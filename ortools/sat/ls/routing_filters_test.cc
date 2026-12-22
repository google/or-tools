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

#include "ortools/sat/ls/routing_filters.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_index.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

TEST(RoutingFiltersTest, DifferentialRandomMovesOnAsymmetricCvrp) {
  CpModelBuilder builder;
  const int n = 10;  // 0 = depot, 1..9 = customers.
  const int64_t cap = 15;
  const std::vector<int64_t> dem = {0, 4, 5, 3, 6, 4, 5, 3, 2, 7};
  std::mt19937 rng(42);
  std::uniform_int_distribution<int64_t> cost_dist(5, 50);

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
      obj += cost_dist(rng) * a;
      if (i == 0) depot_out += a;
      if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(load[j] - load[i], dem[j]).OnlyEnforceIf(a);
      }
    }
  }
  builder.AddLinearConstraint(depot_out, Domain(1, 5));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes(
      {{0, 1, 2, 3, 0}, {0, 4, 5, 6, 0}, {0, 7, 8, 9, 0}, {0, 0}, {0, 0}});
  RoutingFilterManager fm(idx, &state);
  EXPECT_TRUE(fm.IsCurrentFeasible());

  // Run 150 random moves under soft capacity penalty (HGS mode) and verify
  // incremental delta == exact post-commit delta!
  const RoutingPenaltyWeights soft_w{.capacity = 100.0};
  for (int iter = 0; iter < 150; ++iter) {
    const int64_t old_cost = fm.total_cost();
    const int64_t old_cap_ex = fm.total_cap_excess();
    const int mv = iter % 5;
    state.ClearTrial();
    PathPlan p1, p2;
    bool built = false;
    if (mv == 0) {
      // 2-opt on random active path with >= 2 visits.
      const int p = rng() % 3;
      if (state.path_num_visits(p) >= 2) {
        int l = 1 + rng() % state.path_num_visits(p);
        int r = 1 + rng() % state.path_num_visits(p);
        if (l > r) std::swap(l, r);
        if (l < r && state.BuildTwoOptPlan(p, l, r, &p1)) {
          state.StagePlan(p1);
          built = true;
        }
      }
    } else if (mv == 1) {
      // Inter-route Relocate (1 or 2 nodes).
      const int sp = rng() % 4;
      const int dp = rng() % 5;
      if (sp != dp && state.path_num_visits(sp) >= 1) {
        const int pos = 1 + rng() % state.path_num_visits(sp);
        const int dst_after = rng() % (state.path_size(dp) - 1);
        if (state.BuildRelocatePlan(sp, pos, 1, dp, dst_after, false, &p1,
                                    &p2)) {
          state.StagePlan(p1);
          state.StagePlan(p2);
          built = true;
        }
      }
    } else if (mv == 2) {
      // Inter-route Swap(1,1).
      const int pa = rng() % 3;
      const int pb = (pa + 1 + rng() % 2) % 3;
      if (state.path_num_visits(pa) >= 1 && state.path_num_visits(pb) >= 1) {
        const int posa = 1 + rng() % state.path_num_visits(pa);
        const int posb = 1 + rng() % state.path_num_visits(pb);
        if (state.BuildSwapPlan(pa, posa, 1, pb, posb, 1, &p1, &p2)) {
          state.StagePlan(p1);
          state.StagePlan(p2);
          built = true;
        }
      }
    } else if (mv == 3) {
      // 2-opt* between two routes.
      const int pa = rng() % 3;
      const int pb = (pa + 1) % 3;
      const int posa = rng() % (state.path_size(pa) - 1);
      const int posb = rng() % (state.path_size(pb) - 1);
      if (state.BuildTwoOptStarPlan(pa, posa, pb, posb, &p1, &p2)) {
        state.StagePlan(p1);
        state.StagePlan(p2);
        built = true;
      }
    } else {
      // SWAP* between two routes.
      const int pa = rng() % 3;
      const int pb = (pa + 1) % 3;
      if (state.path_num_visits(pa) >= 2 && state.path_num_visits(pb) >= 2) {
        const int posa = 1 + rng() % state.path_num_visits(pa);
        const int posb = 1 + rng() % state.path_num_visits(pb);
        const int insa = rng() % (state.path_size(pa) - 2);
        const int insb = rng() % (state.path_size(pb) - 2);
        if (state.BuildSwapStarPlan(pa, posa, insa, pb, posb, insb, &p1, &p2)) {
          state.StagePlan(p1);
          state.StagePlan(p2);
          built = true;
        }
      }
    }
    if (!built) continue;

    RouteMoveEval ev;
    if (!fm.EvaluateStaged(soft_w, kInf, &ev)) {
      fm.RevertStaged();
      continue;
    }
    fm.CommitStaged();
    EXPECT_EQ(fm.total_cost() - old_cost, ev.cost_delta) << "iter=" << iter;
    EXPECT_EQ(fm.total_cap_excess() - old_cap_ex, ev.cap_excess_delta)
        << "iter=" << iter;
    if (fm.IsCurrentFeasible()) {
      std::vector<int64_t> sol;
      ASSERT_TRUE(idx.WriteSolution(state, &sol));
      EXPECT_TRUE(SolutionIsFeasible(model, sol));
      EXPECT_EQ(ComputeInnerObjective(model.objective(), sol), fm.total_cost());
    }
  }
}

