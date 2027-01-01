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

#include "ortools/sat/disjunctive.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <numeric>
#include <random>
#include <string>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/log_severity.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/model.h"
#include "ortools/sat/old_precedences_propagator.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/util.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {
namespace {

// TODO(user): Add tests for variable duration intervals! The code is trickier
// to get right in this case.

// Macros to improve the test readability below.
#define MIN_START(v) IntegerValue(v)
#define MIN_DURATION(v) IntegerValue(v)

TEST(TaskSetTest, AddEntry) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(1000);
  TaskSet tasks(storage);
  std::mt19937 random(12345);
  for (int i = 0; i < 1000; ++i) {
    tasks.AddEntry({i, MIN_START(absl::Uniform(random, 0, 1000)),
                    MIN_DURATION(absl::Uniform(random, 0, 100))});
  }
  EXPECT_TRUE(
      std::is_sorted(tasks.SortedTasks().begin(), tasks.SortedTasks().end()));
}

TEST(TaskSetTest, EndMinOnEmptySet) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(1000);
  TaskSet tasks(storage);
  int critical_index;
  EXPECT_EQ(kMinIntegerValue,
            tasks.ComputeEndMin(/*task_to_ignore=*/-1, &critical_index));
  EXPECT_EQ(kMinIntegerValue, tasks.ComputeEndMin());
}

TEST(TaskSetTest, EndMinBasicTest) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(3);
  TaskSet tasks(storage);
  int critical_index;
  tasks.AddEntry({0, MIN_START(2), MIN_DURATION(3)});
  tasks.AddEntry({1, MIN_START(2), MIN_DURATION(3)});
  tasks.AddEntry({2, MIN_START(2), MIN_DURATION(3)});
  EXPECT_EQ(11, tasks.ComputeEndMin(/*task_to_ignore=*/-1, &critical_index));
  EXPECT_EQ(11, tasks.ComputeEndMin());
  EXPECT_EQ(0, critical_index);
}

TEST(TaskSetTest, EndMinWithNegativeValue) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(3);
  TaskSet tasks(storage);
  int critical_index;
  tasks.AddEntry({0, MIN_START(-5), MIN_DURATION(1)});
  tasks.AddEntry({1, MIN_START(-6), MIN_DURATION(2)});
  tasks.AddEntry({2, MIN_START(-7), MIN_DURATION(3)});
  EXPECT_EQ(-1, tasks.ComputeEndMin(/*task_to_ignore=*/-1, &critical_index));
  EXPECT_EQ(-1, tasks.ComputeEndMin());
  EXPECT_EQ(0, critical_index);
}

TEST(TaskSetTest, EndMinLimitCase) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(3);
  TaskSet tasks(storage);
  int critical_index;
  tasks.AddEntry({0, MIN_START(2), MIN_DURATION(3)});
  tasks.AddEntry({1, MIN_START(2), MIN_DURATION(3)});
  tasks.AddEntry({2, MIN_START(8), MIN_DURATION(5)});
  EXPECT_EQ(8, tasks.ComputeEndMin(/*task_to_ignore=*/2, &critical_index));
  EXPECT_EQ(0, critical_index);
  EXPECT_EQ(13, tasks.ComputeEndMin(/*task_to_ignore=*/-1, &critical_index));
  EXPECT_EQ(2, critical_index);
}

TEST(TaskSetTest, IgnoringTheLastEntry) {
  FixedCapacityVector<TaskSet::Entry> storage;
  storage.ClearAndReserve(3);
  TaskSet tasks(storage);
  int critical_index;
  tasks.AddEntry({0, MIN_START(2), MIN_DURATION(3)});
  tasks.AddEntry({1, MIN_START(7), MIN_DURATION(3)});
  EXPECT_EQ(10, tasks.ComputeEndMin(/*task_to_ignore=*/-1, &critical_index));
  EXPECT_EQ(5, tasks.ComputeEndMin(/*task_to_ignore=*/1, &critical_index));
}

#define MIN_START(v) IntegerValue(v)
#define MIN_DURATION(v) IntegerValue(v)

