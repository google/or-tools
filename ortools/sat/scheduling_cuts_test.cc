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

#include "ortools/sat/scheduling_cuts.h"

#include <stdint.h>

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/strong_vector.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::EndsWith;
using ::testing::StartsWith;

TEST(CumulativeEnergyCutGenerator, TestCutTimeTableGenerator) {
  Model model;

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(7, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i1 = model.Add(NewInterval(start1, end1, size1));

  const BooleanVariable b = model.Add(NewBooleanVariable());
  const IntegerVariable b_view = model.Add(NewIntegerVariable(0, 1));
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(Literal(b, true), b_view,
                                                IntegerValue(1));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(10, 13));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i2 =
      model.Add(NewOptionalInterval(start2, end2, size2, Literal(b, true)));

  const IntegerVariable demand1 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable demand2 = model.Add(NewIntegerVariable(3, 10));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(10, 10));
  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand1, demand2}, helper, &model);
  model.TakeOwnership(demands_helper);
  CutGenerator cumulative = CreateCumulativeTimeTableCutGenerator(
      helper, demands_helper, capacity, &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 3.0;     // x0
  lp_values[end1] = 10.0;      // x1
  lp_values[size1] = 7.0;      // x2
  lp_values[b_view] = 1.0;     // x3
  lp_values[start2] = 6.0;     // x4
  lp_values[end2] = 13.0;      // x5
  lp_values[size2] = 7.0;      // x6
  lp_values[demand1] = 8.0;    // x7
  lp_values[demand2] = 7.0;    // x8
  lp_values[capacity] = 10.0;  // x9

  cumulative.generate_cuts(manager);
  ASSERT_EQ(1, manager->num_cuts());

  // 3*I3 1*I7 -1*I9 <= 0 -> Normalized to 3*I3 1*I7 <= 10
  EXPECT_THAT(manager->AllConstraints().front().constraint.DebugString(),
              EndsWith("3*I3 1*I7 <= 10"));
}

TEST(CumulativeEnergyCutGenerator, SameDemand) {
  Model model;

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(7, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i1 = model.Add(NewInterval(start1, end1, size1));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(10, 13));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i2 = model.Add(NewInterval(start2, end2, size2));

  const IntegerVariable start3 = model.Add(NewIntegerVariable(4, 8));
  const IntegerVariable end3 = model.Add(NewIntegerVariable(11, 15));
  const IntegerVariable size3 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i3 = model.Add(NewInterval(start3, end3, size3));

  const IntegerVariable demand = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable demand2 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(10, 10));

  LinearExpression e1;
  e1.vars.push_back(demand);
  e1.coeffs.push_back(IntegerValue(7));
  LinearExpression e2;
  e2.vars.push_back(demand2);
  e2.coeffs.push_back(IntegerValue(7));

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand, demand, demand2}, helper, &model);
  model.TakeOwnership(demands_helper);

  CutGenerator cumulative = CreateCumulativeEnergyCutGenerator(
      helper, demands_helper, capacity, std::optional<AffineExpression>(),
      &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 3.0;     // x0
  lp_values[end1] = 10.0;      // x1
  lp_values[size1] = 7.0;      // x2
  lp_values[start2] = 6.0;     // x3
  lp_values[end2] = 13.0;      // x4
  lp_values[size2] = 7.0;      // x5
  lp_values[start3] = 6.0;     // x6
  lp_values[end3] = 13.0;      // x7
  lp_values[size3] = 7.0;      // x8
  lp_values[demand] = 8.0;     // x9
  lp_values[demand2] = 8.0;    // x10
  lp_values[capacity] = 10.0;  // x11

  cumulative.generate_cuts(manager);
  ASSERT_EQ(5, manager->num_cuts());

  // CumulativeEnergy cut.
  EXPECT_THAT(
      manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(0)]
          .constraint.DebugString(),
      EndsWith("1*I9 <= 5"));
  EXPECT_THAT(
      manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(1)]
          .constraint.DebugString(),
      EndsWith("1*I9 1*I10 <= 10"));
  EXPECT_THAT(
      manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(2)]
          .constraint.DebugString(),
      EndsWith("3*I9 2*I10 <= 30"));
  EXPECT_THAT(
      manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(3)]
          .constraint.DebugString(),
      EndsWith("5*I9 2*I10 <= 40"));
  EXPECT_THAT(
      manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(4)]
          .constraint.DebugString(),
      EndsWith("2*I9 3*I10 <= 30"));
}

TEST(CumulativeEnergyCutGenerator, SameDemandTimeTableGenerator) {
  Model model;

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(7, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i1 = model.Add(NewInterval(start1, end1, size1));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(10, 13));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i2 = model.Add(NewInterval(start2, end2, size2));

  const IntegerVariable start3 = model.Add(NewIntegerVariable(4, 8));
  const IntegerVariable end3 = model.Add(NewIntegerVariable(11, 15));
  const IntegerVariable size3 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i3 = model.Add(NewInterval(start3, end3, size3));

  const IntegerVariable demand = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable demand2 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(10, 10));

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand, demand, demand2}, helper, &model);
  model.TakeOwnership(demands_helper);
  CutGenerator cumulative = CreateCumulativeTimeTableCutGenerator(
      helper, demands_helper, capacity, &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 3.0;     // x0
  lp_values[end1] = 10.0;      // x1
  lp_values[size1] = 7.0;      // x2
  lp_values[start2] = 6.0;     // x3
  lp_values[end2] = 13.0;      // x4
  lp_values[size2] = 7.0;      // x5
  lp_values[start3] = 6.0;     // x6
  lp_values[end3] = 13.0;      // x7
  lp_values[size3] = 7.0;      // x8
  lp_values[demand] = 8.0;     // x9
  lp_values[demand2] = 8.0;    // x10
  lp_values[capacity] = 10.0;  // x11

  cumulative.generate_cuts(manager);
  ASSERT_EQ(2, manager->num_cuts());

  // 1*I9 1*I9 <= I11 -> Normalized to 1*I9 <= 5
  EXPECT_THAT(manager->AllConstraints().front().constraint.DebugString(),
              EndsWith("1*I9 <= 5"));
  // 1*I9 1*I10 <= I11 -> Normalized to 1*I9 1*I10 <= 10
  EXPECT_THAT(manager->AllConstraints().back().constraint.DebugString(),
              EndsWith("1*I9 1*I10 <= 10"));
}

TEST(CumulativeEnergyCutGenerator, DetectedPrecedence) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerValue one(1);
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), AffineExpression(size1),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(1, 5));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), AffineExpression(size2),
      kNoLiteralIndex, /*add_linear_relation=*/false);
  CutGenerator disjunctive = CreateNoOverlapPrecedenceCutGenerator(
      intervals_repository->GetOrCreateHelper(/*enforcement_literals=*/{},
                                              {
                                                  i1,
                                                  i2,
                                              }),
      &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 0.0;
  lp_values[NegationOf(start1)] = 0.0;
  lp_values[start2] = 2.0;
  lp_values[NegationOf(start2)] = -2.0;

  disjunctive.generate_cuts(manager);
  ASSERT_EQ(1, manager->num_cuts());

  EXPECT_THAT(manager->AllConstraints().front().constraint.DebugString(),
              EndsWith("1*I0 -1*I1 <= -3"));
}

TEST(CumulativeEnergyCutGenerator, DetectedPrecedenceRev) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerValue one(1);
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), AffineExpression(size1),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(1, 5));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), AffineExpression(size2),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  CutGenerator disjunctive = CreateNoOverlapPrecedenceCutGenerator(
      intervals_repository->GetOrCreateHelper(/*enforcement_literals=*/{},
                                              {
                                                  i2,
                                                  i1,
                                              }),
      &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 0.0;
  lp_values[NegationOf(start1)] = 0.0;
  lp_values[start2] = 2.0;
  lp_values[NegationOf(start2)] = -2.0;

  disjunctive.generate_cuts(manager);
  ASSERT_EQ(1, manager->num_cuts());

  EXPECT_THAT(manager->AllConstraints().front().constraint.DebugString(),
              EndsWith("1*I0 -1*I1 <= -3"));
}

TEST(CumulativeEnergyCutGenerator, DisjunctionOnStart) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerValue one(1);
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 5));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), AffineExpression(size1),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(1, 5));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), AffineExpression(size2),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  CutGenerator disjunctive = CreateNoOverlapPrecedenceCutGenerator(
      intervals_repository->GetOrCreateHelper(/*enforcement_literals=*/{},
                                              {
                                                  i2,
                                                  i1,
                                              }),
      &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 0.0;
  lp_values[NegationOf(start1)] = 0.0;
  lp_values[start2] = 2.0;
  lp_values[NegationOf(start2)] = -2.0;

  disjunctive.generate_cuts(manager);
  ASSERT_EQ(1, manager->num_cuts());

  EXPECT_THAT(manager->AllConstraints().front().constraint.DebugString(),
              StartsWith("15 <= 2*I0 5*I1"));
}