// Objective terms on customer visit times, some negative (serve late), are not
// minimized by earliest arrivals: moves are priced by optimal route timing
// (`ChainTiming`), and `WriteSolution()` must write those optimal times.
TEST(RoutingFiltersTest, DifferentialRandomMovesWithVisitTimeObjective) {
  CpModelBuilder builder;
  const int n = 8;  // 0 = depot, 1..7 = customers.
  std::mt19937 rng(7);
  std::uniform_int_distribution<int64_t> travel_dist(3, 20);
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> time(n);
  LinearExpr obj;
  LinearExpr depot_out;
  for (int u = 1; u < n; ++u) {
    time[u] = builder.NewIntVar(Domain(10 * u, 10 * u + 150));
    obj += (u % 3 == 0 ? -2 : (u % 3 == 1 ? 1 : 0)) * time[u];
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      const BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      const int64_t travel = travel_dist(rng);
      obj += travel * a;
      if (i == 0) depot_out += a;
      if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(time[j] - time[i], travel).OnlyEnforceIf(a);
      }
    }
  }
  builder.AddLinearConstraint(depot_out, Domain(1, 4));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_FALSE(idx.objective().is_pure_arc_cost);

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 0}, {0, 4, 5, 0}, {0, 6, 7, 0}, {0, 0}});
  RoutingFilterManager fm(idx, &state);
  const RoutingPenaltyWeights soft_w{.time_warp = 100.0};
  int num_checked = 0;
  for (int iter = 0; iter < 300; ++iter) {
    const int64_t old_cost = fm.total_cost();
    state.ClearTrial();
    PathPlan p1, p2;
    const int sp = rng() % 4;
    const int dp = rng() % 4;
    if (state.path_num_visits(sp) == 0) continue;
    const int pos = 1 + rng() % state.path_num_visits(sp);
    if (sp == dp) {
      const int r = 1 + rng() % state.path_num_visits(sp);
      if (pos >= r || !state.BuildTwoOptPlan(sp, pos, r, &p1)) continue;
      state.StagePlan(p1);
    } else {
      const int dst_after = rng() % (state.path_size(dp) - 1);
      if (!state.BuildRelocatePlan(sp, pos, 1, dp, dst_after, false, &p1,
                                   &p2)) {
        continue;
      }
      state.StagePlan(p1);
      state.StagePlan(p2);
    }
    RouteMoveEval ev;
    if (!fm.EvaluateStaged(soft_w, kInf, &ev)) {
      fm.RevertStaged();
      continue;
    }
    fm.CommitStaged();
    EXPECT_EQ(fm.total_cost() - old_cost, ev.cost_delta) << "iter=" << iter;
    if (fm.IsCurrentFeasible()) {
      std::vector<int64_t> sol;
      ASSERT_TRUE(idx.WriteSolution(state, &sol));
      EXPECT_TRUE(SolutionIsFeasible(model, sol)) << "iter=" << iter;
      EXPECT_EQ(ComputeInnerObjective(model.objective(), sol), fm.total_cost())
          << "iter=" << iter;
      ++num_checked;
    }
  }
  EXPECT_GT(num_checked, 20);
}