// Tests that the DisjunctiveConstraint propagates as expected on the
// given input. Returns false if a conflict is detected (i.e. no feasible
// solution).
struct TaskWithDuration {
  int min_start;
  int max_end;
  int min_duration;
};
struct Task {
  int min_start;
  int max_end;
};
bool TestDisjunctivePropagation(absl::Span<const TaskWithDuration> input,
                                absl::Span<const Task> expected,
                                int expected_num_enqueues) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  IntervalsRepository* intervals = model.GetOrCreate<IntervalsRepository>();

  const int kStart(0);
  const int kHorizon(10000);

  std::vector<IntervalVariable> ids;
  for (const TaskWithDuration& task : input) {
    const IntervalVariable i =
        model.Add(NewInterval(kStart, kHorizon, task.min_duration));
    ids.push_back(i);
    std::vector<Literal> no_literal_reason;
    std::vector<IntegerLiteral> no_integer_reason;
    EXPECT_TRUE(integer_trail->Enqueue(
        intervals->Start(i).GreaterOrEqual(IntegerValue(task.min_start)),
        no_literal_reason, no_integer_reason));
    EXPECT_TRUE(
        integer_trail->Enqueue(intervals->End(i).LowerOrEqual(task.max_end),
                               no_literal_reason, no_integer_reason));
  }

  // Propagate properly the other bounds of the intervals.
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());

  const int initial_num_enqueues = integer_trail->num_enqueues();
  AddDisjunctive(/*enforcement_literals=*/{}, ids, &model);
  if (!model.GetOrCreate<SatSolver>()->Propagate()) return false;
  CHECK_EQ(input.size(), expected.size());
  for (int i = 0; i < input.size(); ++i) {
    EXPECT_EQ(expected[i].min_start,
              integer_trail->LowerBound(intervals->Start(ids[i])))
        << "task #" << i;
    EXPECT_EQ(expected[i].max_end,
              integer_trail->UpperBound(intervals->End(ids[i])))
        << "task #" << i;
  }

  // The *2 is because there is one Enqueue() for the start and end variable.
  EXPECT_EQ(expected_num_enqueues + initial_num_enqueues,
            integer_trail->num_enqueues());
  return true;
}

// 01234567890
// (----      )
// (    ------)
TEST(DisjunctiveConstraintTest, NoPropagation) {
  EXPECT_TRUE(TestDisjunctivePropagation({{0, 10, 4}, {0, 10, 6}},
                                         {{0, 10}, {0, 10}}, 0));
}

// 01234567890
// (----      )
// (   -------)
TEST(DisjunctiveConstraintTest, Overload) {
  EXPECT_FALSE(TestDisjunctivePropagation({{0, 10, 4}, {0, 10, 7}}, {}, 0));
}

// 01234567890123456789
// (-----        )
//  (        -----)
//   (  ------  )
TEST(DisjunctiveConstraintTest, OverloadFromVilimPhd) {
  EXPECT_FALSE(
      TestDisjunctivePropagation({{0, 13, 5}, {1, 14, 5}, {2, 12, 6}}, {}, 0));
}

// 0123456789012345678901234567890123456789
//     (             [----        )
//      (---     )
//      (     ---)
//              (-----)
//
// TODO(user): The problem with this test is that the other propagators do
// propagate the same bound, but in 2 steps, whereas the edge finding does that
// in one. To properly test this, we need to add options to deactivate some of
// the propagations.
TEST(DisjunctiveConstraintTest, EdgeFindingFromVilimPhd) {
  EXPECT_TRUE(TestDisjunctivePropagation(
      {{4, 30, 4}, {5, 13, 3}, {5, 13, 3}, {13, 18, 5}},
      {{18, 30}, {5, 13}, {5, 13}, {13, 18}}, /*expected_num_enqueues=*/2));
}

// Run only edge finding so that other propagators cannot mask missed pushes.
TEST(DisjunctiveEdgeFindingTest, CertifiedWindowSkipsMaterialization) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  // The window ends at 8, so both tasks due at 7 are non-gray. Each
  // gray task alone fits exactly in the remaining unit of slack.
  const IntervalVariable gray = model.Add(NewInterval(2, 12, 1));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 7, 3)), model.Add(NewInterval(1, 7, 3)), gray,
      model.Add(NewInterval(3, 12, 1))};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  // Unchanged bounds alone would also pass with the certificate disabled.
  // Only a real sweep writes the deadline list.
  const auto& window = helper->GetScratchTaskTimeVector2();
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_TRUE(window.empty());
  EXPECT_EQ(
      model.GetOrCreate<IntegerTrail>()->LowerBound(intervals->Start(gray)), 2);
}