TEST(ComputeMinSumOfEndMinsTest, CombinationOf3) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  IntegerValue one(1);
  IntegerValue two(2);

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), size1, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), size2, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start3 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size3(5);
  const IntervalVariable i3 = intervals_repository->CreateInterval(
      start3, AffineExpression(start3, one, size3), size3, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({two, one, one}, helper, &model);
  model.TakeOwnership(demands_helper);
  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  events.push_back(
      std::make_unique<CompletionTimeEvent>(0, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(1, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(2, helper, demands_helper));

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 1000;

  std::vector<CompletionTimeEvent*> events_ptr(events.size());
  for (int i = 0; i < events.size(); ++i) events_ptr[i] = events[i].get();

  ASSERT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), two, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::FINISHED);
  EXPECT_EQ(min_sum_of_end_mins, 17);
  EXPECT_EQ(min_sum_of_weighted_end_mins, 86);
  EXPECT_FALSE(cut_use_precedences);
}

TEST(ComputeMinSumOfEndMinsTest, CombinationOf3ConstraintStart) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  IntegerValue one(1);
  IntegerValue two(2);

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), size1, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), size2, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start3 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size3(5);
  const IntervalVariable i3 = intervals_repository->CreateInterval(
      start3, AffineExpression(start3, one, size3), size3, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({two, one, one}, helper, &model);
  model.TakeOwnership(demands_helper);

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  events.push_back(
      std::make_unique<CompletionTimeEvent>(0, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(1, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(2, helper, demands_helper));

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 1000;

  std::vector<CompletionTimeEvent*> events_ptr(events.size());
  for (int i = 0; i < events.size(); ++i) events_ptr[i] = events[i].get();

  ASSERT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), two, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::FINISHED);
  EXPECT_EQ(min_sum_of_end_mins, 18);
  EXPECT_EQ(min_sum_of_weighted_end_mins, 86);
}

TEST(ComputeMinSumOfEndMinsTest, Abort) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  IntegerValue one(1);
  IntegerValue two(2);

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), size1, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), size2, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start3 = model.Add(NewIntegerVariable(0, 10));
  const IntegerValue size3(5);
  const IntervalVariable i3 = intervals_repository->CreateInterval(
      start3, AffineExpression(start3, one, size3), size3, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({two, one, one}, helper, &model);
  model.TakeOwnership(demands_helper);

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  events.push_back(
      std::make_unique<CompletionTimeEvent>(0, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(1, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(2, helper, demands_helper));

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 2;

  std::vector<CompletionTimeEvent*> events_ptr(events.size());
  for (int i = 0; i < events.size(); ++i) events_ptr[i] = events[i].get();

  ASSERT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), two, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::ABORTED);
}

TEST(ComputeMinSumOfEndMinsTest, Infeasible) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  IntegerValue one(1);
  IntegerValue two(2);

  const IntegerVariable start1 = model.Add(NewIntegerVariable(1, 3));
  const IntegerValue size1(3);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), size1, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size2(4);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), size2, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start3 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size3(5);
  const IntervalVariable i3 = intervals_repository->CreateInterval(
      start3, AffineExpression(start3, one, size3), size3, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({two, one, one}, helper, &model);
  model.TakeOwnership(demands_helper);

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  events.push_back(
      std::make_unique<CompletionTimeEvent>(0, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(1, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(2, helper, demands_helper));

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 1000;

  std::vector<CompletionTimeEvent*> events_ptr(events.size());
  for (int i = 0; i < events.size(); ++i) events_ptr[i] = events[i].get();

  ASSERT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), two, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::NO_VALID_PERMUTATION);
}

TEST(ComputeMinSumOfEndMinsTest, RejectsDemandExceedingCapacity) {
  for (const int64_t cap_val : {1, 5}) {
    Model model;
    auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
    const IntegerValue one(1);
    const IntegerValue cap(cap_val);
    const IntegerValue demand_val(cap_val + 1);

    std::vector<IntervalVariable> intervals;
    std::vector<AffineExpression> demands;
    for (int i = 0; i < 3; ++i) {
      const IntegerVariable s = model.Add(NewIntegerVariable(0, 20));
      intervals.push_back(intervals_repository->CreateInterval(
          s, AffineExpression(s, one, IntegerValue(4)), IntegerValue(4),
          kNoLiteralIndex, /*add_linear_relation=*/false));
      demands.push_back(AffineExpression(demand_val));
    }

    SchedulingConstraintHelper* helper =
        intervals_repository->GetOrCreateHelper(
            /*enforcement_literals=*/{}, intervals);
    SchedulingDemandHelper* demands_helper =
        new SchedulingDemandHelper(demands, helper, &model);
    model.TakeOwnership(demands_helper);

    std::vector<std::unique_ptr<CompletionTimeEvent>> events;
    std::vector<CompletionTimeEvent*> events_ptr;
    for (int i = 0; i < 3; ++i) {
      events.push_back(
          std::make_unique<CompletionTimeEvent>(i, helper, demands_helper));
      events_ptr.push_back(events.back().get());
    }

    CtExhaustiveHelper ct_helper;
    ct_helper.Init(absl::MakeSpan(events), &model);
    IntegerValue min_sum_of_end_mins(0);
    IntegerValue min_sum_of_weighted_end_mins(0);
    bool cut_use_precedences = false;
    int exploration_credit = 1000;
    EXPECT_EQ(ComputeMinSumOfWeightedEndMins(
                  absl::MakeSpan(events_ptr), cap, 0.01, 0.01, ct_helper,
                  min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                  cut_use_precedences, exploration_credit),
              CompletionTimeExplorationStatus::NO_VALID_PERMUTATION);
  }
}

double ExactMakespan(absl::Span<const int> sizes, std::vector<int>& demands,
                     int capacity) {
  const int64_t kHorizon = 1000;
  CpModelBuilder builder;
  LinearExpr obj;
  CumulativeConstraint cumul = builder.AddCumulative(capacity);
  for (int i = 0; i < sizes.size(); ++i) {
    IntVar s = builder.NewIntVar({0, kHorizon});
    IntervalVar v = builder.NewFixedSizeIntervalVar(s, sizes[i]);
    obj += s + sizes[i];
    cumul.AddDemand(v, demands[i]);
  }
  builder.Minimize(obj);
  const CpSolverResponse response =
      SolveWithParameters(builder.Build(), "num_workers:8");
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  return response.objective_value();
}

double ExactMakespanBruteForce(absl::Span<const int> sizes,
                               std::vector<int>& demands, int capacity) {
  const int64_t kHorizon = 1000;
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  for (int i = 0; i < sizes.size(); ++i) {
    const IntegerVariable start = model.Add(NewIntegerVariable(0, kHorizon));
    const IntegerValue size(sizes[i]);
    const IntervalVariable interval = intervals_repository->CreateInterval(
        start, AffineExpression(start, one, size), size, kNoLiteralIndex,
        /*add_linear_relation=*/false);
    intervals.push_back(interval);
  }

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, intervals);
  std::vector<AffineExpression> demands_expr;
  for (int i = 0; i < demands.size(); ++i) {
    demands_expr.push_back(AffineExpression(demands[i]));
  }
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper(demands_expr, helper, &model);
  model.TakeOwnership(demands_helper);

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  for (int i = 0; i < demands.size(); ++i) {
    events.push_back(
        std::make_unique<CompletionTimeEvent>(i, helper, demands_helper));
  }

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 10000;

  std::vector<CompletionTimeEvent*> events_ptr(events.size());
  for (int i = 0; i < events.size(); ++i) events_ptr[i] = events[i].get();

  EXPECT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), capacity, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::FINISHED);
  return ToDouble(min_sum_of_end_mins);
}

TEST(ComputeMinSumOfEndMinsTest, RandomCases) {
  absl::BitGen random;
  const int kNumTests = DEBUG_MODE ? 50 : 500;
  const int kNumTasks = 7;
  for (int loop = 0; loop < kNumTests; ++loop) {
    const int capacity = absl::Uniform<int>(random, 10, 30);
    std::vector<int> sizes;
    std::vector<int> demands;
    for (int t = 0; t < kNumTasks; ++t) {
      sizes.push_back(absl::Uniform<int>(random, 2, 15));
      demands.push_back(absl::Uniform<int>(random, 1, capacity));
    }

    EXPECT_NEAR(ExactMakespan(sizes, demands, capacity),
                ExactMakespanBruteForce(sizes, demands, capacity), 1e-6);
  }
}

struct SimpleEvent {
  IntegerValue start_min;
  IntegerValue end_max;
  int id = 0;
  bool operator==(const SimpleEvent& other) const {
    return start_min == other.start_min && end_max == other.end_max &&
           id == other.id;
  }
};

SimpleEvent ConvexHull(absl::Span<std::unique_ptr<SimpleEvent>> events) {
  SimpleEvent result = *events[0];
  for (int i = 1; i < events.size(); ++i) {
    result.start_min = std::min(result.start_min, events[i]->start_min);
    result.end_max = std::max(result.end_max, events[i]->end_max);
  }
  return result;
}

TEST(SplitEventsInIndendentSetsTest, BasicTest) {
  std::vector<SimpleEvent> events_arena = {{0, 10},  {2, 12},  {3, 5},
                                           {15, 20}, {12, 21}, {30, 35}};
  std::vector<std::unique_ptr<SimpleEvent>> events;
  events.reserve(events_arena.size());
  for (SimpleEvent& event : events_arena)
    events.push_back(std::make_unique<SimpleEvent>(event));
  const std::vector<absl::Span<std::unique_ptr<SimpleEvent>>> sets =
      SplitEventsInIndendentSets(events);
  EXPECT_EQ(sets.size(), 2);
  EXPECT_EQ(sets[0].size(), 3);
  EXPECT_EQ(ConvexHull(sets[0]), SimpleEvent({0, 12}));
  EXPECT_EQ(sets[1].size(), 2);
  EXPECT_EQ(ConvexHull(sets[1]), SimpleEvent({12, 21}));
}

