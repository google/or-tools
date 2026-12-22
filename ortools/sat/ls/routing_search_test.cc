// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "ortools/sat/ls/routing_search.h"

#include <cmath>
#include <cstdint>
#include <random>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(RoutingSearchTest, HgsImprovesCvrpAndVerifiesSolution) {
  CpModelBuilder builder;
  const int n = 15;  // 0 = depot, 1..14 = customers.
  const int64_t cap = 25;
  std::mt19937 rng(123);
  std::uniform_int_distribution<int> coord(0, 100);
  std::uniform_int_distribution<int64_t> dem_dist(3, 9);
  std::vector<int> xs(n), ys(n);
  std::vector<int64_t> dem(n, 0);
  for (int i = 0; i < n; ++i) {
    xs[i] = coord(rng);
    ys[i] = coord(rng);
    if (i > 0) dem[i] = dem_dist(rng);
  }
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> load(n);
  for (int u = 1; u < n; ++u) {
    load[u] = builder.NewIntVar(Domain(dem[u], cap));
  }
  LinearExpr obj;
  LinearExpr depot_out;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      const int64_t d = static_cast<int64_t>(
          std::llround(std::hypot(xs[i] - xs[j], ys[i] - ys[j])));
      obj += d * a;
      if (i == 0) depot_out += a;
      if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(load[j] - load[i], dem[j]).OnlyEnforceIf(a);
      }
    }
  }
  builder.AddLinearConstraint(depot_out, Domain(1, 6));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());

  RoutingLocalSearchEngine engine(idx);
  std::mt19937_64 srng(7);
  TimeLimit tl(1.0);
  int64_t first_obj = -1;
  RoutingSearchCallbacks cbs;
  cbs.on_solution = [&](const RoutingIncumbent& inc) {
    if (first_obj < 0) first_obj = inc.inner_objective;
    EXPECT_TRUE(SolutionIsFeasible(model, inc.verified_solution));
  };
  engine.RunSearch(srng, &tl, cbs);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "HGS_CVRP_VRPTW");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
  EXPECT_LE(engine.best_incumbent().inner_objective, first_obj);
  EXPECT_GT(engine.stats().hgs_generations, 0);
}

TEST(RoutingSearchTest, TspIlsImprovesTourWithDoubleBridge) {
  CpModelBuilder builder;
  const int n = 16;
  std::mt19937 rng(99);
  std::uniform_int_distribution<int> coord(0, 100);
  std::vector<int> xs(n), ys(n);
  for (int i = 0; i < n; ++i) {
    xs[i] = coord(rng);
    ys[i] = coord(rng);
  }
  auto circuit = builder.AddCircuitConstraint();
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      circuit.AddArc(i, j, a);
      const int64_t d = static_cast<int64_t>(
          std::llround(std::hypot(xs[i] - xs[j], ys[i] - ys[j])));
      obj += d * a;
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));

  RoutingLocalSearchEngine engine(idx);
  std::mt19937_64 srng(1);
  TimeLimit tl(0.5);
  engine.RunSearch(srng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "TSP_ILS_GLS");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

TEST(RoutingSearchTest, OptionalBudgetEngineImprovesOrienteering) {
  CpModelBuilder builder;
  const int n = 10;  // 0 = depot, 1..9 = optional prize nodes.
  auto circuit = builder.AddCircuitConstraint();
  std::vector<IntVar> step_w(n);
  LinearExpr total_w;
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    step_w[i] = builder.NewIntVar(Domain(0, 100));
    total_w += step_w[i];
    for (int j = 0; j < n; ++j) {
      if (i == 0 && j == 0) continue;
      BoolVar a = builder.NewBoolVar();
      circuit.AddArc(i, j, a);
      const int64_t w = (i == j) ? 0 : (5 + abs(i - j) * 2);
      builder.AddEquality(step_w[i], w).OnlyEnforceIf(a);
      if (i == j) obj += (40 + i * 15) * a;
    }
  }
  builder.AddLessOrEqual(total_w, 42);
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));

  RoutingLocalSearchEngine engine(idx);
  std::mt19937_64 srng(3);
  TimeLimit tl(0.5);
  engine.RunSearch(srng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "OptionalBudgetILS");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

TEST(RoutingSearchTest, AsymmetricThreeOptAndGlsImproveAtsp) {
  // Asymmetric TSP where the optimal directed cycle is 0 -> 1 -> 2 -> ... -> 11
  // -> 0 (cost 12) and reverse arcs are much more expensive (cost 100), so
  // symmetric 2-opt cannot fix block inversions — asymmetric 3-opt / Or-opt /
  // GLS solve it.
  CpModelBuilder builder;
  const int n = 12;
  auto circuit = builder.AddCircuitConstraint();
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      circuit.AddArc(i, j, a);
      int64_t cost = 40;
      if (j == (i + 1) % n)
        cost = 1;
      else if (i == (j + 1) % n)
        cost = 100;
      obj += cost * a;
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));

  RoutingLocalSearchEngine engine(idx);
  std::mt19937_64 srng(7);
  TimeLimit tl(0.5);
  engine.RunSearch(srng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.best_incumbent().inner_objective, n);
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

TEST(RoutingSearchTest, HgsGuidedEjectionMinimizesVrptwFleet) {
  // 8 customers with tight time windows that pack cleanly into 2 vehicles
  // ({1,2,3,4} and {5,6,7,8}) with a 10,000 per-vehicle startup cost.
  CpModelBuilder builder;
  const int n = 9;  // 0 = depot, 1..8 = customers.
  const std::vector<int64_t> early = {0, 10, 30, 50, 70, 10, 30, 50, 70};
  const std::vector<int64_t> late = {120, 15, 35, 55, 75, 15, 35, 55, 75};
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> t(n);
  for (int u = 1; u < n; ++u) {
    t[u] = builder.NewIntVar(Domain(early[u], late[u]));
  }
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      const BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      const int64_t tr = (i == 0 || j == 0) ? 10 : 20;
      const int64_t cost = (i == 0) ? 10010 : 10;
      obj += cost * a;
      if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j] - t[i], tr).OnlyEnforceIf(a);
      } else if (i == 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j], tr).OnlyEnforceIf(a);
      } else if (i > 0 && j == 0) {
        builder.AddLessOrEqual(t[i], 120 - tr).OnlyEnforceIf(a);
      }
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));

  RoutingLocalSearchEngine engine(idx);
  std::mt19937_64 srng(11);
  TimeLimit tl(1.0);
  engine.RunSearch(srng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "HGS_CVRP_VRPTW");
  // Optimal 2-vehicle objective: 2 * 10010 + 8 * 10 = 20100.
  EXPECT_EQ(engine.best_incumbent().inner_objective, 20100);
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