TEST(DisjunctiveEdgeFindingTest, GrayBeforeLastNonGray) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable gray = model.Add(NewInterval(0, 12, 2));
  const std::vector<IntervalVariable> tasks = {
      gray, model.Add(NewInterval(1, 7, 3)), model.Add(NewInterval(1, 7, 3))};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(
      model.GetOrCreate<IntegerTrail>()->LowerBound(intervals->Start(gray)), 7);
}

TEST(DisjunctiveEdgeFindingTest, SlackBeforeTurningGray) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  // All three non-gray tasks fit by 8. Once the third turns gray, the
  // first two have just one unit of slack by 7. The fourth task makes
  // the initial window end strictly larger than 8.
  const IntervalVariable third = model.Add(NewInterval(2, 8, 2));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 7, 3)), model.Add(NewInterval(1, 7, 3)), third,
      model.Add(NewInterval(3, 12, 1))};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(
      model.GetOrCreate<IntegerTrail>()->LowerBound(intervals->Start(third)),
      6);
}

TEST(DisjunctiveEdgeFindingTest, ShiftedStartBeyondEnvelope) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  // The minimum size fits in the slack, but the end-min is 8. The real
  // start-min (0), not the shifted start-min (7), can still be pushed.
  const IntegerVariable start = model.Add(NewIntegerVariable(0, 11));
  const IntervalVariable variable =
      model.Add(NewInterval(start, model.Add(NewIntegerVariable(8, 12)),
                            model.Add(NewIntegerVariable(1, 9))));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 7, 3)), model.Add(NewInterval(1, 7, 3)),
      model.Add(NewInterval(2, 12, 1)), variable};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->LowerBound(start), 6);
}

TEST(DisjunctiveEdgeFindingTest, OptionalTasksActivateTwoWindows) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  auto* solver = model.GetOrCreate<SatSolver>();
  const Literal present(model.Add(NewBooleanVariable()), true);
  const IntervalVariable first = model.Add(NewInterval(2, 12, 2));
  const IntervalVariable second = model.Add(NewInterval(22, 32, 2));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 7, 3)),
      model.Add(NewOptionalInterval(1, 7, 3, present)),
      first,
      model.Add(NewInterval(20, 27, 3)),
      model.Add(NewOptionalInterval(21, 27, 3, present)),
      second};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  auto* trail = model.GetOrCreate<IntegerTrail>();
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  ASSERT_TRUE(solver->Propagate());
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(trail->LowerBound(intervals->Start(first)), 2);
  EXPECT_EQ(trail->LowerBound(intervals->Start(second)), 22);

  // Both windows now have two present tasks with the same deadline.
  // The second sweep must not see any events left over from the first.
  ASSERT_TRUE(solver->EnqueueDecisionIfNotConflicting(present));
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(trail->LowerBound(intervals->Start(first)), 6);
  EXPECT_EQ(trail->LowerBound(intervals->Start(second)), 26);

  solver->Backtrack(0);
  ASSERT_TRUE(solver->EnqueueDecisionIfNotConflicting(present.Negated()));
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(trail->LowerBound(intervals->Start(first)), 2);
  EXPECT_EQ(trail->LowerBound(intervals->Start(second)), 22);
}

TEST(DisjunctiveEdgeFindingTest, SecondDeadlineIncludesTies) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  // The first two tasks fill [0, 4). After pushing the last task to 6,
  // the optional envelope is 6. Using the second *distinct* deadline
  // would stop here and miss the push of the third task to 4.
  const IntervalVariable third = model.Add(NewInterval(0, 6, 2));
  const IntervalVariable last = model.Add(NewInterval(0, 10, 1));
  const std::vector<IntervalVariable> tasks = {model.Add(NewInterval(0, 4, 2)),
                                               model.Add(NewInterval(0, 4, 2)),
                                               third, last};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  ASSERT_TRUE(edge_finding.Propagate());
  auto* trail = model.GetOrCreate<IntegerTrail>();
  EXPECT_EQ(trail->LowerBound(intervals->Start(last)), 6);
  EXPECT_EQ(trail->LowerBound(intervals->Start(third)), 4);
}

TEST(DisjunctiveEdgeFindingTest, StopAtSecondDeadline) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable last = model.Add(NewInterval(0, 10, 1));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 3, 2)), model.Add(NewInterval(0, 6, 2)),
      model.Add(NewInterval(0, 6, 2)), last};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  // After pushing the last task, the envelope equals the second deadline.
  // Check the remaining list: the old sweep gives identical bounds but
  // unnecessarily turns one more task gray.
  const auto& remaining = helper->GetScratchTaskTimeVector2();
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(
      model.GetOrCreate<IntegerTrail>()->LowerBound(intervals->Start(last)), 6);
  EXPECT_EQ(remaining.size(), 3);
}