// `FastRelocateDelta()` must agree with `EvaluateStaged()` (accept/reject and
// penalized delta) on every relocate / or-opt move, in both soft-capacity and
// strict-hard modes, including reversed segments and intra-route moves.
TEST(RoutingFiltersTest, FastRelocateDeltaMatchesEvaluateStaged) {
  CpModelBuilder builder;
  const int n = 12;
  const int64_t cap = 18;
  const std::vector<int64_t> dem = {0, 4, 5, 3, 6, 4, 5, 3, 2, 7, 3, 4};
  std::mt19937 rng(7);
  std::uniform_int_distribution<int64_t> cost_dist(5, 60);
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> load(n);
  for (int u = 1; u < n; ++u) load[u] = builder.NewIntVar(Domain(dem[u], cap));
  LinearExpr obj;
  LinearExpr depot_out;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      obj += cost_dist(rng) * a;  // Asymmetric costs exercise reversal.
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
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 4, 0},
                     {0, 5, 6, 7, 0},
                     {0, 8, 9, 10, 11, 0},
                     {0, 0},
                     {0, 0},
                     {0, 0}});
  RoutingFilterManager fm(idx, &state);
  ASSERT_TRUE(fm.supports_fast_relocate());

  int num_compared = 0;
  for (const RoutingPenaltyWeights w :
       {RoutingPenaltyWeights{.capacity = 37.0}, RoutingPenaltyWeights{}}) {
    for (int iter = 0; iter < 400; ++iter) {
      const int sp = rng() % 3;
      const int dp = rng() % 3;
      const int nv = state.path_num_visits(sp);
      if (nv == 0) continue;
      const int pos = 1 + rng() % nv;
      const int len = 1 + rng() % std::min(3, nv - pos + 1);
      const int vpos = rng() % (state.path_size(dp) - 1);
      const bool rev = len > 1 && (rng() % 2 == 0);
      if (sp == dp && vpos >= pos - 1 && vpos < pos + len) continue;
      double fast_pen = 0.0;
      const auto fe =
          fm.FastRelocateDelta(sp, pos, len, dp, vpos, rev, w, &fast_pen);
      state.ClearTrial();
      PathPlan p1, p2;
      ASSERT_TRUE(
          state.BuildRelocatePlan(sp, pos, len, dp, vpos, rev, &p1, &p2));
      state.StagePlan(p1);
      if (sp != dp) state.StagePlan(p2);
      RouteMoveEval ev;
      const bool staged_ok = fm.EvaluateStaged(w, kInf, &ev);
      if (fe == RoutingFilterManager::FastEval::kFallback) {
        fm.RevertStaged();
        continue;
      }
      ++num_compared;
      ASSERT_EQ(fe == RoutingFilterManager::FastEval::kComputed, staged_ok)
          << "iter=" << iter;
      if (staged_ok) {
        EXPECT_DOUBLE_EQ(fast_pen, ev.penalized_delta) << "iter=" << iter;
      }
      // Commit improving soft moves to diversify the tested states.
      if (staged_ok && ev.penalized_delta < 0 && w.capacity > 0) {
        fm.CommitStaged();
      } else {
        fm.RevertStaged();
      }
    }
  }
  EXPECT_GT(num_compared, 300);

  // Inter-route Swap(1..2, 1..2) must match `EvaluateStaged()` as well.
  int num_swaps = 0;
  for (const RoutingPenaltyWeights w :
       {RoutingPenaltyWeights{.capacity = 37.0}, RoutingPenaltyWeights{}}) {
    for (int iter = 0; iter < 300; ++iter) {
      const int p1 = rng() % 3;
      const int p2 = (p1 + 1 + rng() % 2) % 3;
      const int nv1 = state.path_num_visits(p1);
      const int nv2 = state.path_num_visits(p2);
      if (nv1 == 0 || nv2 == 0) continue;
      const int pos1 = 1 + rng() % nv1;
      const int pos2 = 1 + rng() % nv2;
      const int l1 = 1 + rng() % std::min(2, nv1 - pos1 + 1);
      const int l2 = 1 + rng() % std::min(2, nv2 - pos2 + 1);
      double fast_pen = 0.0;
      const auto fe =
          fm.FastSwapDelta(p1, pos1, l1, p2, pos2, l2, w, &fast_pen);
      state.ClearTrial();
      PathPlan pl1, pl2;
      ASSERT_TRUE(state.BuildSwapPlan(p1, pos1, l1, p2, pos2, l2, &pl1, &pl2));
      state.StagePlan(pl1);
      state.StagePlan(pl2);
      RouteMoveEval ev;
      const bool staged_ok = fm.EvaluateStaged(w, kInf, &ev);
      ++num_swaps;
      ASSERT_EQ(fe == RoutingFilterManager::FastEval::kComputed, staged_ok)
          << "iter=" << iter;
      if (staged_ok) {
        EXPECT_DOUBLE_EQ(fast_pen, ev.penalized_delta) << "iter=" << iter;
      }
      if (staged_ok && ev.penalized_delta < 0 && w.capacity > 0) {
        fm.CommitStaged();
      } else {
        fm.RevertStaged();
      }
    }
  }
  EXPECT_GT(num_swaps, 300);

  // Inter-route 2-opt* (tail exchange) must match `EvaluateStaged()` too.
  int num_two_opt_star = 0;
  for (const RoutingPenaltyWeights w :
       {RoutingPenaltyWeights{.capacity = 37.0}, RoutingPenaltyWeights{}}) {
    for (int iter = 0; iter < 300; ++iter) {
      const int p1 = rng() % 3;
      const int p2 = (p1 + 1 + rng() % 2) % 3;
      const int pos1 = rng() % (state.path_size(p1) - 1);
      const int pos2 = rng() % (state.path_size(p2) - 1);
      state.ClearTrial();
      PathPlan pl1, pl2;
      if (!state.BuildTwoOptStarPlan(p1, pos1, p2, pos2, &pl1, &pl2)) continue;
      double fast_pen = 0.0;
      const auto fe = fm.FastTwoOptStarDelta(p1, pos1, p2, pos2, w, &fast_pen);
      state.StagePlan(pl1);
      state.StagePlan(pl2);
      RouteMoveEval ev;
      const bool staged_ok = fm.EvaluateStaged(w, kInf, &ev);
      if (fe == RoutingFilterManager::FastEval::kFallback) {
        fm.RevertStaged();
        continue;
      }
      ++num_two_opt_star;
      ASSERT_EQ(fe == RoutingFilterManager::FastEval::kComputed, staged_ok)
          << "iter=" << iter;
      if (staged_ok) {
        EXPECT_DOUBLE_EQ(fast_pen, ev.penalized_delta) << "iter=" << iter;
      }
      if (staged_ok && ev.penalized_delta < 0 && w.capacity > 0) {
        fm.CommitStaged();
      } else {
        fm.RevertStaged();
      }
    }
  }
  EXPECT_GT(num_two_opt_star, 300);

  // The fast `FindTop3Insertions()` path must return the 3 best positions with
  // the exact `EvaluateSingleInsert()` deltas.
  for (const RoutingPenaltyWeights w :
       {RoutingPenaltyWeights{.capacity = 1e-9}, RoutingPenaltyWeights{}}) {
    for (int node = 1; node < n; ++node) {
      for (int path = 0; path < 3; ++path) {
        if (!state.is_active(node) || state.node_path(node) == path) continue;
        std::array<InsertionSlot, 3> top3;
        const int count = fm.FindTop3Insertions(node, path, w, &top3);
        std::vector<double> all;
        for (int pos = 0; pos + 1 < state.path_size(path); ++pos) {
          RouteMoveEval ev;
          if (fm.EvaluateSingleInsert(node, path, pos, w, kInf, &ev)) {
            all.push_back(ev.penalized_delta);
          }
        }
        std::sort(all.begin(), all.end());
        ASSERT_EQ(count, std::min<int>(3, all.size()));
        for (int k = 0; k < count; ++k) {
          RouteMoveEval ev;
          ASSERT_TRUE(fm.EvaluateSingleInsert(node, path, top3[k].after_pos, w,
                                              kInf, &ev));
          EXPECT_DOUBLE_EQ(top3[k].penalized_delta, ev.penalized_delta);
          EXPECT_EQ(top3[k].cost_delta, ev.cost_delta);
          EXPECT_DOUBLE_EQ(top3[k].penalized_delta, all[k]);
        }
      }
    }
  }
}

