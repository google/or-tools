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

#include "ortools/sat/timetable.h"

#include <stdint.h>

#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_join.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/sat/all_different.h"
#include "ortools/sat/cumulative.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/model.h"
#include "ortools/sat/old_precedences_propagator.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/scheduling_helpers.h"

namespace operations_research {
namespace sat {
namespace {

struct CumulativeTasks {
  int min_duration;
  int min_demand;
  int min_start;
  int max_end;
};

struct Task {
  int min_start;
  int max_end;
};

bool TestTimeTablingPropagation(absl::Span<const CumulativeTasks> tasks,
                                absl::Span<const Task> expected, int capacity) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  PrecedencesPropagator* precedences =
      model.GetOrCreate<PrecedencesPropagator>();
  IntervalsRepository* intervals = model.GetOrCreate<IntervalsRepository>();

  const int num_tasks = tasks.size();
  std::vector<IntervalVariable> interval_vars(num_tasks);
  std::vector<AffineExpression> start_exprs(num_tasks);
  std::vector<AffineExpression> duration_exprs(num_tasks);
  std::vector<AffineExpression> end_exprs(num_tasks);
  std::vector<AffineExpression> demands(num_tasks);
  const AffineExpression capacity_expr =
      AffineExpression(IntegerValue(capacity));

  const int kStart(0);
  const int kHorizon(10000);

  for (int t = 0; t < num_tasks; ++t) {
    const CumulativeTasks& task = tasks[t];
    // Build the task variables.
    interval_vars[t] =
        model.Add(NewInterval(kStart, kHorizon, task.min_duration));
    start_exprs[t] = intervals->Start(interval_vars[t]);
    end_exprs[t] = intervals->End(interval_vars[t]);
    demands[t] = AffineExpression(IntegerValue(task.min_demand));

    // Set task initial minimum starting time.
    std::vector<Literal> no_literal_reason;
    std::vector<IntegerLiteral> no_integer_reason;
    EXPECT_TRUE(
        integer_trail->Enqueue(start_exprs[t].GreaterOrEqual(task.min_start),
                               no_literal_reason, no_integer_reason));
    // Set task initial maximum ending time.
    EXPECT_TRUE(integer_trail->Enqueue(end_exprs[t].LowerOrEqual(task.max_end),
                                       no_literal_reason, no_integer_reason));
  }

  // Propagate properly the other bounds of the intervals.
  EXPECT_TRUE(precedences->Propagate());

  auto* repo = model.GetOrCreate<IntervalsRepository>();
  SchedulingConstraintHelper* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, interval_vars);
  SchedulingDemandHelper* demands_helper =
      model.TakeOwnership(new SchedulingDemandHelper(demands, helper, &model));

  // Propagator responsible for filtering start variables.
  TimeTablingPerTask timetabling(capacity_expr, helper, demands_helper, &model);
  timetabling.RegisterWith(model.GetOrCreate<GenericLiteralWatcher>());

  // Check initial satisfiability
  if (!model.GetOrCreate<SatSolver>()->Propagate()) return false;

  // Check consistency of data.
  CHECK_EQ(num_tasks, expected.size());

