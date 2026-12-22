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

#include "ortools/sat/ls/scheduling_index.h"

#include <cstdint>
#include <vector>

#include "absl/algorithm/container.h"
#include "gtest/gtest.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(SchedulingIndexTest, ExtractsFjspWithRedundantCumulativeAndWriteback) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 20});
  const IntVar s1 = cp.NewIntVar({0, 20});
  const IntVar mk = cp.NewIntVar({0, 30});

  // Task 0 has 2 alternative machines controlled by complementary {p, ~p}.
  const BoolVar p = cp.NewBoolVar();
  const IntervalVar iv0_main = cp.NewFixedSizeIntervalVar(s0, 4);
  const IntervalVar iv0_m0 = cp.NewOptionalFixedSizeIntervalVar(s0, 4, p);
  const IntervalVar iv0_m1 = cp.NewOptionalFixedSizeIntervalVar(s0, 4, p.Not());

  // Task 1 mandatory on M0.
  const IntervalVar iv1_m0 = cp.NewFixedSizeIntervalVar(s1, 5);

  cp.AddNoOverlap({iv0_m0, iv1_m0});
  cp.AddNoOverlap({iv0_m1});
  // Redundant global cumulative relaxation over main intervals (as presolve
  // adds on 47/50 `jssp_fjssp`).
  cp.AddCumulative(2).AddDemand(iv0_main, 1).AddDemand(iv1_m0, 1);

  cp.AddLessOrEqual(s0 + 4, mk);
  cp.AddLessOrEqual(s1 + 5, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.is_pure());
  EXPECT_EQ(index.num_tasks(), 2);
  EXPECT_EQ(index.num_machines(), 2);
  EXPECT_EQ(index.num_cumulatives(), 1);
  EXPECT_EQ(index.num_active_cumulatives(), 0);  // Redundant clique stripped!
  EXPECT_TRUE(index.has_multi_mode());
  EXPECT_TRUE(index.objective().has_makespan);
  EXPECT_EQ(index.num_residual_constraints(), 0);

  // Assign task 0 -> mode 1 (M1, start 0), task 1 -> mode 0 (M0, start 0):
  // makespan = 5.
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(/*task_starts=*/{0, 0}, /*task_modes=*/{1, 0},
                                  /*task_active=*/{1, 1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[mk.index()], 5);
}

TEST(SchedulingIndexTest, ExtractsWeightedTardinessAndEarliness) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar e0 = cp.NewIntVar({0, 35});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar e1 = cp.NewIntVar({0, 35});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, 5, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, 4, e1);
  cp.AddNoOverlap({iv0, iv1});

  // Tardiness via linear inequality (`jssp_wt`): tard0 >= e0 - 6.
  const IntVar tard0 = cp.NewIntVar({0, 30});
  cp.AddGreaterOrEqual(tard0, e0 - 6);

  // Earliness + tardiness via `lin_max` (`fzn_rcpsp-wet`):
  // earl1 = max(0, 10 - e1), tard1 = max(0, e1 - 10).
  const IntVar earl1 = cp.NewIntVar({0, 30});
  const IntVar tard1 = cp.NewIntVar({0, 30});
  cp.AddMaxEquality(earl1, {LinearExpr(0), LinearExpr(10) - e1});
  cp.AddMaxEquality(tard1, {LinearExpr(0), e1 - 10});

  cp.Minimize(3 * tard0 + 2 * earl1 + 5 * tard1);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.is_pure());
  EXPECT_FALSE(index.objective().has_makespan);
  EXPECT_TRUE(index.objective().has_earliness);
  EXPECT_EQ(index.objective().piecewise_terms.size(), 3);

  // Schedule iv0 at [0, 5] (tard0=0) and iv1 at [6, 10] (earl1=0, tard1=0)!
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution({0, 6}, {0, 0}, {1, 1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[tard0.index()], 0);
  EXPECT_EQ(sol[earl1.index()], 0);
  EXPECT_EQ(sol[tard1.index()], 0);
}

TEST(SchedulingIndexTest, ExtractsMultiModeRcpspAndNonRenewable) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 20});
  const IntVar d0 = cp.NewIntVar({2, 5});
  const IntVar e0 = cp.NewIntVar({0, 25});
  const IntVar q0 = cp.NewIntVar({1, 3});
  const IntVar nr0 = cp.NewIntVar({2, 6});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  cp.AddCumulative(4).AddDemand(iv0, q0);

  const BoolVar m0 = cp.NewBoolVar();
  const BoolVar m1 = cp.NewBoolVar();
  cp.AddExactlyOne({m0, m1});
  // Mode 0: dur=2, ren_dem=3, nr=6. Mode 1: dur=5, ren_dem=1, nr=2.
  cp.AddEquality(d0, 2 * m0 + 5 * m1);
  cp.AddEquality(q0, 3 * m0 + 1 * m1);
  cp.AddEquality(nr0, 6 * m0 + 2 * m1);
  // Non-renewable capacity = 4 (forces Mode 1!).
  cp.AddLessOrEqual(nr0, 4);

  const IntVar mk = cp.NewIntVar({0, 25});
  cp.AddLessOrEqual(e0, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.is_pure());
  EXPECT_TRUE(index.has_multi_mode());
  EXPECT_EQ(index.num_tasks(), 1);
  ASSERT_EQ(index.tasks()[0].modes.size(), 2);
  EXPECT_EQ(index.tasks()[0].modes[0].duration, 2);
  EXPECT_EQ(index.tasks()[0].modes[1].duration, 5);
  EXPECT_EQ(index.num_non_renewables(), 1);
  EXPECT_EQ(index.non_renewables()[0].capacity, 4);

  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution({0}, {1}, {1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[mk.index()], 5);
}