TEST(SplitEventsInIndendentSetsTest, PreservesOrderOnTies) {
  std::vector<std::unique_ptr<SimpleEvent>> events;
  // Create enough tied elements interspersed with another key so unstable sort
  // (std::sort / introsort) reorders equal (start_min, end_max) keys.
  for (int i = 0; i < 20; ++i) {
    events.push_back(std::make_unique<SimpleEvent>(SimpleEvent{0, 10, i}));
    events.push_back(std::make_unique<SimpleEvent>(SimpleEvent{0, 5, 100 + i}));
  }
  const std::vector<absl::Span<std::unique_ptr<SimpleEvent>>> sets =
      SplitEventsInIndendentSets(events);
  ASSERT_EQ(sets.size(), 1);
  ASSERT_EQ(sets[0].size(), 40);
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(sets[0][i]->end_max, 5);
    EXPECT_EQ(sets[0][i]->id, 100 + i);
  }
  for (int i = 0; i < 20; ++i) {
    EXPECT_EQ(sets[0][20 + i]->end_max, 10);
    EXPECT_EQ(sets[0][20 + i]->id, i);
  }
}

TEST(ComputeMinSumOfEndMinsTest, WeightedOverflowAbortsExploration) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerValue one(1);
  const IntegerValue cap(2'000'000'000);
  const IntegerValue size1(3'000'000'000);
  const IntegerValue size2(4'000'000'000);

  const IntegerVariable start1 =
      model.Add(NewIntegerVariable(0, 5'000'000'000));
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), size1, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  const IntegerVariable start2 =
      model.Add(NewIntegerVariable(0, 5'000'000'000));
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), size2, kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {i1, i2});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({cap, cap}, helper, &model);
  model.TakeOwnership(demands_helper);

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  events.push_back(
      std::make_unique<CompletionTimeEvent>(0, helper, demands_helper));
  events.push_back(
      std::make_unique<CompletionTimeEvent>(1, helper, demands_helper));

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);
  bool cut_use_precedences = false;
  int exploration_credit = 1000;

  std::vector<CompletionTimeEvent*> events_ptr = {events[0].get(),
                                                  events[1].get()};
  // The weighted sum (3e9 * 6e18 + 7e9 * 8e18) overflows int64_t, so the
  // exploration must be aborted rather than returning a wrapped-around bound.
  EXPECT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), cap, 0.01, 0.01, ct_helper,
                min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::ABORTED);
}

TEST(SchedulingCutsOverflowTest, ScaledAffineIntervalsDoNotProduceInvalidCuts) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  // Mimics mip_scale_for_precision scaling by 2^30 on continuous scheduling
  // variables (reproducing the shipsched.pb.gz DivideByGCD + offset_ overflow).
  const IntegerValue scale(1LL << 30);
  const IntegerVariable x1 = model.Add(NewIntegerVariable(0, 5000));
  const IntegerVariable x2 = model.Add(NewIntegerVariable(0, 5000));
  const IntegerVariable x3 = model.Add(NewIntegerVariable(0, 5000));

  const IntegerValue start_offset = IntegerValue(1000) * scale;
  const IntegerValue size_val = IntegerValue(2000) * scale;
  const IntegerValue end_offset = start_offset + size_val;

  const IntervalVariable i1 = intervals_repository->CreateInterval(
      AffineExpression(x1, scale, start_offset),
      AffineExpression(x1, scale, end_offset), AffineExpression(size_val),
      kNoLiteralIndex, /*add_linear_relation=*/false);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      AffineExpression(x2, scale, start_offset),
      AffineExpression(x2, scale, end_offset), AffineExpression(size_val),
      kNoLiteralIndex, /*add_linear_relation=*/false);
  const IntervalVariable i3 = intervals_repository->CreateInterval(
      AffineExpression(x3, scale, start_offset),
      AffineExpression(x3, scale, end_offset), AffineExpression(size_val),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {i1, i2, i3});
  CutGenerator prec_cuts =
      CreateNoOverlapPrecedenceCutGenerator(helper, &model);
  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);

  auto* manager = model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // Fractional/overlapping LP point: all three intervals start at start_offset.
  lp_values[x1] = 0.0;
  lp_values[x2] = 0.0;
  lp_values[x3] = 0.0;

  // No DCHECK failure on overflow, and every generated cut must be valid.
  EXPECT_TRUE(prec_cuts.generate_cuts(manager));
  EXPECT_TRUE(ct_cuts.generate_cuts(manager));

  // Feasible non-overlapping integer solution: x1 = 0, x2 = 2000, x3 = 4000.
  util_intops::StrongVector<IntegerVariable, double> feasible_solution(
      num_vars.value() * 2, 0.0);
  feasible_solution[x1] = 0.0;
  feasible_solution[NegationOf(x1)] = 0.0;
  feasible_solution[x2] = 2000.0;
  feasible_solution[NegationOf(x2)] = -2000.0;
  feasible_solution[x3] = 4000.0;
  feasible_solution[NegationOf(x3)] = -4000.0;

  for (int i = 0; i < manager->AllConstraints().size(); ++i) {
    const LinearConstraint& ct =
        manager->AllConstraints()[LinearConstraintManager::ConstraintIndex(i)]
            .constraint;
    const double activity = ComputeActivity(ct, feasible_solution);
    if (ct.lb > kMinIntegerValue) {
      EXPECT_GE(activity + 1e-6, ToDouble(ct.lb)) << ct.DebugString();
    }
    if (ct.ub < kMaxIntegerValue) {
      EXPECT_LE(activity - 1e-6, ToDouble(ct.ub)) << ct.DebugString();
    }
  }
}