  for (int t = 0; t < num_tasks; ++t) {
    // Check starting time.
    EXPECT_EQ(expected[t].min_start, integer_trail->LowerBound(start_exprs[t]))
        << "task #" << t;
    // Check ending time.
    EXPECT_EQ(expected[t].max_end, integer_trail->UpperBound(end_exprs[t]))
        << "task #" << t;
  }
  return true;
}

// This is an infeasible instance on which the edge finder finds nothing.
// Cumulative Time Table finds the contradiction.
TEST(TimeTablingPropagation, UNSAT) {
  EXPECT_FALSE(TestTimeTablingPropagation({{3, 2, 0, 4}, {3, 2, 1, 5}}, {}, 3));
}

// This is an instance on which Time Table pushes a task.
TEST(TimeTablingPropagation, TimeTablePush1) {
  EXPECT_TRUE(TestTimeTablingPropagation({{1, 2, 1, 2}, {3, 2, 0, 10}},
                                         {{1, 2}, {2, 10}}, 3));
}

// This is an instance on which Time Table pushes a task.
TEST(TimeTablingPropagation, TimeTablePush2) {
  EXPECT_TRUE(
      TestTimeTablingPropagation({{1, 2, 1, 2}, {1, 2, 3, 4}, {3, 2, 0, 10}},
                                 {{1, 2}, {3, 4}, {4, 10}}, 3));
}

// This is an instance on which Time Table pushes a task.
// Here the two first tasks have the following profile:
// usage ^
//     2 |    **
//     1 |  **--**
//     0 |**------******************> time
//        0 1 2 3 4 5 6
// The interval [2, 3] has a profile too high to accommodate the third task.
TEST(TimeTablingPropagation, TimeTablePush3) {
  EXPECT_TRUE(
      TestTimeTablingPropagation({{3, 1, 0, 4}, {3, 1, 1, 5}, {3, 2, 0, 10}},
                                 {{0, 4}, {1, 5}, {3, 10}}, 3));
}

// This is an instance on which Time Table pushes a task.
// Similar to TimeTablePush3, but the two small tasks have the same profile.
TEST(TimeTablingPropagation, TimeTablePush4) {
  EXPECT_TRUE(
      TestTimeTablingPropagation({{4, 1, 0, 5}, {3, 1, 1, 4}, {3, 2, 0, 10}},
                                 {{0, 5}, {1, 4}, {4, 10}}, 3));
}

// Regression test: there used to be a bug when no profile delta corresponded
// to the start time of a task.
TEST(TimeTablingPropagation, RegressionTest) {
  EXPECT_TRUE(TestTimeTablingPropagation({{3, 1, 0, 3}, {2, 1, 2, 5}},
                                         {{0, 3}, {3, 5}}, 1));
}

// Regression test: there used to be a bug that caused Timetabling to stop
// before reaching its fixed-point.
TEST(TimeTablingPropagation, FixedPoint) {
  EXPECT_TRUE(TestTimeTablingPropagation(
      {{1, 1, 0, 1}, {4, 1, 0, 8}, {2, 1, 1, 5}, {1, 1, 1, 5}},
      {{0, 1}, {3, 8}, {1, 4}, {1, 4}}, 1));
}

// Regression test: there used to be a bug when two back to back
// tasks were exceeding the capacity in the partial sum.
TEST(TimeTablingPropagation, PartialSumBug) {
  EXPECT_TRUE(TestTimeTablingPropagation({{510, 142, 0, 510},
                                          {268, 130, 242, 510},
                                          {74, 147, 510, 584},
                                          {197, 204, 584, 781},
                                          {72, 138, 781, 853},
                                          {170, 231, 853, 1023},
                                          {181, 131, 1023, 1204}},
                                         {{0, 510},
                                          {242, 510},
                                          {510, 584},
                                          {584, 781},
                                          {781, 853},
                                          {853, 1023},
                                          {1023, 1204}},
                                         315));
}

// TODO(user): build automatic FindAll tests for the cumulative constraint.
// Test that we find all the solutions.
TEST(TimeTablingSolve, FindAll) {
  // Instance.
  const std::vector<int> durations = {1, 2, 3, 3, 3, 3};
  const std::vector<int> demands = {1, 1, 1, 1, 4, 4};
  const int capacity = 4;
  const int horizon = 11;

  Model model;
  std::vector<IntervalVariable> intervals(durations.size());
  std::vector<AffineExpression> demand_exprs(durations.size());
  const AffineExpression capacity_expr =
      AffineExpression(IntegerValue(capacity));

  for (int i = 0; i < durations.size(); ++i) {
    intervals[i] = model.Add(NewInterval(0, horizon, durations[i]));
    demand_exprs[i] = AffineExpression(IntegerValue(demands[i]));
  }

  AddCumulative(/*enforcement_literals=*/{}, intervals, demand_exprs,
                capacity_expr, &model);

  int num_solutions_found = 0;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* repository = model.GetOrCreate<IntervalsRepository>();
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::vector<int> solution(durations.size());
    for (int i = 0; i < intervals.size(); ++i) {
      solution[i] =
          integer_trail->LowerBound(repository->Start(intervals[i])).value();
    }
    num_solutions_found++;
    LOG(INFO) << "Found solution: {" << absl::StrJoin(solution, ", ") << "}.";

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // Test that we have the right number of solutions.
  EXPECT_EQ(num_solutions_found, 2040);
}

TEST(TimeTablingSolve, FindAllWithVaryingCapacity) {
  // Instance.
  const std::vector<int> durations = {1, 2, 3};
  const std::vector<int> demands = {1, 2, 3};
  const int horizon = 6;

  // Collect the number of solutions for each capacity value.
  int sum = 0;
  for (const int capacity : {3, 4, 5}) {
    Model model;
    std::vector<IntervalVariable> intervals(durations.size());
    std::vector<AffineExpression> demand_exprs(durations.size());
    const AffineExpression capacity_expr =
        AffineExpression(IntegerValue(capacity));

    for (int i = 0; i < durations.size(); ++i) {
      intervals[i] = model.Add(NewInterval(0, horizon, durations[i]));
      demand_exprs[i] = AffineExpression(IntegerValue(demands[i]));
    }

    AddCumulative(/*enforcement_literals=*/{}, intervals, demand_exprs,
                  capacity_expr, &model);

    int num_solutions_found = 0;
    auto* integer_trail = model.GetOrCreate<IntegerTrail>();
    auto* repository = model.GetOrCreate<IntervalsRepository>();
    while (true) {
      const SatSolver::Status status =
          SolveIntegerProblemWithLazyEncoding(&model);
      if (status != SatSolver::Status::FEASIBLE) break;

      // Add the solution.
      std::vector<int> solution(durations.size());
      for (int i = 0; i < intervals.size(); ++i) {
        solution[i] =
            integer_trail->LowerBound(repository->Start(intervals[i])).value();
      }
      num_solutions_found++;
      LOG(INFO) << "Found solution: {" << absl::StrJoin(solution, ", ") << "}.";

      // Loop to the next solution.
      model.Add(ExcludeCurrentSolutionAndBacktrack());
    }

    LOG(INFO) << "capacity: " << capacity
              << " num_solutions: " << num_solutions_found;
    sum += num_solutions_found;
  }

  // Now solve with a varying capacity.
  Model model;
  std::vector<IntervalVariable> intervals(durations.size());
  std::vector<AffineExpression> demand_exprs(durations.size());
  const AffineExpression capacity_expr =
      AffineExpression(model.Add(NewIntegerVariable(0, 5)));

  for (int i = 0; i < durations.size(); ++i) {
    intervals[i] = model.Add(NewInterval(0, horizon, durations[i]));
    demand_exprs[i] = AffineExpression(IntegerValue(demands[i]));
  }

  AddCumulative(/*enforcement_literals=*/{}, intervals, demand_exprs,
                capacity_expr, &model);

  int num_solutions_found = 0;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* repository = model.GetOrCreate<IntervalsRepository>();
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::vector<int> solution(durations.size());
    for (int i = 0; i < intervals.size(); ++i) {
      solution[i] =
          integer_trail->LowerBound(repository->Start(intervals[i])).value();
    }
    num_solutions_found++;
    LOG(INFO) << "Found solution: {" << absl::StrJoin(solution, ", ") << "}.";

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // Test that we have the right number of solutions.
  EXPECT_EQ(num_solutions_found, sum);
}

TEST(TimeTablingSolve, FindAllWithOptionals) {
  // Instance.
  // Up to two tasks can be scheduled at the same time.
  const std::vector<int> durations = {3, 3, 3};
  const std::vector<int> demands = {2, 2, 2};
  const int capacity = 5;
  const int horizon = 3;
  const int num_solutions = 7;

  Model model;
  std::vector<IntervalVariable> intervals(durations.size());
  std::vector<AffineExpression> demand_exprs(durations.size());
  std::vector<Literal> is_present_literals(durations.size());
  const AffineExpression capacity_expr =
      AffineExpression(IntegerValue(capacity));

  for (int i = 0; i < durations.size(); ++i) {
    is_present_literals[i] = Literal(model.Add(NewBooleanVariable()), true);
    intervals[i] = model.Add(
        NewOptionalInterval(0, horizon, durations[i], is_present_literals[i]));
    demand_exprs[i] = AffineExpression(IntegerValue(demands[i]));
  }

  AddCumulative(/*enforcement_literals=*/{}, intervals, demand_exprs,
                capacity_expr, &model);

  int num_solutions_found = 0;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* repository = model.GetOrCreate<IntervalsRepository>();
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::vector<int> solution(durations.size());
    for (int i = 0; i < intervals.size(); ++i) {
      if (model.Get(Value(is_present_literals[i]))) {
        solution[i] =
            integer_trail->LowerBound(repository->Start(intervals[i])).value();
      } else {
        solution[i] = -1;
      }
    }
    num_solutions_found++;
    LOG(INFO) << "Found solution: {" << absl::StrJoin(solution, ", ") << "}.";

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // Test that we have the right number of solutions.
  EXPECT_EQ(num_solutions_found, num_solutions);
}

// This constructs a reservoir corresponding to a well-behaved parenthesis
// sequence.
TEST(ReservoirTest, FindAllParenthesis) {
  const int n = 3;
  const int size = 2 * n;

  Model model;
  std::vector<IntegerVariable> vars(size);
  std::vector<AffineExpression> times(size);
  std::vector<AffineExpression> deltas(size);
  for (int i = 0; i < size; ++i) {
    vars[i] = model.Add(NewIntegerVariable(0, size - 1));
    times[i] = vars[i];
    deltas[i] = IntegerValue((i % 2 == 1) ? -1 : 1);
  }
  const Literal true_lit = model.GetOrCreate<TrivialLiterals>()->TrueLiteral();
  std::vector<Literal> all_true(size, true_lit);

  AddAllDifferentOnBounds(vars, &model);
  AddReservoirConstraint(/*enforcement_literals=*/{}, times, deltas, all_true,
                         0, size, &model);

  absl::btree_map<std::string, int> sequence_to_count;
  int num_solutions_found = 0;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::string parenthesis_sequence(size, ' ');
    for (int i = 0; i < size; ++i) {
      const int v = model.Get(Value(vars[i]));
      parenthesis_sequence[v] = (i % 2 == 0) ? '(' : ')';
    }
    sequence_to_count[parenthesis_sequence]++;
    num_solutions_found++;

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // To help debug the code.
  for (const auto& entry : sequence_to_count) {
    LOG(INFO) << entry.first << " : " << entry.second;
  }
  LOG(INFO) << "decisions: " << model.GetOrCreate<SatSolver>()->num_branches();
  LOG(INFO) << "conflicts: " << model.GetOrCreate<SatSolver>()->num_failures();

  // Test that we have the right number of solutions.
  //
  // The Catalan number n, which is 5 for n equal three, counts the number of
  // well-formed parenthesis sequences. But we have to multiply this by the
  // permutation for the open and closing parenthesis that are matched to their
  // positions: n!.
  EXPECT_EQ(num_solutions_found, 5 * 6 * 6);
}

// Now some might be absent.
TEST(ReservoirTest, FindAllParenthesisWithOptionality) {
  const int n = 2;
  const int size = 2 * n;

  Model model;
  std::vector<IntegerVariable> vars(size);
  std::vector<AffineExpression> times(size);
  std::vector<AffineExpression> deltas(size);
  std::vector<Literal> present(size);
  for (int i = 0; i < size; ++i) {
    vars[i] = model.Add(NewIntegerVariable(0, size - 1));
    times[i] = vars[i];
    deltas[i] = IntegerValue((i % 2 == 1) ? -1 : 1);
    present[i] = Literal(model.Add(NewBooleanVariable()), true);
  }

  AddAllDifferentOnBounds(vars, &model);
  AddReservoirConstraint(/*enforcement_literals=*/{}, times, deltas, present, 0,
                         size, &model);

  absl::btree_map<std::string, int> sequence_to_count;
  int num_solutions_found = 0;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    std::string parenthesis_sequence(size, '_');
    for (int i = 0; i < size; ++i) {
      if (model.Get(Value(present[i])) == 0) continue;
      const int v = model.Get(Value(vars[i]));
      parenthesis_sequence[v] = (i % 2 == 0) ? '(' : ')';
    }
    sequence_to_count[parenthesis_sequence]++;
    num_solutions_found++;

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // To help debug the code.
  for (const auto& entry : sequence_to_count) {
    LOG(INFO) << entry.first << " : " << entry.second;
  }
  LOG(INFO) << "decisions: " << model.GetOrCreate<SatSolver>()->num_branches();
  LOG(INFO) << "conflicts: " << model.GetOrCreate<SatSolver>()->num_failures();

  // Test that we have the right number of solutions.
  EXPECT_EQ(num_solutions_found, 184);
}

// Enumerate all fixed sequences of [-1, +1] with a partial sum >= 0 and <= 1.
TEST(ReservoirTest, VariableLevelChange) {
  Model model;
  const int size = 8;
  std::vector<AffineExpression> times(size);
  std::vector<AffineExpression> deltas(size);
  for (int i = 0; i < size; ++i) {
    times[i] = IntegerValue(i);
    deltas[i] = model.Add(NewIntegerVariable(-1, 1));
  }
  const Literal true_lit = model.GetOrCreate<TrivialLiterals>()->TrueLiteral();
  std::vector<Literal> all_true(size, true_lit);

  const int min_level = 0;
  const int max_level = 1;
  AddReservoirConstraint(/*enforcement_literals=*/{}, times, deltas, all_true,
                         min_level, max_level, &model);

  absl::btree_map<std::string, int> sequence_to_count;
  int num_solutions_found = 0;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Add the solution.
    // Test that it is a valid one.
    int sum = 0;
    std::vector<int> values;
    for (int i = 0; i < size; ++i) {
      values.push_back(integer_trail->LowerBound(deltas[i]).value());
      sum += values.back();
      EXPECT_GE(sum, min_level);
      EXPECT_LE(sum, max_level);
    }
    sequence_to_count[absl::StrJoin(values, ",")]++;
    num_solutions_found++;

    // Loop to the next solution.
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  // To help debug the code.
  for (const auto& entry : sequence_to_count) {
    LOG(INFO) << entry.first << " : " << entry.second;
  }
  LOG(INFO) << "decisions: " << model.GetOrCreate<SatSolver>()->num_branches();
  LOG(INFO) << "conflicts: " << model.GetOrCreate<SatSolver>()->num_failures();

  // Test that we have the right number of solutions.
  // For each subset of non-zero positions, the values are fixed, it must
  // be an alternating sequence starting at 1.
  EXPECT_EQ(num_solutions_found, 1 << size);
}

TEST(ReservoirTimeTablingTest, WithUnassignedEnforcementLiteral) {
  Model model;
  std::vector<AffineExpression> times(4);
  std::vector<AffineExpression> deltas(4);
  std::vector<Literal> presences(4);
  for (int i = 0; i < 4; ++i) {
    times.push_back(AffineExpression(i + 1));
    deltas.push_back(AffineExpression(i + 2));
    presences.push_back(model.GetOrCreate<TrivialLiterals>()->TrueLiteral());
  }
  const Literal b = Literal(model.Add(NewBooleanVariable()), true);
  // Always false if enforced (sum(deltas) = 2+3+4+5 > 10).
  model.TakeOwnership(new ReservoirTimeTabling({b}, times, deltas, presences,
                                               IntegerValue(10), &model));

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_TRUE(model.GetOrCreate<Trail>()->Assignment().LiteralIsFalse(b));
  EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->num_enqueues(), 0);
}