TEST(SchedulingIndexTest, ExtractsSdstSetupCircuitAndWriteback) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 40});
  const IntVar s1 = cp.NewIntVar({0, 40});
  const IntVar mk = cp.NewIntVar({0, 50});
  const IntervalVar iv0 = cp.NewFixedSizeIntervalVar(s0, 4);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddNoOverlap({iv0, iv1});

  // Circuit over depot=0, task0=1, task1=2 with setup times:
  // depot->1: init=2, depot->2: init=0, 1->2: setup=5, 2->1: setup=1.
  const BoolVar a01 = cp.NewBoolVar();
  const BoolVar a02 = cp.NewBoolVar();
  const BoolVar a12 = cp.NewBoolVar();
  const BoolVar a21 = cp.NewBoolVar();
  const BoolVar a10 = cp.NewBoolVar();
  const BoolVar a20 = cp.NewBoolVar();
  auto cir = cp.AddCircuitConstraint();
  cir.AddArc(0, 1, a01);
  cir.AddArc(0, 2, a02);
  cir.AddArc(1, 2, a12);
  cir.AddArc(2, 1, a21);
  cir.AddArc(1, 0, a10);
  cir.AddArc(2, 0, a20);

  cp.AddGreaterOrEqual(s0, 2).OnlyEnforceIf(a01);
  cp.AddGreaterOrEqual(s1, s0 + 4 + 5).OnlyEnforceIf(a12);
  cp.AddGreaterOrEqual(s0, s1 + 3 + 1).OnlyEnforceIf(a21);
  cp.AddLessOrEqual(s0 + 4, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.has_setup_circuits());
  EXPECT_TRUE(index.is_pure());
  ASSERT_EQ(index.num_machines(), 1);
  ASSERT_TRUE(index.machines()[0].setup.valid());
  EXPECT_EQ(index.machines()[0].setup.init_setup_est[0], 2);
  EXPECT_EQ(index.machines()[0].setup.setup_time[0][1], 5);
  EXPECT_EQ(index.machines()[0].setup.setup_time[1][0], 1);

  // Optimal order: task 1 at [0, 3], setup 1 -> task 0 at [4, 8], mk = 8.
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution({4, 0}, {0, 0}, {1, 1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[mk.index()], 8);
}

TEST(SchedulingIndexTest, ExtractsMaxLagPrecedencesAndResidualSideRows) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv0 = cp.NewFixedSizeIntervalVar(s0, 4);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(2).AddDemand(iv0, 1).AddDemand(iv1, 1);
  // Two-sided lag: 4 <= s1 - s0 <= 10 (has_max_lag = true).
  cp.AddLinearConstraint(s1 - s0, Domain(4, 10));
  // Extra side constraint (goes to Residual Set R): s0 + s1 >= 8.
  cp.AddGreaterOrEqual(s0 + s1, 8);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(s0 + 4, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.has_max_lag());
  EXPECT_FALSE(index.is_pure());
  EXPECT_EQ(index.num_residual_constraints(), 1);
}

TEST(SchedulingIndexTest,
     ExtractsUncapacitatedMilestoneChainWithoutStealingMk) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar milestone = cp.NewIntVar({0, 30});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar mk = cp.NewIntVar({0, 40});
  const IntervalVar iv0 = cp.NewFixedSizeIntervalVar(s0, 4);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddNoOverlap({iv0, iv1});

  // Uncapacitated waiting/milestone step between iv0 and iv1:
  // s0 + 4 <= milestone, milestone + 5 <= s1.
  cp.AddLessOrEqual(s0 + 4, milestone);
  cp.AddLessOrEqual(milestone + 5, s1);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.is_pure());
  EXPECT_EQ(index.num_tasks(), 3);  // iv0, iv1, + duration-0 milestone.
  EXPECT_EQ(index.num_residual_constraints(), 0);
  EXPECT_TRUE(index.objective().has_makespan);
  EXPECT_EQ(index.objective().makespan_var, mk.index());

  // Schedule s0=0, s1=9, milestone=4 -> mk = 12.
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution({0, 9, 4}, {0, 0, 0}, {1, 1, 1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[milestone.index()], 4);
  EXPECT_EQ(sol[mk.index()], 12);
}

TEST(SchedulingIndexTest, ExtractsTwoModeEnforcedMaxLagAndModeConflicts) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar({2, 5});
  const IntVar e0 = cp.NewIntVar({0, 35});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar d1 = cp.NewIntVar({3, 6});
  const IntVar e1 = cp.NewIntVar({0, 36});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, d1, e1);
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, 2);

  // Two-mode tasks encoded via single booleans `b0`, `b1`.
  const BoolVar b0 = cp.NewBoolVar();
  const BoolVar b1 = cp.NewBoolVar();
  cp.AddEquality(d0, 2 + 3 * b0);
  cp.AddEquality(d1, 3 + 3 * b1);

  // Mode-pair max-lag precedences:
  //   (b0 && b1) => 2 <= s1 - s0 <= 6
  //   (~b0 && b1) => s1 - s0 >= 4
  cp.AddLinearConstraint(s1 - s0, Domain(2, 6)).OnlyEnforceIf({b0, b1});
  cp.AddGreaterOrEqual(s1 - s0, 4).OnlyEnforceIf({b0.Not(), b1});

  // Mode conflict: cannot pick both `b0 == 0` and `b1 == 0`.
  cp.AddAtMostOne({b0.Not(), b1.Not()});

  // Mode-enforced makespan lag exceeding duration (`mk >= s0 + 7` when `b0`).
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(s0 + 7, mk).OnlyEnforceIf(b0);
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);

  const CpModelProto model = cp.Build();
  SchedulingIndex index;
  index.Build(model);

  EXPECT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.is_pure());
  EXPECT_TRUE(index.has_multi_mode());
  EXPECT_TRUE(index.has_max_lag());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  EXPECT_EQ(index.mode_conflicts().size(), 1);
  EXPECT_GE(index.precedences().size(), 3);

  // Mode 0 of task 0 has `b0 == 1` (dur=5, min_makespan_lag=7).
  // Schedule s0=0, s1=2 with modes (0, 0) -> mk = max(0+7, 2+6) = 8.
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution({0, 2}, {0, 0}, {1, 1}, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[mk.index()], 8);
}

// Task 0's two modes have the same duration and demand, so its mode Boolean
// `h` appears only in the enforcement of mode-pair lags with task 1 (as after
// presolve on multi-mode RCPSP/max). The index must promote `h` to a mode
// literal of task 0 so that these lags are precedences, not residual rows.
TEST(SchedulingIndexTest, PromotesHiddenModeLiteralFromEnforcedLags) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar d1 = cp.NewIntVar({3, 6});
  const IntVar e1 = cp.NewIntVar({0, 36});
  const IntervalVar iv0 = cp.NewFixedSizeIntervalVar(s0, 4);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, d1, e1);
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, 2);
  const BoolVar b1 = cp.NewBoolVar();  // Task 1's mode (changes duration).
  cp.AddEquality(d1, 3 + 3 * b1);
  const BoolVar h = cp.NewBoolVar();  // Task 0's hidden mode.
  cp.AddGreaterOrEqual(s1 - s0, 5).OnlyEnforceIf({h, b1});
  cp.AddGreaterOrEqual(s1 - s0, 1).OnlyEnforceIf({h.Not(), b1});
  cp.AddGreaterOrEqual(s1 - s0, 9).OnlyEnforceIf({h, b1.Not()});
  cp.AddGreaterOrEqual(s1 - s0, 2).OnlyEnforceIf({h.Not(), b1.Not()});
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(s0 + 4, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.has_multi_mode());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  // Tasks by start variable (detection may reorder them).
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t0].modes.size(), 2);
  EXPECT_EQ(index.tasks()[t0].modes[0].duration,
            index.tasks()[t0].modes[1].duration);
  // Task 0 in mode 1 (h false) and task 1 in its 6-long mode (b1 true):
  // s1 - s0 >= 1. Writing s0 = 0, s1 = 1 must set h = 0 and be feasible.
  int b1_true_mode = -1;
  for (int m = 0; m < 2; ++m) {
    if (index.tasks()[t1].modes[m].duration == 6) b1_true_mode = m;
  }
  ASSERT_GE(b1_true_mode, 0);
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  starts[t0] = 0;
  starts[t1] = 1;
  modes[t0] = 1;
  modes[t1] = b1_true_mode;
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[h.index()], 0);
}