TEST(CumulativeEnergyCutGenerator,
     MakespanWithSubwindowOverloadAfterMakespanMin) {
  Model model;

  // Task 1 and Task 2 are optional in [5, 10] with size 4, demand 6 on a fixed
  // capacity of 10, while Task 3 spans [0, 20] so max_end_max = 20 and all
  // tasks belong to one connected component. makespan has lower bound 0 and LP
  // value 20.0.
  // The sub-window [5, 10] (> makespan_min = 0 and < max_end_max = 20) has
  // available energy 50, while LP energy in [5, 10] is 24 + 24 + 5 * 4 = 68 >
  // 50.
  const BooleanVariable b1 = model.Add(NewBooleanVariable());
  const IntegerVariable b1_view = model.Add(NewIntegerVariable(0, 1));
  const BooleanVariable b2 = model.Add(NewBooleanVariable());
  const IntegerVariable b2_view = model.Add(NewIntegerVariable(0, 1));
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(Literal(b1, true), b1_view,
                                                IntegerValue(1));
  integer_encoder->AssociateToIntegerEqualValue(Literal(b2, true), b2_view,
                                                IntegerValue(1));

  const IntegerVariable start1 = model.Add(NewIntegerVariable(5, 6));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(9, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(4, 4));
  const IntervalVariable i1 =
      model.Add(NewOptionalInterval(start1, end1, size1, Literal(b1, true)));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(5, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(9, 10));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(4, 4));
  const IntervalVariable i2 =
      model.Add(NewOptionalInterval(start2, end2, size2, Literal(b2, true)));

  const IntegerVariable start3 = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable end3 = model.Add(NewIntegerVariable(10, 20));
  const IntegerVariable size3 = model.Add(NewIntegerVariable(10, 10));
  const IntervalVariable i3 = model.Add(NewInterval(start3, end3, size3));

  const IntegerVariable makespan = model.Add(NewIntegerVariable(0, 20));

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2, i3});
  SchedulingDemandHelper* demands_helper = new SchedulingDemandHelper(
      {AffineExpression(IntegerValue(6)), AffineExpression(IntegerValue(6)),
       AffineExpression(IntegerValue(4))},
      helper, &model);
  model.TakeOwnership(demands_helper);

  CutGenerator cumulative = CreateCumulativeEnergyCutGenerator(
      helper, demands_helper, AffineExpression(IntegerValue(10)),
      AffineExpression(makespan), &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[b1_view] = 1.0;
  lp_values[b2_view] = 1.0;
  lp_values[makespan] = 20.0;

  cumulative.generate_cuts(manager);
  ASSERT_EQ(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  // Cuts off the infeasible solution (b1 = 1, b2 = 1).
  EXPECT_GT(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
  // Keeps feasible solutions (b1 = 1, b2 = 0) and (b1 = 0, b2 = 1).
  lp_values[b2_view] = 0.0;
  EXPECT_LE(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
  lp_values[b1_view] = 0.0;
  lp_values[b2_view] = 1.0;
  EXPECT_LE(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
}

TEST(CumulativeTimeTableCutGeneratorTest,
     AbortsOnUnpropagatedDecomposedEnergy) {
  Model model;

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(7, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i1 = model.Add(NewInterval(start1, end1, size1));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(10, 13));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i2 = model.Add(NewInterval(start2, end2, size2));

  const IntegerVariable demand1 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable demand2 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(10, 10));

  const BooleanVariable b1 = model.Add(NewBooleanVariable());
  const BooleanVariable b2 = model.Add(NewBooleanVariable());
  const IntegerVariable b1_view = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable b2_view = model.Add(NewIntegerVariable(0, 1));
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(Literal(b1, true), b1_view,
                                                IntegerValue(1));
  integer_encoder->AssociateToIntegerEqualValue(Literal(b2, true), b2_view,
                                                IntegerValue(1));

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand1, demand2}, helper, &model);
  model.TakeOwnership(demands_helper);
  // Branch 1 has fixed_demand = 12 > demand1_max = 10, so decomposed energy is
  // not propagated to the demand bounds.
  demands_helper->OverrideDecomposedEnergies(
      {{{Literal(b1, true), IntegerValue(7), IntegerValue(12)},
        {Literal(b2, true), IntegerValue(7), IntegerValue(5)}},
       {}});

  CutGenerator cumulative = CreateCumulativeTimeTableCutGenerator(
      helper, demands_helper, capacity, &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[demand1] = 8.0;
  lp_values[demand2] = 8.0;
  lp_values[capacity] = 10.0;
  lp_values[b1_view] = 0.5;
  lp_values[b2_view] = 0.5;

  EXPECT_TRUE(cumulative.generate_cuts(manager));
  EXPECT_EQ(manager->num_cuts(), 0);
}

TEST(CumulativeTimeTableCutGeneratorTest, OptionalTaskDoesNotTagEnergy) {
  Model model;

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(7, 10));
  const IntegerVariable size1 = model.Add(NewIntegerVariable(7, 7));
  const IntervalVariable i1 = model.Add(NewInterval(start1, end1, size1));

  const BooleanVariable presence = model.Add(NewBooleanVariable());
  const IntegerVariable presence_view = model.Add(NewIntegerVariable(0, 1));
  const BooleanVariable alt1 = model.Add(NewBooleanVariable());
  const BooleanVariable alt2 = model.Add(NewBooleanVariable());
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(Literal(presence, true),
                                                presence_view, IntegerValue(1));

  const IntegerVariable start2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(10, 13));
  const IntegerVariable size2 = model.Add(NewIntegerVariable(5, 7));
  const IntervalVariable i2 = model.Add(
      NewOptionalInterval(start2, end2, size2, Literal(presence, true)));

  const IntegerVariable demand1 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable demand2 = model.Add(NewIntegerVariable(3, 10));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(10, 10));

  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, {i1, i2});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand1, demand2}, helper, &model);
  model.TakeOwnership(demands_helper);
  demands_helper->OverrideDecomposedEnergies(
      {{},
       {{Literal(alt1, true), IntegerValue(5), IntegerValue(10)},
        {Literal(alt2, true), IntegerValue(7), IntegerValue(3)}}});

  CutGenerator cumulative = CreateCumulativeTimeTableCutGenerator(
      helper, demands_helper, capacity, &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[presence_view] = 1.0;
  lp_values[demand1] = 8.0;
  lp_values[demand2] = 7.0;
  lp_values[capacity] = 10.0;

  EXPECT_TRUE(cumulative.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  // Cuts off the violated LP point (presence_view = 1, demand1 = 8, demand2 =
  // 7).
  EXPECT_GT(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
  // Keeps feasible points where task 2 is absent or demands fit in capacity.
  lp_values[presence_view] = 0.0;
  EXPECT_LE(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
  lp_values[presence_view] = 1.0;
  lp_values[demand1] = 5.0;
  lp_values[demand2] = 5.0;
  EXPECT_LE(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
}

TEST(NoOverlapPrecedenceCutGeneratorTest,
     InfeasiblePairEmitsDetectedPrecedenceNotBalas) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerValue one(1);
  // Task 1: start in [0, 3], size = 5 -> end in [5, 8].
  // Task 2: start in [1, 4], size = 5 -> end in [6, 9].
  // Neither task can precede the other (end_min_1 = 5 > start_max_2 = 4 and
  // end_min_2 = 6 > start_max_1 = 3).
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerValue size1(5);
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, AffineExpression(start1, one, size1), AffineExpression(size1),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  const IntegerVariable start2 = model.Add(NewIntegerVariable(1, 4));
  const IntegerValue size2(5);
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, AffineExpression(start2, one, size2), AffineExpression(size2),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  CutGenerator disjunctive = CreateNoOverlapPrecedenceCutGenerator(
      intervals_repository->GetOrCreateHelper(/*enforcement_literals=*/{},
                                              {i1, i2}),
      &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[start1] = 0.0;
  lp_values[NegationOf(start1)] = 0.0;
  lp_values[start2] = 1.0;
  lp_values[NegationOf(start2)] = -1.0;

  EXPECT_TRUE(disjunctive.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  // Separates the violated LP point (start1 = 0, start2 = 1) where i1 and i2
  // overlap.
  EXPECT_GT(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
  // Preserves feasible non-overlapping schedules (i1 before i2: start1 + 5 <=
  // start2).
  lp_values[start1] = 0.0;
  lp_values[NegationOf(start1)] = 0.0;
  lp_values[start2] = 5.0;
  lp_values[NegationOf(start2)] = -5.0;
  EXPECT_LE(ComputeActivity(cut, lp_values), ToDouble(cut.ub));
}

TEST(ComputeMinSumOfEndMinsTest, CompletionTimeEventUsesDecomposedEnergyMin) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerVariable start = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable size = model.Add(NewIntegerVariable(2, 4));
  const IntegerVariable end = model.Add(NewIntegerVariable(2, 14));
  const IntervalVariable interval = model.Add(NewInterval(start, end, size));
  const IntegerVariable demand = model.Add(NewIntegerVariable(3, 6));

  const BooleanVariable b1 = model.Add(NewBooleanVariable());
  const BooleanVariable b2 = model.Add(NewBooleanVariable());

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {interval});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand}, helper, &model);
  model.TakeOwnership(demands_helper);
  // Base demand_min * size_min = 3 * 2 = 6, while decomposed energy is 12 on
  // every alternative (2 * 6 = 12 and 4 * 3 = 12).
  demands_helper->OverrideDecomposedEnergies(
      {{{Literal(b1, true), IntegerValue(2), IntegerValue(6)},
        {Literal(b2, true), IntegerValue(4), IntegerValue(3)}}});
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  ASSERT_TRUE(demands_helper->CacheAllEnergyValues());

  const CompletionTimeEvent event(0, helper, demands_helper);
  EXPECT_EQ(event.energy_min, IntegerValue(12));
  EXPECT_TRUE(event.use_decomposed_energy_min);
}

TEST(ComputeMinSumOfEndMinsTest, CutUsePrecedencesResetsBetweenCalls) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  for (int i = 0; i < 3; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 20));
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(3)), IntegerValue(3),
        kNoLiteralIndex, /*add_linear_relation=*/false));
  }
  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));

  std::vector<std::unique_ptr<CompletionTimeEvent>> events;
  for (int i = 0; i < 3; ++i) {
    events.push_back(std::make_unique<CompletionTimeEvent>(i, helper, nullptr));
  }
  CtExhaustiveHelper ct_helper;
  ct_helper.Init(absl::MakeSpan(events), &model);

  IntegerValue min_sum_of_end_mins(0);
  IntegerValue min_sum_of_weighted_end_mins(0);
  bool cut_use_precedences = true;
  int exploration_credit = 100;
  std::vector<CompletionTimeEvent*> events_ptr = {
      events[0].get(), events[1].get(), events[2].get()};

  ASSERT_EQ(ComputeMinSumOfWeightedEndMins(
                absl::MakeSpan(events_ptr), IntegerValue(1), 0.01, 0.01,
                ct_helper, min_sum_of_end_mins, min_sum_of_weighted_end_mins,
                cut_use_precedences, exploration_credit),
            CompletionTimeExplorationStatus::FINISHED);
  EXPECT_FALSE(cut_use_precedences);
}

TEST(CumulativeCompletionTimeCutGeneratorTest,
     ExhaustiveWeightedCutTagsEnergy) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  const IntegerVariable start0 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable size0 = model.Add(NewIntegerVariable(2, 4));
  const IntegerVariable end0 = model.Add(NewIntegerVariable(2, 14));
  const IntervalVariable i0 = model.Add(NewInterval(start0, end0, size0));
  const IntegerVariable demand0 = model.Add(NewIntegerVariable(3, 6));
  const BooleanVariable b1 = model.Add(NewBooleanVariable());
  const BooleanVariable b2 = model.Add(NewBooleanVariable());

  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 10));
  const AffineExpression end1(start1, one, IntegerValue(3));
  const IntervalVariable i1 = intervals_repository->CreateInterval(
      start1, end1, IntegerValue(3), kNoLiteralIndex,
      /*add_linear_relation=*/false);
  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 10));
  const AffineExpression end2(start2, one, IntegerValue(3));
  const IntervalVariable i2 = intervals_repository->CreateInterval(
      start2, end2, IntegerValue(3), kNoLiteralIndex,
      /*add_linear_relation=*/false);

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {i0, i1, i2});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand0, AffineExpression(IntegerValue(4)),
                                  AffineExpression(IntegerValue(4))},
                                 helper, &model);
  model.TakeOwnership(demands_helper);
  demands_helper->OverrideDecomposedEnergies(
      {{{Literal(b1, true), IntegerValue(2), IntegerValue(6)},
        {Literal(b2, true), IntegerValue(4), IntegerValue(3)}},
       {},
       {}});

  CutGenerator ct_cuts = CreateCumulativeCompletionTimeCutGenerator(
      helper, demands_helper, AffineExpression(IntegerValue(6)), &model);
  LinearConstraintManager* const manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[end0] = 2.0;
  lp_values[start1] = 0.0;
  lp_values[start2] = 0.0;

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  // Separates the violated LP point (end0 = 2, start1 = 0, start2 = 0).
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  // Preserves a feasible schedule (i0 in [0, 4], i1 in [4, 7], i2 in [7, 10]).
  lp_values[end0] = 4.0;
  lp_values[start1] = 4.0;
  lp_values[start2] = 7.0;
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