TEST(TimeTablingPerTaskTest, PruneDemandMaxCompulsoryTaskWithDemandMinZero) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  PrecedencesPropagator* precedences =
      model.GetOrCreate<PrecedencesPropagator>();
  IntervalsRepository* intervals = model.GetOrCreate<IntervalsRepository>();

  const int capacity = 3;
  const AffineExpression capacity_expr =
      AffineExpression(IntegerValue(capacity));

  // Task 0: fixed in [0, 10), duration 10, fixed demand 2.
  IntervalVariable t0 = model.Add(NewInterval(0, 10, 10));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t0).GreaterOrEqual(0), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t0).LowerOrEqual(10), {}, {}));

  // Task 1: start in [0, 2], duration 8, end in [8, 10].
  // Compulsory part is [2, 8).
  // Demand is variable d1 with domain [0, 3].
  IntervalVariable t1 = model.Add(NewInterval(0, 10, 8));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t1).GreaterOrEqual(0), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t1).LowerOrEqual(2), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t1).GreaterOrEqual(8), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t1).LowerOrEqual(10), {}, {}));

  IntegerVariable d1_var = model.Add(NewIntegerVariable(0, 3));

  std::vector<IntervalVariable> interval_vars = {t0, t1};
  std::vector<AffineExpression> demands = {AffineExpression(IntegerValue(2)),
                                           AffineExpression(d1_var)};

  EXPECT_TRUE(precedences->Propagate());

  SchedulingConstraintHelper* helper =
      intervals->GetOrCreateHelper(/*enforcement_literals=*/{}, interval_vars);
  SchedulingDemandHelper* demands_helper =
      model.TakeOwnership(new SchedulingDemandHelper(demands, helper, &model));

  TimeTablingPerTask timetabling(capacity_expr, helper, demands_helper, &model);
  timetabling.RegisterWith(model.GetOrCreate<GenericLiteralWatcher>());

  EXPECT_TRUE(timetabling.Propagate());
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());

  // During [2, 8), t0 has demand 2. Capacity is 3.
  // t1 is compulsory during [2, 8), so its demand cannot exceed 3 - 2 = 1.
  // DemandMax of d1 should be pruned from 3 to 1!
  EXPECT_EQ(integer_trail->LowerBound(d1_var), IntegerValue(0));
  EXPECT_EQ(integer_trail->UpperBound(d1_var), IntegerValue(1));
}