TEST(SchedulingIndexTest, ModeCompatibilityAtMostOneIsNotANewModeGroup) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar({3, 7});
  const IntVar e0 = cp.NewIntVar({0, 37});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar d1 = cp.NewIntVar({2, 6});
  const IntVar e1 = cp.NewIntVar({0, 36});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, d1, e1);
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, 3);
  // Task 0: 3 modes chosen by an `exactly_one`.
  const BoolVar a0 = cp.NewBoolVar();
  const BoolVar a1 = cp.NewBoolVar();
  const BoolVar a2 = cp.NewBoolVar();
  cp.AddExactlyOne({a0, a1, a2});
  cp.AddEquality(d0, 3 * a0 + 5 * a1 + 7 * a2);
  // Task 1: 2 modes chosen by `b`.
  const BoolVar b = cp.NewBoolVar();
  cp.AddEquality(d1, 2 + 4 * b);
  // Mode compatibility: task 1 in its short mode forces task 0 in mode a2.
  cp.AddAtMostOne({b.Not(), a0, a1});
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_EQ(index.num_tasks(), 2);
  for (const TaskPrimitive& task : index.tasks()) {
    if (task.start.var == s0.index()) {
      ASSERT_EQ(task.modes.size(), 3);
      EXPECT_EQ(task.modes[0].mode_lit, a0.index());
      EXPECT_EQ(task.modes[1].mode_lit, a1.index());
      EXPECT_EQ(task.modes[2].mode_lit, a2.index());
    } else {
      ASSERT_EQ(task.start.var, s1.index());
      ASSERT_EQ(task.modes.size(), 2);
      for (const TaskMode& mode : task.modes) {
        EXPECT_EQ(PositiveRef(mode.mode_lit), b.index());
      }
    }
  }
}

TEST(SchedulingIndexTest,
     ModeGroupIgnoresOtherTaskDemandMergedWithModeLiteral) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar({5, 10});
  const IntVar e0 = cp.NewIntVar({0, 40});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  // Task 0: 3 modes, size 10 in mode a0 and 5 otherwise.
  const BoolVar a0 = cp.NewBoolVar();
  const BoolVar a1 = cp.NewBoolVar();
  const BoolVar a2 = cp.NewBoolVar();
  cp.AddExactlyOne({a0, a1, a2});
  cp.AddEquality(d0, 5 + 5 * a0);
  // Presolve merged task 1's 0/1 demand with the literal `a2`.
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, a2);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  bool found_task0 = false;
  for (const TaskPrimitive& task : index.tasks()) {
    if (task.start.var != s0.index()) continue;
    found_task0 = true;
    ASSERT_EQ(task.modes.size(), 3);
    EXPECT_EQ(task.modes[0].mode_lit, a0.index());
    EXPECT_EQ(task.modes[0].duration, 10);
    EXPECT_EQ(task.modes[1].duration, 5);
    EXPECT_EQ(task.modes[2].duration, 5);
  }
  EXPECT_TRUE(found_task0);
}

TEST(SchedulingIndexTest, ModeClassBooleanBecomesAModeImpliedValue) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar({3, 7});
  const IntVar e0 = cp.NewIntVar({0, 37});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  const BoolVar a0 = cp.NewBoolVar();
  const BoolVar a1 = cp.NewBoolVar();
  const BoolVar a2 = cp.NewBoolVar();
  cp.AddExactlyOne({a0, a1, a2});
  cp.AddEquality(d0, 3 * a0 + 5 * a1 + 7 * a2);
  // Task 0's 0/1 demand `x` is 1 in modes a0, a1 and 0 in mode a2.
  const BoolVar x = cp.NewBoolVar();
  cp.AddAtMostOne({x.Not(), a0, a1});
  cp.AddAtMostOne({x, a2});
  cp.AddCumulative(1).AddDemand(iv0, x).AddDemand(iv1, 1);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t0].modes.size(), 3);
  // Mode a2 (duration 7) has no demand: both tasks may overlap.
  ASSERT_EQ(index.tasks()[t0].modes[2].duration, 7);
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  modes[t0] = 2;
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[x.index()], 0);
}

TEST(SchedulingIndexTest, RelaxedModeSizeUsesSmallestValue) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar(Domain::FromValues({2, 6, 7}));
  const IntVar e0 = cp.NewIntVar({0, 37});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(3).AddDemand(iv0, 2).AddDemand(iv1, 2);
  // Presolved 3-mode task: the two long modes lost their literal and their
  // durations became the range [6, 7].
  const BoolVar b = cp.NewBoolVar();
  cp.AddEquality(d0, 2).OnlyEnforceIf(b);
  cp.AddLinearConstraint(d0, {6, 7}).OnlyEnforceIf(b.Not());
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
  }
  ASSERT_GE(t0, 0);
  const TaskPrimitive& task = index.tasks()[t0];
  ASSERT_EQ(task.modes.size(), 2);
  int long_mode = -1;
  for (int m = 0; m < 2; ++m) {
    if (task.modes[m].mode_lit == NegatedRef(b.index())) long_mode = m;
  }
  ASSERT_GE(long_mode, 0);
  EXPECT_EQ(task.modes[long_mode].duration, 6);
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  modes[t0] = long_mode;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (t != t0) starts[t] = 6;
  }
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingIndexTest, SplitsModesOnFreeBooleanSize) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar e0 = cp.NewIntVar({0, 36});
  const BoolVar p = cp.NewBoolVar();
  const BoolVar b = cp.NewBoolVar();
  // Presolved 3-mode task: modes p (size 5), ~p (size 5) and ~p (size 6),
  // the last two distinguished only by `b`.
  const IntervalVar iv_p = cp.NewOptionalIntervalVar(s0, 5 + b, e0, p);
  const IntervalVar iv_np = cp.NewOptionalIntervalVar(s0, 5 + b, e0, p.Not());
  cp.AddBoolAnd({b.Not()}).OnlyEnforceIf(p);
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(3).AddDemand(iv_p, 2).AddDemand(iv_np, 1).AddDemand(iv1, 2);
  // `b` also consumes a non-renewable resource with the mode literal.
  cp.AddLessOrEqual(2 * b + 3 * p, 4);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
  }
  ASSERT_GE(t0, 0);
  EXPECT_EQ(index.num_tasks(), 2);
  const TaskPrimitive& task = index.tasks()[t0];
  ASSERT_EQ(task.modes.size(), 3);
  int long_mode = -1;
  for (int m = 0; m < 3; ++m) {
    if (task.modes[m].duration == 6) {
      EXPECT_EQ(task.modes[m].mode_lit, NegatedRef(p.index()));
      long_mode = m;
    }
  }
  ASSERT_GE(long_mode, 0);
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  modes[t0] = long_mode;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (t != t0) starts[t] = 6;
  }
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[b.index()], 1);
  EXPECT_EQ(sol[p.index()], 0);
}