TEST(CumulativeCompletionTimeCutGeneratorTest,
     TrimmedDecomposedEnergySkipsFalseLiterals) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();

  const IntegerVariable s0 = model.Add(NewIntegerVariable(0, 50));
  const IntegerVariable sz0 = model.Add(NewIntegerVariable(8, 10));
  const IntegerVariable e0 = model.Add(NewIntegerVariable(8, 60));
  const IntegerVariable d0 = model.Add(NewIntegerVariable(2, 4));
  const IntervalVariable i0 = model.Add(NewInterval(s0, e0, sz0));

  const BooleanVariable false_var = model.Add(NewBooleanVariable());
  const BooleanVariable alt1 = model.Add(NewBooleanVariable());
  const BooleanVariable alt2 = model.Add(NewBooleanVariable());
  ASSERT_TRUE(sat_solver->AddUnitClause(Literal(false_var, false)));

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {i0});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({d0}, helper, &model);
  model.TakeOwnership(demands_helper);
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));

  CompletionTimeEvent event(0, helper, demands_helper);
  event.decomposed_energy = {
      {Literal(false_var, true), IntegerValue(2), IntegerValue(10)},
      {Literal(alt1, true), IntegerValue(8), IntegerValue(4)},
      {Literal(alt2, true), IntegerValue(10), IntegerValue(2)},
  };

  // Trimming past time = 5 (shift = 5 > false_var's fixed_size = 2) must skip
  // false_var and keep the two live branches with trimmed sizes 3 and 5.
  std::vector<CompletionTimeEvent> trimmed;
  CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
      &event, IntegerValue(5), sat_solver->Assignment(), trimmed);
  ASSERT_EQ(trimmed.size(), 1);
  EXPECT_TRUE(trimmed[0].lifted);
  EXPECT_EQ(trimmed[0].start_min, IntegerValue(5));
  EXPECT_EQ(trimmed[0].size_min, IntegerValue(3));
  // Remaining branches: (3, 4) -> 12 and (5, 2) -> 10 > size_min*demand_min=6.
  EXPECT_EQ(trimmed[0].energy_min, IntegerValue(10));
  EXPECT_TRUE(trimmed[0].use_decomposed_energy_min);
  EXPECT_EQ(trimmed[0].decomposed_energy.size(), 2);

  // With _lifted_plus, end_min = 8 > time = 5 keeps fixed_size = 5
  // (trimmed to min(max(8, 0 + 5) - 5, 5) = 3). A non-false branch with
  // fixed_size = 0 still has zero residual duration after time = 5.
  event.decomposed_energy.push_back(
      {Literal(alt1, false), IntegerValue(5), IntegerValue(4)});
  std::vector<CompletionTimeEvent> lifted_plus_branches;
  CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
      &event, IntegerValue(5), sat_solver->Assignment(), lifted_plus_branches);
  ASSERT_EQ(lifted_plus_branches.size(), 1);
  EXPECT_TRUE(lifted_plus_branches[0].lifted_plus);

  event.decomposed_energy.push_back(
      {Literal(alt2, false), IntegerValue(0), IntegerValue(4)});
  std::vector<CompletionTimeEvent> dropped;
  CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
      &event, IntegerValue(5), sat_solver->Assignment(), dropped);
  EXPECT_TRUE(dropped.empty());
}

TEST(NoOverlapCompletionTimeCutGeneratorTest,
     LastStartMinBucketWithLiftedTasks) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  // Tasks 0..5 have start_min = 0, size = 10; task 6 is the sole task in the
  // last start_min bucket (start_min = 5, size = 10).
  for (int i = 0; i < 6; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 100));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
  }
  const IntegerVariable s6 = model.Add(NewIntegerVariable(5, 100));
  starts.push_back(s6);
  intervals.push_back(intervals_repository->CreateInterval(
      s6, AffineExpression(s6, one, IntegerValue(10)), IntegerValue(10),
      kNoLiteralIndex, /*add_linear_relation=*/false));

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  for (int i = 0; i < 6; ++i) {
    lp_values[starts[i]] = 0.0;
  }
  lp_values[s6] = 5.0;

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  // Separates the violated LP point (starts = 0, s6 = 5).
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  // Preserves a feasible sequential schedule (0, 10, ..., 60).
  for (int i = 0; i < 6; ++i) {
    lp_values[starts[i]] = 10.0 * i;
  }
  lp_values[s6] = 60.0;
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

TEST(CompletionTimeCutGeneratorTest, IncludesStartVarsInCutGeneratorVars) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();

  const IntegerVariable start = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable size = model.Add(NewIntegerVariable(2, 5));
  const IntegerVariable end = model.Add(NewIntegerVariable(2, 15));
  const IntervalVariable interval = model.Add(NewInterval(start, end, size));
  const IntegerVariable demand = model.Add(NewIntegerVariable(1, 2));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(4, 4));

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, {interval});
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper({demand}, helper, &model);
  model.TakeOwnership(demands_helper);

  const CutGenerator no_overlap_gen =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  EXPECT_NE(
      std::find(no_overlap_gen.vars.begin(), no_overlap_gen.vars.end(), start),
      no_overlap_gen.vars.end());
  EXPECT_NE(
      std::find(no_overlap_gen.vars.begin(), no_overlap_gen.vars.end(), end),
      no_overlap_gen.vars.end());

  const CutGenerator cumul_gen = CreateCumulativeCompletionTimeCutGenerator(
      helper, demands_helper, AffineExpression(capacity), &model);
  EXPECT_NE(std::find(cumul_gen.vars.begin(), cumul_gen.vars.end(), start),
            cumul_gen.vars.end());
  EXPECT_NE(std::find(cumul_gen.vars.begin(), cumul_gen.vars.end(), end),
            cumul_gen.vars.end());
}

TEST(CumulativeCompletionTimeCutGeneratorTest,
     SkipsWindowWithZeroReachableCapacity) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<AffineExpression> demands;
  std::vector<IntegerVariable> starts;
  // 7 mandatory tasks with fixed demand = 6 (> capacity = 5) trigger the
  // Queyranne branch with reachable_capacity == 0.
  for (int i = 0; i < 7; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 50));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
    demands.push_back(AffineExpression(IntegerValue(6)));
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper(demands, helper, &model);
  model.TakeOwnership(demands_helper);

  CutGenerator ct_cuts = CreateCumulativeCompletionTimeCutGenerator(
      helper, demands_helper, AffineExpression(IntegerValue(5)), &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  EXPECT_EQ(manager->num_cuts(), 0);
}