TEST(DisjunctiveEdgeFindingTest, FirstRoundDoesNotSortDeadlines) {
  Model model;
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  // The first three tasks finish at 6. The gray task needs three more
  // units, so even the latest deadline (8) triggers a push. Afterwards
  // there is no reason to order the other deadlines.
  const IntervalVariable gray = model.Add(NewInterval(3, 12, 3));
  const std::vector<IntervalVariable> tasks = {
      model.Add(NewInterval(0, 8, 2)), model.Add(NewInterval(1, 6, 2)),
      model.Add(NewInterval(2, 7, 2)), gray};
  auto* helper = intervals->GetOrCreateHelper({}, tasks);
  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  DisjunctiveEdgeFinding edge_finding(/*time_direction=*/true, helper, &model);
  const auto& remaining = helper->GetScratchTaskTimeVector2();
  ASSERT_TRUE(edge_finding.Propagate());
  EXPECT_EQ(
      model.GetOrCreate<IntegerTrail>()->LowerBound(intervals->Start(gray)), 6);
  ASSERT_EQ(remaining.size(), 3);
  EXPECT_EQ(remaining[0].time, 8);
  EXPECT_EQ(remaining[1].time, 6);
  EXPECT_EQ(remaining[2].time, 7);
}

TEST(DisjunctiveEdgeFindingTest, GrayTailAndAbsentHoleInReverseTime) {
  // In reverse time the window ends at 13. When the task released
  // at 2 is due at 12, it initially contributes to theta: the tail
  // must be pushed to 8 before this task turns gray. At deadline 13
  // it starts gray, so the tail is already at the mandatory end of 6.
  for (const int deadline : {12, 13}) {
    SCOPED_TRACE(deadline);
    Model model;
    auto* intervals = model.GetOrCreate<IntervalsRepository>();
    auto* solver = model.GetOrCreate<SatSolver>();
    const Literal present(model.Add(NewBooleanVariable()), true);
    const IntervalVariable active = model.Add(NewInterval(-deadline, -2, 2));
    const IntervalVariable late = model.Add(NewInterval(-16, -6, 5));
    const std::vector<IntervalVariable> tasks = {
        late, model.Add(NewInterval(-7, 0, 3)),
        model.Add(NewOptionalInterval(-10, -1, 4, present)), active,
        model.Add(NewInterval(-7, -1, 3))};
    auto* helper = intervals->GetOrCreateHelper({}, tasks);
    ASSERT_TRUE(solver->Propagate());
    ASSERT_TRUE(solver->EnqueueDecisionIfNotConflicting(present.Negated()));
    DisjunctiveEdgeFinding edge_finding(/*time_direction=*/false, helper,
                                        &model);
    ASSERT_TRUE(edge_finding.Propagate());
    auto* trail = model.GetOrCreate<IntegerTrail>();
    EXPECT_EQ(trail->UpperBound(intervals->End(active)), -6);
    EXPECT_EQ(trail->UpperBound(intervals->End(late)),
              deadline == 12 ? -8 : -6);
    solver->Backtrack(0);
    EXPECT_EQ(trail->UpperBound(intervals->End(active)), -2);
    EXPECT_EQ(trail->UpperBound(intervals->End(late)), -6);
  }
}

// 0123456789012345678901234567890123456789
// (-----------              )
//  (                ----------)
//     (      --     ] )
TEST(DisjunctiveConstraintTest, NotLastFromVilimPhd) {
  EXPECT_TRUE(TestDisjunctivePropagation({{0, 25, 11}, {1, 27, 10}, {4, 20, 2}},
                                         {{0, 25}, {1, 27}, {4, 17}}, 1));
}

// 0123456789012345678901234567890123456789
// (-----        )
//  (        -----)
//        (---       )
//           [ <- the new bound for the third task.
TEST(DisjunctiveConstraintTest, DetectablePrecedenceFromVilimPhd) {
  EXPECT_TRUE(TestDisjunctivePropagation({{0, 13, 5}, {1, 14, 5}, {7, 17, 3}},
                                         {{0, 13}, {1, 14}, {10, 17}}, 1));
}

