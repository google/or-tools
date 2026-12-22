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

#include "ortools/sat/scheduling_helpers.h"

#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"

namespace operations_research {
namespace sat {
namespace {

TEST(SchedulingConstraintHelperTest, PushConstantBoundWithOptionalIntervals) {
  Model model;
  auto* repo = model.GetOrCreate<IntervalsRepository>();

  const AffineExpression start(IntegerValue(0));
  const AffineExpression size(IntegerValue(10));
  const AffineExpression end(IntegerValue(10));

  Literal presence2 = Literal(model.Add(NewBooleanVariable()), true);
  IntervalVariable inter1 =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);
  IntervalVariable inter2 =
      repo->CreateInterval(start, end, size, presence2.Index(), false);

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter1, inter2});

  EXPECT_TRUE(helper->IncreaseStartMin(1, IntegerValue(20)));
  EXPECT_FALSE(model.Get(Value(presence2)));
}

TEST(SchedulingDemandHelperTest, EnergyInWindow) {
  Model model;

  const AffineExpression start(model.Add(NewIntegerVariable(0, 10)));
  const AffineExpression size(model.Add(NewIntegerVariable(2, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(model.Add(NewIntegerVariable(2, 10)));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(4));

  const Literal alt1 = Literal(model.Add(NewBooleanVariable()), true);
  const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
  demands_helper.OverrideDecomposedEnergies(
      {{{alt1, IntegerValue(2), IntegerValue(4)},
        {alt2, IntegerValue(4), IntegerValue(2)}}});
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(8));

  EXPECT_EQ(0, demands_helper.EnergyMinInWindow(0, 8, 2));
  EXPECT_EQ(8, demands_helper.EnergyMinInWindow(0, 0, 10));
  EXPECT_EQ(0, demands_helper.EnergyMinInWindow(0, 2, 10));
  EXPECT_EQ(0, demands_helper.EnergyMinInWindow(0, 0, 8));
  EXPECT_EQ(4, demands_helper.EnergyMinInWindow(0, 0, 9));
}

TEST(SchedulingDemandHelperTest, EnergyInWindowTakeIntoAccountWindowSize) {
  Model model;

  const AffineExpression start(model.Add(NewIntegerVariable(0, 4)));
  const AffineExpression size(model.Add(NewIntegerVariable(6, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(model.Add(NewIntegerVariable(6, 10)));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();

  const Literal alt1 = Literal(model.Add(NewBooleanVariable()), true);
  const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
  demands_helper.OverrideDecomposedEnergies(
      {{{alt1, IntegerValue(8), IntegerValue(6)},
        {alt2, IntegerValue(6), IntegerValue(8)}}});
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(48));

  EXPECT_EQ(6, demands_helper.EnergyMinInWindow(0, 5, 6));
}

TEST(SchedulingDemandHelperTest, LinearizedDemandWithAffineExpression) {
  Model model;

  const AffineExpression start(model.Add(NewIntegerVariable(0, 10)));
  const AffineExpression size(model.Add(NewIntegerVariable(2, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(
      AffineExpression(model.Add(NewIntegerVariable(2, 10)), 2, 5));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();

  LinearConstraintBuilder builder(&model);
  ASSERT_TRUE(demands_helper.AddLinearizedDemand(0, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "2*I3 + 5");
}

TEST(SchedulingDemandHelperTest, LinearizedDemandWithDecomposedEnergy) {
  Model model;

  const AffineExpression start(model.Add(NewIntegerVariable(0, 10)));
  const AffineExpression size(model.Add(NewIntegerVariable(2, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(model.Add(NewIntegerVariable(2, 10)));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(4));

  const Literal alt1 = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var1(model.Add(NewIntegerVariable(0, 1)));
  model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerEqualValue(
      alt1, var1, IntegerValue(1));

  const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var2(model.Add(NewIntegerVariable(0, 1)));
  model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerEqualValue(
      alt2, var2, IntegerValue(1));
  demands_helper.OverrideDecomposedEnergies(
      {{{alt1, IntegerValue(2), IntegerValue(4)},
        {alt2, IntegerValue(4), IntegerValue(2)}}});
  demands_helper.CacheAllEnergyValues();
  LinearConstraintBuilder builder(&model);
  ASSERT_TRUE(demands_helper.AddLinearizedDemand(0, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "4*I4 2*I5");
}

TEST(SchedulingDemandHelperTest, FilteredDecomposedEnergy) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();

  const AffineExpression start(model.Add(NewIntegerVariable(0, 10)));
  const AffineExpression size(model.Add(NewIntegerVariable(2, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(model.Add(NewIntegerVariable(2, 10)));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(4));

  const std::vector<LiteralValueValue> no_energy;
  EXPECT_EQ(demands_helper.FilteredDecomposedEnergy(0), no_energy);

  const Literal alt1 = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var1(model.Add(NewIntegerVariable(0, 1)));
  encoder->AssociateToIntegerEqualValue(alt1, var1, IntegerValue(1));

  const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var2(model.Add(NewIntegerVariable(0, 1)));
  encoder->AssociateToIntegerEqualValue(alt2, var2, IntegerValue(1));
  const std::vector<LiteralValueValue> energy = {
      {alt1, IntegerValue(2), IntegerValue(4)},
      {alt2, IntegerValue(4), IntegerValue(2)}};
  demands_helper.OverrideDecomposedEnergies({energy});
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.FilteredDecomposedEnergy(0), energy);

  EXPECT_EQ(sat_solver->EnqueueDecisionAndBackjumpOnConflict(alt1.Negated()),
            0);
  const std::vector<LiteralValueValue> filtered_energy = {
      {alt2, IntegerValue(4), IntegerValue(2)}};
  EXPECT_EQ(demands_helper.FilteredDecomposedEnergy(0), filtered_energy);
  EXPECT_EQ(demands_helper.DecomposedEnergies()[0], energy);
}

TEST(SchedulingDemandHelperTest, FilteredDecomposedEnergyWithFalseLiteral) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  TrivialLiterals* trivial_literals = model.GetOrCreate<TrivialLiterals>();

  const AffineExpression start(model.Add(NewIntegerVariable(0, 10)));
  const AffineExpression size(model.Add(NewIntegerVariable(2, 10)));
  const AffineExpression end(model.Add(NewIntegerVariable(0, 10)));
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable inter =
      repo->CreateInterval(start, end, size, kNoLiteralIndex, false);

  const AffineExpression demand(model.Add(NewIntegerVariable(2, 10)));

  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
  SchedulingDemandHelper demands_helper({demand}, helper, &model);
  demands_helper.CacheAllEnergyValues();
  EXPECT_EQ(demands_helper.EnergyMin(0), IntegerValue(4));

  const std::vector<LiteralValueValue> no_energy;
  EXPECT_EQ(demands_helper.FilteredDecomposedEnergy(0), no_energy);

  const Literal alt1 = trivial_literals->FalseLiteral();
  const IntegerVariable var1(model.Add(NewIntegerVariable(0, 1)));
  model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerEqualValue(
      alt1, var1, IntegerValue(1));

  const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var2(model.Add(NewIntegerVariable(0, 1)));
  encoder->AssociateToIntegerEqualValue(alt2, var2, IntegerValue(1));
  const std::vector<LiteralValueValue> energy = {
      {alt1, IntegerValue(2), IntegerValue(4)},
      {alt2, IntegerValue(4), IntegerValue(2)}};
  demands_helper.OverrideDecomposedEnergies({energy});
  demands_helper.CacheAllEnergyValues();
  const std::vector<LiteralValueValue> filtered_energy = {
      {alt2, IntegerValue(4), IntegerValue(2)}};
  EXPECT_EQ(demands_helper.DecomposedEnergies()[0], filtered_energy);
  EXPECT_EQ(demands_helper.FilteredDecomposedEnergy(0), filtered_energy);
  EXPECT_EQ(0, model.GetOrCreate<SatSolver>()->CurrentDecisionLevel());
}

TEST(SchedulingConstraintHelperTest,
     AddReasonForBeingBeforeWithNonIdenticalFixedSizeInterval) {
  // Regression test for b/558769779: when `start` and `end` share the same
  // variable and `size` is constant, `start + size == end` may still not hold
  // identically (different constants or coefficients), so `StartMax(before)`
  // can be strictly tighter than `UpperBound(starts_[before])`.
  {
    // Different constants: start = var + 1, end = var - 3, size = 0.
    Model model;
    const IntegerVariable var = model.Add(NewIntegerVariable(0, 6));
    auto* repo = model.GetOrCreate<IntervalsRepository>();
    const IntervalVariable inter0 = repo->CreateInterval(
        AffineExpression(var, 1, 1), AffineExpression(var, 1, -3),
        AffineExpression(0), kNoLiteralIndex, /*add_linear_relation=*/false);
    const IntervalVariable inter1 = repo->CreateInterval(
        AffineExpression(1), AffineExpression(4), AffineExpression(3),
        kNoLiteralIndex, /*add_linear_relation=*/false);

    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter0, inter1});
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_EQ(helper->StartMax(0), 3);
    EXPECT_EQ(helper->EndMin(1), 4);
    helper->ResetReason();
    helper->AddReasonForBeingBeforeAssumingNoOverlap(0, 1);
    EXPECT_TRUE(helper->PushTaskOrderWhenPresent(0, 1));
    EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->UpperBound(var), 4);
  }
  {
    // Different coefficients: start = 2 * var + 1, end = var + 2, size = 0.
    Model model;
    const IntegerVariable var = model.Add(NewIntegerVariable(0, 6));
    auto* repo = model.GetOrCreate<IntervalsRepository>();
    const IntervalVariable inter0 = repo->CreateInterval(
        AffineExpression(var, 2, 1), AffineExpression(var, 1, 2),
        AffineExpression(0), kNoLiteralIndex, /*add_linear_relation=*/false);
    const IntervalVariable inter1 = repo->CreateInterval(
        AffineExpression(2), AffineExpression(9), AffineExpression(7),
        kNoLiteralIndex, /*add_linear_relation=*/false);

    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter0, inter1});
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_EQ(helper->StartMax(0), 8);
    EXPECT_EQ(helper->EndMin(1), 9);
    helper->ResetReason();
    helper->AddReasonForBeingBeforeAssumingNoOverlap(0, 1);
    EXPECT_TRUE(helper->PushTaskOrderWhenPresent(0, 1));
    EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->UpperBound(var), 0);
  }
}

TEST(SchedulingConstraintHelperTest, TaskOrderPushIsNoOp) {
  // 1. Both optional and unassigned -> no-op.
  // 2. One present, one unassigned, order neither implied nor conflicting ->
  //    no-op.
  // 3. One present, one unassigned, order conflicting -> NOT no-op.
  // 4. Both present -> NOT no-op.
  // 5. One absent -> no-op.
  {
    Model model;
    auto* repo = model.GetOrCreate<IntervalsRepository>();
    const Literal p0(model.Add(NewBooleanVariable()), true);
    const Literal p1(model.Add(NewBooleanVariable()), true);
    const IntegerVariable s0 = model.Add(NewIntegerVariable(0, 10));
    const IntegerVariable s1 = model.Add(NewIntegerVariable(0, 10));
    const IntervalVariable i0 = repo->CreateInterval(
        AffineExpression(s0), AffineExpression(s0, 1, 3), AffineExpression(3),
        p0.Index(), /*add_linear_relation=*/false);
    const IntervalVariable i1 = repo->CreateInterval(
        AffineExpression(s1), AffineExpression(s1, 1, 3), AffineExpression(3),
        p1.Index(), /*add_linear_relation=*/false);
    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {i0, i1});

    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_TRUE(helper->TaskOrderPushIsNoOp(0, 1));

    // Fix p0 = true, p1 still unassigned, s0/s1 overlap-neutral -> no-op.
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p0));
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_TRUE(helper->TaskOrderPushIsNoOp(0, 1));

    // Fix p1 = true -> both present -> NOT no-op.
    ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p1));
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_FALSE(helper->TaskOrderPushIsNoOp(0, 1));
  }
  {
    // One present, one unassigned, order conflicting (end_min(0) >
    // start_max(1))
    // -> NOT no-op, and PushTaskOrderWhenPresent pushes absence of task 1.
    Model model;
    auto* repo = model.GetOrCreate<IntervalsRepository>();
    const Literal p0(model.Add(NewBooleanVariable()), true);
    const Literal p1(model.Add(NewBooleanVariable()), true);
    const IntegerVariable s0 = model.Add(NewIntegerVariable(5, 10));
    const IntegerVariable s1 = model.Add(NewIntegerVariable(0, 4));
    const IntervalVariable i0 = repo->CreateInterval(
        AffineExpression(s0), AffineExpression(s0, 1, 3), AffineExpression(3),
        p0.Index(), /*add_linear_relation=*/false);
    const IntervalVariable i1 = repo->CreateInterval(
        AffineExpression(s1), AffineExpression(s1, 1, 3), AffineExpression(3),
        p1.Index(), /*add_linear_relation=*/false);
    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {i0, i1});

    auto* sat_solver = model.GetOrCreate<SatSolver>();
    ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p0));
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    EXPECT_FALSE(helper->TaskOrderPushIsNoOp(0, 1));
    helper->ResetReason();
    helper->AddPresenceReason(0);
    EXPECT_TRUE(helper->PushTaskOrderWhenPresent(0, 1));
    EXPECT_TRUE(helper->IsAbsent(1));
    EXPECT_TRUE(helper->TaskOrderPushIsNoOp(0, 1));
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
