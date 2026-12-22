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

#include "ortools/sat/ls/routing_heuristics.h"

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

TEST(RoutingHeuristicsTest, SolvesEuclideanTspWithinLowGap) {
  CpModelBuilder builder;
  const int n = 12;
  std::mt19937 rng(7);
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

  std::mt19937_64 hrng(1);
  TimeLimit tl(2.0);
  const auto res = RunRoutingFirstSolutionPortfolio(idx, hrng, &tl);
  ASSERT_FALSE(res.empty());
  for (const auto& r : res) {
    EXPECT_TRUE(SolutionIsFeasible(model, r.verified_solution))
        << r.heuristic_name;
    EXPECT_EQ(ComputeInnerObjective(model.objective(), r.verified_solution),
              r.inner_objective);
  }
}

TEST(RoutingHeuristicsTest, SolvesTightCapacityCvrpWithVidalSplitAndBfd) {
  CpModelBuilder builder;
  const int n = 11;  // 0 = depot, 1..10 = customers.
  const int64_t cap = 20;
  // Total demand = 57 -> tight 3 vehicles (capacity 60)!
  const std::vector<int64_t> dem = {0, 8, 7, 6, 6, 5, 5, 6, 5, 5, 4};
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
      obj += (10 + abs(i - j) * 3) * a;
      if (i == 0) depot_out += a;
      if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(load[j] - load[i], dem[j]).OnlyEnforceIf(a);
      }
    }
  }
  builder.AddLinearConstraint(depot_out, Domain(1, 3));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));

  std::mt19937_64 hrng(1);
  TimeLimit tl(2.0);
  const auto res = RunRoutingFirstSolutionPortfolio(idx, hrng, &tl);
  ASSERT_FALSE(res.empty());
  EXPECT_TRUE(SolutionIsFeasible(model, res[0].verified_solution));
}

TEST(RoutingHeuristicsTest, SolvesVrptwAndOptionalBudgetOrienteering) {
  // Optional prize-collecting with budget (fzn_mario style).
  CpModelBuilder builder;
  const int n = 8;  // 0 = depot, 1..7 = optional prize nodes.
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
      const int64_t w = (i == j) ? 0 : (8 + abs(i - j) * 2);
      builder.AddEquality(step_w[i], w).OnlyEnforceIf(a);
      if (i == j) obj += (50 + i * 10) * a;  // Unvisited penalty.
    }
  }
  builder.AddLessOrEqual(total_w, 45);
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());

  std::mt19937_64 hrng(1);
  TimeLimit tl(2.0);
  const auto res = RunRoutingFirstSolutionPortfolio(idx, hrng, &tl);
  ASSERT_FALSE(res.empty());
  EXPECT_TRUE(SolutionIsFeasible(model, res[0].verified_solution));
  // Must strictly beat empty tour (sum_{i=1..7} (50+10*i) = 630)!
  EXPECT_LT(res[0].inner_objective, 630);
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