TEST(DisjunctiveConstraintTest, Precedences) {
  Model model;
  Trail* trail = model.GetOrCreate<Trail>();
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* precedences = model.GetOrCreate<PrecedencesPropagator>();
  auto* intervals = model.GetOrCreate<IntervalsRepository>();
  auto* lin2_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();

  const auto add_affine_coeff_one_precedence = [&](const AffineExpression e1,
                                                   const AffineExpression& e2) {
    CHECK_NE(e1.var, kNoIntegerVariable);
    CHECK_EQ(e1.coeff, 1);
    CHECK_NE(e2.var, kNoIntegerVariable);
    CHECK_EQ(e2.coeff, 1);
    precedences->AddPrecedenceWithOffset(e1.var, e2.var,
                                         e1.constant - e2.constant);
    lin2_bounds->AddUpperBound(LinearExpression2::Difference(e1.var, e2.var),
                               e2.constant - e1.constant);
  };

  const int kStart(0);
  const int kHorizon(10000);

  std::vector<IntervalVariable> ids;
  ids.push_back(model.Add(NewInterval(kStart, kHorizon, 10)));
  ids.push_back(model.Add(NewInterval(kStart, kHorizon, 10)));
  ids.push_back(model.Add(NewInterval(kStart, kHorizon, 10)));
  AddDisjunctive(/*enforcement_literals=*/{}, ids, &model);

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  for (const IntervalVariable i : ids) {
    EXPECT_EQ(0, integer_trail->LowerBound(intervals->Start(i)));
  }

  // Now with the precedences.
  add_affine_coeff_one_precedence(intervals->End(ids[0]),
                                  intervals->Start(ids[2]));
  add_affine_coeff_one_precedence(intervals->End(ids[1]),
                                  intervals->Start(ids[2]));
  EXPECT_TRUE(precedences->Propagate(trail));
  EXPECT_EQ(10, integer_trail->LowerBound(intervals->Start(ids[2])));

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_EQ(20, integer_trail->LowerBound(intervals->Start(ids[2])));
}

// This test should enumerate all the permutations of kNumIntervals elements.
// It used to fail before CL 134067105.
TEST(SchedulingTest, Permutations) {
  static const int kNumIntervals = 4;
  Model model;
  std::vector<IntervalVariable> intervals;
  for (int i = 0; i < kNumIntervals; ++i) {
    const IntervalVariable interval =
        model.Add(NewInterval(0, kNumIntervals, 1));
    intervals.push_back(interval);
  }
  AddDisjunctive(/*enforcement_literals=*/{}, intervals, &model);

  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  IntervalsRepository* repository = model.GetOrCreate<IntervalsRepository>();
  std::vector<std::vector<int>> solutions;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::vector<int> solution(kNumIntervals, -1);
    for (int i = 0; i < intervals.size(); ++i) {
      const IntervalVariable interval = intervals[i];
      const int64_t start_time =
          integer_trail->LowerBound(repository->Start(interval)).value();
      DCHECK_GE(start_time, 0);
      DCHECK_LT(start_time, kNumIntervals);
      solution[start_time] = i;
    }
    solutions.push_back(solution);
    LOG(INFO) << "Found solution: {" << absl::StrJoin(solution, ", ") << "}.";

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // Test that we do have all the permutations (but in a random order).
  std::sort(solutions.begin(), solutions.end());
  std::vector<int> expected(kNumIntervals);
  std::iota(expected.begin(), expected.end(), 0);
  for (int i = 0; i < solutions.size(); ++i) {
    EXPECT_EQ(expected, solutions[i]);
    if (i + 1 < solutions.size()) {
      EXPECT_TRUE(std::next_permutation(expected.begin(), expected.end()));
    } else {
      // We enumerated all the permutations.
      EXPECT_FALSE(std::next_permutation(expected.begin(), expected.end()));
    }
  }
}

// ============================================================================
// Random tests with comparison with a simple time-decomposition encoding.
// ============================================================================

