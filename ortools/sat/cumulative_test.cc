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

#include "ortools/sat/cumulative.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/random/seed_sequences.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "gtest/gtest.h"
#include "ortools/base/log_severity.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/model.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// RcpspInstance contains the data to define an instance of the Resource
// Constrained Project Scheduling Problem (RCPSP). We only consider a restricted
// variant of the RCPSP which is the problem of scheduling a set of
// non-preemptive tasks that consume a given quantity of a resource without
// exceeding the resource's capacity. We assume that the duration of a task, its
// demand, and the resource capacity are fixed.
struct RcpspInstance {
  RcpspInstance() : capacity(0), min_start(0), max_end(0) {}
  std::vector<int64_t> durations;
  std::vector<bool> optional;
  std::vector<int64_t> demands;
  int64_t capacity;
  int64_t min_start;
  int64_t max_end;
  std::string DebugString() const {
    std::string result = "RcpspInstance {\n";
    result += " demands:   {" + absl::StrJoin(demands, ", ") + "}\n";
    result += " durations: {" + absl::StrJoin(durations, ", ") + "}\n";
    result += " optional:  {" + absl::StrJoin(optional, ", ") + "}\n";
    result += " min_start: " + absl::StrCat(min_start) + "\n";
    result += " max_end:   " + absl::StrCat(max_end) + "\n";
    result += " capacity:  " + absl::StrCat(capacity) + "\n}";
    return result;
  }
};

// Generates a random RcpspInstance with num_tasks tasks such that:
// - the duration of a task is a fixed random number in
//   [min_duration, max_duration];
// - tasks can be optional if enable_optional is true;
// - the demand of a task is a fixed random number in [min_demand, max_demand];
// - the resource capacity is a fixed random number in
//   [max_demand - 1, max_capacity]. This allows the capacity to be lower than
//   the highest demand to generate trivially infeasible instances.
// - the energy (i.e. surface) of the resource is 120% of the total energy of
//   the tasks. This allows the generation of infeasible instances.
RcpspInstance GenerateRandomInstance(int num_tasks, int min_duration,
                                     int max_duration, int min_demand,
                                     int max_demand, int max_capacity,
                                     int min_start, bool enable_optional) {
  absl::BitGen random;
  RcpspInstance instance;
  int energy = 0;

  // Generate task demands and durations.
  int max_of_all_durations = 0;
  for (int t = 0; t < num_tasks; ++t) {
    const int duration = absl::Uniform(random, min_duration, max_duration + 1);
    const int demand = absl::Uniform(random, min_demand, max_demand + 1);
    energy += duration * demand;
    max_of_all_durations = std::max(max_of_all_durations, duration);
    instance.durations.push_back(duration);
    instance.demands.push_back(demand);
    instance.optional.push_back(enable_optional &&
                                absl::Bernoulli(random, 0.5));
  }

  // Generate the resource capacity.
  instance.capacity = absl::Uniform(random, max_demand, max_capacity + 1);

  // Generate the time window.
  instance.min_start = min_start;
  instance.max_end =
      min_start +
      std::max(static_cast<int>(std::round(energy * 1.2 / instance.capacity)),
               max_of_all_durations);
  return instance;
}

template <class Cumulative>
int CountAllSolutions(const RcpspInstance& instance, SatParameters parameters,
                      const Cumulative& cumulative) {
  Model model;
  parameters.set_use_disjunctive_constraint_in_cumulative(false);
  model.GetOrCreate<SatSolver>()->SetParameters(parameters);

  DCHECK_EQ(instance.demands.size(), instance.durations.size());
  DCHECK_LE(instance.min_start, instance.max_end);

  const int num_tasks = instance.demands.size();
  std::vector<IntervalVariable> intervals(num_tasks);
  std::vector<AffineExpression> demands(num_tasks);
  const AffineExpression capacity = IntegerValue(instance.capacity);

  for (int t = 0; t < num_tasks; ++t) {
    if (instance.optional[t]) {
      const Literal is_present = Literal(model.Add(NewBooleanVariable()), true);
      intervals[t] =
          model.Add(NewOptionalInterval(instance.min_start, instance.max_end,
                                        instance.durations[t], is_present));
    } else {
      intervals[t] = model.Add(NewInterval(instance.min_start, instance.max_end,
                                           instance.durations[t]));
    }
    demands[t] = IntegerValue(instance.demands[t]);
  }

  cumulative(/*enforcement_literals=*/{}, intervals, demands, capacity, &model,
             nullptr);

  // Make sure that every Boolean variable is considered as a decision variable
  // to be fixed.
  if (parameters.search_branching() == SatParameters::FIXED_SEARCH) {
    SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
    for (int i = 0; i < sat_solver->NumVariables(); ++i) {
      model.Add(
          NewIntegerVariableFromLiteral(Literal(BooleanVariable(i), true)));
    }
  }

  int num_solutions_found = 0;
  // Loop until there is no remaining solution to find.
  while (true) {
    // Try to find a solution.
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    // Leave the loop if there is no solution left.
    if (status != SatSolver::Status::FEASIBLE) break;
    num_solutions_found++;
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }

  return num_solutions_found;
}