TEST(TimeTablingPerTaskTest,
     PruneDemandMaxCompulsoryTaskWithPositiveDemandMin) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  PrecedencesPropagator* precedences =
      model.GetOrCreate<PrecedencesPropagator>();
  IntervalsRepository* intervals = model.GetOrCreate<IntervalsRepository>();

  const int capacity = 3;
  const AffineExpression capacity_expr =
      AffineExpression(IntegerValue(capacity));

  // Task 0: fixed in [0, 10), duration 10, fixed demand 1.
  IntervalVariable t0 = model.Add(NewInterval(0, 10, 10));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t0).GreaterOrEqual(0), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t0).LowerOrEqual(10), {}, {}));

  // Task 1: start in [0, 2], duration 8, end in [8, 10].
  // Compulsory part is [2, 8). Demand is variable d1 with domain [1, 3].
  // Profile height on [2, 8) is 1 + 1 = 2 == capacity - DemandMin(t1), so
  // StartMin cannot be pushed, but DemandMax can still be pruned from 3 to 2.
  IntervalVariable t1 = model.Add(NewInterval(0, 10, 8));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t1).GreaterOrEqual(0), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->Start(t1).LowerOrEqual(2), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t1).GreaterOrEqual(8), {}, {}));
  EXPECT_TRUE(
      integer_trail->Enqueue(intervals->End(t1).LowerOrEqual(10), {}, {}));

  IntegerVariable d1_var = model.Add(NewIntegerVariable(1, 3));

  std::vector<IntervalVariable> interval_vars = {t0, t1};
  std::vector<AffineExpression> demands = {AffineExpression(IntegerValue(1)),
                                           AffineExpression(d1_var)};

  EXPECT_TRUE(precedences->Propagate());

  SchedulingConstraintHelper* helper =
      intervals->GetOrCreateHelper(/*enforcement_literals=*/{}, interval_vars);
  SchedulingDemandHelper* demands_helper =
      model.TakeOwnership(new SchedulingDemandHelper(demands, helper, &model));

  TimeTablingPerTask timetabling(capacity_expr, helper, demands_helper, &model);
  timetabling.RegisterWith(model.GetOrCreate<GenericLiteralWatcher>());

  EXPECT_TRUE(timetabling.Propagate());
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());

  EXPECT_EQ(integer_trail->UpperBound(d1_var), IntegerValue(2));
}