TEST(SchedulingIndexTest, SplitsEveryModeOnFreeBooleanOfOneMode) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar e0 = cp.NewIntVar({0, 36});
  const BoolVar p = cp.NewBoolVar();
  const BoolVar b = cp.NewBoolVar();
  // Mode p has size 4, mode ~p size 5 + b; `b` also consumes a budget.
  const IntervalVar iv_p = cp.NewOptionalFixedSizeIntervalVar(s0, 4, p);
  const IntervalVar iv_np = cp.NewOptionalIntervalVar(s0, 5 + b, e0, p.Not());
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(3).AddDemand(iv_p, 2).AddDemand(iv_np, 1).AddDemand(iv1, 2);
  cp.AddLessOrEqual(2 * b + 3 * p, 4);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(s0 + 4, mk);
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
  }
  ASSERT_GE(t0, 0);
  const TaskPrimitive& task = index.tasks()[t0];
  // Every mode carries an implied value of `b`.
  for (const TaskMode& mode : task.modes) {
    EXPECT_TRUE(absl::c_any_of(mode.implied_var_vals, [&](const auto& vv) {
      return vv.first == b.index();
    }));
  }
  // Mode p written over a base solution with b = 1 resets b.
  int p_mode = -1;
  int long_mode = -1;
  for (int m = 0; m < static_cast<int>(task.modes.size()); ++m) {
    if (task.modes[m].mode_lit == p.index() && p_mode < 0) p_mode = m;
    if (task.modes[m].duration == 6) long_mode = m;
  }
  ASSERT_GE(p_mode, 0);
  ASSERT_GE(long_mode, 0);
  std::vector<int64_t> base(model.variables_size(), 0);
  base[b.index()] = 1;
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (t != t0) starts[t] = 6;
  }
  modes[t0] = p_mode;
  const std::vector<uint8_t> active(index.num_tasks(), 1);
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(starts, modes, active, base, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  // The long mode (b = 1) is read back from its solution.
  modes[t0] = long_mode;
  ASSERT_TRUE(index.WriteSolution(starts, modes, active, base, &sol));
  ASSERT_TRUE(SolutionIsFeasible(model, sol));
  std::vector<int64_t> read_starts;
  std::vector<int> read_modes;
  std::vector<uint8_t> read_active;
  index.ExtractStateFromSolution(sol, &read_starts, &read_modes, &read_active);
  EXPECT_EQ(read_modes[t0], long_mode);
}

TEST(SchedulingIndexTest, ClaimsOptionalIntervalWithModeImpliedPresence) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar d0 = cp.NewIntVar({3, 7});
  const IntVar e0 = cp.NewIntVar({0, 37});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const BoolVar a0 = cp.NewBoolVar();
  const BoolVar a1 = cp.NewBoolVar();
  const BoolVar a2 = cp.NewBoolVar();
  cp.AddExactlyOne({a0, a1, a2});
  cp.AddEquality(d0, 3 * a0 + 5 * a1 + 7 * a2);
  // Task 0 uses the second resource only in modes a0 and a1 (presence `x`).
  const BoolVar x = cp.NewBoolVar();
  cp.AddAtMostOne({x.Not(), a0, a1});
  cp.AddAtMostOne({x, a2});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv0_res = cp.NewOptionalIntervalVar(s0, d0, e0, x);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(2).AddDemand(iv0, 1).AddDemand(iv1, 1);
  cp.AddCumulative(1).AddDemand(iv0_res, 1).AddDemand(iv1, 1);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  EXPECT_FALSE(index.has_optional_tasks());
  EXPECT_EQ(index.num_tasks(), 2);
  int t0 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
  }
  ASSERT_GE(t0, 0);
  const TaskPrimitive& task = index.tasks()[t0];
  ASSERT_EQ(task.modes.size(), 3);
  // Modes a0 and a1 use both resources, mode a2 only the first one.
  EXPECT_EQ(task.modes[0].cum_demands.size(), 2);
  EXPECT_EQ(task.modes[1].cum_demands.size(), 2);
  EXPECT_EQ(task.modes[2].cum_demands.size(), 1);
  // Mode a2 overlapping task 1 on the second resource is feasible.
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  modes[t0] = 2;
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[x.index()], 0);
}

