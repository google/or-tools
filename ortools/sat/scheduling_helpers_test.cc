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

#include <utility>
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

TEST(SchedulingConstraintHelperTest, ScratchStorageSurvivesSubsetGrowth) {
  Model model;
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 8, 2)), model.Add(NewInterval(1, 9, 2)),
      model.Add(NewInterval(2, 10, 2))};
  auto* source = repo->GetOrCreateHelper({}, tasks);
  SchedulingConstraintHelper subset(3, &model);
  ASSERT_TRUE(subset.ResetFromSubset(*source, {1}));
  auto& first = subset.GetScratchTaskTimeVector1();
  auto& second = subset.GetScratchTaskTimeVector2();
  auto& set = subset.GetScratchTaskSet();
  first.push_back({0, IntegerValue(1)});
  second.push_back({0, IntegerValue(9)});
  set.push_back({0, IntegerValue(1), IntegerValue(2)});
  const auto* a = first.data();
  const auto* b = second.data();
  const auto* c = set.data();
  EXPECT_NE(a, b);
  ASSERT_TRUE(subset.ResetFromSubset(*source, {2, 0, 1}));
  EXPECT_TRUE(subset.GetScratchTaskTimeVector1().empty());
  EXPECT_TRUE(subset.GetScratchTaskTimeVector2().empty());
  EXPECT_TRUE(subset.GetScratchTaskSet().empty());
  EXPECT_EQ(first.data(), a);
  EXPECT_EQ(second.data(), b);
  EXPECT_EQ(set.data(), c);
  for (int i = 0; i < subset.NumTasks(); ++i) {
    first.push_back({i, subset.StartMin(i)});
    second.push_back({i, subset.EndMax(i)});
    set.push_back({i, subset.StartMin(i), subset.SizeMin(i)});
  }
  EXPECT_EQ(first.back().time, 1);
  EXPECT_EQ(second.back().time, 9);
  EXPECT_EQ(set.back().size_min, 2);
}

TEST(SchedulingConstraintHelperTest, ScratchRecoversAfterStorageReplacement) {
  Model model;
  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 8, 2)), model.Add(NewInterval(1, 9, 2)),
      model.Add(NewInterval(2, 10, 2))};
  auto* helper = repo->GetOrCreateHelper({}, tasks);
  auto& first = helper->GetScratchTaskTimeVector1();
  auto& second = helper->GetScratchTaskTimeVector2();
  first.ClearAndReserve(1);
  second = std::move(first);
  const auto* small = second.data();
  auto& restored = helper->GetScratchTaskTimeVector2();
  ASSERT_NE(restored.data(), small);
  auto& moved_from = helper->GetScratchTaskTimeVector1();
  ASSERT_NE(moved_from.data(), nullptr);
  for (int i = 0; i < helper->NumTasks(); ++i) {
    restored.push_back({i, helper->EndMax(i)});
    moved_from.push_back({i, helper->StartMin(i)});
  }
  EXPECT_EQ(restored.back().time, 10);
  EXPECT_EQ(moved_from.back().time, 2);
}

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

TEST(SchedulingDemandHelperTest, DecreaseEnergyMaxIncludesEnergyMinReason) {
  {
    Model model;
    SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
    IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
    auto* repo = model.GetOrCreate<IntervalsRepository>();

    const IntegerVariable start_var = model.Add(NewIntegerVariable(0, 10));
    const IntegerVariable size_var = model.Add(NewIntegerVariable(1, 2));
    const IntegerVariable end_var = model.Add(NewIntegerVariable(0, 10));
    const IntegerVariable demand_var = model.Add(NewIntegerVariable(1, 2));
    const Literal present = Literal(model.Add(NewBooleanVariable()), true);
    const IntervalVariable inter = repo->CreateInterval(
        AffineExpression(start_var), AffineExpression(end_var),
        AffineExpression(size_var), present.Index(),
        /*add_linear_relation=*/false);

    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
    SchedulingDemandHelper demands_helper({AffineExpression(demand_var)},
                                          helper, &model);

    const Literal size_ge_2 = encoder->GetOrCreateAssociatedLiteral(
        IntegerLiteral::GreaterOrEqual(size_var, IntegerValue(2)));
    sat_solver->EnqueueDecisionAndBackjumpOnConflict(size_ge_2);
    ASSERT_EQ(sat_solver->CurrentDecisionLevel(), 1);
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    ASSERT_TRUE(demands_helper.CacheAllEnergyValues());
    ASSERT_EQ(demands_helper.EnergyMin(0), IntegerValue(2));

    helper->ResetReason();
    EXPECT_TRUE(demands_helper.DecreaseEnergyMax(0, IntegerValue(1)));
    EXPECT_TRUE(
        model.GetOrCreate<Trail>()->Assignment().LiteralIsFalse(present));
    std::vector<IntegerLiteral> integer_reason;
    std::vector<Literal> literal_reason;
    helper->AppendAndResetReason(&integer_reason, &literal_reason);
    EXPECT_FALSE(integer_reason.empty());

    // Backtracking the size decision must allow the interval to be present.
    sat_solver->Backtrack(0);
    sat_solver->EnqueueDecisionAndBackjumpOnConflict(present);
    ASSERT_EQ(sat_solver->CurrentDecisionLevel(), 1);
    EXPECT_FALSE(sat_solver->ModelIsUnsat());
    EXPECT_TRUE(
        model.GetOrCreate<Trail>()->Assignment().LiteralIsTrue(present));
  }
  {
    Model model;
    SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
    auto* repo = model.GetOrCreate<IntervalsRepository>();

    const Literal present = Literal(model.Add(NewBooleanVariable()), true);
    const IntervalVariable inter = repo->CreateInterval(
        AffineExpression(model.Add(NewIntegerVariable(0, 10))),
        AffineExpression(model.Add(NewIntegerVariable(0, 10))),
        AffineExpression(model.Add(NewIntegerVariable(1, 2))), present.Index(),
        /*add_linear_relation=*/false);
    SchedulingConstraintHelper* helper =
        repo->GetOrCreateHelper(/*enforcement_literals=*/{}, {inter});
    SchedulingDemandHelper demands_helper(
        {AffineExpression(model.Add(NewIntegerVariable(1, 2)))}, helper,
        &model);
    const Literal alt1 = Literal(model.Add(NewBooleanVariable()), true);
    const Literal alt2 = Literal(model.Add(NewBooleanVariable()), true);
    demands_helper.OverrideDecomposedEnergies(
        {{{alt1, IntegerValue(2), IntegerValue(2)},
          {alt2, IntegerValue(1), IntegerValue(1)}}});

    sat_solver->EnqueueDecisionAndBackjumpOnConflict(alt1);
    ASSERT_EQ(sat_solver->CurrentDecisionLevel(), 1);
    ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
    ASSERT_TRUE(demands_helper.CacheAllEnergyValues());
    ASSERT_EQ(demands_helper.EnergyMin(0), IntegerValue(4));

    helper->ResetReason();
    EXPECT_TRUE(demands_helper.DecreaseEnergyMax(0, IntegerValue(3)));
    EXPECT_TRUE(
        model.GetOrCreate<Trail>()->Assignment().LiteralIsFalse(present));
    std::vector<IntegerLiteral> integer_reason;
    std::vector<Literal> literal_reason;
    helper->AppendAndResetReason(&integer_reason, &literal_reason);
    EXPECT_EQ(literal_reason, std::vector<Literal>{alt1.Negated()});
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