TEST(ReservoirTimeTablingTest, DownstreamPeakForcesOptionalAbsenceAndPresence) {
  // Event 0: optional positive (+4) at time in [0, 2] (or fixed at t=1).
  // Event 1: mandatory positive (+8) at fixed t=5.
  // Event 2: optional negative (-3) at fixed t=4.
  // Capacity = 10.
  // At t=5: without event 2, height is 8 <= 10 (event 2 not yet forced).
  // Wait: if event 1 has +12, then at t=5 without event 2 height is 12 > 10,
  // so event 2 (fixed t=4 < 5, start == end!) MUST be present, bringing height
  // at t=5 to 12 - 3 = 9. Then event 0 (+4, ub=2 <= 5) would raise t=5 to
  // 9 + 4 = 13 > 10, so event 0 MUST be absent!
  for (const bool fixed_pos_time : {false, true}) {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
    const Literal act_pos = Literal(model.Add(NewBooleanVariable()), true);
    const Literal act_neg = Literal(model.Add(NewBooleanVariable()), true);

    const AffineExpression t0 =
        fixed_pos_time ? AffineExpression(IntegerValue(1))
                       : AffineExpression(model.Add(NewIntegerVariable(0, 2)));
    const std::vector<AffineExpression> times = {
        t0, AffineExpression(IntegerValue(5)),
        AffineExpression(IntegerValue(4))};
    const std::vector<AffineExpression> deltas = {
        AffineExpression(IntegerValue(4)), AffineExpression(IntegerValue(12)),
        AffineExpression(IntegerValue(-3))};
    const std::vector<Literal> presences = {act_pos, true_lit, act_neg};

    model.TakeOwnership(new ReservoirTimeTabling(
        /*enforcement_literals=*/{}, times, deltas, presences, IntegerValue(10),
        &model));

    EXPECT_TRUE(sat_solver->Propagate());
    const VariablesAssignment& assignment =
        model.GetOrCreate<Trail>()->Assignment();
    EXPECT_TRUE(assignment.LiteralIsTrue(act_neg));
    EXPECT_TRUE(assignment.LiteralIsFalse(act_pos));
  }
}

TEST(ReservoirTimeTablingTest, PrunesVariableDemandUpperBoundAllSigns) {
  // Capacity = 10.
  // Event 0: mandatory, t=0, d0 in [0, 10] (min_d == 0).
  // Event 1: mandatory, t in [0, 3], d1 in [2, 10] (min_d > 0).
  // Event 2: mandatory, t in [0, 4], d2 in [-8, -1] (min_d < 0).
  // Event 3: mandatory, t=6, fixed d3 = +13.
  // Optimistic profile at t=6: d0_min(0) + d1_min(2) + d2_min(-8) + 13 = 7.
  // Slack at t=6 is 10 - 7 = 3.
  // Every event with ub(t) <= 6 gets d_e <= min_d + 3:
  //   d0 <= 0 + 3 = 3
  //   d1 <= 2 + 3 = 5
  //   d2 <= -8 + 3 = -5
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));

  const IntegerVariable d0 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable d1 = model.Add(NewIntegerVariable(2, 10));
  const IntegerVariable d2 = model.Add(NewIntegerVariable(-8, -1));
  const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable t2 = model.Add(NewIntegerVariable(0, 4));

  const std::vector<AffineExpression> times = {
      AffineExpression(IntegerValue(0)), AffineExpression(t1),
      AffineExpression(t2), AffineExpression(IntegerValue(6))};
  const std::vector<AffineExpression> deltas = {
      AffineExpression(d0), AffineExpression(d1), AffineExpression(d2),
      AffineExpression(IntegerValue(13))};
  const std::vector<Literal> presences = {true_lit, true_lit, true_lit,
                                          true_lit};

  model.TakeOwnership(new ReservoirTimeTabling(
      /*enforcement_literals=*/{}, times, deltas, presences, IntegerValue(10),
      &model));

  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->UpperBound(d0), IntegerValue(3));
  EXPECT_EQ(integer_trail->UpperBound(d1), IntegerValue(5));
  EXPECT_EQ(integer_trail->UpperBound(d2), IntegerValue(-5));
}