TEST(SchedulingIndexTest, SharedModeLiteralAcrossTasks) {
  CpModelBuilder cp;
  // Presolve merged the equivalent mode literals of two tasks into `b`.
  const BoolVar b = cp.NewBoolVar();
  const IntVar s0 = cp.NewIntVar({0, 40});
  const IntVar e0 = cp.NewIntVar({0, 50});
  const IntVar s1 = cp.NewIntVar({0, 40});
  const IntVar e1 = cp.NewIntVar({0, 50});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, 3 + 6 * b, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, 7 + 3 * b, e1);
  cp.AddCumulative(3).AddDemand(iv0, 2).AddDemand(iv1, 2);
  // A lag enforced by `b` between the two tasks.
  cp.AddGreaterOrEqual(s1 - s0, 9).OnlyEnforceIf(b);
  cp.AddGreaterOrEqual(s1 - s0, 3).OnlyEnforceIf(b.Not());
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  ASSERT_EQ(index.num_tasks(), 2);
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < 2; ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t0].modes.size(), 2);
  ASSERT_EQ(index.tasks()[t1].modes.size(), 2);
  // Mode 0 is `b` in both tasks.
  EXPECT_EQ(index.tasks()[t0].modes[0].duration, 9);
  EXPECT_EQ(index.tasks()[t1].modes[0].duration, 10);
  EXPECT_EQ(index.tasks()[t0].modes[1].duration, 3);
  EXPECT_EQ(index.tasks()[t1].modes[1].duration, 7);
  // The mixed mode pairs are forbidden.
  int num_conflicts = 0;
  for (const ModeConflict& mc : index.mode_conflicts()) {
    if ((mc.task1 == t0 && mc.task2 == t1) ||
        (mc.task1 == t1 && mc.task2 == t0)) {
      EXPECT_NE(mc.mode1, mc.mode2);
      ++num_conflicts;
    }
  }
  EXPECT_EQ(num_conflicts, 2);
  std::vector<int64_t> starts(2, 0);
  std::vector<int> modes(2, 0);
  starts[t1] = 9;
  std::vector<int64_t> sol;
  ASSERT_TRUE(
      index.WriteSolution(starts, modes, std::vector<uint8_t>(2, 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingIndexTest, OneSidedModeClassBooleanSplitsFreeModes) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar e0 = cp.NewIntVar({0, 40});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const BoolVar a0 = cp.NewBoolVar();
  const BoolVar a1 = cp.NewBoolVar();
  const BoolVar a2 = cp.NewBoolVar();
  cp.AddExactlyOne({a0, a1, a2});
  // `x` (size 1 instead of 8) is forced in modes a0 and a1, free in a2.
  const BoolVar x = cp.NewBoolVar();
  cp.AddAtMostOne({x.Not(), a0, a1});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, 8 - 7 * x, e0);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddCumulative(1).AddDemand(iv0, 1).AddDemand(iv1, 1);
  const IntVar mk = cp.NewIntVar({0, 50});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
  }
  ASSERT_GE(t0, 0);
  const TaskPrimitive& task = index.tasks()[t0];
  // a0 (1), a1 (1), and a2 split into x = 0 (8) and x = 1 (1).
  ASSERT_EQ(task.modes.size(), 4);
  int a2_long = -1;
  for (int m = 0; m < 4; ++m) {
    const TaskMode& mode = task.modes[m];
    if (mode.mode_lit == a0.index() || mode.mode_lit == a1.index()) {
      EXPECT_EQ(mode.duration, 1);
    }
    if (mode.mode_lit == a2.index() && mode.duration == 8) a2_long = m;
  }
  ASSERT_GE(a2_long, 0);
  std::vector<int64_t> starts(index.num_tasks(), 0);
  std::vector<int> modes(index.num_tasks(), 0);
  modes[t0] = a2_long;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (t != t0) starts[t] = 8;
  }
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(
      starts, modes, std::vector<uint8_t>(index.num_tasks(), 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[x.index()], 0);
}

TEST(SchedulingIndexTest, ExactlyOnesSharingAMergedModeLiteral) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 40});
  const IntVar d0 = cp.NewIntVar(Domain::FromValues({2, 5, 7}));
  const IntVar e0 = cp.NewIntVar({0, 50});
  const IntVar s1 = cp.NewIntVar({0, 40});
  const IntVar d1 = cp.NewIntVar({8, 10});
  const IntVar e1 = cp.NewIntVar({0, 50});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, d1, e1);
  cp.AddCumulative(3).AddDemand(iv0, 2).AddDemand(iv1, 2);
  // Task 0 modes {a, b, c}, task 1 modes {b, e, f}: presolve merged the
  // equivalent modes of both tasks into `b`.
  const BoolVar a = cp.NewBoolVar();
  const BoolVar b = cp.NewBoolVar();
  const BoolVar c = cp.NewBoolVar();
  const BoolVar e = cp.NewBoolVar();
  const BoolVar f = cp.NewBoolVar();
  cp.AddExactlyOne({a, b, c});
  cp.AddExactlyOne({b, e, f});
  cp.AddEquality(d0, 7).OnlyEnforceIf(a);
  cp.AddEquality(d0, 2).OnlyEnforceIf(b);
  cp.AddEquality(d0, 5).OnlyEnforceIf(c);
  cp.AddEquality(d1, 10).OnlyEnforceIf(b);
  cp.AddEquality(d1, 8).OnlyEnforceIf(e);
  cp.AddEquality(d1, 9).OnlyEnforceIf(f);
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  ASSERT_EQ(index.num_tasks(), 2);
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < 2; ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t0].modes.size(), 3);
  ASSERT_EQ(index.tasks()[t1].modes.size(), 3);
  int b0 = -1;
  int b1 = -1;
  for (int m = 0; m < 3; ++m) {
    if (index.tasks()[t0].modes[m].mode_lit == b.index()) b0 = m;
    if (index.tasks()[t1].modes[m].mode_lit == b.index()) b1 = m;
  }
  ASSERT_GE(b0, 0);
  ASSERT_GE(b1, 0);
  EXPECT_EQ(index.tasks()[t0].modes[b0].duration, 2);
  EXPECT_EQ(index.tasks()[t1].modes[b1].duration, 10);
  // Exactly the pairs where one task selects `b` and the other not.
  int num_conflicts = 0;
  for (const ModeConflict& mc : index.mode_conflicts()) {
    const int m0 = mc.task1 == t0 ? mc.mode1 : mc.mode2;
    const int m1 = mc.task1 == t0 ? mc.mode2 : mc.mode1;
    EXPECT_NE(m0 == b0, m1 == b1);
    ++num_conflicts;
  }
  EXPECT_EQ(num_conflicts, 4);
  std::vector<int64_t> starts(2, 0);
  std::vector<int> modes(2, 0);
  modes[t0] = b0;
  modes[t1] = b1;
  starts[t1] = 2;
  std::vector<int64_t> sol;
  ASSERT_TRUE(
      index.WriteSolution(starts, modes, std::vector<uint8_t>(2, 1), {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingIndexTest, HiddenModePromotionLinkedToAnotherTask) {
  CpModelBuilder cp;
  const BoolVar b = cp.NewBoolVar();  // Mode of task 0 (and hidden of 1).
  const BoolVar c = cp.NewBoolVar();  // Mode of task 2.
  const IntVar s0 = cp.NewIntVar({0, 40});
  const IntVar e0 = cp.NewIntVar({0, 50});
  const IntVar s1 = cp.NewIntVar({0, 40});
  const IntVar s2 = cp.NewIntVar({0, 40});
  const IntVar e2 = cp.NewIntVar({0, 50});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, 3 + 2 * b, e0);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 4);
  const IntervalVar iv2 = cp.NewIntervalVar(s2, 2 + 3 * c, e2);
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, 2).AddDemand(iv2, 2);
  // Lags between tasks 1 and 2 depending on `b` (task 1's hidden mode, the
  // same as task 0's mode) and on task 2's mode.
  cp.AddGreaterOrEqual(s2 - s1, 6).OnlyEnforceIf({b, c});
  cp.AddGreaterOrEqual(s2 - s1, 2).OnlyEnforceIf({b.Not(), c});
  cp.AddGreaterOrEqual(s2 - s1, 5).OnlyEnforceIf({b, c.Not()});
  cp.AddGreaterOrEqual(s2 - s1, 1).OnlyEnforceIf({b.Not(), c.Not()});
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(s1 + 4, mk);
  cp.AddLessOrEqual(e2, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t1].modes.size(), 2);
  EXPECT_EQ(PositiveRef(index.tasks()[t1].modes[0].mode_lit), b.index());
  // Tasks 0 and 1 must agree on `b`.
  int num_conflicts = 0;
  for (const ModeConflict& mc : index.mode_conflicts()) {
    if ((mc.task1 == t0 && mc.task2 == t1) ||
        (mc.task1 == t1 && mc.task2 == t0)) {
      const int m0 = mc.task1 == t0 ? mc.mode1 : mc.mode2;
      const int m1 = mc.task1 == t0 ? mc.mode2 : mc.mode1;
      EXPECT_NE(index.tasks()[t0].modes[m0].mode_lit,
                index.tasks()[t1].modes[m1].mode_lit);
      ++num_conflicts;
    }
  }
  EXPECT_EQ(num_conflicts, 2);
}