TEST(RoutingFiltersTest, VrptwMonoidAndSingleInsertExactMatch) {
  CpModelBuilder builder;
  const int n = 6;  // 0 = depot, 1..5 = customers.
  const std::vector<int64_t> early = {0, 10, 25, 45, 20, 60};
  const std::vector<int64_t> late = {120, 35, 50, 75, 45, 95};
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> t(n);
  for (int u = 1; u < n; ++u) {
    t[u] = builder.NewIntVar(Domain(early[u], late[u]));
  }
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      const int64_t dur = 10 + ((i * 3 + j * 5) % 9);
      obj += dur * a;
      if (i == 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j], dur).OnlyEnforceIf(a);
      } else if (i > 0 && j == 0) {
        builder.AddLessOrEqual(t[i], 120 - dur).OnlyEnforceIf(a);
      } else if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j] - t[i], dur).OnlyEnforceIf(a);
      }
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());
  ASSERT_EQ(idx.dimensions().size(), 1);
  ASSERT_EQ(idx.dimensions()[0].kind, ArcDimensionPrimitive::Kind::kTimeWindow);

  // Start with customers 1, 2, 3 on route 0; customers 4, 5 inactive.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 0}, {0, 0}, {0, 0}, {0, 0}, {0, 0}});
  RoutingFilterManager fm(idx, &state);
  ASSERT_TRUE(fm.IsCurrentFeasible());

  // Compare EvaluateSingleInsert vs
  // StagePlan(BuildInsertNodePlan)+EvaluateStaged for every position of
  // inactive node 4 on route 0 (both hard & soft TW).
  const RoutingPenaltyWeights soft_tw{.time_warp = 50.0};
  for (int pos = 0; pos <= state.path_size(0) - 2; ++pos) {
    RouteMoveEval fast_ev;
    const bool fast_ok =
        fm.EvaluateSingleInsert(4, 0, pos, soft_tw, kInf, &fast_ev);
    state.ClearTrial();
    PathPlan plan;
    ASSERT_TRUE(state.BuildInsertNodePlan(4, 0, pos, &plan));
    state.StagePlan(plan);
    RouteMoveEval staged_ev;
    const bool staged_ok = fm.EvaluateStaged(soft_tw, kInf, &staged_ev);
    fm.RevertStaged();

    ASSERT_EQ(fast_ok, staged_ok) << "pos=" << pos;
    if (fast_ok) {
      EXPECT_EQ(fast_ev.cost_delta, staged_ev.cost_delta);
      EXPECT_EQ(fast_ev.tw_excess_delta, staged_ev.tw_excess_delta);
      EXPECT_DOUBLE_EQ(fast_ev.penalized_delta, staged_ev.penalized_delta);
    }
  }

  // Test FindTop3Insertions ordering.
  std::array<InsertionSlot, 3> top3;
  const int cnt = fm.FindTop3Insertions(4, 0, soft_tw, &top3);
  EXPECT_EQ(cnt, 3);
  EXPECT_LE(top3[0].penalized_delta, top3[1].penalized_delta);
  EXPECT_LE(top3[1].penalized_delta, top3[2].penalized_delta);
}