TEST(ReservoirTimeTablingTest, VariableDemandWakesOnTimeUbDecrease) {
  // Event 0: mandatory, t0 in [0, 10], d0 in [-3, 5].
  // Event 1: mandatory, t1 = 4, d1 = +8.
  // Event 2: mandatory, t2 = 8, d2 = -8.
  // Capacity = 10.
  // Initially ub(t0) = 10 > 8: at t=4 profile without e0 is 8 <= 10 (no time
  // push), and at t >= 10 profile without e0 is 0 (0 + 5 <= 10, no delta push).
  // Once we enqueue t0 <= 4, ub(t0) = 4 reaches the peak at t=4, so the watch
  // wakes the propagator and prunes d0 <= 10 - 8 = 2.
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));

  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable d0 = model.Add(NewIntegerVariable(-3, 5));

  const std::vector<AffineExpression> times = {
      AffineExpression(t0), AffineExpression(IntegerValue(4)),
      AffineExpression(IntegerValue(8))};
  const std::vector<AffineExpression> deltas = {
      AffineExpression(d0), AffineExpression(IntegerValue(8)),
      AffineExpression(IntegerValue(-8))};
  const std::vector<Literal> presences = {true_lit, true_lit, true_lit};

  model.TakeOwnership(new ReservoirTimeTabling(
      /*enforcement_literals=*/{}, times, deltas, presences, IntegerValue(10),
      &model));

  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->UpperBound(d0), IntegerValue(5));

  EXPECT_TRUE(
      integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(t0, 4), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->UpperBound(d0), IntegerValue(2));
}

TEST(ReservoirTimeTablingTest, NegativeVariableDemandChainsTimeAndDeltaPush) {
  // Event 0: mandatory, t0 in [0, 10], d0 in [-6, -1].
  // Event 1: mandatory, t1 = 4, d1 = +10.
  // Event 2: mandatory, t2 = 8, d2 = -10.
  // Capacity = 7.
  // TryToDecreaseMax pushes t0 <= 4, and TryToDecreaseDeltaMax immediately
  // follows with d0 <= 7 - 10 = -3.
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));

  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable d0 = model.Add(NewIntegerVariable(-6, -1));

  const std::vector<AffineExpression> times = {
      AffineExpression(t0), AffineExpression(IntegerValue(4)),
      AffineExpression(IntegerValue(8))};
  const std::vector<AffineExpression> deltas = {
      AffineExpression(d0), AffineExpression(IntegerValue(10)),
      AffineExpression(IntegerValue(-10))};
  const std::vector<Literal> presences = {true_lit, true_lit, true_lit};

  model.TakeOwnership(new ReservoirTimeTabling(
      /*enforcement_literals=*/{}, times, deltas, presences, IntegerValue(7),
      &model));

  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->UpperBound(t0), IntegerValue(4));
  EXPECT_EQ(integer_trail->UpperBound(d0), IntegerValue(-3));
}

TEST(ReservoirTimeTablingTest, VariableDemandExactSolutionCountUnderSearch) {
  // Exhaustively enumerate solutions of a small two-sided variable-demand +
  // optional reservoir and compare against brute-force truth.
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));

  const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable d0 = model.Add(NewIntegerVariable(0, 3));
  const IntegerVariable d1 = model.Add(NewIntegerVariable(-3, 0));
  const Literal a0 = Literal(model.Add(NewBooleanVariable()), true);
  const Literal a1 = Literal(model.Add(NewBooleanVariable()), true);

  // Fixed +2 at t=1 forces interactions with both sides [min_level=-1, max=3].
  AddReservoirConstraint(
      /*enforcement_literals=*/{},
      {AffineExpression(t0), AffineExpression(t1),
       AffineExpression(IntegerValue(1))},
      {AffineExpression(d0), AffineExpression(d1),
       AffineExpression(IntegerValue(2))},
      {a0, a1, true_lit}, /*min_level=*/-1, /*max_level=*/3, &model);

  int expected_solutions = 0;
  for (int vt0 = 0; vt0 <= 2; ++vt0) {
    for (int vt1 = 0; vt1 <= 2; ++vt1) {
      for (int vd0 = 0; vd0 <= 3; ++vd0) {
        for (int vd1 = -3; vd1 <= 0; ++vd1) {
          for (int va0 = 0; va0 <= 1; ++va0) {
            for (int va1 = 0; va1 <= 1; ++va1) {
              bool ok = true;
              for (int tau = 0; tau <= 2; ++tau) {
                int level = (1 <= tau ? 2 : 0) + (va0 && vt0 <= tau ? vd0 : 0) +
                            (va1 && vt1 <= tau ? vd1 : 0);
                if (level < -1 || level > 3) {
                  ok = false;
                  break;
                }
              }
              if (ok) ++expected_solutions;
            }
          }
        }
      }
    }
  }

  int found_solutions = 0;
  const std::vector<IntegerVariable> vars = {t0, t1, d0, d1};
  const std::vector<Literal> lits = {a0, a1};
  const VariablesAssignment& assignment =
      model.GetOrCreate<Trail>()->Assignment();
  while (SolveIntegerProblemWithLazyEncoding(&model) ==
         SatSolver::Status::FEASIBLE) {
    ++found_solutions;
    std::vector<Literal> clause;
    for (const IntegerVariable v : vars) {
      const IntegerValue val = integer_trail->LowerBound(v);
      clause.push_back(model.GetOrCreate<IntegerEncoder>()
                           ->GetOrCreateLiteralAssociatedToEquality(v, val)
                           .Negated());
    }
    for (const Literal lit : lits) {
      clause.push_back(assignment.LiteralIsTrue(lit) ? lit.Negated() : lit);
    }
    sat_solver->Backtrack(0);
    if (!sat_solver->AddProblemClause(clause)) break;
  }
  EXPECT_EQ(found_solutions, expected_solutions);
}