TEST(CumulativeTimeDecompositionTest, AllPermutations) {
  RcpspInstance instance;
  instance.demands = {1, 1, 1, 1, 1};
  instance.durations = {1, 1, 1, 1, 1};
  instance.optional = {false, false, false, false, false};
  instance.capacity = 1;
  instance.min_start = 0;
  instance.max_end = 5;
  ASSERT_EQ(120,
            CountAllSolutions(instance, {}, AddCumulativeTimeDecomposition));
}

TEST(CumulativeTimeDecompositionTest, FindAll) {
  RcpspInstance instance;
  instance.demands = {1, 1, 1, 1, 4, 4};
  instance.durations = {1, 2, 3, 3, 3, 3};
  instance.optional = {false, false, false, false, false, false};
  instance.capacity = 4;
  instance.min_start = 0;
  instance.max_end = 11;
  ASSERT_EQ(2040,
            CountAllSolutions(instance, {}, AddCumulativeTimeDecomposition));
  ASSERT_EQ(2040, CountAllSolutions(instance, {}, AddCumulativeUsingReservoir));
}

TEST(CumulativeTimeDecompositionTest, OptionalTasks1) {
  RcpspInstance instance;
  instance.demands = {3, 3, 3};
  instance.durations = {1, 1, 1};
  instance.optional = {true, true, true};
  instance.capacity = 7;
  instance.min_start = 0;
  instance.max_end = 2;
  ASSERT_EQ(25, CountAllSolutions(instance, {}, AddCumulative));
  ASSERT_EQ(25, CountAllSolutions(instance, {}, AddCumulativeUsingReservoir));
}

// Up to two tasks can be scheduled at the same time.
TEST(CumulativeTimeDecompositionTest, OptionalTasks2) {
  RcpspInstance instance;
  instance.demands = {3, 3, 3};
  instance.durations = {3, 3, 3};
  instance.optional = {true, true, true};
  instance.capacity = 7;
  instance.min_start = 0;
  instance.max_end = 3;
  ASSERT_EQ(7, CountAllSolutions(instance, {}, AddCumulativeTimeDecomposition));
  ASSERT_EQ(7, CountAllSolutions(instance, {}, AddCumulativeUsingReservoir));
}

TEST(CumulativeTimeDecompositionTest, RegressionTest1) {
  RcpspInstance instance;
  instance.demands = {5, 4, 1};
  instance.durations = {1, 1, 2};
  instance.optional = {false, false, false};
  instance.capacity = 5;
  instance.min_start = 0;
  instance.max_end = 2;
  ASSERT_EQ(0, CountAllSolutions(instance, {}, AddCumulativeTimeDecomposition));
}

// Cumulative was pruning too many solutions on that instance.
TEST(CumulativeTimeDecompositionTest, RegressionTest2) {
  SatParameters parameters;
  parameters.set_use_overload_checker_in_cumulative(false);
  parameters.set_use_timetable_edge_finding_in_cumulative(false);
  RcpspInstance instance;
  instance.demands = {4, 4, 3};
  instance.durations = {2, 2, 3};
  instance.optional = {true, true, true};
  instance.capacity = 6;
  instance.min_start = 0;
  instance.max_end = 5;
  ASSERT_EQ(22, CountAllSolutions(instance, parameters,
                                  AddCumulativeTimeDecomposition));
}

bool CheckCumulative(const SatParameters& parameters,
                     const RcpspInstance& instance) {
  const int64_t num_solutions_ref =
      CountAllSolutions(instance, parameters, AddCumulativeTimeDecomposition);
  const int64_t num_solutions_test =
      CountAllSolutions(instance, parameters, AddCumulative);
  if (num_solutions_ref != num_solutions_test) {
    LOG(INFO) << "Want: " << num_solutions_ref
              << " solutions, got: " << num_solutions_test << " solutions.";
    LOG(INFO) << instance.DebugString();
    return false;
  }
  const int64_t num_solutions_reservoir =
      CountAllSolutions(instance, parameters, AddCumulativeUsingReservoir);
  if (num_solutions_ref != num_solutions_reservoir) {
    LOG(INFO) << "Want: " << num_solutions_ref
              << " solutions, got: " << num_solutions_reservoir
              << " solutions.";
    LOG(INFO) << instance.DebugString();
    return false;
  }
  return true;
}