// A presolved two-machine FJSSP job `j0 -> j1` without main intervals: each
// task has one optional interval per machine sharing its start variable.
struct TwoTaskFjssp {
  CpModelBuilder cp;
  IntVar s0, s1, mk;
  BoolVar l0a, l0b, l1a, l1b;
};

void BuildTwoTaskFjssp(TwoTaskFjssp& m) {
  CpModelBuilder& cp = m.cp;
  m.s0 = cp.NewIntVar({0, 30});
  m.s1 = cp.NewIntVar({0, 30});
  m.mk = cp.NewIntVar({0, 40});
  m.l0a = cp.NewBoolVar();
  m.l0b = cp.NewBoolVar();
  m.l1a = cp.NewBoolVar();
  m.l1b = cp.NewBoolVar();
  cp.AddExactlyOne({m.l0a, m.l0b});
  cp.AddExactlyOne({m.l1a, m.l1b});
  // Durations: j0 = 5 (machine a) / 3 (machine b), j1 = 6 (a) / 4 (b).
  const IntervalVar i0a = cp.NewOptionalFixedSizeIntervalVar(m.s0, 5, m.l0a);
  const IntervalVar i0b = cp.NewOptionalFixedSizeIntervalVar(m.s0, 3, m.l0b);
  const IntervalVar i1a = cp.NewOptionalFixedSizeIntervalVar(m.s1, 6, m.l1a);
  const IntervalVar i1b = cp.NewOptionalFixedSizeIntervalVar(m.s1, 4, m.l1b);
  cp.AddNoOverlap({i0a, i1a});
  cp.AddNoOverlap({i0b, i1b});
  cp.Minimize(m.mk);
}

TEST(SchedulingIndexTest, ModeDependentPrecedenceWithoutMainInterval) {
  TwoTaskFjssp m;
  BuildTwoTaskFjssp(m);
  // `end(j0) <= start(j1)` as `s0 + 3 + 2 * l0a <= s1`.
  m.cp.AddLessOrEqual(m.s0 + 2 * m.l0a - m.s1, -3);
  // `end(j1) <= mk` with the mode-independent part only: `s1 + 6 <= mk`.
  m.cp.AddLessOrEqual(m.s1 + 6, m.mk);
  const CpModelProto model = m.cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  ASSERT_EQ(index.precedences().size(), 1);
  const TaskPrecedence& edge = index.precedences()[0];
  EXPECT_EQ(index.tasks()[edge.from_task].start.var, m.s0.index());
  EXPECT_EQ(index.tasks()[edge.to_task].start.var, m.s1.index());
  EXPECT_FALSE(edge.from_start);
  EXPECT_EQ(edge.min_delay, 0);
}

TEST(SchedulingIndexTest, MakespanFromModeDependentRowsOnly) {
  TwoTaskFjssp m;
  BuildTwoTaskFjssp(m);
  // No 2-var makespan row: `s0 + 3 + 2 * l0a <= mk`, `s1 + 6 - 2 * l1b <= mk`.
  m.cp.AddLessOrEqual(m.s0 + 2 * m.l0a - m.mk, -3);
  m.cp.AddLessOrEqual(m.s1 - 2 * m.l1b - m.mk, -6);
  const CpModelProto model = m.cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_TRUE(index.objective().has_makespan);
  EXPECT_EQ(index.num_residual_constraints(), 0);
  ASSERT_EQ(index.num_tasks(), 2);
  for (const TaskPrimitive& task : index.tasks()) {
    for (const TaskMode& mode : task.modes) {
      EXPECT_EQ(mode.min_makespan_lag, mode.duration);
    }
  }
}

TEST(SchedulingIndexTest, StartToStartPrecedenceBecomesEndToStart) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 30});
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntVar s2 = cp.NewIntVar({0, 30});
  const IntervalVar iv0 = cp.NewFixedSizeIntervalVar(s0, 5);
  const IntervalVar iv1 = cp.NewFixedSizeIntervalVar(s1, 4);
  const IntervalVar iv2 = cp.NewFixedSizeIntervalVar(s2, 3);
  cp.AddNoOverlap({iv0, iv1, iv2});
  // `s1 >= s0 + 7` with duration(t0) = 5: end-to-start with delay 2.
  cp.AddGreaterOrEqual(s1 - s0, 7);
  // `s2 >= s1 + 2` with duration(t1) = 4 > 2: stays start-to-start.
  cp.AddGreaterOrEqual(s2 - s1, 2);
  cp.Minimize(s2);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_EQ(index.precedences().size(), 2);
  for (const TaskPrecedence& edge : index.precedences()) {
    const int from_var = index.tasks()[edge.from_task].start.var;
    if (from_var == s0.index()) {
      EXPECT_FALSE(edge.from_start);
      EXPECT_EQ(edge.min_delay, 2);
    } else {
      EXPECT_EQ(from_var, s1.index());
      EXPECT_TRUE(edge.from_start);
      EXPECT_EQ(edge.min_delay, 2);
    }
  }
}