void AddDisjunctiveTimeDecomposition(
    absl::Span<const Literal> /*enforcement_literals*/,
    absl::Span<const IntervalVariable> vars, Model* model) {
  const int num_tasks = vars.size();
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  IntegerEncoder* encoder = model->GetOrCreate<IntegerEncoder>();
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();

  // Compute time range.
  IntegerValue min_start = kMaxIntegerValue;
  IntegerValue max_end = kMinIntegerValue;
  for (int t = 0; t < num_tasks; ++t) {
    const AffineExpression start = repository->Start(vars[t]);
    const AffineExpression end = repository->End(vars[t]);
    min_start = std::min(min_start, integer_trail->LowerBound(start));
    max_end = std::max(max_end, integer_trail->UpperBound(end));
  }

  // Add a constraint for each point of time.
  for (IntegerValue time = min_start; time <= max_end; ++time) {
    std::vector<Literal> presence_at_time;
    for (const IntervalVariable var : vars) {
      const AffineExpression start = repository->Start(var);
      const AffineExpression end = repository->End(var);

      const IntegerValue start_min = integer_trail->LowerBound(start);
      const IntegerValue end_max = integer_trail->UpperBound(end);
      if (end_max <= time || time < start_min) continue;

      // This will be true iff interval is present at time.
      // TODO(user): we actually only need one direction of the equivalence.
      presence_at_time.push_back(
          Literal(model->Add(NewBooleanVariable()), true));

      std::vector<Literal> presence_condition;
      presence_condition.push_back(encoder->GetOrCreateAssociatedLiteral(
          start.LowerOrEqual(IntegerValue(time))));
      presence_condition.push_back(encoder->GetOrCreateAssociatedLiteral(
          end.GreaterOrEqual(IntegerValue(time + 1))));
      if (repository->IsOptional(var)) {
        presence_condition.push_back(repository->PresenceLiteral(var));
      }
      AddReifiedBoolAnd(presence_condition, presence_at_time.back(), model);
    }
    AddAtMostOneConstraint(presence_at_time, model);

    // Abort if UNSAT.
    if (model->GetOrCreate<SatSolver>()->ModelIsUnsat()) return;
  }
}

struct OptionalTasksWithDuration {
  int min_start;
  int max_end;
  int duration;
  bool is_optional;
};

// TODO(user): we never generate zero duration for now.
std::vector<OptionalTasksWithDuration> GenerateRandomInstance(
    int num_tasks, absl::BitGenRef randomizer) {
  std::vector<OptionalTasksWithDuration> instance;
  for (int i = 0; i < num_tasks; ++i) {
    OptionalTasksWithDuration task;
    task.min_start = absl::Uniform(randomizer, 0, 10);
    task.max_end = absl::Uniform(randomizer, 0, 10);
    if (task.min_start > task.max_end) std::swap(task.min_start, task.max_end);
    if (task.min_start == task.max_end) ++task.max_end;
    task.duration =
        1 + absl::Uniform(randomizer, 0, task.max_end - task.min_start - 1);
    task.is_optional = absl::Bernoulli(randomizer, 1.0 / 2);
    instance.push_back(task);
  }
  return instance;
}

int CountAllSolutions(
    absl::Span<const OptionalTasksWithDuration> instance,
    const std::function<void(const std::vector<Literal>&,
                             const std::vector<IntervalVariable>&, Model*)>&
        add_disjunctive) {
  Model model;
  std::vector<IntervalVariable> intervals;
  for (const OptionalTasksWithDuration& task : instance) {
    if (task.is_optional) {
      const Literal is_present = Literal(model.Add(NewBooleanVariable()), true);
      intervals.push_back(model.Add(NewOptionalInterval(
          task.min_start, task.max_end, task.duration, is_present)));
    } else {
      intervals.push_back(
          model.Add(NewInterval(task.min_start, task.max_end, task.duration)));
    }
  }
  add_disjunctive(/*enforcement_literals=*/{}, intervals, &model);

  int num_solutions_found = 0;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;
    num_solutions_found++;
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }
  return num_solutions_found;
}

std::string InstanceDebugString(
    absl::Span<const OptionalTasksWithDuration> instance) {
  std::string result;
  for (const OptionalTasksWithDuration& task : instance) {
    absl::StrAppend(&result, "[", task.min_start, ", ", task.max_end,
                    "] duration:", task.duration,
                    " is_optional:", task.is_optional, "\n");
  }
  return result;
}