// Checks that the cumulative constraint performs trivial propagation by
// updating the capacity and demand variables.
TEST(CumulativeTest, CapacityAndDemand) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  const IntervalVariable interval = model.Add(NewInterval(-1000, 1000, 1));
  const IntegerVariable demand = model.Add(NewIntegerVariable(5, 15));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(0, 10));
  const IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  AddCumulative(/*enforcement_literals=*/{}, {interval},
                {AffineExpression(demand)}, AffineExpression(capacity), &model);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_EQ(integer_trail->LowerBound(capacity), 5);
  ASSERT_EQ(integer_trail->UpperBound(capacity), 10);
  ASSERT_EQ(integer_trail->LowerBound(demand), 5);
  ASSERT_EQ(integer_trail->UpperBound(demand), 10);
}

// Checks that the cumulative constraint adapts the demand of the task to
// prevent the capacity overload.
TEST(CumulativeTest, CapacityAndZeroDemand) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  const IntegerVariable start = model.Add(NewIntegerVariable(-1000, 1000));
  const IntegerVariable size = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable end = model.Add(NewIntegerVariable(-1000, 1000));
  const IntervalVariable interval = model.Add(NewInterval(start, end, size));
  const IntegerVariable demand = model.Add(NewIntegerVariable(11, 15));
  const IntegerVariable capacity = model.Add(NewIntegerVariable(0, 10));
  const IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  AddCumulative(/*enforcement_literals=*/{}, {interval},
                {AffineExpression(demand)}, AffineExpression(capacity), &model);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_EQ(integer_trail->LowerBound(capacity), 0);
  ASSERT_EQ(integer_trail->UpperBound(capacity), 10);
  ASSERT_EQ(integer_trail->LowerBound(demand), 11);
  ASSERT_EQ(integer_trail->UpperBound(demand), 15);
  ASSERT_EQ(integer_trail->UpperBound(size), 0);
}

// Checks that the cumulative constraint removes the task to prevent the
// capacity overload.
TEST(CumulativeTest, CapacityAndOptionalTask) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  const Literal l = Literal(model.Add(NewBooleanVariable()), true);
  const IntervalVariable interval =
      model.Add(NewOptionalInterval(-1000, 1000, 1, l));
  const IntegerVariable demand = model.Add(ConstantIntegerVariable(15));
  const IntegerVariable capacity = model.Add(ConstantIntegerVariable(10));
  AddCumulative(/*enforcement_literals=*/{}, {interval},
                {AffineExpression(demand)}, AffineExpression(capacity), &model);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_FALSE(model.Get(Value(l)));
}

// Cumulative was pruning too many solutions on that instance.
TEST(CumulativeTest, RegressionTest1) {
  SatParameters parameters;
  parameters.set_use_overload_checker_in_cumulative(false);
  parameters.set_use_timetable_edge_finding_in_cumulative(false);
  RcpspInstance instance;
  instance.demands = {4, 4, 3};
  instance.durations = {2, 2, 3};
  instance.optional = {true, true, true};
  instance.capacity = 6;
  instance.min_start = 0;
  instance.max_end = 5;
  ASSERT_EQ(22, CountAllSolutions(instance, parameters, AddCumulative));
}

// Cumulative was pruning too many solutions on that instance.
TEST(CumulativeTest, RegressionTest2) {
  SatParameters parameters;
  parameters.set_use_overload_checker_in_cumulative(false);
  parameters.set_use_timetable_edge_finding_in_cumulative(false);
  RcpspInstance instance;
  instance.demands = {5, 4};
  instance.durations = {4, 4};
  instance.optional = {true, true};
  instance.capacity = 6;
  instance.min_start = 0;
  instance.max_end = 7;
  ASSERT_EQ(9, CountAllSolutions(instance, parameters, AddCumulative));
}

// ========================================================================
// All the tests below check that the cumulative propagator finds the exact
// same number of solutions as its time point decomposition.
// ========================================================================

// Param1: Number of tasks.
// Param3: Enable overload checking.
// Param4: Enable timetable edge finding.
typedef ::testing::tuple<int, bool, bool> CumulativeTestParams;

class RandomCumulativeTest
    : public ::testing::TestWithParam<CumulativeTestParams> {
 protected:
  int GetNumTasks() { return ::testing::get<0>(GetParam()); }

  SatParameters GetSatParameters() {
    SatParameters parameters;
    parameters.set_use_disjunctive_constraint_in_cumulative(false);
    parameters.set_use_overload_checker_in_cumulative(
        ::testing::get<1>(GetParam()));
    parameters.set_use_timetable_edge_finding_in_cumulative(
        ::testing::get<2>(GetParam()));
    return parameters;
  }
};