TEST(ReservoirTimeTablingTest, ActiveEventsAtMaxIntegerValueBoundary) {
  // 1. Mandatory positive event at kMaxIntegerValue must still trigger
  // conflict.
  {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
    model.TakeOwnership(new ReservoirTimeTabling(
        /*enforcement_literals=*/{},
        {AffineExpression(IntegerValue(0)), AffineExpression(kMaxIntegerValue)},
        {AffineExpression(IntegerValue(5)), AffineExpression(IntegerValue(6))},
        {true_lit, true_lit}, IntegerValue(10), &model));
    EXPECT_FALSE(sat_solver->Propagate());
  }

  // 2. Downstream peak at kMaxIntegerValue must force earlier optional positive
  // event absent.
  {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
    const Literal act_pos = Literal(model.Add(NewBooleanVariable()), true);
    model.TakeOwnership(new ReservoirTimeTabling(
        /*enforcement_literals=*/{},
        {AffineExpression(IntegerValue(0)), AffineExpression(kMaxIntegerValue)},
        {AffineExpression(IntegerValue(4)), AffineExpression(IntegerValue(8))},
        {act_pos, true_lit}, IntegerValue(10), &model));
    EXPECT_TRUE(sat_solver->Propagate());
    EXPECT_TRUE(
        model.GetOrCreate<Trail>()->Assignment().LiteralIsFalse(act_pos));
  }

  // 3. Optional negative event at kMaxIntegerValue must stay in the profile and
  // not be double-subtracted when height without it is <= capacity.
  {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
    const Literal act_neg = Literal(model.Add(NewBooleanVariable()), true);
    const IntegerVariable t_neg = model.Add(
        NewIntegerVariable(kMaxIntegerValue.value(), kMaxIntegerValue.value()));
    model.TakeOwnership(new ReservoirTimeTabling(
        /*enforcement_literals=*/{},
        {AffineExpression(IntegerValue(0)), AffineExpression(t_neg)},
        {AffineExpression(IntegerValue(10)),
         AffineExpression(IntegerValue(-5))},
        {true_lit, act_neg}, IntegerValue(10), &model));
    EXPECT_TRUE(sat_solver->Propagate());
    EXPECT_FALSE(
        model.GetOrCreate<Trail>()->Assignment().LiteralIsAssigned(act_neg));
  }
}

TEST(ReservoirTimeTablingTest,
     LazyAndMinimizedReasonsMatchBruteForceBothConflictResolutions) {
  // Stress-test lazy reasons + slack minimization under both legacy and new
  // integer conflict resolution on an enforced + optional + variable-demand
  // reservoir with multiple overlapping events and slack.
  for (const bool use_new_resolution : {false, true}) {
    Model model;
    model.GetOrCreate<SatParameters>()->set_use_new_integer_conflict_resolution(
        use_new_resolution);
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* integer_trail = model.GetOrCreate<IntegerTrail>();
    const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
    const Literal enf = Literal(model.Add(NewBooleanVariable()), true);

    const IntegerVariable t0 = model.Add(NewIntegerVariable(0, 3));
    const IntegerVariable t1 = model.Add(NewIntegerVariable(0, 3));
    const IntegerVariable t2 = model.Add(NewIntegerVariable(0, 3));
    const IntegerVariable d0 = model.Add(NewIntegerVariable(-1, 3));
    const IntegerVariable d1 = model.Add(NewIntegerVariable(1, 3));
    const Literal a2 = Literal(model.Add(NewBooleanVariable()), true);

    AddReservoirConstraint(
        {enf},
        {AffineExpression(t0), AffineExpression(t1), AffineExpression(t2),
         AffineExpression(IntegerValue(1))},
        {AffineExpression(d0), AffineExpression(d1),
         AffineExpression(IntegerValue(-3)), AffineExpression(IntegerValue(2))},
        {true_lit, true_lit, a2, true_lit}, /*min_level=*/-2, /*max_level=*/3,
        &model);

    // Count solutions when enf == true.
    EXPECT_TRUE(sat_solver->AddUnitClause(enf));

    int expected = 0;
    for (int vt0 = 0; vt0 <= 3; ++vt0) {
      for (int vt1 = 0; vt1 <= 3; ++vt1) {
        for (int vt2 = 0; vt2 <= 3; ++vt2) {
          for (int vd0 = -1; vd0 <= 3; ++vd0) {
            for (int vd1 = 1; vd1 <= 3; ++vd1) {
              for (int va2 = 0; va2 <= 1; ++va2) {
                bool ok = true;
                for (int tau = 0; tau <= 3; ++tau) {
                  const int lvl =
                      (vt0 <= tau ? vd0 : 0) + (vt1 <= tau ? vd1 : 0) +
                      (va2 && vt2 <= tau ? -3 : 0) + (1 <= tau ? 2 : 0);
                  if (lvl < -2 || lvl > 3) {
                    ok = false;
                    break;
                  }
                }
                if (ok) ++expected;
              }
            }
          }
        }
      }
    }

    int found = 0;
    const std::vector<IntegerVariable> vars = {t0, t1, t2, d0, d1};
    const VariablesAssignment& assignment =
        model.GetOrCreate<Trail>()->Assignment();
    while (SolveIntegerProblemWithLazyEncoding(&model) ==
           SatSolver::Status::FEASIBLE) {
      ++found;
      std::vector<Literal> clause;
      for (const IntegerVariable v : vars) {
        const IntegerValue val = integer_trail->LowerBound(v);
        clause.push_back(model.GetOrCreate<IntegerEncoder>()
                             ->GetOrCreateLiteralAssociatedToEquality(v, val)
                             .Negated());
      }
      clause.push_back(assignment.LiteralIsTrue(a2) ? a2.Negated() : a2);
      sat_solver->Backtrack(0);
      if (!sat_solver->AddProblemClause(clause)) break;
    }
    EXPECT_EQ(found, expected) << "use_new_resolution=" << use_new_resolution;
  }
}