TEST(NoOverlapCompletionTimeCutGeneratorTest,
     DetectsPrecedencesPerClusterWhenOver100Tasks) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  // Cluster 0: 3 tasks with sizes 10, 2, 2 and root-level precedences
  // end_0 <= start_1 and end_0 <= start_2. Without precedence detection,
  // min_sum_of_ends = 20 and min_sum_of_weighted = 152. With precedences,
  // min_sum_of_ends = 36 > LP sum (15 + 10 + 10 = 35).
  const std::vector<IntegerValue> c0_sizes = {IntegerValue(10), IntegerValue(2),
                                              IntegerValue(2)};
  for (const IntegerValue sz : c0_sizes) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 100));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, sz), sz, kNoLiteralIndex,
        /*add_linear_relation=*/false));
  }
  // 33 disjoint clusters of 3 tasks each -> 102 tasks total (> 100), so
  // initializing CtExhaustiveHelper on the full task list skips precedences.
  for (int c = 1; c < 34; ++c) {
    const int64_t base = 1000LL * c;
    for (int k = 0; k < 3; ++k) {
      const IntegerVariable s = model.Add(NewIntegerVariable(base, base + 20));
      starts.push_back(s);
      intervals.push_back(intervals_repository->CreateInterval(
          s, AffineExpression(s, one, IntegerValue(2)), IntegerValue(2),
          kNoLiteralIndex, /*add_linear_relation=*/false));
    }
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  ASSERT_TRUE(helper->NotifyLevelZeroPrecedence(0, 1));
  ASSERT_TRUE(helper->NotifyLevelZeroPrecedence(0, 2));

  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // Cluster 0 LP values: end_0 = 15, end_1 = 10, end_2 = 10 -> sum = 35 < 36,
  // weighted = 10*15 + 2*10 + 2*10 = 190 > 152.
  lp_values[starts[0]] = 5.0;
  lp_values[starts[1]] = 8.0;
  lp_values[starts[2]] = 8.0;
  // Disjoint clusters placed sequentially so they generate no cuts.
  for (int c = 1; c < 34; ++c) {
    const double base = 1000.0 * c;
    for (int k = 0; k < 3; ++k) {
      lp_values[starts[3 * c + k]] = base + 2.0 * k;
    }
  }

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  // Feasible sequential schedule respecting end_0 <= start_1, end_0 <= start_2:
  // s0 = 0, s1 = 10, s2 = 12.
  lp_values[starts[0]] = 0.0;
  lp_values[starts[1]] = 10.0;
  lp_values[starts[2]] = 12.0;
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

// Helper: checks whether a concrete assignment (times, deltas, presences)
// satisfies the reservoir constraint [min_level, max_level] at every timestamp.
bool IsReservoirAssignmentFeasible(absl::Span<const int64_t> t_vals,
                                   absl::Span<const int64_t> d_vals,
                                   absl::Span<const int> z_vals,
                                   int64_t min_level, int64_t max_level) {
  std::vector<std::pair<int64_t, int64_t>> events;
  events.reserve(t_vals.size());
  for (int i = 0; i < t_vals.size(); ++i) {
    if (z_vals[i] != 0 && d_vals[i] != 0) {
      events.push_back({t_vals[i], d_vals[i]});
    }
  }
  std::sort(events.begin(), events.end());
  int64_t level = 0;
  for (int i = 0; i < events.size();) {
    const int64_t t = events[i].first;
    while (i < events.size() && events[i].first == t) {
      level += events[i].second;
      ++i;
    }
    if (level < min_level || level > max_level) return false;
  }
  return true;
}

TEST(ReservoirCutGeneratorsTest, TimeTableSeparatesVariableAndOptional) {
  Model model;
  auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();

  // Event 0: mandatory, t0 in [0, 2], d0 in [3, 8] (guaranteed by t = 2).
  // Event 1: optional (b1), t1 in [0, 2], d1 in [4, 7] (guaranteed by t = 2).
  // Event 2: mandatory pure consumer, t2 in [1, 5], d2 in [-4, -1] (uncertain
  //          at t = 2, still contributes d2 cleanly!).
  // Capacity max_level = 6, min_level = 0.
  // At t = 2: d0 + 4*b1 + d2 <= 6 (or d0 + d1 + 7*(b1-1) + d2 <= 6).
  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable t2 = model.Add(NewIntegerVariable(1, 5));
  const IntegerVariable d0 = model.Add(NewIntegerVariable(3, 8));
  const IntegerVariable d1 = model.Add(NewIntegerVariable(4, 7));
  const IntegerVariable d2 = model.Add(NewIntegerVariable(-4, -1));
  const BooleanVariable b1 = model.Add(NewBooleanVariable());
  const IntegerVariable b1_view = model.Add(NewIntegerVariable(0, 1));
  encoder->AssociateToIntegerEqualValue(Literal(b1, true), b1_view,
                                        IntegerValue(1));

  const std::vector<AffineExpression> times = {t0, t1, t2};
  const std::vector<AffineExpression> deltas = {d0, d1, d2};
  const std::vector<Literal> presences = {trivial_literals->TrueLiteral(),
                                          Literal(b1, true),
                                          trivial_literals->TrueLiteral()};

  CutGenerator gen = CreateReservoirTimeTableCutGenerator(
      times, deltas, presences, /*min_level=*/0, /*max_level=*/6, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[t0] = 0.0;
  lp_values[t1] = 1.0;
  lp_values[t2] = 3.0;
  lp_values[d0] = 6.0;
  lp_values[d1] = 6.0;
  lp_values[d2] = -1.0;
  lp_values[b1_view] = 1.0;

  EXPECT_TRUE(gen.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);

  // Verify the cut separates the LP point and holds for all feasible integer
  // assignments.
  const auto orig_lp_values = lp_values;
  bool separated = false;
  for (const auto& ct_info : manager->AllConstraints()) {
    const LinearConstraint& cut = ct_info.constraint;
    const double lp_act = ComputeActivity(cut, orig_lp_values);
    if (lp_act > ToDouble(cut.ub) + 1e-4 || lp_act < ToDouble(cut.lb) - 1e-4) {
      separated = true;
    }
    for (int64_t vt0 = 0; vt0 <= 2; ++vt0) {
      for (int64_t vt1 = 0; vt1 <= 2; ++vt1) {
        for (int64_t vt2 = 1; vt2 <= 5; ++vt2) {
          for (int64_t vd0 = 3; vd0 <= 8; ++vd0) {
            for (int64_t vd1 = 4; vd1 <= 7; ++vd1) {
              for (int64_t vd2 = -4; vd2 <= -1; ++vd2) {
                for (int vz1 = 0; vz1 <= 1; ++vz1) {
                  if (!IsReservoirAssignmentFeasible({vt0, vt1, vt2},
                                                     {vd0, vd1, vd2},
                                                     {1, vz1, 1}, 0, 6)) {
                    continue;
                  }
                  lp_values[t0] = vt0;
                  lp_values[t1] = vt1;
                  lp_values[t2] = vt2;
                  lp_values[d0] = vd0;
                  lp_values[d1] = vd1;
                  lp_values[d2] = vd2;
                  lp_values[b1_view] = vz1;
                  const double act = ComputeActivity(cut, lp_values);
                  EXPECT_GE(act, ToDouble(cut.lb) - 1e-6);
                  EXPECT_LE(act, ToDouble(cut.ub) + 1e-6);
                }
              }
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(separated);
}

TEST(ReservoirCutGeneratorsTest, IntegralSeparatesSubWindowPeak) {
  Model model;
  auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();

  // 2 producers (+5 each) in [0, 3] and 2 consumers (-5 each) in [3, 6],
  // capacity [0, 5].
  // LP places producers at t = 1 and consumers at t = 4 -> level is 10 on
  // [1, 3], violating max_level = 5 on sub-window [1, 3] even though the global
  // integral over [0, 6] is 10*(6-3) = 30 <= 5*7 = 35!
  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable t2 = model.Add(NewIntegerVariable(3, 6));
  const IntegerVariable t3 = model.Add(NewIntegerVariable(3, 6));
  const std::vector<AffineExpression> times = {t0, t1, t2, t3};
  const std::vector<AffineExpression> deltas = {
      IntegerValue(5), IntegerValue(5), IntegerValue(-5), IntegerValue(-5)};
  const std::vector<Literal> presences(4, trivial_literals->TrueLiteral());

  CutGenerator gen = CreateReservoirIntegralCutGenerator(
      times, deltas, presences, /*min_level=*/0, /*max_level=*/5, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  lp_values[t0] = 1.0;
  lp_values[t1] = 1.0;
  lp_values[t2] = 4.0;
  lp_values[t3] = 4.0;

  EXPECT_TRUE(gen.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);

  const auto orig_lp_values = lp_values;
  bool separated = false;
  for (const auto& ct_info : manager->AllConstraints()) {
    const LinearConstraint& cut = ct_info.constraint;
    const double lp_act = ComputeActivity(cut, orig_lp_values);
    if (lp_act > ToDouble(cut.ub) + 1e-4 || lp_act < ToDouble(cut.lb) - 1e-4) {
      separated = true;
    }
    for (int64_t vt0 = 0; vt0 <= 3; ++vt0) {
      for (int64_t vt1 = 0; vt1 <= 3; ++vt1) {
        for (int64_t vt2 = 3; vt2 <= 6; ++vt2) {
          for (int64_t vt3 = 3; vt3 <= 6; ++vt3) {
            if (!IsReservoirAssignmentFeasible(
                    {vt0, vt1, vt2, vt3}, {5, 5, -5, -5}, {1, 1, 1, 1}, 0, 5)) {
              continue;
            }
            lp_values[t0] = vt0;
            lp_values[t1] = vt1;
            lp_values[t2] = vt2;
            lp_values[t3] = vt3;
            const double act = ComputeActivity(cut, lp_values);
            EXPECT_GE(act, ToDouble(cut.lb) - 1e-6);
            EXPECT_LE(act, ToDouble(cut.ub) + 1e-6);
          }
        }
      }
    }
  }
  EXPECT_TRUE(separated);
}

TEST(ReservoirCutGeneratorsTest, ExhaustiveRandomizedSoundness) {
  absl::BitGen random;
  for (int trial = 0; trial < 40; ++trial) {
    Model model;
    auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();
    auto* encoder = model.GetOrCreate<IntegerEncoder>();

    const int n = 3;
    std::vector<IntegerVariable> t_vars;
    std::vector<IntegerVariable> d_vars;
    std::vector<IntegerVariable> z_views;
    std::vector<bool> z_negated;
    std::vector<int64_t> t_mins, t_maxs, d_mins, d_maxs;
    std::vector<bool> is_optional;
    std::vector<AffineExpression> times;
    std::vector<AffineExpression> deltas;
    std::vector<Literal> presences;

    for (int i = 0; i < n; ++i) {
      const int64_t t_min = absl::Uniform<int64_t>(random, -2, 3);
      const int64_t t_max = t_min + absl::Uniform<int64_t>(random, 0, 4);
      const int64_t d_min = absl::Uniform<int64_t>(random, -3, 3);
      const int64_t d_max = d_min + absl::Uniform<int64_t>(random, 0, 3);
      t_mins.push_back(t_min);
      t_maxs.push_back(t_max);
      d_mins.push_back(d_min);
      d_maxs.push_back(d_max);

      const IntegerVariable tv = model.Add(NewIntegerVariable(t_min, t_max));
      t_vars.push_back(tv);
      times.push_back(AffineExpression(tv));

      const IntegerVariable dv = model.Add(NewIntegerVariable(d_min, d_max));
      d_vars.push_back(dv);
      deltas.push_back(AffineExpression(dv));

      const int opt_mode = absl::Uniform<int>(random, 0, 4);
      if (opt_mode == 0) {
        is_optional.push_back(false);
        presences.push_back(trivial_literals->TrueLiteral());
        z_views.push_back(kNoIntegerVariable);
        z_negated.push_back(false);
      } else {
        is_optional.push_back(true);
        const BooleanVariable bv = model.Add(NewBooleanVariable());
        const Literal lit(bv, true);
        presences.push_back(lit);
        if (opt_mode == 1) {
          // Direct view.
          const IntegerVariable zv = model.Add(NewIntegerVariable(0, 1));
          encoder->AssociateToIntegerEqualValue(lit, zv, IntegerValue(1));
          z_views.push_back(zv);
          z_negated.push_back(false);
        } else if (opt_mode == 2) {
          // Negated view.
          const IntegerVariable zv = model.Add(NewIntegerVariable(0, 1));
          encoder->AssociateToIntegerEqualValue(lit.Negated(), zv,
                                                IntegerValue(1));
          z_views.push_back(zv);
          z_negated.push_back(true);
        } else {
          // No LP view.
          z_views.push_back(kNoIntegerVariable);
          z_negated.push_back(false);
        }
      }
    }

    const int64_t min_level = absl::Uniform<int64_t>(random, -3, 1);
    const int64_t max_level = absl::Uniform<int64_t>(random, 0, 4);

    CutGenerator tt_gen = CreateReservoirTimeTableCutGenerator(
        times, deltas, presences, min_level, max_level, &model);
    CutGenerator int_gen = CreateReservoirIntegralCutGenerator(
        times, deltas, presences, min_level, max_level, &model);

    LinearConstraintManager* manager =
        model.GetOrCreate<LinearConstraintManager>();
    const IntegerVariable num_vars =
        model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
    auto& lp_values = *model.GetOrCreate<ModelLpValues>();
    lp_values.resize(num_vars.value() * 2, 0.0);

    // Sample 3 random fractional LP points and collect cuts.
    for (int sample = 0; sample < 3; ++sample) {
      for (int i = 0; i < n; ++i) {
        lp_values[t_vars[i]] =
            absl::Uniform<double>(random, static_cast<double>(t_mins[i]),
                                  static_cast<double>(t_maxs[i]) + 1e-9);
        lp_values[d_vars[i]] =
            absl::Uniform<double>(random, static_cast<double>(d_mins[i]),
                                  static_cast<double>(d_maxs[i]) + 1e-9);
        if (z_views[i] != kNoIntegerVariable) {
          lp_values[z_views[i]] = absl::Uniform<double>(random, 0.0, 1.0);
        }
      }
      EXPECT_TRUE(tt_gen.generate_cuts(manager));
      EXPECT_TRUE(int_gen.generate_cuts(manager));
    }

    if (manager->num_cuts() == 0) continue;

    // Brute-force check every generated cut against EVERY feasible integer
    // assignment.
    std::vector<int64_t> tv(n), dv(n);
    std::vector<int> zv(n);
    auto check_all = [&](auto&& self, int idx) -> void {
      if (idx == n) {
        if (!IsReservoirAssignmentFeasible(tv, dv, zv, min_level, max_level)) {
          return;
        }
        for (int i = 0; i < n; ++i) {
          lp_values[t_vars[i]] = static_cast<double>(tv[i]);
          lp_values[d_vars[i]] = static_cast<double>(dv[i]);
          if (z_views[i] != kNoIntegerVariable) {
            lp_values[z_views[i]] =
                static_cast<double>(z_negated[i] ? (1 - zv[i]) : zv[i]);
          }
        }
        for (const auto& ct_info : manager->AllConstraints()) {
          const LinearConstraint& cut = ct_info.constraint;
          const double act = ComputeActivity(cut, lp_values);
          ASSERT_GE(act, ToDouble(cut.lb) - 1e-6)
              << "Cut violated LB: " << cut.DebugString();
          ASSERT_LE(act, ToDouble(cut.ub) + 1e-6)
              << "Cut violated UB: " << cut.DebugString();
        }
        return;
      }
      const int z_lo = is_optional[idx] ? 0 : 1;
      for (int z = z_lo; z <= 1; ++z) {
        zv[idx] = z;
        for (int64_t t = t_mins[idx]; t <= t_maxs[idx]; ++t) {
          tv[idx] = t;
          for (int64_t d = d_mins[idx]; d <= d_maxs[idx]; ++d) {
            dv[idx] = d;
            self(self, idx + 1);
          }
        }
      }
    };
    check_all(check_all, 0);
  }
}

TEST(ReservoirCutsTest, FreezePresenceViewsAndOnlyReferenceRegisteredVars) {
  Model model;
  auto* encoder = model.GetOrCreate<IntegerEncoder>();
  auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();

  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 5));
  const BooleanVariable b_both = model.Add(NewBooleanVariable());
  const Literal lit_both(b_both, true);
  // Create negated view BEFORE direct view so opposite_var < direct_var.
  const IntegerVariable v_neg = model.Add(NewIntegerVariable(0, 1));
  encoder->AssociateToIntegerEqualValue(lit_both.Negated(), v_neg,
                                        IntegerValue(1));
  const IntegerVariable v_dir = model.Add(NewIntegerVariable(0, 1));
  encoder->AssociateToIntegerEqualValue(lit_both, v_dir, IntegerValue(1));
  ASSERT_LT(v_neg, v_dir);

  // Create a second optional literal with NO view at construction time.
  const BooleanVariable b_late = model.Add(NewBooleanVariable());
  const Literal lit_late(b_late, true);

  const std::vector<AffineExpression> times = {
      AffineExpression(t0), AffineExpression(t1),
      AffineExpression(IntegerValue(0))};
  const std::vector<AffineExpression> deltas = {
      AffineExpression(IntegerValue(6)), AffineExpression(IntegerValue(6)),
      AffineExpression(IntegerValue(6))};
  const std::vector<Literal> presences = {lit_both, lit_late,
                                          trivial_literals->TrueLiteral()};

  CutGenerator tt_gen = CreateReservoirTimeTableCutGenerator(
      times, deltas, presences, /*min_level=*/0, /*max_level=*/10, &model);
  CutGenerator int_gen = CreateReservoirIntegralCutGenerator(
      times, deltas, presences, /*min_level=*/0, /*max_level=*/10, &model);

  // Associate a view for `lit_late` AFTER cut generator construction (TOCTOU).
  const IntegerVariable v_late = model.Add(NewIntegerVariable(0, 1));
  encoder->AssociateToIntegerEqualValue(lit_late, v_late, IntegerValue(1));

  EXPECT_TRUE(std::binary_search(tt_gen.vars.begin(), tt_gen.vars.end(),
                                 PositiveVariable(v_neg)));
  EXPECT_FALSE(std::binary_search(tt_gen.vars.begin(), tt_gen.vars.end(),
                                  PositiveVariable(v_dir)));
  EXPECT_FALSE(std::binary_search(tt_gen.vars.begin(), tt_gen.vars.end(),
                                  PositiveVariable(v_late)));
  EXPECT_EQ(tt_gen.vars, int_gen.vars);

  // Size lp_values ONLY up to the pre-TOCTOU variables so any dynamic access to
  // `v_late` would be caught immediately.
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.assign(v_dir.value() + 2, 0.0);
  lp_values[t0] = 0.0;
  lp_values[t1] = 0.0;
  lp_values[v_neg] = 0.0;  // lit_both LP value = 1.0 -> level = 12 > 10.
  lp_values[v_dir] = 1.0;

  EXPECT_TRUE(tt_gen.generate_cuts(manager));
  EXPECT_TRUE(int_gen.generate_cuts(manager));
  EXPECT_GT(manager->num_cuts(), 0);
  for (const auto& ct_info : manager->AllConstraints()) {
    for (int k = 0; k < ct_info.constraint.num_terms; ++k) {
      const IntegerVariable var = ct_info.constraint.vars[k];
      EXPECT_TRUE(std::binary_search(tt_gen.vars.begin(), tt_gen.vars.end(),
                                     PositiveVariable(var)))
          << "Cut referenced unregistered variable " << var << ": "
          << ct_info.constraint.DebugString();
    }
  }
}

TEST(ReservoirCutsTest, ExtremeTimeRangesAndSentinelCollisionRejection) {
  // 1. Extreme time span where `t_max - t_min` exceeds INT64_MAX and
  // global_t_max == kMaxIntegerValue (2^63 - 2 rounds to 2^63 in double).
  {
    Model model;
    auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();
    const int64_t half_huge = 5000000000000000000LL;
    const IntegerVariable t0 = model.Add(NewIntegerVariable(-half_huge, 0));
    const IntegerVariable t1 =
        model.Add(NewIntegerVariable(half_huge, kMaxIntegerValue.value()));
    const std::vector<AffineExpression> times = {AffineExpression(t0),
                                                 AffineExpression(t1)};
    const std::vector<AffineExpression> deltas = {
        AffineExpression(IntegerValue(5)), AffineExpression(IntegerValue(5))};
    const std::vector<Literal> presences = {trivial_literals->TrueLiteral(),
                                            trivial_literals->TrueLiteral()};
    CutGenerator int_gen = CreateReservoirIntegralCutGenerator(
        times, deltas, presences, /*min_level=*/0, /*max_level=*/4, &model);
    LinearConstraintManager* manager =
        model.GetOrCreate<LinearConstraintManager>();
    auto& lp_values = *model.GetOrCreate<ModelLpValues>();
    lp_values.assign(
        model.GetOrCreate<IntegerTrail>()->NumIntegerVariables().value() * 2,
        0.0);
    lp_values[t0] = -100.0;
    lp_values[t1] = static_cast<double>(kMaxIntegerValue.value());
    EXPECT_TRUE(int_gen.generate_cuts(manager));
    for (const auto& ct_info : manager->AllConstraints()) {
      EXPECT_GT(ct_info.constraint.ub, kMinIntegerValue);
      EXPECT_LT(ct_info.constraint.ub, kMaxIntegerValue);
    }
  }

  // 2. Witness where offset_ == kMaxIntegerValue shifts finite ub = 0 onto
  // kMinIntegerValue (`-infinity` sentinel).
  {
    Model model;
    auto* encoder = model.GetOrCreate<IntegerEncoder>();
    auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();
    const int64_t b = 1844674407370955159LL;
    const IntegerVariable t0 = model.Add(NewIntegerVariable(b - 6, b - 5));
    const BooleanVariable bz2 = model.Add(NewBooleanVariable());
    const Literal lit_z2(bz2, true);
    const IntegerVariable z2 = model.Add(NewIntegerVariable(0, 1));
    encoder->AssociateToIntegerEqualValue(lit_z2, z2, IntegerValue(1));

    const std::vector<AffineExpression> times = {
        AffineExpression(t0), AffineExpression(IntegerValue(b - 5)),
        AffineExpression(IntegerValue(b - 5))};
    const std::vector<AffineExpression> deltas = {
        AffineExpression(IntegerValue(5)), AffineExpression(IntegerValue(1)),
        AffineExpression(IntegerValue(-6))};
    const std::vector<Literal> presences = {trivial_literals->TrueLiteral(),
                                            trivial_literals->TrueLiteral(),
                                            lit_z2};

    CutGenerator int_gen = CreateReservoirIntegralCutGenerator(
        times, deltas, presences, /*min_level=*/-6, /*max_level=*/0, &model);
    LinearConstraintManager* manager =
        model.GetOrCreate<LinearConstraintManager>();
    auto& lp_values = *model.GetOrCreate<ModelLpValues>();
    lp_values.assign(
        model.GetOrCreate<IntegerTrail>()->NumIntegerVariables().value() * 2,
        0.0);
    lp_values[t0] = static_cast<double>(b - 6);
    lp_values[z2] = 0.0;
    EXPECT_TRUE(int_gen.generate_cuts(manager));
    for (const auto& ct_info : manager->AllConstraints()) {
      EXPECT_GT(ct_info.constraint.ub, kMinIntegerValue);
      EXPECT_LT(ct_info.constraint.ub, kMaxIntegerValue);
    }
  }
}

TEST(NoOverlapCompletionTimeCutGeneratorTest, LiftedPlusUsesEndMin) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  // Task 0: start_min = 0, size_min = 5, but end_min = 10 > 0 + 5 = 5.
  // At window time = 7, old lifting skips task 0 (0 + 5 <= 7), while
  // _lifted_plus recovers trimmed size = min(10 - 7, 5) = 3.
  const IntegerVariable s0 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable sz0 = model.Add(NewIntegerVariable(5, 10));
  const IntegerVariable e0 = model.Add(NewIntegerVariable(10, 20));
  starts.push_back(s0);
  intervals.push_back(model.Add(NewInterval(s0, e0, sz0)));

  for (int i = 0; i < 7; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(7, 100));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // Only the start_min = 7 bucket with lifted task 0 (LP LHS = 3*10 + 70*47 =
  // 3320 < RHS = 3530) is violated; without lifted task 0, 70*47 >= 3290.
  lp_values[s0] = 0.0;
  lp_values[sz0] = 5.0;
  lp_values[e0] = 10.0;
  for (int i = 1; i <= 7; ++i) {
    lp_values[starts[i]] = 37.0;
  }

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  // Feasible schedule: task 0 in [0, 10], tasks 1..7 at 10, 20, ..., 70.
  lp_values[s0] = 0.0;
  lp_values[sz0] = 10.0;
  lp_values[e0] = 10.0;
  for (int i = 1; i <= 7; ++i) {
    lp_values[starts[i]] = 10.0 * i;
  }
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

TEST(NoOverlapCompletionTimeCutGeneratorTest,
     JacksonFluidBoundStrengthensStaggeredReleaseDates) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  // 4 tasks starting at >= 0 and 4 starting at >= 100, all size 10 and
  // spanning [0, 200] so they stay in one connected component.
  for (int i = 0; i < 4; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 190));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
  }
  for (int i = 0; i < 4; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(100, 190));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // LP weighted sum = 4*10*20 + 4*10*125 = 5800 < Jackson bound 6000.
  // Without Jackson, single-start_min bound on start_min=0 is 3600 <= 5800,
  // and start_min=100 has 4 tasks with sum(end) = 500 <= 500.
  for (int i = 0; i < 4; ++i) lp_values[starts[i]] = 10.0;
  for (int i = 4; i < 8; ++i) lp_values[starts[i]] = 115.0;

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  for (int i = 0; i < 4; ++i) lp_values[starts[i]] = 10.0 * i;
  for (int i = 4; i < 8; ++i) lp_values[starts[i]] = 100.0 + 10.0 * (i - 4);
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

TEST(NoOverlapCompletionTimeCutGeneratorTest,
     ExhaustiveTransitiveDelayProducesTighterCut) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  // Feasible sequential schedule respecting end_0 <= start_1 <= start_2:
  // all 3 tasks have sizes 2, 5, 2 in [0, 30] with 0 -> 1 -> 2, so feasible
  // ends are >= (2, 7, 9) and task 2 starts at >= 7.
  const std::vector<IntegerValue> sizes = {IntegerValue(2), IntegerValue(5),
                                           IntegerValue(2)};
  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  for (const IntegerValue sz : sizes) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 30));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, sz), sz, kNoLiteralIndex,
        /*add_linear_relation=*/false));
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  ASSERT_TRUE(helper->NotifyLevelZeroPrecedence(0, 1));
  ASSERT_TRUE(helper->NotifyLevelZeroPrecedence(1, 2));

  CutGenerator ct_cuts =
      CreateNoOverlapCompletionTimeCutGenerator(helper, &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // Violated LP: s0 = 0 (e0 = 2), s1 = 2 (e1 = 7), s2 = 0 (e2 = 2).
  lp_values[starts[0]] = 0.0;
  lp_values[starts[1]] = 2.0;
  lp_values[starts[2]] = 0.0;

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  lp_values[starts[0]] = 0.0;
  lp_values[starts[1]] = 2.0;
  lp_values[starts[2]] = 7.0;
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}