class FastRandomCumulativeTest : public RandomCumulativeTest {};
class SlowRandomCumulativeTest : public RandomCumulativeTest {};

TEST_P(FastRandomCumulativeTest, FindAll) {
  ASSERT_TRUE(CheckCumulative(
      GetSatParameters(),
      GenerateRandomInstance(GetNumTasks(), 1, 4, 1, 5, 7, 0, false)));
}

TEST_P(FastRandomCumulativeTest, FindAllNegativeTime) {
  ASSERT_TRUE(CheckCumulative(
      GetSatParameters(),
      GenerateRandomInstance(GetNumTasks(), 1, 4, 1, 5, 7, -100, false)));
}

TEST_P(SlowRandomCumulativeTest, FindAllZeroDuration) {
  ASSERT_TRUE(CheckCumulative(
      GetSatParameters(),
      GenerateRandomInstance(GetNumTasks(), 0, 4, 1, 5, 7, 0, false)));
}

TEST_P(SlowRandomCumulativeTest, FindAllZeroDemand) {
  ASSERT_TRUE(CheckCumulative(
      GetSatParameters(),
      GenerateRandomInstance(GetNumTasks(), 1, 4, 0, 5, 7, 0, false)));
}

TEST_P(SlowRandomCumulativeTest, FindAllOptionalTasks) {
  ASSERT_TRUE(CheckCumulative(
      GetSatParameters(),
      GenerateRandomInstance(GetNumTasks(), 1, 4, 0, 5, 7, 0, true)));
}

INSTANTIATE_TEST_SUITE_P(
    All, FastRandomCumulativeTest,
    ::testing::Combine(::testing::Range(3, DEBUG_MODE ? 4 : 6),
                       ::testing::Bool(), ::testing::Bool()));

INSTANTIATE_TEST_SUITE_P(
    All, SlowRandomCumulativeTest,
    ::testing::Combine(::testing::Range(3, DEBUG_MODE ? 4 : 5),
                       ::testing::Bool(), ::testing::Bool()));

TEST(CumulativeTest, OptionalIntervalWithNegativeSizeMin) {
  Model model;
  const Literal is_present = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable y = model.Add(NewIntegerVariable(-1, 1));
  AddImplication({is_present}, IntegerLiteral::GreaterOrEqual(y, 0), &model);

  auto* repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable a = model.Add(NewInterval(-1, 1, 2));
  const IntervalVariable z = repo->CreateInterval(
      AffineExpression(IntegerValue(0)), AffineExpression(y),
      AffineExpression(y), is_present.Index());

  model.GetOrCreate<SatParameters>()
      ->set_use_disjunctive_constraint_in_cumulative(true);
  AddCumulative(/*enforcement_literals=*/{}, {a, z},
                {IntegerValue(1), IntegerValue(3)}, IntegerValue(2), &model);

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->AddUnitClause(is_present));
  EXPECT_EQ(SolveIntegerProblemWithLazyEncoding(&model),
            SatSolver::Status::FEASIBLE);
  EXPECT_EQ(model.Get(Value(y)), 0);
}

TEST(CumulativeTest, LiftsOrderedChainIntoDisjunctiveClique) {
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_use_disjunctive_constraint_in_cumulative(true);
  const IntervalVariable heavy = model.Add(NewInterval(0, 9, 4));
  const IntervalVariable first = model.Add(NewInterval(0, 9, 3));
  const IntervalVariable second = model.Add(NewInterval(0, 9, 3));

  auto* const repo = model.GetOrCreate<IntervalsRepository>();
  const auto [expr, ub] = EncodeDifferenceLowerThan(
      repo->End(first), repo->Start(second), IntegerValue(0));
  model.GetOrCreate<RootLevelLinear2Bounds>()->AddUpperBound(expr, ub);

  // Total energy is 4*3 + 3*2 + 3*2 = 24 <= 4*9 = 36 and no task has a
  // mandatory part, so root UNSAT (4 + 3 + 3 = 10 > 9) requires lifting both
  // `first` and `second` alongside `heavy`.
  AddCumulative(/*enforcement_literals=*/{}, {heavy, first, second},
                {IntegerValue(3), IntegerValue(2), IntegerValue(2)},
                IntegerValue(4), &model);

  ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
  EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 3);
  EXPECT_FALSE(model.GetOrCreate<SatSolver>()->FinishPropagation());
}