TEST(DisjunctiveTest, RandomComparisonWithSimpleEncoding) {
  std::mt19937 randomizer(12345);
  const int num_tests = DEBUG_MODE ? 100 : 1000;
  for (int test = 0; test < num_tests; ++test) {
    const int num_tasks = absl::Uniform(randomizer, 1, 6);
    const std::vector<OptionalTasksWithDuration> instance =
        GenerateRandomInstance(num_tasks, randomizer);
    EXPECT_EQ(CountAllSolutions(instance, AddDisjunctiveTimeDecomposition),
              CountAllSolutions(instance, AddDisjunctive))
        << InstanceDebugString(instance);
    EXPECT_EQ(
        CountAllSolutions(instance, AddDisjunctive),
        CountAllSolutions(
            instance,
            [](const std::vector<Literal>& /*enforcement_literals*/,
               const std::vector<IntervalVariable>& intervals, Model* model) {
              AddDisjunctiveWithBooleanPrecedencesOnly(intervals, model);
            }))
        << InstanceDebugString(instance);
  }
}

TEST(DisjunctiveTest, TwoIntervalsTest) {
  // All the ways to put 2 intervals of size 4 and 3 in [0,9]. There are just
  // two non-busy unit intervals, so:
  // - 2 possibilities with 1 hole of size 2 at the beginning
  // - 2 possibilities with 1 hole of size 2 at the end.
  // - 2 possibilities with 1 hole of size 2 in the middle.
  // - 2 possibilities with 2 holes around the interval of size 3.
  // - 2 possibilities with 2 holes around the interval of size 4.
  // - 2 possibilities with 2 holes on both extremities.
  std::vector<OptionalTasksWithDuration> instance;
  instance.push_back({0, 9, 4, false});
  instance.push_back({0, 9, 3, false});
  EXPECT_EQ(12, CountAllSolutions(instance, AddDisjunctive));
}

namespace {

void AddLowerOrEqualWithOffset(AffineExpression a, IntegerVariable b,
                               int64_t offset, Model* model) {
  const int64_t rhs = -a.constant.value() - offset;
  std::vector<IntegerVariable> vars = {a.var, b};
  std::vector<IntegerValue> coeffs = {a.coeff.value(), -1};
  AddWeightedSumLowerOrEqual({}, vars, coeffs, rhs, model);

  // We also need to register them.
  model->GetOrCreate<RootLevelLinear2Bounds>()->AddUpperBound(
      LinearExpression2::Difference(a.var, b), rhs);
}

}  // namespace

TEST(DisjunctiveTest, Precedences) {
  Model model;

  std::vector<IntervalVariable> ids;
  ids.push_back(model.Add(NewInterval(0, 7, 3)));
  ids.push_back(model.Add(NewInterval(0, 7, 2)));
  AddDisjunctive(/*enforcement_literals=*/{}, ids, &model);

  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  IntervalsRepository* intervals = model.GetOrCreate<IntervalsRepository>();

  AddLowerOrEqualWithOffset(intervals->End(ids[0]), var, 5, &model);
  AddLowerOrEqualWithOffset(intervals->End(ids[1]), var, 4, &model);

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_EQ(model.Get(LowerBound(var)), (3 + 2) + std::min(4, 5));
}

TEST(DisjunctiveTest, OptionalIntervalsWithLinkedPresence) {
  Model model;
  const Literal alternative = Literal(model.Add(NewBooleanVariable()), true);

  std::vector<IntervalVariable> intervals;
  intervals.push_back(model.Add(NewOptionalInterval(0, 6, 3, alternative)));
  intervals.push_back(model.Add(NewOptionalInterval(0, 6, 2, alternative)));
  intervals.push_back(
      model.Add(NewOptionalInterval(0, 6, 4, alternative.Negated())));
  AddDisjunctive(/*enforcement_literals=*/{}, intervals, &model);

  int num_solutions_found = 0;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;
    num_solutions_found++;
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }
  EXPECT_EQ(num_solutions_found, /*alternative*/ 6 + /*!alternative*/ 3);
}

TEST(DisjunctiveTest, NegativeMaxSizeDoesNotCreatePrecedenceLiterals) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_use_strong_propagation_in_disjunctive(true);
  params->set_max_size_to_create_precedence_literals_in_disjunctive(-1);
  const std::vector<IntervalVariable> intervals = {
      model.Add(NewInterval(0, 10, 2)),
      model.Add(NewInterval(0, 10, 2)),
      model.Add(NewInterval(0, 10, 2)),
  };
  AddDisjunctive(/*enforcement_literals=*/{}, intervals, &model);
  EXPECT_EQ(model.GetOrCreate<SatSolver>()->NumVariables(), 0);
}