TEST(SchedulingIndexTest, ModeConflictsFollowFreeBooleanSplit) {
  CpModelBuilder cp;
  const IntVar s0 = cp.NewIntVar({0, 40});
  const IntVar d0 = cp.NewIntVar(Domain::FromValues({2, 5, 7}));
  const IntVar e0 = cp.NewIntVar({0, 50});
  const IntVar s1 = cp.NewIntVar({0, 40});
  const IntVar d1 = cp.NewIntVar({8, 10});
  const IntVar e1 = cp.NewIntVar({0, 50});
  const IntervalVar iv0 = cp.NewIntervalVar(s0, d0, e0);
  const IntervalVar iv1 = cp.NewIntervalVar(s1, d1, e1);
  // Task 1's demand uses a free Boolean `y`, so its modes are split on `y`
  // after the conflicts of the merged literal `b` are created.
  const BoolVar y = cp.NewBoolVar();
  cp.AddCumulative(4).AddDemand(iv0, 2).AddDemand(iv1, LinearExpr(y) + 1);
  const BoolVar a = cp.NewBoolVar();
  const BoolVar b = cp.NewBoolVar();
  const BoolVar c = cp.NewBoolVar();
  const BoolVar e = cp.NewBoolVar();
  const BoolVar f = cp.NewBoolVar();
  cp.AddExactlyOne({a, b, c});
  cp.AddExactlyOne({b, e, f});
  cp.AddEquality(d0, 7).OnlyEnforceIf(a);
  cp.AddEquality(d0, 2).OnlyEnforceIf(b);
  cp.AddEquality(d0, 5).OnlyEnforceIf(c);
  cp.AddEquality(d1, 10).OnlyEnforceIf(b);
  cp.AddEquality(d1, 8).OnlyEnforceIf(e);
  cp.AddEquality(d1, 9).OnlyEnforceIf(f);
  cp.AddLessOrEqual(LinearExpr(y) + e, 1);
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.AddLessOrEqual(e0, mk);
  cp.AddLessOrEqual(e1, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  int t0 = -1;
  int t1 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var == s0.index()) t0 = t;
    if (index.tasks()[t].start.var == s1.index()) t1 = t;
  }
  ASSERT_GE(t0, 0);
  ASSERT_GE(t1, 0);
  ASSERT_EQ(index.tasks()[t1].modes.size(), 6);
  auto is_b = [&](int t, int m) {
    return index.tasks()[t].modes[m].mode_lit == b.index();
  };
  // Exactly the pairs where one task selects `b` and the other not:
  // 2 x 2 (t0 not b, t1 b with y = 0/1) + 1 x 4 (t0 b, t1 not b).
  int num_conflicts = 0;
  for (const ModeConflict& mc : index.mode_conflicts()) {
    if (!((mc.task1 == t0 && mc.task2 == t1) ||
          (mc.task1 == t1 && mc.task2 == t0))) {
      continue;
    }
    EXPECT_NE(is_b(mc.task1, mc.mode1), is_b(mc.task2, mc.mode2));
    ++num_conflicts;
  }
  EXPECT_EQ(num_conflicts, 8);
}

TEST(SchedulingIndexTest, NoConflictsBetweenImplicitAllFalseModes) {
  CpModelBuilder cp;
  // Two independent 3-mode tasks given by `at_most_one` groups (the third
  // mode is "all literals false").
  std::vector<IntVar> starts;
  std::vector<IntervalVar> ivs;
  for (int t = 0; t < 2; ++t) {
    const BoolVar l1 = cp.NewBoolVar();
    const BoolVar l2 = cp.NewBoolVar();
    cp.AddAtMostOne({l1, l2});
    const IntVar s = cp.NewIntVar({0, 40});
    const IntVar d = cp.NewIntVar({4, 9});
    const IntVar e = cp.NewIntVar({0, 50});
    cp.AddEquality(d, 6).OnlyEnforceIf(l1);
    cp.AddEquality(d, 9).OnlyEnforceIf(l2);
    starts.push_back(s);
    ivs.push_back(cp.NewIntervalVar(s, d, e));
  }
  cp.AddNoOverlap(ivs);
  const IntVar mk = cp.NewIntVar({0, 60});
  for (int t = 0; t < 2; ++t) {
    cp.AddLessOrEqual(starts[t] + 10, mk);
  }
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.mode_conflicts().empty());
}

TEST(SchedulingIndexTest, MakespanLagRowStaysResidualWithSinkTask) {
  CpModelBuilder cp;
  // Task A: duration 5 on machine 0 (b) or machine 1 (~b), no main interval.
  const IntVar sa = cp.NewIntVar({0, 30});
  const BoolVar b = cp.NewBoolVar();
  const IntervalVar a0 = cp.NewOptionalFixedSizeIntervalVar(sa, 5, b);
  const IntervalVar a1 = cp.NewOptionalFixedSizeIntervalVar(sa, 5, b.Not());
  const IntVar s1 = cp.NewIntVar({0, 30});
  const IntervalVar i1 = cp.NewFixedSizeIntervalVar(s1, 3);
  cp.AddNoOverlap({a0, i1});
  cp.AddNoOverlap({a1});
  // Sink task: a size-0 interval starting at the makespan `mk`.
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.NewFixedSizeIntervalVar(mk, 0);
  // Mode-dependent tail: `sa + 19 - 14 * b <= mk`, plus `s1 + 3 <= mk`.
  cp.AddLessOrEqual(sa - 14 * b - mk, -19);
  cp.AddLessOrEqual(s1 - mk, -3);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_TRUE(index.objective().has_makespan);
  ASSERT_GE(index.objective().makespan_sink_task, 0);
  // `WriteSolution()` writes `mk = start[sink]` and ignores the per-mode
  // lags, so the 3-var row must stay residual (checked by the LS).
  EXPECT_GE(index.num_residual_constraints(), 1);
}