TEST(CumulativeTest, SkipsAlreadyOrderedLiftCandidateAndRedundantClique) {
  {
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_use_disjunctive_constraint_in_cumulative(true);
    const IntervalVariable heavy = model.Add(NewInterval(0, 20, 4));
    const IntervalVariable ordered_big = model.Add(NewInterval(0, 20, 6));
    const IntervalVariable unordered_small = model.Add(NewInterval(0, 20, 2));
    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    const auto [expr, ub] = EncodeDifferenceLowerThan(
        repo->End(ordered_big), repo->Start(heavy), IntegerValue(0));
    model.GetOrCreate<RootLevelLinear2Bounds>()->AddUpperBound(expr, ub);

    AddCumulative(/*enforcement_literals=*/{},
                  {heavy, ordered_big, unordered_small},
                  {IntegerValue(3), IntegerValue(2), IntegerValue(2)},
                  IntegerValue(4), &model);

    ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
    SchedulingConstraintHelper* const helper = repo->AllDisjunctiveHelpers()[0];
    ASSERT_EQ(helper->NumTasks(), 2);
    EXPECT_EQ(helper->Starts()[0], repo->Start(heavy));
    EXPECT_EQ(helper->Starts()[1], repo->Start(unordered_small));
  }
  {
    // Both heavy tasks are already ordered at level zero -> no disjunctive.
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_use_disjunctive_constraint_in_cumulative(true);
    const IntervalVariable a = model.Add(NewInterval(0, 20, 4));
    const IntervalVariable b = model.Add(NewInterval(0, 20, 4));
    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    const auto [expr, ub] = EncodeDifferenceLowerThan(
        repo->End(a), repo->Start(b), IntegerValue(0));
    model.GetOrCreate<RootLevelLinear2Bounds>()->AddUpperBound(expr, ub);

    AddCumulative(/*enforcement_literals=*/{}, {a, b},
                  {IntegerValue(3), IntegerValue(3)}, IntegerValue(4), &model);
    EXPECT_TRUE(repo->AllDisjunctiveHelpers().empty());
  }
  {
    // Duplicate interval in core must still be rejected via AddDisjunctive().
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_use_disjunctive_constraint_in_cumulative(true);
    const Literal present = Literal(model.Add(NewBooleanVariable()), true);
    const IntervalVariable dup =
        model.Add(NewOptionalInterval(0, 10, 3, present));
    AddCumulative(/*enforcement_literals=*/{}, {dup, dup},
                  {IntegerValue(3), IntegerValue(3)}, IntegerValue(4), &model);
    EXPECT_TRUE(model.GetOrCreate<SatSolver>()->FinishPropagation());
    EXPECT_TRUE(
        model.GetOrCreate<SatSolver>()->Assignment().LiteralIsFalse(present));
  }
}

TEST(CumulativeTest, LoadCpModelBuildsTransitivePrecedencesBeforeCumulative) {
  CpModelBuilder cp_model;
  const IntVar s_heavy = cp_model.NewIntVar({0, 5});
  const IntVar s_a = cp_model.NewIntVar({0, 6});
  const IntVar mid = cp_model.NewIntVar({0, 9});
  const IntVar s_b = cp_model.NewIntVar({0, 6});
  const IntervalVar heavy = cp_model.NewFixedSizeIntervalVar(s_heavy, 4);
  const IntervalVar a = cp_model.NewFixedSizeIntervalVar(s_a, 3);
  const IntervalVar b = cp_model.NewFixedSizeIntervalVar(s_b, 3);

  // Place cumulative before the 2-hop precedence a -> mid -> b.
  auto cumul = cp_model.AddCumulative(4);
  cumul.AddDemand(heavy, 3);
  cumul.AddDemand(a, 2);
  cumul.AddDemand(b, 2);
  cp_model.AddLessOrEqual(s_a + 3, mid);
  cp_model.AddLessOrEqual(mid, s_b);

  const CpModelProto proto = cp_model.Build();
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_use_disjunctive_constraint_in_cumulative(true);
  LoadCpModel(proto, &model);

  auto* const repo = model.GetOrCreate<IntervalsRepository>();
  ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
  EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 3);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->ModelIsUnsat() ||
              !model.GetOrCreate<SatSolver>()->FinishPropagation());
}

TEST(CumulativeTest, WorkLimitZeroFallsBackToSingleLift) {
  Model model;
  SatParameters* const params = model.GetOrCreate<SatParameters>();
  params->set_use_disjunctive_constraint_in_cumulative(true);
  params->set_transitive_precedences_work_limit(0);
  const IntervalVariable heavy = model.Add(NewInterval(0, 20, 4));
  const IntervalVariable lift = model.Add(NewInterval(0, 20, 5));
  AddCumulative(/*enforcement_literals=*/{}, {heavy, lift},
                {IntegerValue(3), IntegerValue(2)}, IntegerValue(4), &model);
  auto* const repo = model.GetOrCreate<IntervalsRepository>();
  ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
  EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 2);
}