TEST(DisjunctiveTest, NotLastWithOptionalTaskAfterAllCriticalTasks) {
  Model model;
  const IntegerVariable start0 = model.Add(NewIntegerVariable(0, 14));
  const IntegerVariable end0 = model.Add(NewIntegerVariable(0, 14));
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 14));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(0, 14));
  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 14));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(0, 14));
  const Literal is_short = Literal(model.Add(NewBooleanVariable()), true);

  IntervalsRepository* const intervals_repo =
      model.GetOrCreate<IntervalsRepository>();
  const std::vector<IntervalVariable> intervals = {
      intervals_repo->CreateInterval(start0, end0, kNoIntegerVariable,
                                     IntegerValue(1), is_short.Index()),
      intervals_repo->CreateInterval(start0, end0, kNoIntegerVariable,
                                     IntegerValue(7),
                                     is_short.Negated().Index()),
      intervals_repo->CreateInterval(start1, end1, kNoIntegerVariable,
                                     IntegerValue(5), kNoLiteralIndex),
      intervals_repo->CreateInterval(start2, end2, kNoIntegerVariable,
                                     IntegerValue(5), kNoLiteralIndex),
  };
  AddDisjunctive(/*enforcement_literals=*/{}, intervals, &model);
  AddLowerOrEqualWithOffset(AffineExpression(end0), start1, 0, &model);
  AddLowerOrEqualWithOffset(AffineExpression(end0), start2, 1, &model);

  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  ASSERT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(sat_solver->Assignment().LiteralIsTrue(is_short));
  EXPECT_EQ(SolveIntegerProblemWithLazyEncoding(&model),
            SatSolver::Status::FEASIBLE);
}

TEST(DisjunctiveTest, NotLastPushesOptionalTaskAbsenceUnderAssumption) {
  Model model;
  const IntegerVariable start0 = model.Add(NewIntegerVariable(0, 16));
  const IntegerVariable end0 = model.Add(NewIntegerVariable(0, 16));
  const IntegerVariable start1 = model.Add(NewIntegerVariable(0, 16));
  const IntegerVariable end1 = model.Add(NewIntegerVariable(0, 16));
  const IntegerVariable start2 = model.Add(NewIntegerVariable(0, 16));
  const IntegerVariable end2 = model.Add(NewIntegerVariable(0, 16));
  const Literal is_present = Literal(model.Add(NewBooleanVariable()), true);
  const Literal trigger = Literal(model.Add(NewBooleanVariable()), true);

  IntervalsRepository* const intervals_repo =
      model.GetOrCreate<IntervalsRepository>();
  const std::vector<IntervalVariable> intervals = {
      intervals_repo->CreateInterval(start0, end0, kNoIntegerVariable,
                                     IntegerValue(6), is_present.Index()),
      intervals_repo->CreateInterval(start1, end1, kNoIntegerVariable,
                                     IntegerValue(5), kNoLiteralIndex),
      intervals_repo->CreateInterval(start2, end2, kNoIntegerVariable,
                                     IntegerValue(5), kNoLiteralIndex),
  };
  AddDisjunctive(/*enforcement_literals=*/{}, intervals, &model);
  AddLowerOrEqualWithOffset(AffineExpression(end0), start1, 0, &model);
  AddLowerOrEqualWithOffset(AffineExpression(end0), start2, 1, &model);
  AddImplication({trigger},
                 IntegerLiteral::LowerOrEqual(end1, IntegerValue(15)), &model);
  AddImplication({trigger},
                 IntegerLiteral::LowerOrEqual(end2, IntegerValue(15)), &model);

  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  ASSERT_TRUE(sat_solver->Propagate());
  EXPECT_FALSE(sat_solver->Assignment().LiteralIsAssigned(is_present));

  // Under trigger = true, DisjunctiveNotLast deduces the optional task must
  // be absent rather than reporting a conflict on trigger.
  EXPECT_EQ(sat_solver->EnqueueDecisionAndBacktrackOnConflict(trigger),
            SatSolver::FEASIBLE);
  EXPECT_TRUE(sat_solver->Assignment().LiteralIsFalse(is_present));

  // Backtracking to level 0 leaves is_present unassigned and still feasible.
  sat_solver->Backtrack(0);
  EXPECT_FALSE(sat_solver->Assignment().LiteralIsAssigned(is_present));
  EXPECT_EQ(sat_solver->EnqueueDecisionAndBacktrackOnConflict(is_present),
            SatSolver::FEASIBLE);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