TEST(RoutingFiltersTest, OptionalPrizeAndBudgetMakeActiveInactive) {
  CpModelBuilder builder;
  const int n = 5;  // 0 = depot, 1..4 = optional prize nodes.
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
      const int64_t w = (i == j) ? 0 : (10 + i + j);
      builder.AddEquality(step_w[i], w).OnlyEnforceIf(a);
      if (i == j) obj += 100 * a;  // Unvisited penalty.
    }
  }
  builder.AddLessOrEqual(total_w, 42);
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 0}});
  RoutingFilterManager fm(idx, &state);
  EXPECT_TRUE(fm.IsCurrentFeasible());
  // 3 unvisited optional nodes (2, 3, 4) -> cost = 300.
  EXPECT_EQ(fm.total_cost(), 300);

  // Insert node 2 after depot (0 -> 2 -> 1 -> 0): budget = 12+13+11 = 36 <= 42!
  const RoutingPenaltyWeights hard_w;
  int best_pos = -1;
  RouteMoveEval ev;
  ASSERT_TRUE(fm.FindBestInsertion(2, 0, hard_w, &best_pos, &ev));
  EXPECT_EQ(ev.cost_delta, -100);
  state.ClearTrial();
  PathPlan plan;
  ASSERT_TRUE(state.BuildInsertNodePlan(2, 0, best_pos, &plan));
  state.StagePlan(plan);
  RouteMoveEval ev2;
  ASSERT_TRUE(fm.EvaluateStaged(hard_w, kInf, &ev2));
  EXPECT_EQ(ev2.cost_delta, -100);
  fm.CommitStaged();
  EXPECT_EQ(fm.total_cost(), 200);

  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(ComputeInnerObjective(model.objective(), sol), 200);

  // Inserting node 3 exceeds budget 42 -> must be rejected in hard mode!
  EXPECT_FALSE(fm.FindBestInsertion(3, 0, hard_w, &best_pos, &ev));

  // Removing node 1 restores cost +100 and remains feasible!
  state.ClearTrial();
  ASSERT_TRUE(state.BuildRemoveNodePlan(1, &plan));
  state.StagePlan(plan);
  ASSERT_TRUE(fm.EvaluateStaged(hard_w, kInf, &ev2));
  EXPECT_EQ(ev2.cost_delta, +100);
  fm.CommitStaged();
  EXPECT_EQ(fm.total_cost(), 300);
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(RoutingFiltersTest, ReversedSplitLinkExactDepotStartObjectiveDelta) {
  // Verify O(1) TimeWarpSummary `-latest` objective matches
  // ComputeInnerObjective exactly before and after a 2-opt move on a
  // predecessor-encoded TSPTW.
  CpModelBuilder builder;
  constexpr int n = 4;
  const int64_t dist[n][n] = {
      {0, 10, 20, 30},
      {12, 0, 15, 25},
      {18, 15, 0, 10},
      {22, 25, 10, 0},
  };
  const int64_t early[n] = {0, 5, 30, 50};
  const int64_t late[n] = {200, 150, 150, 150};

  CircuitConstraint circuit = builder.AddCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  for (int v = 0; v < n; ++v) {
    for (int u = 0; u < n; ++u) {
      if (v == u) continue;
      x[v][u] = builder.NewBoolVar();
      circuit.AddArc(v, u, x[v][u]);
    }
  }
  std::vector<IntVar> ave(n), prev_dep(n), arr(n), dep(n);
  prev_dep[0] = builder.NewIntVar({0, 200});
  for (int v = 1; v < n; ++v) {
    ave[v] = builder.NewIntVar({0, 50});
    prev_dep[v] = builder.NewIntVar({0, 200});
    arr[v] = builder.NewIntVar({0, 200});
    dep[v] = builder.NewIntVar({early[v], late[v]});
  }
  for (int v = 1; v < n; ++v) {
    builder.AddEquality(arr[v], prev_dep[v] + ave[v]);
    builder.AddMaxEquality(dep[v], {LinearExpr(early[v]), LinearExpr(arr[v])});
    for (int u = 0; u < n; ++u) {
      if (u == v) continue;
      builder.AddEquality(ave[v], dist[u][v]).OnlyEnforceIf(x[v][u]);
      if (u == 0) {
        builder.AddEquality(prev_dep[v], 0).OnlyEnforceIf(x[v][0]);
      } else {
        builder.AddEquality(prev_dep[v], dep[u]).OnlyEnforceIf(x[v][u]);
      }
    }
  }
  LinearExpr obj(prev_dep[0]);
  for (int u = 1; u < n; ++u) {
    builder.AddEquality(prev_dep[0], dep[u]).OnlyEnforceIf(x[0][u]);
    obj += dist[u][0] * x[0][u];
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.is_pure());

  // Reversed tour 0 -> 1 -> 2 -> 3 -> 0 (forward 0 -> 3 -> 2 -> 1 -> 0):
  //   dep[3] = 50, dep[2] = max(30, 60) = 60, dep[1] = max(5, 75) = 75,
  //   prev_dep[0] = 75, return dist[1][0] = 12 => obj = 87.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 0}});
  RoutingFilterManager fm(idx, &state);
  ASSERT_TRUE(fm.IsCurrentFeasible());
  EXPECT_EQ(fm.total_cost(), 87);

  // Reverse [1..3] -> 0 -> 3 -> 2 -> 1 -> 0 (forward 0 -> 1 -> 2 -> 3 -> 0):
  //   obj drops from 87 to 72 (cost_delta = -15).
  state.ClearTrial();
  PathPlan plan;
  ASSERT_TRUE(state.BuildTwoOptPlan(0, 1, 3, &plan));
  state.StagePlan(plan);
  RouteMoveEval ev;
  const RoutingPenaltyWeights hard_w;
  ASSERT_TRUE(fm.EvaluateStaged(hard_w, 0.0, &ev));
  EXPECT_TRUE(ev.hard_feasible);
  EXPECT_EQ(ev.cost_delta, -15);
  fm.CommitStaged();
  EXPECT_EQ(fm.total_cost(), 72);

  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(ComputeInnerObjective(model.objective(), sol), 72);
}