TEST(CumulativeTest, LiftsLargestUnorderedCandidateFirst) {
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_use_disjunctive_constraint_in_cumulative(true);
  const IntervalVariable heavy = model.Add(NewInterval(0, 20, 4));
  const IntervalVariable small = model.Add(NewInterval(0, 20, 2));
  const IntervalVariable large = model.Add(NewInterval(0, 20, 5));
  auto* const repo = model.GetOrCreate<IntervalsRepository>();

  // `small` appears before `large`, but `large` must be lifted first because it
  // has the larger minimum size.
  AddCumulative(/*enforcement_literals=*/{}, {heavy, small, large},
                {IntegerValue(3), IntegerValue(2), IntegerValue(2)},
                IntegerValue(4), &model);

  ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
  SchedulingConstraintHelper* const helper = repo->AllDisjunctiveHelpers()[0];
  ASSERT_EQ(helper->NumTasks(), 2);
  EXPECT_EQ(helper->Starts()[0], repo->Start(heavy));
  EXPECT_EQ(helper->Starts()[1], repo->Start(large));
}

TEST(CumulativeTest, WorkLimitStopsLiftingAndIsSharedAcrossCumulatives) {
  {
    Model model;
    SatParameters* const params = model.GetOrCreate<SatParameters>();
    params->set_use_disjunctive_constraint_in_cumulative(true);
    params->set_transitive_precedences_work_limit(1);
    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    auto* const root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
    TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
    const double dtime_before = time_limit->GetElapsedDeterministicTime();

    const IntervalVariable heavy1 = model.Add(NewInterval(0, 20, 4));
    const IntervalVariable a = model.Add(NewInterval(0, 20, 3));
    const IntervalVariable b = model.Add(NewInterval(0, 20, 2));
    const auto [expr1, ub1] = EncodeDifferenceLowerThan(
        repo->End(a), repo->Start(b), IntegerValue(0));
    root_bounds->AddUpperBound(expr1, ub1);
    AddCumulative(/*enforcement_literals=*/{}, {heavy1, a, b},
                  {IntegerValue(3), IntegerValue(2), IntegerValue(2)},
                  IntegerValue(4), &model);

    ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
    EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 2);
    EXPECT_GT(time_limit->GetElapsedDeterministicTime(), dtime_before);

    // The second cumulative shares the exhausted budget and falls back to a
    // single lift instead of lifting the ordered pair (c, d).
    const IntervalVariable heavy2 = model.Add(NewInterval(0, 20, 4));
    const IntervalVariable c = model.Add(NewInterval(0, 20, 3));
    const IntervalVariable d = model.Add(NewInterval(0, 20, 2));
    const auto [expr2, ub2] = EncodeDifferenceLowerThan(
        repo->End(c), repo->Start(d), IntegerValue(0));
    root_bounds->AddUpperBound(expr2, ub2);
    AddCumulative(/*enforcement_literals=*/{}, {heavy2, c, d},
                  {IntegerValue(3), IntegerValue(2), IntegerValue(2)},
                  IntegerValue(4), &model);

    ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 2);
    EXPECT_EQ(repo->AllDisjunctiveHelpers()[1]->NumTasks(), 2);
  }
  {
    Model model;
    SatParameters* const params = model.GetOrCreate<SatParameters>();
    params->set_use_disjunctive_constraint_in_cumulative(true);
    params->set_max_deterministic_time(0.5);
    TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
    time_limit->ResetLimitFromParameters(*params);
    time_limit->AdvanceDeterministicTime(1.0);
    ASSERT_TRUE(time_limit->LimitReached());
    const IntervalVariable heavy = model.Add(NewInterval(0, 20, 4));
    const IntervalVariable lift = model.Add(NewInterval(0, 20, 5));
    AddCumulative(/*enforcement_literals=*/{}, {heavy, lift},
                  {IntegerValue(3), IntegerValue(2)}, IntegerValue(4), &model);
    EXPECT_TRUE(model.GetOrCreate<IntervalsRepository>()
                    ->AllDisjunctiveHelpers()
                    .empty());
  }
  {
    // The fallback loop in CollectUnitCoeffCliquePrecedences() must still
    // charge skipped iterations (self-pair and constant start) to the shared
    // budget and deterministic timer.
    Model model;
    SatParameters* const params = model.GetOrCreate<SatParameters>();
    params->set_use_disjunctive_constraint_in_cumulative(true);
    params->set_transitive_precedences_work_limit(2);
    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    auto* const root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
    TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
    const double dtime_before = time_limit->GetElapsedDeterministicTime();

    const IntegerVariable s0 = model.Add(NewIntegerVariable(3, 20));
    const IntegerVariable v1 = model.Add(NewIntegerVariable(0, 20));
    const IntegerVariable v2 = model.Add(NewIntegerVariable(0, 20));
    for (const IntegerVariable v : {v1, v2}) {
      const auto [expr, ub] = EncodeDifferenceLowerThan(
          AffineExpression(s0), AffineExpression(v), IntegerValue(0));
      root_bounds->AddUpperBound(expr, ub);
    }
    const IntervalVariable a = repo->CreateInterval(
        AffineExpression(s0), AffineExpression(s0, 1, 3),
        AffineExpression(IntegerValue(3)), kNoLiteralIndex);
    const IntervalVariable b = model.Add(NewInterval(0, 3, 3));
    AddCumulative(/*enforcement_literals=*/{}, {a, b},
                  {IntegerValue(3), IntegerValue(3)}, IntegerValue(4), &model);

    EXPECT_GT(time_limit->GetElapsedDeterministicTime(), dtime_before);
    ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
    EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 2);
  }
}