TEST(CumulativeCompletionTimeCutGeneratorTest,
     PrecedenceChainsTighteningAndWeightTransfer) {
  Model model;
  auto* intervals_repository = model.GetOrCreate<IntervalsRepository>();
  const IntegerValue one(1);

  std::vector<IntervalVariable> intervals;
  std::vector<IntegerVariable> starts;
  std::vector<AffineExpression> demands;
  // 6 tasks of size 10, demand 1 forming a chain 0->1->2->3->4->5, plus task 6
  // of size 10, demand 1, on capacity 4. TaskChain reduces reachable capacity
  // from 4 to 2 (at most 1 chain task + task 6 active at once).
  for (int i = 0; i < 7; ++i) {
    const IntegerVariable s = model.Add(NewIntegerVariable(0, 100));
    starts.push_back(s);
    intervals.push_back(intervals_repository->CreateInterval(
        s, AffineExpression(s, one, IntegerValue(10)), IntegerValue(10),
        kNoLiteralIndex, /*add_linear_relation=*/false));
    demands.push_back(AffineExpression(IntegerValue(1)));
  }

  SchedulingConstraintHelper* helper = intervals_repository->GetOrCreateHelper(
      /*enforcement_literals=*/{}, intervals);
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(helper->NotifyLevelZeroPrecedence(i, i + 1));
  }
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper(demands, helper, &model);
  model.TakeOwnership(demands_helper);

  CutGenerator ct_cuts = CreateCumulativeCompletionTimeCutGenerator(
      helper, demands_helper, AffineExpression(IntegerValue(4)), &model);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  const IntegerVariable num_vars =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(num_vars.value() * 2, 0.0);
  // Inverted LP relaxation: late chain tasks have small LP values while task 0
  // is at 50, triggering precedence weight transfer and chain tightening.
  for (int i = 0; i < 6; ++i) {
    lp_values[starts[i]] = 10.0 * (5 - i);
  }
  lp_values[starts[6]] = 0.0;

  EXPECT_TRUE(ct_cuts.generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_LT(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
  // Feasible sequential schedule: chain 0..5 at 0, 10, ..., 50; task 6 at 0.
  for (int i = 0; i < 6; ++i) {
    lp_values[starts[i]] = 10.0 * i;
  }
  lp_values[starts[6]] = 0.0;
  EXPECT_GE(ComputeActivity(cut, lp_values), ToDouble(cut.lb));
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