TEST(RoutingFiltersTest, EnforcesTwoArcChainBounds) {
  // 0 = depot, 1..3 = customers. Customer 2's dimension var was eliminated by
  // presolve, leaving a 2-arc chain bound `(1->2 ∧ 2->3) => y[1] <= 15`.
  // Since `0->1 => y[1] >= 20`, route [0, 1, 2, 3, 0] is infeasible while
  // [0, 1, 2, 0] + [0, 3, 0] is feasible.
  CpModelBuilder builder;
  const int n = 4;
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  const IntVar y1 = builder.NewIntVar(Domain(0, 100));
  const IntVar y3 = builder.NewIntVar(Domain(0, 100));
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = builder.NewBoolVar();
      routes.AddArc(i, j, x[i][j]);
      obj += 10 * x[i][j];
    }
  }
  // Link y1 and y3 into one dimension via transitions.
  builder.AddGreaterOrEqual(y3 - y1, 5).OnlyEnforceIf(x[1][3]);
  builder.AddGreaterOrEqual(y1 - y3, 5).OnlyEnforceIf(x[3][1]);
  builder.AddGreaterOrEqual(y1, 20).OnlyEnforceIf(x[0][1]);
  builder.AddGreaterOrEqual(y3, 10).OnlyEnforceIf(x[0][3]);
  // 2-arc chain bound: `(x[1][2] ∧ x[2][3]) => y[1] <= 15`.
  builder.AddLessOrEqual(y1, 15).OnlyEnforceIf({x[1][2], x[2][3]});
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  ASSERT_EQ(idx.dimensions().size(), 1);
  ASSERT_EQ(idx.dimensions()[0].arc_pair_bounds.size(), 1);

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 0}, {0, 0}, {0, 0}});
  RoutingFilterManager fm_bad(idx, &state);
  EXPECT_FALSE(fm_bad.IsCurrentFeasible());
  EXPECT_EQ(fm_bad.total_tw_excess(), 5);

  state.ResetRoutes({{0, 1, 2, 0}, {0, 3, 0}, {0, 0}});
  RoutingFilterManager fm_ok(idx, &state);
  EXPECT_TRUE(fm_ok.IsCurrentFeasible());
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