TEST(CumulativeTest, SplitsCliqueIntoNonOverlappingComponents) {
  {
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_use_disjunctive_constraint_in_cumulative(true);
    const IntervalVariable c1 = model.Add(NewInterval(0, 30, 3));
    const IntervalVariable c2 = model.Add(NewInterval(0, 30, 3));
    const IntervalVariable x = model.Add(NewInterval(0, 30, 4));
    const IntervalVariable y = model.Add(NewInterval(0, 30, 2));
    const IntervalVariable light = model.Add(NewInterval(0, 30, 10));

    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    auto* const root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
    const auto add_prec = [&](IntervalVariable before, IntervalVariable after) {
      const auto [expr, ub] = EncodeDifferenceLowerThan(
          repo->End(before), repo->Start(after), IntegerValue(0));
      root_bounds->AddUpperBound(expr, ub);
    };
    // Partition {c1, x} before {c2, y}, leaving `light` bridging the whole
    // cumulative so only the extracted clique splits.
    add_prec(c1, c2);
    add_prec(c1, y);
    add_prec(x, c2);
    add_prec(x, y);

    AddCumulative(
        /*enforcement_literals=*/{}, {c1, c2, x, y, light},
        {IntegerValue(3), IntegerValue(3), IntegerValue(2), IntegerValue(2),
         IntegerValue(1)},
        IntegerValue(4), &model);

    ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 2);
    EXPECT_EQ(repo->AllCumulativeHelpers().size(), 1);
    std::vector<std::vector<IntegerVariable>> components;
    for (const SchedulingConstraintHelper* helper :
         repo->AllDisjunctiveHelpers()) {
      std::vector<IntegerVariable> vars;
      for (const AffineExpression start : helper->Starts()) {
        vars.push_back(start.var);
      }
      std::sort(vars.begin(), vars.end());
      components.push_back(std::move(vars));
    }
    std::sort(components.begin(), components.end());

    std::vector<IntegerVariable> first = {repo->Start(c1).var,
                                          repo->Start(x).var};
    std::vector<IntegerVariable> second = {repo->Start(c2).var,
                                           repo->Start(y).var};
    std::sort(first.begin(), first.end());
    std::sort(second.begin(), second.end());
    std::vector<std::vector<IntegerVariable>> expected = {first, second};
    std::sort(expected.begin(), expected.end());
    EXPECT_EQ(components, expected);
  }
  {
    // Totally ordered cumulative covering all tasks (via shared start/end
    // variable) splits into singletons and skips both disjunctive and
    // cumulative.
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_use_disjunctive_constraint_in_cumulative(true);
    const IntegerVariable start = model.Add(NewIntegerVariable(0, 20));
    auto* const repo = model.GetOrCreate<IntervalsRepository>();
    const IntervalVariable a = repo->CreateInterval(
        AffineExpression(start), AffineExpression(start, 1, 3),
        AffineExpression(IntegerValue(3)), kNoLiteralIndex);
    const IntervalVariable b = repo->CreateInterval(
        AffineExpression(start, 1, 3), AffineExpression(start, 1, 6),
        AffineExpression(IntegerValue(3)), kNoLiteralIndex);

    AddCumulative(/*enforcement_literals=*/{}, {a, b},
                  {IntegerValue(3), IntegerValue(3)}, IntegerValue(4), &model);
    EXPECT_TRUE(repo->AllDisjunctiveHelpers().empty());
    EXPECT_TRUE(repo->AllCumulativeHelpers().empty());
  }
}