TEST(SchedulingIndexTest, MergesModeEnforcedPrecedencesIntoEndToStart) {
  CpModelBuilder cp;
  // Task A runs on machine 0 (duration 3, `l1`) or machine 1 (duration 5,
  // `l2`); B follows A with one precedence per machine option.
  const IntVar sa = cp.NewIntVar({0, 30});
  const IntVar sb = cp.NewIntVar({0, 30});
  const BoolVar l1 = cp.NewBoolVar();
  const BoolVar l2 = cp.NewBoolVar();
  cp.AddExactlyOne({l1, l2});
  const IntervalVar a1 = cp.NewOptionalFixedSizeIntervalVar(sa, 3, l1);
  const IntervalVar a2 = cp.NewOptionalFixedSizeIntervalVar(sa, 5, l2);
  const IntervalVar b = cp.NewFixedSizeIntervalVar(sb, 4);
  cp.AddNoOverlap({a1, b});
  cp.AddNoOverlap({a2});
  cp.AddGreaterOrEqual(sb - sa, 3 + 1).OnlyEnforceIf(l1);
  cp.AddGreaterOrEqual(sb - sa, 5 + 1).OnlyEnforceIf(l2);
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(sb + 4, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_EQ(index.num_residual_constraints(), 0);
  ASSERT_EQ(index.precedences().size(), 1);
  const TaskPrecedence& edge = index.precedences()[0];
  EXPECT_EQ(index.tasks()[edge.from_task].start.var, sa.index());
  EXPECT_EQ(index.tasks()[edge.to_task].start.var, sb.index());
  EXPECT_FALSE(edge.from_start);
  EXPECT_EQ(edge.enforcement_lit, kNoLiteral);
  EXPECT_EQ(edge.min_delay, 1);
}

TEST(SchedulingIndexTest, WritesAbsentOptionalIntervalVariables) {
  CpModelBuilder cp;
  // Task A: mode `l0` runs an optional interval of size 3 on the resource,
  // mode `l1` does nothing (duration 0). Its end `ea` is linked by a plain
  // linear row and precedes B.
  const BoolVar l0 = cp.NewBoolVar();
  const BoolVar l1 = cp.NewBoolVar();
  cp.AddExactlyOne({l0, l1});
  const IntVar sa = cp.NewIntVar({0, 20});
  const IntVar za = cp.NewIntVar({0, 3});
  const IntVar ea = cp.NewIntVar({0, 23});
  const IntervalVar a = cp.NewOptionalIntervalVar(sa, za, ea, l0);
  cp.AddEquality(za, 3).OnlyEnforceIf(l0);
  cp.AddEquality(LinearExpr(sa) + za - ea, 0);
  const IntVar sb = cp.NewIntVar({0, 20});
  const IntervalVar b = cp.NewFixedSizeIntervalVar(sb, 2);
  cp.AddCumulative(1).AddDemand(a, 1).AddDemand(b, 1);
  cp.AddLessOrEqual(ea, sb);
  const IntVar mk = cp.NewIntVar({0, 30});
  cp.AddLessOrEqual(sb + 2, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_EQ(index.num_tasks(), 2);
  int ta = -1;
  for (int t = 0; t < 2; ++t) {
    if (index.tasks()[t].start.var == sa.index()) ta = t;
  }
  ASSERT_GE(ta, 0);
  int empty_mode = -1;
  for (int m = 0; m < static_cast<int>(index.tasks()[ta].modes.size()); ++m) {
    if (index.tasks()[ta].modes[m].duration == 0) empty_mode = m;
  }
  ASSERT_GE(empty_mode, 0);
  // Base values from a previous solution where A used its interval.
  std::vector<int64_t> base(model.variables_size(), 0);
  base[l0.index()] = 1;
  base[za.index()] = 3;
  base[ea.index()] = 3;
  base[sb.index()] = 3;
  std::vector<int64_t> starts(2, 0);
  std::vector<int> modes(2, 0);
  modes[ta] = empty_mode;
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(starts, modes, std::vector<uint8_t>(2, 1),
                                  base, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(sol[ea.index()], 0);
}

TEST(SchedulingIndexTest, LinksTasksSharingAStartVariable) {
  CpModelBuilder cp;
  // Two intervals on different resources whose starts are `x + 18` and
  // `x + 15`: two tasks with a rigid 3-unit gap.
  const IntVar x = cp.NewIntVar({0, 20});
  const IntervalVar i1 = cp.NewFixedSizeIntervalVar(x + 18, 9);
  const IntervalVar i2 = cp.NewFixedSizeIntervalVar(x + 15, 9);
  const IntVar y = cp.NewIntVar({0, 40});
  const IntervalVar i3 = cp.NewFixedSizeIntervalVar(y, 4);
  cp.AddCumulative(1).AddDemand(i1, 1).AddDemand(i3, 1);
  cp.AddCumulative(1).AddDemand(i2, 1);
  const IntVar mk = cp.NewIntVar({0, 60});
  cp.AddLessOrEqual(x + 27, mk);
  cp.AddLessOrEqual(y + 4, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_TRUE(index.has_max_lag());
  int t1 = -1;
  int t2 = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (index.tasks()[t].start.var != x.index()) continue;
    if (index.tasks()[t].start.offset == 18) t1 = t;
    if (index.tasks()[t].start.offset == 15) t2 = t;
  }
  ASSERT_GE(t1, 0);
  ASSERT_GE(t2, 0);
  int num_links = 0;
  for (const TaskPrecedence& p : index.precedences()) {
    if (!p.from_start) continue;
    if (p.from_task == t1 && p.to_task == t2) {
      EXPECT_EQ(p.min_delay, -3);
      ++num_links;
    }
    if (p.from_task == t2 && p.to_task == t1) {
      EXPECT_EQ(p.min_delay, 3);
      ++num_links;
    }
  }
  EXPECT_EQ(num_links, 2);
}

TEST(SchedulingIndexTest, NoRigidLinksWithMixedStartCoefficients) {
  CpModelBuilder cp;
  // Starts `x` and `20 - x` share `x` with opposite coefficients (negated
  // starts). The max-lag engines cannot use such a pair, so the rigid pair
  // `y`, `y + 3` must not switch the model to them either.
  const IntVar x = cp.NewIntVar({0, 10});
  const IntervalVar i1 = cp.NewFixedSizeIntervalVar(x, 3);
  const IntervalVar i2 = cp.NewFixedSizeIntervalVar(20 - x, 3);
  const IntVar y = cp.NewIntVar({0, 20});
  const IntervalVar i3 = cp.NewFixedSizeIntervalVar(y, 3);
  const IntervalVar i4 = cp.NewFixedSizeIntervalVar(y + 3, 3);
  cp.AddNoOverlap({i1, i3});
  cp.AddNoOverlap({i2, i4});
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(23 - x, mk);
  cp.AddLessOrEqual(y + 6, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  EXPECT_FALSE(index.has_max_lag());
}

TEST(SchedulingIndexTest, NoRigidLinksOnModeDependentStart) {
  CpModelBuilder cp;
  // Task A starts at `x` in mode `l0` and at `y` in mode `l1`: `x` is not its
  // start in every mode, so B (on `x + 3`) must not be linked to A.
  const BoolVar l0 = cp.NewBoolVar();
  const BoolVar l1 = cp.NewBoolVar();
  cp.AddExactlyOne({l0, l1});
  const IntVar x = cp.NewIntVar({0, 20});
  const IntVar y = cp.NewIntVar({0, 20});
  const IntervalVar a0 = cp.NewOptionalFixedSizeIntervalVar(x, 3, l0);
  const IntervalVar a1 = cp.NewOptionalFixedSizeIntervalVar(y, 3, l1);
  const IntervalVar b = cp.NewFixedSizeIntervalVar(x + 3, 2);
  cp.AddNoOverlap({a0, a1});
  cp.AddNoOverlap({b});
  const IntVar mk = cp.NewIntVar({0, 40});
  cp.AddLessOrEqual(x + 5, mk);
  cp.AddLessOrEqual(y + 3, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  int ta = -1;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (!index.tasks()[t].shared_start_var) ta = t;
  }
  ASSERT_GE(ta, 0);
  for (const TaskPrecedence& p : index.precedences()) {
    EXPECT_FALSE(p.from_start && (p.from_task == ta || p.to_task == ta));
  }
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