TEST(ReservoirTimeTablingTest,
     LowerBoundBeforeHandlesUnlinkedAssociatedLiteralAndLevelZeroBounds) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* trail = model.GetOrCreate<Trail>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();
  integer_trail->UseNewConflictResolution();

  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const Literal b_dec1 = Literal(model.Add(NewBooleanVariable()), true);
  const Literal b_x_ge_5 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(x, 5));
  const Literal b_dec2 = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->Propagate());

  // Enter level 1 so IntegerTrail is past root level.
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b_dec1));
  ASSERT_EQ(trail->CurrentDecisionLevel(), 1);

  // Enqueue b_x_ge_5 at bool_index B0 and b_dec2 at B0 + 1 without running
  // IntegerTrail::Propagate(), then push weaker bound x >= 2 at bool_index
  // B0 + 2 before capturing `source_index`.
  EXPECT_TRUE(integer_trail->EnqueueLiteral(b_x_ge_5, {b_dec1.Negated()}, {}));
  EXPECT_TRUE(integer_trail->EnqueueLiteral(b_dec2, {b_dec1.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 2),
                                     {b_dec2.Negated()}, {}));

  const GlobalTrailIndex source_index{
      .level = trail->CurrentDecisionLevel(),
      .bool_index = trail->Index(),
      .integer_index = integer_trail->Index(),
  };

  // Push y >= 1 AFTER `source_index` at the exact same (level, bool_index).
  EXPECT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(y, 1),
                                     {b_dec2.Negated()}, {}));

  // Propagating b_x_ge_5 calls EnqueueAssociatedIntegerLiteral(x >= 5), which
  // unlinks x >= 2 and appends x >= 5 at a higher integer_trail_index with an
  // earlier GlobalTrailIndex (level 1, bool_index = B0 + 1 < B0 + 2).
  EXPECT_TRUE(sat_solver->Propagate());

  EXPECT_EQ(integer_trail->LowerBoundBefore(x, source_index), IntegerValue(5));
  EXPECT_EQ(integer_trail->LowerBoundBefore(y, source_index), IntegerValue(0));

  // Level-zero / out-of-range source indices safely return the level-0 bound.
  EXPECT_EQ(integer_trail->LowerBoundBefore(x, GlobalTrailIndex{0, 0, 0}),
            IntegerValue(0));
  EXPECT_EQ(integer_trail->LowerBoundBefore(x, GlobalTrailIndex{0, 0, -1}),
            IntegerValue(0));
}

TEST(ReservoirTimeTablingTest,
     StaleProfileIndexNotReadAfterBacktrackAndMidPassActivation) {
  // Regression test: an optional positive event `e4` is placed at a large
  // profile index in branch 1, then becomes inactive in a smaller profile in
  // branch 2, and is activated mid-pass by an earlier negative event sharing
  // the same presence literal `shared_p`. Its lookup must not read stale
  // rectangles past `profile_.size()`.
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const Literal true_lit = Literal(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->AddUnitClause(true_lit));
  const Literal shared_p = Literal(model.Add(NewBooleanVariable()), true);
  const Literal p_big = Literal(model.Add(NewBooleanVariable()), true);
  const Literal p_spike = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable t4 = model.Add(NewIntegerVariable(0, 8));

  const std::vector<AffineExpression> times = {
      AffineExpression(IntegerValue(1)),
      AffineExpression(IntegerValue(2)),
      AffineExpression(IntegerValue(3)),
      AffineExpression(IntegerValue(4)),
      AffineExpression(t4),
      AffineExpression(IntegerValue(5)),
      AffineExpression(IntegerValue(6))};
  const std::vector<AffineExpression> deltas = {
      AffineExpression(IntegerValue(-6)), AffineExpression(IntegerValue(1)),
      AffineExpression(IntegerValue(1)),  AffineExpression(IntegerValue(1)),
      AffineExpression(IntegerValue(5)),  AffineExpression(IntegerValue(12)),
      AffineExpression(IntegerValue(-5))};
  const std::vector<Literal> presences = {shared_p, p_big,   p_big,   p_big,
                                          shared_p, p_spike, true_lit};

  model.TakeOwnership(new ReservoirTimeTabling(
      /*enforcement_literals=*/{}, times, deltas, presences, IntegerValue(10),
      &model));
  EXPECT_TRUE(sat_solver->Propagate());

  // Branch 1: build a large profile (size 8) placing e4 at index 6 (start=8).
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p_big));
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(shared_p));
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p_spike.Negated()));
  EXPECT_EQ(integer_trail->LowerBound(t4), IntegerValue(0));

  // Backtrack to level 0, then Branch 2: smaller profile (size 5) where e4 is
  // initially inactive, then e0 forces `shared_p = true` mid-pass.
  sat_solver->Backtrack(0);
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(p_spike));
  EXPECT_TRUE(model.GetOrCreate<Trail>()->Assignment().LiteralIsTrue(shared_p));
  EXPECT_EQ(integer_trail->LowerBound(t4), IntegerValue(6));
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