TEST(CumulativeTest,
     DoesNotSplitAcrossOptionalVariableSizeIntervalWithoutOrder) {
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_use_disjunctive_constraint_in_cumulative(true);
  const IntervalVariable a = model.Add(NewInterval(0, 2, 2));
  const IntervalVariable c = model.Add(NewInterval(0, 2, 2));
  const Literal is_present = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable start_b = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable end_b = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable size_b = model.Add(NewIntegerVariable(2, 5));
  auto* const repo = model.GetOrCreate<IntervalsRepository>();
  const IntervalVariable b =
      repo->CreateInterval(start_b, end_b, size_b, is_present.Index());

  // When `b` is absent, start_b = 10 and end_b = 0 satisfy both unconditional
  // precedences while `a` and `c` still overlap at [0, 2].
  auto* const root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
  const auto [expr1, ub1] =
      EncodeDifferenceLowerThan(repo->End(a), repo->Start(b), IntegerValue(0));
  root_bounds->AddUpperBound(expr1, ub1);
  AddConditionalAffinePrecedence({}, repo->End(a), repo->Start(b), &model);
  const auto [expr2, ub2] =
      EncodeDifferenceLowerThan(repo->End(b), repo->Start(c), IntegerValue(0));
  root_bounds->AddUpperBound(expr2, ub2);
  AddConditionalAffinePrecedence({}, repo->End(b), repo->Start(c), &model);

  AddCumulative(/*enforcement_literals=*/{}, {a, b, c},
                {IntegerValue(3), IntegerValue(3), IntegerValue(3)},
                IntegerValue(4), &model);

  ASSERT_EQ(repo->AllDisjunctiveHelpers().size(), 1);
  EXPECT_EQ(repo->AllDisjunctiveHelpers()[0]->NumTasks(), 3);
  EXPECT_EQ(SolveIntegerProblemWithLazyEncoding(&model),
            SatSolver::Status::INFEASIBLE);
}

TEST(CumulativeTest, RandomPrecedencesAndOptionalsPreserveSolutionCount) {
  absl::SeedSeq seed_seq({12345});
  absl::BitGen random(seed_seq);
  for (int iter = 0; iter < 40; ++iter) {
    const int num_tasks = absl::Uniform(random, 3, DEBUG_MODE ? 4 : 5);
    const int capacity = absl::Uniform(random, 2, 7);
    std::vector<int> sizes(num_tasks);
    std::vector<int> demands(num_tasks);
    std::vector<bool> is_opt(num_tasks);
    int energy = 0;
    int max_size = 0;
    for (int i = 0; i < num_tasks; ++i) {
      sizes[i] = absl::Uniform(random, 0, 4);
      demands[i] = absl::Uniform(random, 1, capacity + 1);
      is_opt[i] = absl::Bernoulli(random, 0.35);
      energy += sizes[i] * demands[i];
      max_size = std::max(max_size, sizes[i]);
    }
    const int horizon =
        std::min(6, std::max(max_size, (energy * 6) / (5 * capacity) + 1));
    std::vector<std::pair<int, int>> precs;
    for (int i = 0; i < num_tasks; ++i) {
      for (int j = i + 1; j < num_tasks; ++j) {
        if (sizes[i] <= horizon && sizes[j] <= horizon &&
            absl::Bernoulli(random, 0.35)) {
          precs.push_back({i, j});
        }
      }
    }
    const auto count_with = [&](bool use_disjunctive) {
      Model model;
      model.GetOrCreate<SatParameters>()
          ->set_use_disjunctive_constraint_in_cumulative(use_disjunctive);
      std::vector<IntervalVariable> intervals(num_tasks);
      std::vector<AffineExpression> demand_exprs(num_tasks);
      for (int i = 0; i < num_tasks; ++i) {
        if (is_opt[i]) {
          const Literal lit = Literal(model.Add(NewBooleanVariable()), true);
          intervals[i] =
              model.Add(NewOptionalInterval(0, horizon, sizes[i], lit));
        } else {
          intervals[i] = model.Add(NewInterval(0, horizon, sizes[i]));
        }
        demand_exprs[i] = IntegerValue(demands[i]);
      }
      auto* const repo = model.GetOrCreate<IntervalsRepository>();
      auto* const root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
      for (const auto [i, j] : precs) {
        const auto [expr, ub] = EncodeDifferenceLowerThan(
            repo->End(intervals[i]), repo->Start(intervals[j]),
            IntegerValue(0));
        root_bounds->AddUpperBound(expr, ub);
        AddConditionalAffinePrecedence({}, repo->End(intervals[i]),
                                       repo->Start(intervals[j]), &model);
      }
      AddCumulative(/*enforcement_literals=*/{}, intervals, demand_exprs,
                    IntegerValue(capacity), &model);
      int count = 0;
      while (SolveIntegerProblemWithLazyEncoding(&model) ==
             SatSolver::Status::FEASIBLE) {
        ++count;
        model.Add(ExcludeCurrentSolutionAndBacktrack());
      }
      return count;
    };
    EXPECT_EQ(count_with(true), count_with(false)) << "iter=" << iter;
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
