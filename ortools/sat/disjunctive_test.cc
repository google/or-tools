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
#include "ortools/sat/scheduling_helpers.h"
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

TEST(DisjunctiveTest, DisjunctiveNotLastUsesLazyReason) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const std::vector<IntervalVariable> intervals = {
      model.Add(NewInterval(2, 8, 3)),
      model.Add(NewInterval(2, 8, 3)),
      model.Add(NewInterval(0, 11, 4)),
  };
  SchedulingConstraintHelper* helper =
      model.GetOrCreate<IntervalsRepository>()->GetOrCreateHelper(
          /*enforcement_literals=*/{}, intervals);
  DisjunctiveNotLast not_last(/*time_direction=*/true, helper, &model);

  const Literal decision(model.Add(NewBooleanVariable()), true);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(decision),
            kUnsatTrailIndex);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));

  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
  EXPECT_TRUE(not_last.Propagate());
  EXPECT_LE(helper->EndMax(2), 5);
  EXPECT_GT(integer_trail->NumLazyReasons(), 0);

  // Trigger a conflict using the lazy reason and verify backtracking clears it.
  EXPECT_FALSE(integer_trail->Enqueue(
      helper->Starts()[2].GreaterOrEqual(IntegerValue(2)), {}, {}));
  sat_solver->Backtrack(0);
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

TEST(DisjunctiveTest, DisjunctiveNotLastLazyReasonPrecedencePolarity) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* intervals_repo = model.GetOrCreate<IntervalsRepository>();

  // Give `t` an unlinked Start/End pair so UpdateCachedValues() tightens
  // StartMax(t) = 15 while Start(t) <= 19 on the IntegerTrail. When `lit` is
  // true, ct1 must precede t (End(ct1) <= Start(t)), tightening StartMax(ct1)
  // to 17 (so ct1 is not pushed before t). Together with ct2 and ct3
  // (StartMax = 11), NotLast pushes EndMax(t) <= 11 using a lazy reason that
  // records `lit.Negated()` in `saved_prec_lits_`.
  const Literal lit(model.Add(NewBooleanVariable()), true);
  const IntervalVariable ct1 = model.Add(NewInterval(3, 23, 2));
  const IntervalVariable ct2 = model.Add(NewInterval(2, 17, 6));
  const IntervalVariable ct3 = model.Add(NewInterval(2, 17, 6));
  const IntegerVariable t_start = model.Add(NewIntegerVariable(0, 19));
  const IntegerVariable t_end = model.Add(NewIntegerVariable(4, 19));
  const IntervalVariable t = intervals_repo->CreateInterval(
      AffineExpression(t_start), AffineExpression(t_end), AffineExpression(4),
      kNoLiteralIndex, /*add_linear_relation=*/false);

  AddConditionalAffinePrecedence({lit}, intervals_repo->End(ct1),
                                 AffineExpression(t_start), &model);
  SchedulingConstraintHelper* helper =
      intervals_repo->GetOrCreateHelper({}, {ct1, ct2, ct3, t});
  DisjunctiveNotLast not_last(/*time_direction=*/true, helper, &model);

  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(lit),
            kUnsatTrailIndex);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  EXPECT_TRUE(not_last.Propagate());

  EXPECT_LE(integer_trail->UpperBound(t_end), 11);
  EXPECT_GT(integer_trail->NumLazyReasons(), 0);

  // ReasonFor() must contain `lit.Negated()` (literal at false), not `lit`.
  const std::vector<Literal> reason =
      integer_trail->ReasonFor(AffineExpression(t_end).LowerOrEqual(11));
  bool has_negated_lit = false;
  for (const Literal l : reason) {
    EXPECT_NE(l, lit);
    if (l == lit.Negated()) has_negated_lit = true;
  }
  EXPECT_TRUE(has_negated_lit);

  sat_solver->Backtrack(0);
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

TEST(DisjunctiveTest, DisjunctiveNotLastLazyReasonWithEnforcedConstraint) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* intervals_repo = model.GetOrCreate<IntervalsRepository>();

  const Literal enf(model.Add(NewBooleanVariable()), true);
  const std::vector<IntervalVariable> intervals = {
      model.Add(NewInterval(4, 10, 3)),
      model.Add(NewInterval(4, 10, 3)),
      model.Add(NewInterval(4, 13, 4)),
  };
  SchedulingConstraintHelper* helper =
      intervals_repo->GetOrCreateHelper({enf}, intervals);
  auto* not_last =
      new DisjunctiveNotLast(/*time_direction=*/true, helper, &model);
  helper->Register(not_last, /*priority=*/3);
  model.TakeOwnership(not_last);

  ASSERT_TRUE(sat_solver->Propagate());
  // Enforcing the constraint causes a conflict via DisjunctiveNotLast; the
  // learned clause must include `enf` so `enf` is fixed to false.
  EXPECT_EQ(sat_solver->EnqueueDecisionAndBackjumpOnConflict(enf), 0);
  EXPECT_TRUE(sat_solver->Assignment().LiteralIsFalse(enf));
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

TEST(DisjunctiveTest, DisjunctiveNotLastLazyReasonWithOptionalTarget) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* intervals_repo = model.GetOrCreate<IntervalsRepository>();

  const Literal p_t(model.Add(NewBooleanVariable()), true);
  const IntervalVariable t = model.Add(NewOptionalInterval(0, 13, 4, p_t));
  const std::vector<IntervalVariable> intervals = {
      model.Add(NewInterval(4, 10, 3)),
      model.Add(NewInterval(4, 10, 3)),
      t,
  };
  SchedulingConstraintHelper* helper =
      intervals_repo->GetOrCreateHelper({}, intervals);
  DisjunctiveNotLast not_last(/*time_direction=*/true, helper, &model);

  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(p_t),
            kUnsatTrailIndex);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_TRUE(helper->SynchronizeAndSetTimeDirection(true));
  EXPECT_TRUE(not_last.Propagate());

  const AffineExpression t_end = intervals_repo->End(t);
  EXPECT_LE(integer_trail->UpperBound(t_end), 7);
  EXPECT_GT(integer_trail->NumLazyReasons(), 0);

  // The lazy reason for End(t) <= 7 must include PresenceLiteral(t) (`!p_t`).
  const std::vector<Literal> reason =
      integer_trail->ReasonFor(t_end.LowerOrEqual(7));
  bool has_presence_lit = false;
  for (const Literal l : reason) {
    if (l == p_t.Negated()) has_presence_lit = true;
  }
  EXPECT_TRUE(has_presence_lit);

  sat_solver->Backtrack(0);
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

TEST(DisjunctiveTest,
     DisjunctiveNotLastLazyReasonWithUnbackedCachedBoundsAndPrePushTrail) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();

  // Create tasks with separate start/end/size variables and no LinearPropagator
  // linking them so SchedulingConstraintHelper::UpdateCachedValues() tightens
  // StartMax and SizeMin beyond the raw IntegerTrail bounds.
  // ct0: start in [0, 100], end in [8, 20], size = 5 => StartMax=15, smin=3.
  const IntegerVariable s0 = model.Add(NewIntegerVariable(0, 100));
  const IntegerVariable e0 = model.Add(NewIntegerVariable(8, 20));
  // ct1: start in [3, 15], end in [7, 19], size = 4 => StartMax=15, smin=3.
  const IntegerVariable s1 = model.Add(NewIntegerVariable(3, 15));
  const IntegerVariable e1 = model.Add(NewIntegerVariable(7, 19));
  // ct2: start in [0, 10], end in [14, 15], size in [1, 10] => dmin=4,
  // StartMax=10, ShiftedStartMin=10.
  const IntegerVariable s2 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable e2 = model.Add(NewIntegerVariable(14, 15));
  const IntegerVariable d2 = model.Add(NewIntegerVariable(1, 10));
  // t: start in [0, 100], end in [4, 25], size = 4.
  // Deciding `e3 <= 19` tightens StartMax(3) = 15 (via e3 - 4), and NotLast
  // then pushes `e3 <= 15`. The lazy reason must look strictly before the
  // `e3 <= 15` trail entry so it cites `e3 <= 19` rather than `e3 <= 15`.
  const IntegerVariable s3 = model.Add(NewIntegerVariable(0, 100));
  const IntegerVariable e3 = model.Add(NewIntegerVariable(4, 25));
  const Literal e3_le_19 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(e3, 19));

  SchedulingConstraintHelper helper(
      {AffineExpression(s0), AffineExpression(s1), AffineExpression(s2),
       AffineExpression(s3)},
      {AffineExpression(e0), AffineExpression(e1), AffineExpression(e2),
       AffineExpression(e3)},
      {AffineExpression(5), AffineExpression(4), AffineExpression(d2),
       AffineExpression(4)},
      {kNoLiteralIndex, kNoLiteralIndex, kNoLiteralIndex, kNoLiteralIndex},
      &model);
  DisjunctiveNotLast not_last(/*time_direction=*/true, &helper, &model);

  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(e3_le_19),
            kUnsatTrailIndex);
  ASSERT_TRUE(sat_solver->Propagate());
  helper.RecomputeCache(3);
  ASSERT_TRUE(helper.SynchronizeAndSetTimeDirection(true));
  ASSERT_EQ(helper.EndMax(3), 19);
  ASSERT_EQ(helper.StartMax(3), 15);

  EXPECT_TRUE(not_last.Propagate());
  EXPECT_LE(helper.EndMax(3), 15);
  EXPECT_GT(integer_trail->NumLazyReasons(), 0);

  // ReasonFor(e3 <= 15) must include `!e3_le_19` (proving LowerBoundBefore did
  // not circularly read the pushed `e3 <= 15` entry).
  const std::vector<Literal> reason =
      integer_trail->ReasonFor(AffineExpression(e3).LowerOrEqual(15));
  bool has_e3_le_19 = false;
  for (const Literal l : reason) {
    if (l == e3_le_19.Negated()) has_e3_le_19 = true;
  }
  EXPECT_TRUE(has_e3_le_19);
  EXPECT_FALSE(integer_trail->Enqueue(
      AffineExpression(e3).GreaterOrEqual(IntegerValue(16)), {}, {}));
  sat_solver->Backtrack(0);
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
