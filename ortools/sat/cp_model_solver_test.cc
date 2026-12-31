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

#include "ortools/sat/cp_model_solver.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/strings/str_join.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/macros/os_support.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_test_utils.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/subsolver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::AnyOf;
using ::testing::Eq;
using ::testing::UnorderedElementsAre;

int AddVariable(int64_t lb, int64_t ub, CpModelProto* model) {
  const int index = model->variables_size();
  sat::IntegerVariableProto* var = model->add_variables();
  var->add_domain(lb);
  var->add_domain(ub);
  return index;
}

int AddInterval(int64_t start, int64_t size, int64_t end, CpModelProto* model) {
  const int index = model->constraints_size();
  IntervalConstraintProto* interval =
      model->add_constraints()->mutable_interval();
  interval->mutable_start()->add_vars(AddVariable(start, end - size, model));
  interval->mutable_start()->add_coeffs(1);
  interval->mutable_size()->set_offset(size);
  *interval->mutable_end() = interval->start();
  interval->mutable_end()->set_offset(size);
  return index;
}

int AddOptionalInterval(int64_t start, int64_t size, int64_t end,
                        int existing_enforcement_variable,
                        CpModelProto* model) {
  const int index = model->constraints_size();
  ConstraintProto* constraint = model->add_constraints();
  constraint->add_enforcement_literal(existing_enforcement_variable);
  IntervalConstraintProto* interval = constraint->mutable_interval();
  interval->mutable_start()->add_vars(AddVariable(start, end - size, model));
  interval->mutable_start()->add_coeffs(1);
  interval->mutable_size()->set_offset(size);
  *interval->mutable_end() = interval->start();
  interval->mutable_end()->set_offset(size);
  return index;
}

TEST(LoadCpModelTest, PureSatProblem) {
  const CpModelProto model_proto = Random3SatProblem(100, 3);
  LOG(INFO) << CpModelStats(model_proto);
  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  LOG(INFO) << CpSolverResponseStats(response);
}

TEST(LoadCpModelTest, PureSatProblemWithLimit) {
  const CpModelProto model_proto = Random3SatProblem(500);
  LOG(INFO) << CpModelStats(model_proto);
  SatParameters params;
  params.set_max_deterministic_time(0.00001);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
  LOG(INFO) << CpSolverResponseStats(response);
}

TEST(LoadCpModelTest, PureSatPresolveIgnoredWhenPresolveDisabled) {
  {
    CpModelProto model_proto;
    AddVariable(0, 1, &model_proto);
    AddVariable(0, 1, &model_proto);
    BoolArgumentProto* const bool_or =
        model_proto.add_constraints()->mutable_bool_or();
    bool_or->add_literals(0);
    bool_or->add_literals(1);
    SatParameters params;
    params.set_cp_model_presolve(false);
    params.set_cp_model_pure_sat_presolve(true);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(response.solution_size(), 2);
    EXPECT_TRUE(SolutionIsFeasible(
        model_proto, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
  }
  {
    // A non-pure-SAT model must not fail when cp_model_presolve is false.
    CpModelProto model_proto;
    AddVariable(0, 5, &model_proto);
    model_proto.mutable_objective()->add_vars(0);
    model_proto.mutable_objective()->add_coeffs(1);
    SatParameters params;
    params.set_cp_model_presolve(false);
    params.set_cp_model_pure_sat_presolve(true);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(response.solution_size(), 1);
    EXPECT_EQ(response.solution(0), 0);
  }
}

TEST(LoadCpModelTest, BooleanLinearOptimizationProblem) {
  const CpModelProto model_proto = RandomLinearProblem(20, 5);
  LOG(INFO) << CpModelStats(model_proto);
  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  LOG(INFO) << CpSolverResponseStats(response);
}

TEST(StopAfterFirstSolutionTest, BooleanLinearOptimizationProblem) {
  const CpModelProto model_proto = RandomLinearProblem(100, 100);
  LOG(INFO) << CpModelStats(model_proto);

  Model model;
  SatParameters params;
  params.set_num_workers(8);
  params.set_stop_after_first_solution(true);

  int num_solutions = 0;
  model.Add(NewFeasibleSolutionObserver(
      [&num_solutions](const CpSolverResponse& /*r*/) { num_solutions++; }));
  model.Add(NewSatParameters(params));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::FEASIBLE);
  EXPECT_GE(num_solutions, 1);

  // Because we have 8 threads and we currently report all solutions as we find
  // them, we might report more than one by the time every subsolver is
  // terminated. This happens 8% of the time as of March 2020.
  EXPECT_LE(num_solutions, 2);
  LOG(INFO) << CpSolverResponseStats(response);
}

TEST(RelativeGapLimitTest, BooleanLinearOptimizationProblem) {
  const CpModelProto model_proto = RandomLinearProblem(100, 100);
  LOG(INFO) << CpModelStats(model_proto);

  Model model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_relative_gap_limit(1e10);  // Should stop at the first solution!

  int num_solutions = 0;
  model.Add(NewFeasibleSolutionObserver(
      [&num_solutions](const CpSolverResponse& /*r*/) { num_solutions++; }));
  model.Add(NewSatParameters(params));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);

  // We reported OPTIMAL, but there is indeed a gap.
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_LT(response.best_objective_bound() + 1e-6, response.objective_value());
  EXPECT_EQ(1, num_solutions);
  LOG(INFO) << CpSolverResponseStats(response);
}

TEST(LoadCpModelTest, InvalidProblem) {
  CpModelProto model_proto;
  model_proto.add_variables();  // No domain.
  Model model;
  EXPECT_EQ(SolveCpModel(model_proto, &model).status(),
            CpSolverStatus::MODEL_INVALID);
}

TEST(LoadCpModelTest, UnsatProblem) {
  CpModelProto model_proto;
  for (int i = 0; i < 2; ++i) {
    AddVariable(i, i, &model_proto);
  }
  auto* ct = model_proto.add_constraints()->mutable_linear();
  ct->add_domain(0);
  ct->add_domain(0);
  ct->add_vars(0);
  ct->add_coeffs(1);
  ct->add_vars(1);
  ct->add_coeffs(1);
  Model model;
  EXPECT_EQ(SolveCpModel(model_proto, &model).status(),
            CpSolverStatus::INFEASIBLE);
}

TEST(LoadCpModelTest, SimpleCumulative) {
  CpModelProto model_proto;
  AddInterval(0, 2, 4, &model_proto);
  AddInterval(1, 2, 4, &model_proto);
  ConstraintProto* ct = model_proto.add_constraints();
  ct->mutable_cumulative()->add_intervals(0);
  ct->mutable_cumulative()->add_demands()->set_offset(3);
  ct->mutable_cumulative()->add_intervals(1);
  ct->mutable_cumulative()->add_demands()->set_offset(4);
  ct->mutable_cumulative()->mutable_capacity()->set_offset(6);

  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 0);  // start_1
  EXPECT_EQ(response.solution(1), 2);  // start_2
}

TEST(SolverCpModelTest, EmptyModel) {
  CpModelProto cp_model;
  cp_model.mutable_solution_hint();

  SatParameters params;
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, SimpleInterval) {
  CpModelProto model_proto;
  const int deadline = 6;
  const int i1 = AddInterval(0, 3, deadline, &model_proto);
  const int i3 = AddInterval(3, 3, deadline, &model_proto);
  NoOverlapConstraintProto* no_overlap =
      model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(i1);
  no_overlap->add_intervals(i3);
  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, SimpleOptionalIntervalFeasible) {
  CpModelProto model_proto;
  const int deadline = 6;
  const int i1_enforcement = AddVariable(0, 1, &model_proto);
  const int i1 =
      AddOptionalInterval(0, 3, deadline, i1_enforcement, &model_proto);

  const int i2_enforcement = AddVariable(0, 1, &model_proto);
  const int i2 =
      AddOptionalInterval(2, 2, deadline, i2_enforcement, &model_proto);

  const int i3 = AddInterval(3, 3, deadline, &model_proto);

  NoOverlapConstraintProto* no_overlap =
      model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(i1);
  no_overlap->add_intervals(i2);
  no_overlap->add_intervals(i3);

  BoolArgumentProto* one_of_intervals_on =
      model_proto.add_constraints()->mutable_bool_xor();
  one_of_intervals_on->add_literals(i1_enforcement);
  one_of_intervals_on->add_literals(i2_enforcement);

  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, SimpleOptionalIntervalInfeasible) {
  CpModelProto model_proto;
  const int deadline = 6;
  const int i1_enforcement = AddVariable(0, 1, &model_proto);
  const int i1 =
      AddOptionalInterval(0, 3, deadline, i1_enforcement, &model_proto);

  const int i2_enforcement = AddVariable(0, 1, &model_proto);
  const int i2 =
      AddOptionalInterval(2, 2, deadline, i2_enforcement, &model_proto);

  const int i3 = AddInterval(3, 3, deadline, &model_proto);

  NoOverlapConstraintProto* no_overlap =
      model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(i1);
  no_overlap->add_intervals(i2);
  no_overlap->add_intervals(i3);

  BoolArgumentProto* one_of_intervals_on =
      model_proto.add_constraints()->mutable_bool_and();
  one_of_intervals_on->add_literals(i1_enforcement);
  one_of_intervals_on->add_literals(i2_enforcement);

  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, NoOverlapWithEnforcementLiteral) {
  CpModelProto model_proto;
  const int enforcement = AddVariable(0, 1, &model_proto);
  const int i1 = AddInterval(0, 3, 5, &model_proto);
  const int i2 = AddInterval(0, 2, 5, &model_proto);

  ConstraintProto* no_overlap = model_proto.add_constraints();
  no_overlap->add_enforcement_literal(enforcement);
  no_overlap->mutable_no_overlap()->add_intervals(i1);
  no_overlap->mutable_no_overlap()->add_intervals(i2);

  Model model;
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  model.Add(NewSatParameters(params));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // Two solutions when the constraint is enforced (i1 before i2, or i2 before
  // i1, tightly packed), and 3 * 4 otherwise -- 3 possible starts for i1, 4 for
  // i2).
  EXPECT_EQ(count, 2 + 3 * 4);
}

TEST(SolveCpModelTest, NoOverlapStrongPropagationWithFixedSearch) {
  // Regression test for https://github.com/google/or-tools/issues/5701.
  {
    // Enforced no_overlap: b = 1 would overlap [0, 2) and [1, 2).
    CpModelProto model_proto;
    const int b = AddVariable(0, 1, &model_proto);
    const int i0 = AddInterval(0, 2, 2, &model_proto);
    const int i1 = AddInterval(2, 1, 3, &model_proto);
    const int i2 = AddInterval(1, 1, 2, &model_proto);

    ConstraintProto* no_overlap = model_proto.add_constraints();
    no_overlap->add_enforcement_literal(b);
    no_overlap->mutable_no_overlap()->add_intervals(i0);
    no_overlap->mutable_no_overlap()->add_intervals(i1);
    no_overlap->mutable_no_overlap()->add_intervals(i2);

    model_proto.mutable_objective()->add_vars(b);
    model_proto.mutable_objective()->add_coeffs(-1);

    Model model;
    SatParameters params;
    params.set_num_workers(1);
    params.set_cp_model_presolve(false);
    params.set_search_branching(SatParameters::FIXED_SEARCH);
    params.set_use_strong_propagation_in_disjunctive(true);
    model.Add(NewSatParameters(params));

    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.solution(b), 0);
  }
  for (const int max_size : {0, -1}) {
    // No enforcement literal and no precedence literals created
    // (max_size_to_create_precedence_literals_in_disjunctive <= 0): the
    // model is infeasible since [x + 1, x + 2) overlaps another interval
    // for both values of x.
    CpModelProto model_proto;
    const int x = AddVariable(0, 1, &model_proto);
    const int i0 = AddInterval(0, 2, 2, &model_proto);
    const int i1 = AddInterval(2, 1, 3, &model_proto);
    const int i2 = model_proto.constraints_size();
    IntervalConstraintProto* interval =
        model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(x);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_start()->set_offset(1);
    interval->mutable_size()->set_offset(1);
    interval->mutable_end()->add_vars(x);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(2);

    ConstraintProto* no_overlap = model_proto.add_constraints();
    no_overlap->mutable_no_overlap()->add_intervals(i0);
    no_overlap->mutable_no_overlap()->add_intervals(i1);
    no_overlap->mutable_no_overlap()->add_intervals(i2);

    model_proto.mutable_objective()->add_vars(x);
    model_proto.mutable_objective()->add_coeffs(-1);

    Model model;
    SatParameters params;
    params.set_num_workers(1);
    params.set_cp_model_presolve(false);
    params.set_search_branching(SatParameters::FIXED_SEARCH);
    params.set_use_strong_propagation_in_disjunctive(true);
    params.set_max_size_to_create_precedence_literals_in_disjunctive(max_size);
    model.Add(NewSatParameters(params));

    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  }
}

TEST(SolveCpModelTest, NoOverlap2DWithEnforcementLiteral) {
  CpModelProto model_proto;
  const int enforcement = AddVariable(0, 1, &model_proto);
  const int i1 = AddInterval(0, 3, 5, &model_proto);
  const int i2 = AddInterval(0, 2, 5, &model_proto);
  const int i3 = AddInterval(0, 4, 5, &model_proto);
  const int i4 = AddInterval(0, 1, 2, &model_proto);
  const int i5 = AddInterval(0, 1, 2, &model_proto);
  const int i6 = AddInterval(0, 1, 2, &model_proto);

  ConstraintProto* no_overlap_2d = model_proto.add_constraints();
  no_overlap_2d->add_enforcement_literal(enforcement);
  no_overlap_2d->mutable_no_overlap_2d()->add_x_intervals(i1);
  no_overlap_2d->mutable_no_overlap_2d()->add_x_intervals(i2);
  no_overlap_2d->mutable_no_overlap_2d()->add_x_intervals(i3);
  no_overlap_2d->mutable_no_overlap_2d()->add_y_intervals(i4);
  no_overlap_2d->mutable_no_overlap_2d()->add_y_intervals(i5);
  no_overlap_2d->mutable_no_overlap_2d()->add_y_intervals(i6);

  Model model;
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  model.Add(NewSatParameters(params));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // Eight solutions when the constraint is enforced (i1 before i2 on x, or i2
  // before i1 on x, tightly packed, each with 2 possible x starts for i3, and
  // two vertical placements -- i1 and i2 above or below i4), and 3 * 4 * 2^4
  // otherwise -- 3 possible starts for i1, 4 for i2, 2 for i3, i4, i5, and i6).
  EXPECT_EQ(count, 8 + 3 * 4 * 2 * 2 * 2 * 2);
}

TEST(SolveCpModelTest, CumulativeWithEnforcementLiteral) {
  CpModelProto model_proto;
  const int enforcement = AddVariable(0, 1, &model_proto);
  const int i1 = AddInterval(0, 3, 5, &model_proto);
  const int i2 = AddInterval(0, 2, 5, &model_proto);
  const int i3 = AddInterval(0, 4, 5, &model_proto);

  ConstraintProto* cumulative = model_proto.add_constraints();
  cumulative->add_enforcement_literal(enforcement);
  cumulative->mutable_cumulative()->add_intervals(i1);
  cumulative->mutable_cumulative()->add_intervals(i2);
  cumulative->mutable_cumulative()->add_intervals(i3);
  cumulative->mutable_cumulative()->add_demands()->set_offset(1);
  cumulative->mutable_cumulative()->add_demands()->set_offset(1);
  cumulative->mutable_cumulative()->add_demands()->set_offset(1);
  cumulative->mutable_cumulative()->mutable_capacity()->set_offset(2);

  Model model;
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  model.Add(NewSatParameters(params));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // Four solutions when the constraint is enforced (i1 before i2, or i2 before
  // i1, tightly packed, each with 2 possible starts for i3), and 3 * 4 * 2
  // otherwise -- 3 possible starts for i1, 4 for i2, 2 for i3).
  EXPECT_EQ(count, 4 + 3 * 4 * 2);
}

TEST(SolveCpModelTest, CumulativeWithEnforcementAndDynamicPrecedence) {
  CpModelProto model_proto;
  const int b = AddVariable(0, 1, &model_proto);
  auto* i_a = model_proto.add_constraints()->mutable_interval();
  i_a->mutable_start()->set_offset(0);
  i_a->mutable_size()->set_offset(3);
  i_a->mutable_end()->set_offset(3);
  auto* i_b = model_proto.add_constraints()->mutable_interval();
  i_b->mutable_start()->set_offset(0);
  i_b->mutable_size()->set_offset(0);
  i_b->mutable_end()->set_offset(0);

  ConstraintProto* cumulative = model_proto.add_constraints();
  cumulative->add_enforcement_literal(NegatedRef(b));
  cumulative->mutable_cumulative()->add_intervals(0);
  cumulative->mutable_cumulative()->add_intervals(1);
  cumulative->mutable_cumulative()->add_demands()->set_offset(3);
  cumulative->mutable_cumulative()->add_demands()->set_offset(0);
  cumulative->mutable_cumulative()->mutable_capacity()->set_offset(2);

  Model model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_cp_model_presolve(false);
  params.set_use_dynamic_precedence_in_cumulative(true);
  model.Add(NewSatParameters(params));

  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(b), 1);
}

TEST(SolveCpModelTest, NonInstantiatedVariables) {
  CpModelProto model_proto;
  const int a = AddVariable(0, 10, &model_proto);
  const int b = AddVariable(0, 10, &model_proto);
  auto* linear_constraint = model_proto.add_constraints()->mutable_linear();
  linear_constraint->add_vars(a);
  linear_constraint->add_vars(b);
  linear_constraint->add_coeffs(1);
  linear_constraint->add_coeffs(1);
  linear_constraint->add_domain(4);
  linear_constraint->add_domain(5);

  // We need to fix the first one, otherwise the lower bound will not be
  // enough for the second.
  model_proto.add_search_strategy()->add_variables(0);

  Model model;
  SatParameters params;
  params.set_instantiate_all_variables(false);
  params.set_search_branching(SatParameters::FIXED_SEARCH);
  params.set_cp_model_presolve(false);
  params.set_num_workers(1);
  model.Add(NewSatParameters(params));

  const CpSolverResponse response = SolveCpModel(model_proto, &model);

  // Because we didn't try to instantiate the variables, we just did one round
  // of propagation. Note that this allows using the solver as a simple
  // propagation engine with no search decision (modulo the binary variable that
  // will be instantiated anyway)!
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(2, response.solution_size());
  EXPECT_EQ(response.solution(0), 0);

  // Note that this one was not instantiated, but we used its lower bound.
  EXPECT_EQ(response.solution(1), 4);
}

// When there is nothing to do, we had a bug that didn't copy the solution
// with the core-based solver, this simply tests this corner case.
TEST(SolveCpModelTest, TrivialModelWithCore) {
  CpModelProto model_proto;
  const int a = AddVariable(1, 1, &model_proto);
  model_proto.mutable_objective()->add_vars(a);
  model_proto.mutable_objective()->add_coeffs(1);
  Model model;
  SatParameters params;
  params.set_optimize_with_core(true);
  params.set_cp_model_presolve(false);
  model.Add(NewSatParameters(params));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_TRUE(SolutionIsFeasible(
      model_proto, std::vector<int64_t>(response.solution().begin(),
                                        response.solution().end())));
}

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_THREADS)
static_assert(operations_research::kTargetOsSupportsThreads);

TEST(SolveCpModelTest, IntervalsWithSeveralEnforcementLiterals) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      interval {
        start { offset: 0 }
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      enforcement_literal: [ 1, 2 ]
      interval {
        start { offset: 0 }
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      enforcement_literal: [ 2, 0 ]
      interval {
        start { offset: 0 }
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // All combinations except (1, 1, 1) are feasible.
  EXPECT_EQ(count, 7);
}

TEST(SolveCpModelTest, TrivialLinearTranslatedModel) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -461168601842738790, 461168601842738790 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -4611686018427387903, 4611686018427387903 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective { vars: 2 coeffs: -1 scaling_factor: -1 }
  )pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(
      model_proto, std::vector<int64_t>(response.solution().begin(),
                                        response.solution().end())));
}

TEST(ConvertMPModelProtoToCpModelProtoTest, SimpleLinearExampleWithMaximize) {
  MPModelProto mp_model = ParseTestProto(R"pb(
    maximize: true
    objective_offset: 0
    variable {
      lower_bound: -10
      upper_bound: 10
      objective_coefficient: 1
      is_integer: true
    }
    variable {
      lower_bound: -10
      upper_bound: 10
      objective_coefficient: 2
      is_integer: true
    }
    constraint {
      lower_bound: -100
      upper_bound: 100
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
    }
  )pb");
  CpModelProto cp_model;
  SolverLogger logger;
  const std::vector<double> zero_errors(mp_model.variable_size(), 0.0);
  ConvertMPModelProtoToCpModelProto(
      SatParameters(), MipModelProtoWrapper(std::move(mp_model)),
      /*num_clamped=*/0, zero_errors, zero_errors, &cp_model, &logger);
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(cp_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(
      cp_model, std::vector<int64_t>(response.solution().begin(),
                                     response.solution().end())));
}

TEST(SolveCpModelTest, SmallDualConnectedComponentsModel) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 8 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 6 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ -1, -2, -3, -4 ]
      scaling_factor: -1
    }
  )pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(
      model_proto, std::vector<int64_t>(response.solution().begin(),
                                        response.solution().end())));
}

TEST(SolveCpModelTest, DualConnectedComponentsModel) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 8 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 20 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 20 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ -1, -2, -3, -4 ]
      scaling_factor: -1
    }
  )pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(
      model_proto, std::vector<int64_t>(response.solution().begin(),
                                        response.solution().end())));
}

TEST(SolveCpModelTest, EnumerateAllSolutions) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 24);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsBis) {
  const std::string model_str = R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 6, 6 ]
      }
    }
  )pb";
  const CpModelProto model_proto = ParseTestProto(model_str);

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
        // Test the response was correctly filled.
        EXPECT_NE(0, response.num_branches());
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 5);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsDomainsWithHoleInVar) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2, 4, 5 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: 2
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 3 * 4 + 1);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsDomainsWithHoleInEnforcedLinear1) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 5 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 2, 4, 4 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 5 * 3 + 3);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsDomainsWithHoleInEnforcedLinear2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1, 3, 4 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 9 * 3 + (9 - 3));
}

TEST(SolveCpModelTest, EnumerateAllSolutionsDomainsWithHoleInLinear2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1, 3, 4 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 9 - 3);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsAndCopyToResponse) {
  const std::string model_str = R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 6, 6 ]
      }
    }
  )pb";
  const CpModelProto model_proto = ParseTestProto(model_str);

  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_fill_additional_solutions_in_response(true);
  params.set_solution_pool_size(1000);  // A big enough value.

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  std::vector<std::vector<int64_t>> additional_solutions;
  for (const auto& solution : response.additional_solutions()) {
    additional_solutions.push_back(std::vector<int64_t>(
        solution.values().begin(), solution.values().end()));
  }
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_THAT(additional_solutions,
              UnorderedElementsAre(
                  UnorderedElementsAre(1, 5), UnorderedElementsAre(2, 4),
                  UnorderedElementsAre(3, 3), UnorderedElementsAre(4, 2),
                  UnorderedElementsAre(5, 1)));

  // Not setting the solution_pool_size high enough gives a partial result.
  // Because we randomize variable order, we don't know which solution will be
  // in the pool deterministically.
  params.set_solution_pool_size(3);
  const CpSolverResponse response2 = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response2.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response2.additional_solutions().size(), 3);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsOfEmptyModel) {
  const std::string model_str = R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
  )pb";
  const CpModelProto model_proto = ParseTestProto(model_str);

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 27);
}

TEST(SolveCpModelTest, SolutionsAreCorrectlyPostsolvedInTheObserver) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 3, 3 ] }
    variables { domain: [ 1, 4 ] }
  )pb");
  Model model;
  model.Add(NewFeasibleSolutionObserver([](const CpSolverResponse& response) {
    EXPECT_EQ(response.solution_size(), 4);
    LOG(INFO) << absl::StrJoin(response.solution(), " ");
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, ObjectiveDomainLowerBound) {
  // y = 10 - 2x.
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 2, 1 ]
        domain: [ 10, 10 ]
      }
    }
    objective {
      vars: 1
      coeffs: 1
      domain: [ 1, 10 ]
    }
  )pb");
  for (int lb = 1; lb <= 8; ++lb) {
    model_proto.mutable_objective()->set_domain(0, lb);
    Model model;
    model.Add(NewSatParameters("cp_model_presolve:false"));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.objective_value(), lb % 2 ? lb + 1 : lb);
  }
}

TEST(SolveCpModelTest, AtMostAndExactlyOneWithEnforcementLiteral) {
  // a => at_most_one(a, a)
  // not(b) => exactly_one(not(b), not(b))
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      at_most_one { literals: [ 0, 0 ] }
    }
    constraints {
      enforcement_literal: -2
      exactly_one { literals: [ -2, -2 ] }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_THAT(response.solution(), ::testing::ElementsAre(0, 1));
}

TEST(SolveCpModelTest, BoolXorWithEnforcementLiteral) {
  // a => a xor b
  // not(a) => a xor a
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      bool_xor { literals: [ 0, 1 ] }
    }
    constraints {
      enforcement_literal: -1
      bool_xor { literals: [ 0, 0 ] }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_THAT(response.solution(), ::testing::ElementsAre(1, 0));
}

TEST(SolveCpModelTest, BoolXorWithEnforcementLiteralPresolved) {
  // a => a xor b
  // not(a) => a xor a
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      bool_xor { literals: [ 0, 1 ] }
    }
    constraints {
      enforcement_literal: -1
      bool_xor { literals: [ 0, 0 ] }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:true"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_THAT(response.solution(), ::testing::ElementsAre(1, 0));
}

TEST(SolveCpModelTest, IntDivWithEnforcementLiteral) {
  // not(b) => 7x / 3y = 17, x in [0, 10], y in [1, 2]
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      enforcement_literal: -1
      int_prod {
        target { offset: 17 }
        exprs { vars: 1 coeffs: 7 }
        exprs { vars: 2 coeffs: 3 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, IntModWithEnforcementLiteral) {
  // not(b) => x % 10 = y, x in [8, 11], y in [2, 7]
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 8, 11 ] }
    constraints {
      enforcement_literal: -1
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { offset: 10 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, IntProdWithEnforcementLiteral) {
  // not(b) => x.y.z = 17
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 20 ] }
    variables { domain: [ 2, 20 ] }
    variables { domain: [ 2, 20 ] }
    constraints {
      enforcement_literal: -1
      int_prod {
        target { offset: 17 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, SquareIntProdWithEnforcementLiteral) {
  // not(b) => x^2 = 17
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 20 ] }
    constraints {
      enforcement_literal: -1
      int_prod {
        target { offset: 17 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, IntProdWithEnforcementLiteralButNoTerms) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      int_prod { target { vars: 0 coeffs: -4096 offset: 4096 } }
    }
  )pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, LinMaxObjectiveDomainLowerBoundInfeasible) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 2, 9223372036854775807 ]
      }
    }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    objective { vars: 2 coeffs: 1 }
  )pb");

  Model model;
  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, LinMaxUniqueTargetLowerBoundInfeasible) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 2, 9223372036854775807 ]
      }
    }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, LinMaxUniqueTarget) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 4 ]
      }
    }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, LinMaxWithEnforcementLiteral) {
  // not(b) => z = max(x, y), x in [2, 5], y in [0, 4], z in [6, 9].
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 5 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 6, 9 ] }
    constraints {
      enforcement_literal: -1
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, AllDifferentWithEnforcementLiteral) {
  // not(b) => all_diff(x, y+1, 2-z), x,y+1,3-z in [1, 2].
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      enforcement_literal: -1
      all_diff {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 offset: 1 }
        exprs { vars: 3 coeffs: -1 offset: 3 }
      }
    })pb");
  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 1);
}

TEST(SolveCpModelTest, FeasibleCircuitWithEnforcementLiteral) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      circuit {
        tails: [ 0, 1, 2, 3, 0, 2, 1 ]
        heads: [ 1, 2, 3, 0, 2, 1, 3 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
    LOG(INFO) << absl::StrJoin(response.solution(), " ");
    EXPECT_TRUE(SolutionIsFeasible(
        model_proto, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
    ++count;
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // Two feasible circuits (0, 1, 2, 3) and (0, 2, 1, 3), plus 2^6 solutions
  // when the circuit constraint is not enforced.
  EXPECT_EQ(count, 2 + 2 * 2 * 2 * 2 * 2 * 2);
}

TEST(SolveCpModelTest, InfeasibleCircuitDueToMultiArcsWithEnforcementLiteral) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      circuit {
        tails: [ 0, 0, 1 ]
        heads: [ 1, 1, 0 ]
        literals: [ 0, 0, 1 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
    LOG(INFO) << absl::StrJoin(response.solution(), " ");
    EXPECT_TRUE(SolutionIsFeasible(
        model_proto, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
    ++count;
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // No feasible circuit, but 2 solutions with a false enforcement literal.
  EXPECT_EQ(count, 2);
}

TEST(SolveCpModelTest,
     InfeasibleCircuitDueToMissingArcsWithEnforcementLiteral) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 4
      circuit {
        tails: [ 0, 1, 0, 2 ]
        heads: [ 1, 1, 2, 2 ]
        literals: [ 0, 1, 2, 3 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
    LOG(INFO) << absl::StrJoin(response.solution(), " ");
    EXPECT_TRUE(SolutionIsFeasible(
        model_proto, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
    ++count;
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // No feasible circuit, but 2^4 solutions with a false enforcement literal.
  EXPECT_EQ(count, 2 * 2 * 2 * 2);
}

// The graph looks like this with a self-loop at 2. If 2 is not selected
// (self-loop) then there is one solution (0,1,3,0) and (0,3,5,0). Otherwise,
// there are 2 more solutions with 2 inserted in one of the two routes.
//
//   0  ---> 1 ---> 4 -------------
//   |       |      ^             |
//   |       -----> 2* --> 5 ---> 0
//   |              ^      ^
//   |              |      |
//   -------------> 3 ------
//
TEST(CircuitConstraintTest, RouteConstraintWithEnforcementLiteral) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 11
      routes {
        tails: [ 0, 0, 1, 1, 2, 2, 2, 3, 3, 4, 5 ]
        heads: [ 1, 3, 2, 4, 2, 4, 5, 2, 5, 0, 0 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
    LOG(INFO) << absl::StrJoin(response.solution(), " ");
    EXPECT_TRUE(SolutionIsFeasible(
        model_proto, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
    ++count;
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // 3 solutions when the constraint is enforced, 2^11 otherwise.
  EXPECT_EQ(count, 3 + 2048);
}

TEST(SolveCpModelTest, HintWithCore) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 8 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      scaling_factor: 1
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 2, 3 ]
    }
  )pb");
  Model model;
  model.Add(NewSatParameters("optimize_with_core:true, linearization_level:0"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(2.0, response.objective_value());
}

TEST(SolveCpModelTest, BadHintWithCore) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 8 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective { vars: 2 scaling_factor: 1 coeffs: 1 }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 4, 5 ]
    }
  )pb");
  Model model;
  model.Add(NewSatParameters("optimize_with_core:true, linearization_level:0"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(2.0, response.objective_value());
}

TEST(SolveCpModelTest, EqualWeightAmoCompressionWithCore) {
  CpModelProto model_proto;
  constexpr int kGroupSize = 36;
  for (int i = 0; i < 2 * kGroupSize; ++i) {
    auto* var = model_proto.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  auto* exo1 = model_proto.add_constraints()->mutable_exactly_one();
  auto* exo2 = model_proto.add_constraints()->mutable_exactly_one();
  auto* obj = model_proto.mutable_objective();
  for (int i = 0; i < kGroupSize; ++i) {
    exo1->add_literals(i);
    obj->add_vars(i);
    obj->add_coeffs(i < kGroupSize / 2 ? 2 : 5);
  }
  for (int j = 0; j < kGroupSize; ++j) {
    const int var = kGroupSize + j;
    exo2->add_literals(var);
    obj->add_vars(var);
    obj->add_coeffs(j < kGroupSize / 2 ? 3 : 7);
  }
  // Make the cheap half of exo1 incompatible with the cheap half of exo2.
  for (int i = 0; i < kGroupSize / 2; ++i) {
    for (int j = 0; j < kGroupSize / 2; ++j) {
      auto* clause = model_proto.add_constraints()->mutable_bool_or();
      clause->add_literals(-(i + 1));
      clause->add_literals(-(kGroupSize + j + 1));
    }
  }
  Model model;
  model.Add(
      NewSatParameters("optimize_with_core:true, linearization_level:0, "
                       "cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(8.0, response.objective_value());
}

TEST(SolveCpModelTest, PrimaryAmoFoldingSoundnessWithCore) {
  // Test both a true primary ExactlyOne (size 105) and a primary AtMostOne (not
  // ExactlyOne, size 105) where all primary literals can be 0 while y = 1.
  for (const bool is_exactly_one : {false, true}) {
    CpModelProto model_proto;
    for (int i = 0; i < 107; ++i) {
      auto* var = model_proto.add_variables();
      var->add_domain(0);
      var->add_domain(1);
    }
    auto* amo_ct = model_proto.add_constraints();
    for (int i = 0; i < 105; ++i) {
      if (is_exactly_one) {
        amo_ct->mutable_exactly_one()->add_literals(i);
      } else {
        amo_ct->mutable_at_most_one()->add_literals(i);
      }
    }
    // Variable 105 (y) and Variable 106 (y2) form an AMO {y, y2}.
    auto* y_amo = model_proto.add_constraints()->mutable_at_most_one();
    y_amo->add_literals(105);
    y_amo->add_literals(106);

    // Primary literals 0..49 imply y (105), and 50..104 imply ~y (-106).
    for (int i = 0; i < 50; ++i) {
      auto* clause = model_proto.add_constraints()->mutable_bool_or();
      clause->add_literals(-(i + 1));
      clause->add_literals(105);
      // Also forbid 0..49 so that if is_exactly_one is false, all 0..104 can be
      // 0 while y = 1.
      if (!is_exactly_one) {
        model_proto.add_constraints()->mutable_bool_or()->add_literals(
            -(i + 1));
      }
    }
    for (int i = 50; i < 105; ++i) {
      auto* clause = model_proto.add_constraints()->mutable_bool_or();
      clause->add_literals(-(i + 1));
      clause->add_literals(-106);
    }
    // Require y (105) or y2 (106) to be true.
    auto* req = model_proto.add_constraints()->mutable_bool_or();
    req->add_literals(105);
    req->add_literals(106);

    auto* obj = model_proto.mutable_objective();
    for (int i = 0; i < 105; ++i) {
      obj->add_vars(i);
      obj->add_coeffs(i < 50 ? 2 : 3);
    }
    obj->add_vars(105);
    obj->add_coeffs(5);
    obj->add_vars(106);
    obj->add_coeffs(10);

    Model model;
    model.Add(
        NewSatParameters("optimize_with_core:true, linearization_level:0, "
                         "cp_model_presolve:false"));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    // When is_exactly_one is true, picking i in 0..49 forces y=1 (cost 2+5=7).
    // When is_exactly_one is false, all 0..104 can be 0 and y=1 (cost 5).
    EXPECT_EQ(response.objective_value(), is_exactly_one ? 7.0 : 5.0);
  }
}

TEST(SolveCpModelTest, ForcedBadHint) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 8 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective { vars: 2 scaling_factor: 1 coeffs: 1 }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 4, 5 ]
    }
  )pb");
  Model model;
  model.Add(NewSatParameters(
      "fix_variables_to_their_hinted_value:true, linearization_level:0"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, UnforcedBadHint) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 8 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective { vars: 2 scaling_factor: 1 coeffs: 1 }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 4, 5 ]
    }
  )pb");
  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, HintWithNegativeRef) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    solution_hint { vars: -1 values: 1 }
  )pb");
  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(SolveCpModelTest, SolutionHintBasicTest) {
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_num_workers(1);
  for (int loop = 0; loop < 50; ++loop) {
    CpModelProto model_proto;

    // Because the random problem might be UNSAT, we loop a few times until we
    // have a SAT one.
    for (;;) {
      model_proto = Random3SatProblem(200, 3);

      // Find a solution.
      Model model;
      model.Add(NewSatParameters(params));
      const CpSolverResponse response = SolveCpModel(model_proto, &model);
      if (response.status() != CpSolverStatus::OPTIMAL) continue;
      if (response.num_conflicts() == 0) continue;

      // Copy the solution to the hint.
      for (int i = 0; i < response.solution_size(); ++i) {
        model_proto.mutable_solution_hint()->add_vars(i);
        model_proto.mutable_solution_hint()->add_values(response.solution(i));
      }
      break;
    }

    // Now solve again, we should have no conflict!
    {
      Model model;
      int num_solution = 0;
      model.Add(NewSatParameters(params));
      model.Add(NewFeasibleSolutionObserver(
          [&num_solution](const CpSolverResponse& /*r*/) { num_solution++; }));
      const CpSolverResponse response = SolveCpModel(model_proto, &model);
      EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      EXPECT_EQ(response.num_conflicts(), 0);
      EXPECT_EQ(num_solution, 1);
    }
  }
}

TEST(SolveCpModelTest, SolutionHintRepairTest) {
  SatParameters params;
  params.set_num_workers(1);
  params.set_cp_model_presolve(false);

  // NOTE(user): This test doesn't ensure that the hint is repaired. It only
  // makes sure that the solver doesn't crash if the hint is perturbed.
  CpModelProto model_proto;

  // Because the random problem might be UNSAT, we loop a few times until we
  // have a SAT one.
  for (;;) {
    model_proto = Random3SatProblem(200, 3);

    // Find a solution.
    Model model;
    model.Add(NewSatParameters(params));

    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    if (response.status() != CpSolverStatus::OPTIMAL) continue;
    if (response.num_conflicts() == 0) continue;

    // Copy the solution to the hint with small perturbation.
    model_proto.mutable_solution_hint()->add_vars(0);
    model_proto.mutable_solution_hint()->add_values(response.solution(0) ^ 1);
    for (int i = 1; i < response.solution_size(); ++i) {
      model_proto.mutable_solution_hint()->add_vars(i);
      model_proto.mutable_solution_hint()->add_values(response.solution(i));
    }
    break;
  }

  // Now solve again.
  {
    Model model;
    params.set_repair_hint(true);
    model.Add(NewSatParameters(params));
    int num_solution = 0;
    model.Add(NewFeasibleSolutionObserver(
        [&num_solution](const CpSolverResponse& /*r*/) { num_solution++; }));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(num_solution, 1);
  }
}

TEST(SolveCpModelTest, SolutionHintMinimizeL1DistanceTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 1, 2, 4, 8 ]
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 0, 1, 0, 1 ]
    }
  )pb");

  // TODO(user): Instead, we might change the presolve to always try to keep the
  // given hint feasible.
  Model model;
  SatParameters params;
  params.set_repair_hint(true);
  params.set_stop_after_first_solution(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_num_workers(1);
  model.Add(NewSatParameters(params));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_THAT(response.status(),
              AnyOf(Eq(CpSolverStatus::OPTIMAL), Eq(CpSolverStatus::FEASIBLE)));
  EXPECT_THAT(response.objective_value(), AnyOf(Eq(1), Eq(2), Eq(4), Eq(8)));
}

TEST(SolveCpModelTest, SolutionHintObjectiveTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 1, 2, 3, 4 ]
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 1, 0, 0, 1 ]
    }
  )pb");
  Model model;
  std::vector<double> solutions;
  SatParameters* parameters = model.GetOrCreate<SatParameters>();
  parameters->set_cp_model_presolve(false);
  parameters->set_log_search_progress(true);
  model.Add(
      NewFeasibleSolutionObserver([&solutions](const CpSolverResponse& r) {
        solutions.push_back(r.objective_value());
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  ASSERT_GE(solutions.size(), 2);
  EXPECT_EQ(solutions[0], 5.0);
  EXPECT_EQ(solutions.back(), 0.0);
}

TEST(SolveCpModelTest, SolutionHintOptimalObjectiveTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ -1, 2, 3, -4 ]
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 1, 0, 0, 1 ]
    }
  )pb");
  Model model;
  std::vector<double> solutions;
  model.Add(
      NewFeasibleSolutionObserver([&solutions](const CpSolverResponse& r) {
        solutions.push_back(r.objective_value());
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(solutions.size(), 1);
  EXPECT_EQ(solutions[0], -5.0);
}

TEST(SolveCpModelTest, SolutionHintEnumerateTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    constraints {
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, 1 ]
        domain: [ 10, 10 ]
      }
    }
    solution_hint { vars: 0 values: -1 }
  )pb");
  Model model;
  SatParameters parameters;
  parameters.set_cp_model_presolve(false);
  parameters.set_enumerate_all_solutions(true);
  model.Add(NewSatParameters(parameters));
  int num_solutions = 0;
  model.Add(NewFeasibleSolutionObserver(
      [&num_solutions](const CpSolverResponse& /*r*/) { num_solutions++; }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(num_solutions, 11);
}

TEST(SolveCpModelTest, SolutionHintAndAffineRelation) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 4, 4, 8, 8, 12, 12 ] }
    variables { domain: [ 2, 2, 4, 4, 6, 6 ] }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 8, 4 ]
    }
  )pb");
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_stop_after_first_solution(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::FEASIBLE);
  EXPECT_EQ(response.solution(0), 8);
  EXPECT_EQ(response.solution(1), 4);
  EXPECT_EQ(response.num_conflicts(), 0);
}

TEST(SolveCpModelTest, MultipleEnforcementLiteral) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 25 + 25 + 25 + /*when enforced*/ 5);
}

TEST(SolveCpModelTest, IntProdWithNonAffineExpressions) {
  // z = (x-2y-1)^2 = (3-x)(1+x)
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ -5, 5 ] }  # x
    variables { domain: [ -5, 5 ] }  # y
    variables { domain: [ -5, 5 ] }  # z
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, -2 ]
          offset: -1
        }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, -2 ]
          offset: -1
        }
      }
    }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 offset: 3 }
        exprs { vars: 0 coeffs: 1 offset: 1 }
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  absl::flat_hash_set<std::vector<int>> solutions;
  model.Add(NewFeasibleSolutionObserver([&solutions](
                                            const CpSolverResponse& response) {
    solutions.insert({response.solution().begin(), response.solution().end()});
  }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_THAT(solutions,
              testing::UnorderedElementsAre(testing::ElementsAre(-1, -1, 0),
                                            testing::ElementsAre(1, -1, 4),
                                            testing::ElementsAre(1, 1, 4),
                                            testing::ElementsAre(3, 1, 0)));
}

TEST(SolveCpModelTest, TightenedDomains) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 7 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_fill_tightened_domains_in_response(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  CpSolverResponse response_with_domains_only;
  *response_with_domains_only.mutable_tightened_variables() =
      response.tightened_variables();

  const CpSolverResponse expected_domains = ParseTestProto(R"pb(
    tightened_variables { domain: [ 0, 5 ] }
    tightened_variables { domain: [ 1, 3 ] }
    tightened_variables { domain: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(expected_domains,
              testing::EqualsProto(response_with_domains_only));
}

TEST(SolveCpModelTest, TightenedDomainsAfterPresolve) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 7 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_fill_tightened_domains_in_response(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_stop_after_presolve(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  CpSolverResponse response_with_domains_only;
  *response_with_domains_only.mutable_tightened_variables() =
      response.tightened_variables();

  const CpSolverResponse expected_domains = ParseTestProto(R"pb(
    tightened_variables { domain: [ 0, 5 ] }
    tightened_variables { domain: [ 1, 3 ] }
    tightened_variables { domain: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(expected_domains,
              testing::EqualsProto(response_with_domains_only));
}

TEST(SolveCpModelTest, TightenedDomains2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 100 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 1
        coeffs: 1
        domain: [ 90, 100 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_fill_tightened_domains_in_response(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  CpSolverResponse response_with_domains_only;
  *response_with_domains_only.mutable_tightened_variables() =
      response.tightened_variables();

  const CpSolverResponse expected_domains = ParseTestProto(R"pb(
    tightened_variables { domain: [ 0, 1 ] }
    tightened_variables { domain: [ 0, 10, 90, 100 ] }
  )pb");
  EXPECT_THAT(expected_domains,
              testing::EqualsProto(response_with_domains_only));
}

TEST(SolveCpModelTest, TightenedDomainsIfInfeasible) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 80, 87 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_fill_tightened_domains_in_response(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(CpSolverStatus::INFEASIBLE, response.status());
  EXPECT_TRUE(response.tightened_variables().empty());
}

TEST(SolveCpModelTest, PermutedObjectiveNoPresolve) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 7, 10 ] }
    variables { domain: [ 4, 10 ] }
    variables { domain: [ 5, 10 ] }
    objective {
      vars: [ 2, 1, 0 ]
      coeffs: [ 1, 2, 3 ]
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());
}

TEST(SolveCpModelTest, TriviallyInfeasibleAssumptions) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    assumptions: [ 0, 1 ]
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(1));
}

TEST(SolveCpModelTest, TriviallyInfeasibleNegatedAssumptions) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    assumptions: [ 0, -2 ]
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(-2));
}

TEST(SolveCpModelTest, IntegralLpSolutionsRespectAssumptions) {
  for (const bool negate_assumptions : {false, true}) {
    SCOPED_TRACE(negate_assumptions);
    CpModelProto model_proto = ParseTestProto(R"pb(
      variables { domain: [ -2147483648, 2147483648 ] }
      variables { domain: [ -2147483648, 2147483648 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      # x - y >= 1 and y - x >= 1 cannot both hold.
      constraints {
        enforcement_literal: 2
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 1, -1 ]
          domain: [ 1, 9223372036854775807 ]
        }
      }
      constraints {
        enforcement_literal: 3
        linear {
          vars: [ 1, 0 ]
          coeffs: [ 1, -1 ]
          domain: [ 1, 9223372036854775807 ]
        }
      }
      assumptions: [ 2, 3 ]
    )pb");
    if (negate_assumptions) {
      for (int i = 0; i < 2; ++i) {
        const int literal = -model_proto.assumptions(i) - 1;
        model_proto.set_assumptions(i, literal);
        model_proto.mutable_constraints(i)->set_enforcement_literal(0, literal);
      }
    }

    SatParameters params;
    params.set_num_workers(1);
    params.set_linearization_level(2);
    params.set_keep_all_feasible_solutions_in_presolve(true);
    params.set_permute_variable_randomly(false);
    params.set_permute_presolve_constraint_order(false);
    params.set_use_absl_random(false);
    params.set_max_deterministic_time(1);
    // An integral LP solution with both guards disabled satisfies the
    // constraints, but violates the assumptions and must not be reported.
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
    EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
                UnorderedElementsAre(model_proto.assumptions(0),
                                     model_proto.assumptions(1)));
  }
}

TEST(SolveCpModelTest, AssumptionsAndInfeasibility) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 4, 4 ]
      }
    }
    assumptions: [ 0 ]
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(0));
}

TEST(SolveCpModelTest, AssumptionsAndInfeasibility2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 4, 4 ]
      }
    }
    assumptions: [ 3, 0, 2 ]
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(0));
}

TEST(SolveCpModelTest, AssumptionsAndInfeasibility3) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # a
    variables { domain: [ 0, 1 ] }  # b
    variables { domain: [ 0, 1 ] }  # i1
    variables { domain: [ 0, 1 ] }  # i2
    variables { domain: [ 0, 1 ] }  # i3
    variables { domain: [ 0, 1 ] }  # i4
    constraints {
      enforcement_literal: 2
      bool_or { literals: [ -1, 1 ] }
    }
    constraints {
      enforcement_literal: 3
      bool_or { literals: [ 0, 1 ] }
    }
    constraints {
      enforcement_literal: 4
      bool_or { literals: [ -2, -1 ] }
    }
    constraints {
      enforcement_literal: 5
      bool_or { literals: [ -2 ] }
    }
    assumptions: [ 2, 3, 4, 5 ]
  )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(2, 3, 5));
}

TEST(SolveCpModelTest, PureSatPresolveWithFixedAssumption) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }  # 0: unused fixed var
    variables { domain: [ 0, 0 ] }  # 1: fixed-false assumption
    variables { domain: [ 0, 1 ] }  # 2: free var in clause
    constraints { bool_or { literals: [ 2 ] } }
    assumptions: [ 1 ]
  )pb");

  SatParameters params;
  params.set_cp_model_pure_sat_presolve(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(1));
}

TEST(SolveCpModelTest, FixedFalseAssumptionMergedWithFixedConstantVar) {
  // var 0 is fixed to 0 and kept alive by a circuit constraint (NOT in
  // assumptions). var 1 is fixed to 0 and IS in assumptions. Even though
  // presolve's constant_to_index merges var 1 onto var 0, the unsat core must
  // return original assumption 1 (not 0).
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }  # 0: fixed arc in circuit
    variables { domain: [ 0, 0 ] }  # 1: fixed-false assumption
    variables { domain: [ 0, 1 ] }  # 2: free arc 0 -> 1
    variables { domain: [ 0, 1 ] }  # 3: free arc 1 -> 0
    variables { domain: [ 0, 1 ] }  # 4: self-loop 0 -> 0
    variables { domain: [ 0, 1 ] }  # 5: self-loop 1 -> 1
    constraints {
      circuit {
        tails: [ 0, 0, 1, 1, 0 ]
        heads: [ 1, 0, 0, 1, 1 ]
        literals: [ 2, 4, 3, 5, 0 ]
      }
    }
    assumptions: [ 1 ]
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(1));
}

TEST(SolveCpModelTest, AssumptionsMappedToAffineRepresentative) {
  // Assumption var 1 is affine-equivalent to non-assumption rep var 0
  // (var 1 == var 0). Unsat core must report original assumption 1 (not 0).
  const CpModelProto positive_equiv = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: rep (not in assumptions)
    variables { domain: [ 0, 1 ] }  # 1: == 0 (in assumptions)
    variables { domain: [ 0, 1 ] }  # 2: unrelated assumption
    variables { domain: [ 0, 1 ] }  # 3: helper
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ 3 ] }
    }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ -4 ] }
    }
    assumptions: [ 2, 1 ]
  )pb");

  // Negated equivalence: var 1 == 1 - var 0, assumption is 1 (so rep lit is
  // ~0). Unsat core must still report original assumption 1 (not -1).
  const CpModelProto negated_equiv = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: rep (not in assumptions)
    variables { domain: [ 0, 1 ] }  # 1: == 1 - 0 (in assumptions)
    variables { domain: [ 0, 1 ] }  # 2: helper
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: -1
      bool_or { literals: [ 2 ] }
    }
    constraints {
      enforcement_literal: -1
      bool_or { literals: [ -3 ] }
    }
    assumptions: [ 1 ]
  )pb");

  for (const bool permute : {false, true}) {
    for (const bool presolve : {false, true}) {
      SatParameters params;
      params.set_cp_model_presolve(presolve);
      params.set_permute_variable_randomly(permute);
      params.set_random_seed(42);

      const CpSolverResponse r1 = SolveWithParameters(positive_equiv, params);
      EXPECT_EQ(r1.status(), CpSolverStatus::INFEASIBLE);
      EXPECT_THAT(r1.sufficient_assumptions_for_infeasibility(),
                  testing::ElementsAre(1));

      const CpSolverResponse r2 = SolveWithParameters(negated_equiv, params);
      EXPECT_EQ(r2.status(), CpSolverStatus::INFEASIBLE);
      EXPECT_THAT(r2.sufficient_assumptions_for_infeasibility(),
                  testing::ElementsAre(1));
    }
  }

  // Feasible case with negated equivalence and debug_postsolve_with_full_solver
  // verifies mapping_proto_.assumptions() is also satisfied during postsolve.
  const CpModelProto feasible_negated = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: rep
    variables { domain: [ 0, 1 ] }  # 1: == 1 - 0
    variables { domain: [ 0, 1 ] }  # 2: helper
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints { bool_or { literals: [ 0, 2 ] } }
    assumptions: [ 1 ]
  )pb");
  for (const bool full_postsolve : {false, true}) {
    SatParameters params;
    params.set_debug_postsolve_with_full_solver(full_postsolve);
    const CpSolverResponse resp = SolveWithParameters(feasible_negated, params);
    ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp.solution(0), 0);
    EXPECT_EQ(resp.solution(1), 1);
    EXPECT_EQ(resp.solution(2), 1);
  }
}

TEST(SolveCpModelTest, AssumptionsContradictoryAndEquivalentViaAffine) {
  // var 0 + var 1 == 1 and assumptions: [0, 1] -> both map to opposite
  // polarities of rep var 0, and core must report both original assumptions.
  const CpModelProto contradictory = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints { bool_or { literals: [ 0, 2 ] } }
    assumptions: [ 0, 1, 2 ]
  )pb");

  // var 0 == var 1 and assumptions: [1, 0] -> deduplicated; a single original
  // assumption is sufficient because var 0 == var 1 is enforced by the model.
  const CpModelProto equivalent = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ 2 ] }
    }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ -3 ] }
    }
    assumptions: [ 1, 0 ]
  )pb");

  for (const bool permute : {false, true}) {
    SatParameters params;
    params.set_permute_variable_randomly(permute);
    params.set_random_seed(7);

    const CpSolverResponse r1 = SolveWithParameters(contradictory, params);
    EXPECT_EQ(r1.status(), CpSolverStatus::INFEASIBLE);
    EXPECT_THAT(r1.sufficient_assumptions_for_infeasibility(),
                testing::UnorderedElementsAre(0, 1));

    const CpSolverResponse r2 = SolveWithParameters(equivalent, params);
    EXPECT_EQ(r2.status(), CpSolverStatus::INFEASIBLE);
    EXPECT_THAT(
        r2.sufficient_assumptions_for_infeasibility(),
        testing::AnyOf(testing::ElementsAre(0), testing::ElementsAre(1)));
  }
}

TEST(SolveCpModelTest, AssumptionsWithEarlyFixedVariableRemoval) {
  // Build a model with > 1000 fixed variables (> 50% fixed) so
  // MaybeRemoveFixedVariables() runs before RegisterVariablesUsedInAssumptions,
  // and verify affine-remapped assumptions still map back to original literals.
  CpModelProto model_proto;
  constexpr int kNumFixed = 1050;
  for (int i = 0; i < kNumFixed; ++i) {
    auto* v = model_proto.add_variables();
    v->add_domain(0);
    v->add_domain(0);
  }
  const int rep_var = model_proto.variables_size();
  for (int i = 0; i < 3; ++i) {
    auto* v = model_proto.add_variables();
    v->add_domain(0);
    v->add_domain(1);
  }
  const int assumed_var = rep_var + 1;
  const int helper_var = rep_var + 2;

  // rep_var == assumed_var.
  auto* eq = model_proto.add_constraints()->mutable_linear();
  eq->add_vars(rep_var);
  eq->add_coeffs(1);
  eq->add_vars(assumed_var);
  eq->add_coeffs(-1);
  eq->add_domain(0);
  eq->add_domain(0);

  // rep_var => helper_var and rep_var => ~helper_var.
  auto* c1 = model_proto.add_constraints();
  c1->add_enforcement_literal(rep_var);
  c1->mutable_bool_or()->add_literals(helper_var);
  auto* c2 = model_proto.add_constraints();
  c2->add_enforcement_literal(rep_var);
  c2->mutable_bool_or()->add_literals(NegatedRef(helper_var));

  // Include both a fixed-true negated assumption (~0) and the affine assumption
  // (assumed_var).
  model_proto.add_assumptions(NegatedRef(0));
  model_proto.add_assumptions(assumed_var);

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_THAT(response.sufficient_assumptions_for_infeasibility(),
              testing::ElementsAre(assumed_var));
}

TEST(SolveCpModelTest, RegressionTest) {
  // This used to wrongly return UNSAT.
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: -2
      bool_or { literals: -1 }
    }
  )pb");
  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

// This used to crash because of how nodes with no arcs were handled.
TEST(SolveCpModelTest, RouteConstraintRegressionTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      routes {
        tails: [ 0, 1, 3 ]
        heads: [ 1, 3, 0 ]
        literals: [ 0, 2, 1 ]
      }
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(SolveCpModelTest, ObjectiveInnerObjectiveBasic) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 2, 10 ] }
    variables { domain: [ 2, 10 ] }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 2 ]
      scaling_factor: 10
      offset: 5
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 10 * (6 + 5));
  EXPECT_EQ(response.best_objective_bound(), 10 * (6 + 5));
  EXPECT_EQ(response.inner_objective_lower_bound(), 6);
  EXPECT_EQ(response.inner_objective_value(), 6);
}

TEST(SolveCpModelTest, ObjectiveInnerObjectiveFixedByUnaryConstraint) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 2, 2 ]
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 3 ]
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 6);
  EXPECT_EQ(response.best_objective_bound(), 6);
  EXPECT_EQ(response.inner_objective_lower_bound(), 6);
  EXPECT_EQ(response.inner_objective_value(), 6);
}

TEST(SolveCpModelTest, ObjectiveDomainWithCore) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 6, 100 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      scaling_factor: 1
      domain: [ 3, 4, 8, 10 ]
    }
  )pb");
  Model model;
  SatParameters params;
  params.set_optimize_with_core(true);
  params.set_linearization_level(0);
  params.set_log_search_progress(true);
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(8.0, response.objective_value());
}

TEST(SolveCpModelTest, ObjectiveDomainWithCore2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 6, 8 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      scaling_factor: 1
      domain: [ 3, 4, 9, 10 ]
    }
  )pb");
  Model model;
  SatParameters params;
  params.set_optimize_with_core(true);
  params.set_linearization_level(0);
  params.set_log_search_progress(true);
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, EnumerateAllSolutionsReservoir) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 1, 4 ] }
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: -1 }
        level_changes: { offset: 3 }
        level_changes: { offset: -3 }
        min_level: 0
        max_level: 3
      }
    }
  )pb");

  // We can have (var0 <= var1) <= (var2 <= var3) or the other way.
  for (const bool encode : {true, false}) {
    SatParameters params;
    params.set_enumerate_all_solutions(true);
    params.set_expand_reservoir_constraints(encode);
    Model model;
    model.Add(NewSatParameters(params));
    int count = 0;
    model.Add(
        NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
          LOG(INFO) << absl::StrJoin(response.solution(), " ");
          ++count;
        }));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(count, 89);
  }
}

TEST(SolveCpModelTest, EmptyModel) {
  const CpModelProto model_proto = ParseTestProto(R"pb()pb");
  SatParameters params;
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, EmptyOptimizationModel) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective { offset: 0 }
  )pb");
  SatParameters params;
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, EmptyOptimizationModelBuggy) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective { offset: 0 }
  )pb");
  SatParameters params;
  params.set_num_workers(1);
  params.set_log_search_progress(true);

  // This causes the inner solver to abort before finding the empty solution!
  params.set_max_number_of_conflicts(0);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
}

TEST(SolveCpModelTest, EmptyOptimizationModelMultiThread) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective { offset: 0 }
  )pb");
  SatParameters params;
  params.set_log_search_progress(true);

  // This causes the inner solver to abort before finding the empty solution!
  // In non-interleave mode, everyone aborts and we finish with UNKNOWN.
  params.set_max_number_of_conflicts(0);
  params.set_num_workers(8);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, EmptyOptimizationModelBuggyInterleave) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective { offset: 0 }
  )pb");
  SatParameters params;
  params.set_log_search_progress(true);

  // This causes each chunk to abort right away with UNKNOWN. But because we are
  // in chunked mode, we always reschedule full solver and we never finish if
  // there is no time limit.
  //
  // TODO(user): Fix this behavior by not rescheduling in this case?
  params.set_max_number_of_conflicts(0);
  params.set_num_workers(8);
  params.set_interleave_search(true);
  params.set_use_feasibility_jump(false);
  params.set_interleave_batch_size(10);
  params.set_max_time_in_seconds(1);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);

  // The feasibility jump solver does not care about max_number_of_conflicts(),
  // so it finds the empty solution. But it is disabled in interleaved search.
  EXPECT_THAT(response.status(), testing::Eq(CpSolverStatus::UNKNOWN));
}

TEST(PresolveCpModelTest, Issue4068) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      no_overlap_2d {
        x_intervals: [ 1, 2 ]
        y_intervals: [ 3, 4 ]
      }
    }
    constraints {
      interval {
        start {}
        end {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        size {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      interval {
        start {}
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      interval {
        start {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
        end {
          vars: [ 2 ]
          coeffs: [ 1 ]
          offset: 2
        }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { offset: 2 }
        end {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: 2
        }
        size {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(cp_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 2);
}

TEST(PresolveCpModelTest, EmptyExactlyOne) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints { exactly_one {} }
  )pb");
  Model model;
  const CpSolverResponse response = SolveCpModel(cp_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, PresolveStatusChangeCallbacks) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 5, 5 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective {
      vars: [ 0, 2 ]
      coeffs: [ 1, 2 ]
    }
  )pb");
  Model model;
  std::vector<SolverStatusChangeInfo> presolve_events;
  model.GetOrCreate<SharedResponseManager>()->AddStatusChangeCallback(
      [&presolve_events](const SolverStatusChangeInfo& info) {
        if (info.presolve_started || info.presolve_ended) {
          presolve_events.push_back(info);
        }
      });
  const CpSolverResponse response = SolveCpModel(cp_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(presolve_events.size(), 2);
  EXPECT_TRUE(presolve_events[0].presolve_started);
  EXPECT_FALSE(presolve_events[0].presolve_ended);
  EXPECT_EQ(presolve_events[0].num_variables, 3);
  EXPECT_EQ(presolve_events[0].num_constraints, 2);
  EXPECT_EQ(presolve_events[0].num_terms, 4);

  EXPECT_FALSE(presolve_events[1].presolve_started);
  EXPECT_TRUE(presolve_events[1].presolve_ended);
  EXPECT_EQ(presolve_events[1].num_variables, 0);
  EXPECT_EQ(presolve_events[1].num_constraints, 0);
  EXPECT_EQ(presolve_events[1].num_terms, 0);
}

TEST(PresolveCpModelTest, EmptyConstantProduct) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints { int_prod { target { offset: 2 } } })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, EmptyElement) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints { element {} })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, EmptyCumulativeNegativeCapacity) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints { cumulative { capacity { offset: -1 } } })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, BadAutomaton) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints {
      automaton {
        transition_tail: -2
        transition_head: -1
        transition_label: 1
        exprs { coeffs: 1 }
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, ConstantEnforcementLiteral) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    constraints {
      enforcement_literal: -1
      bool_xor {}
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, EmptySearchStrategyExpr) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints {}
    search_strategy {
      domain_reduction_strategy: SELECT_UPPER_HALF
      exprs {}
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, ConstantSearchStrategyExpr) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    constraints {}
    search_strategy {
      domain_reduction_strategy: SELECT_UPPER_HALF
      exprs { offset: 1 }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NegativeElement) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints { element { target: -1 vars: -1 } }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, NegativeAutomaton) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    constraints {
      automaton {
        final_states: 3
        transition_tail: 0
        transition_head: 0
        transition_label: 0
        vars: [ -1 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, ImpossibleInterval) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end {}
        size {}
      }
    })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, BadCumulative) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    constraints { cumulative { capacity { vars: 0 coeffs: -1 } } })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, NegatedStrategy) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 4617263143898057573 ] }
    variables { domain: [ 1, 1 ] }
    search_strategy { variables: -1 }
    assumptions: 1)pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, CumulativeWithOverflow) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 3, 3 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      enforcement_literal: 0
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 3 coeffs: 1 }
        size { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      cumulative {
        intervals: 0
        demands { offset: 4402971607593202523 }
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, CumulativeWithOverflow2) {
  const CpModelProto cp_model =
      ParseTestProto(
          R"pb(
            variables { domain: [ 1, 10 ] }
            variables { domain: [ 1, 10 ] }
            constraints {
              cumulative { capacity { vars: 0 coeffs: 0 offset: -1 } }
            })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, NoOverlap2dCornerCase) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        constraints {
          enforcement_literal: 2
          interval {
            start { vars: 0 coeffs: 1 }
            end { vars: 1 coeffs: 1 }
            size { offset: 3 }
          }
        }
        constraints {
          enforcement_literal: 2
          interval {
            start { vars: 3 coeffs: 1 }
            end { vars: 2 coeffs: 1 }
            size { offset: 2 }
          }
        }
        constraints { no_overlap_2d { x_intervals: 0 y_intervals: 1 } }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, BadDivision) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 1, 4 ] }
        constraints {
          int_div {
            target { vars: 1 coeffs: 0 }
            exprs { offset: 1 }
            exprs { vars: 1 coeffs: 0 offset: 1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, CumulativeWithNegativeCapacity) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 2, 6 ] }
        constraints {
          enforcement_literal: 1
          interval {
            start { vars: 2 coeffs: 1 }
            end { vars: 4 coeffs: 1 }
            size { vars: 3 coeffs: 1 }
          }
        }
        constraints {
          cumulative {
            capacity { offset: -1 }
            intervals: 0
            demands { vars: 0 coeffs: -1 offset: 1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, TrivialTableNegated) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        constraints {
          table {
            values: [ 0, 1 ]
            negated: true
            exprs { offset: 1 }
            exprs { vars: 0 coeffs: 1 }
          }
        })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, TrivialTable) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        constraints {
          table {
            values: [ 0, 1 ]
            exprs { offset: 1 }
            exprs { vars: 0 coeffs: 1 }
          }
        })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(NoOverlap2dCpModelTest, RequiresLns) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables: {
      name: "x_0"
      domain: [ 0, 80 ]
    }
    variables: {
      name: "y_0"
      domain: [ 0, 40 ]
    }
    variables: {
      name: "x_1"
      domain: [ 0, 80 ]
    }
    variables: {
      name: "y_1"
      domain: [ 0, 60 ]
    }
    variables: {
      name: "x_2"
      domain: [ 0, 90 ]
    }
    variables: {
      name: "y_2"
      domain: [ 0, 50 ]
    }
    variables: { domain: [ 1, 1 ] }
    variables: { domain: [ 0, 200 ] }
    variables: { domain: [ 0, 200 ] }
    variables: { domain: [ 0, 200 ] }
    variables: { domain: [ 0, 200 ] }
    variables: { domain: [ 0, 200 ] }
    variables: { domain: [ 0, 200 ] }
    constraints: {
      no_overlap_2d: {
        x_intervals: [ 1, 3, 5 ]
        y_intervals: [ 2, 4, 6 ]
      }
    }
    constraints: {
      name: "x_interval_0"
      enforcement_literal: 6
      interval: {
        start: { vars: 0 coeffs: 1 }
        end: { vars: 0 coeffs: 1 offset: 20 }
        size: { offset: 20 }
      }
    }
    constraints: {
      name: "y_interval_0"
      enforcement_literal: 6
      interval: {
        start: { vars: 1 coeffs: 1 }
        end: { vars: 1 coeffs: 1 offset: 60 }
        size: { offset: 60 }
      }
    }
    constraints: {
      name: "x_interval_1"
      enforcement_literal: 6
      interval: {
        start: { vars: 2 coeffs: 1 }
        end: { vars: 2 coeffs: 1 offset: 20 }
        size: { offset: 20 }
      }
    }
    constraints: {
      name: "y_interval_1"
      enforcement_literal: 6
      interval: {
        start: { vars: 3 coeffs: 1 }
        end: { vars: 3 coeffs: 1 offset: 40 }
        size: { offset: 40 }
      }
    }
    constraints: {
      name: "x_interval_2"
      enforcement_literal: 6
      interval: {
        start: { vars: 4 coeffs: 1 }
        end: { vars: 4 coeffs: 1 offset: 10 }
        size: { offset: 10 }
      }
    }
    constraints: {
      name: "y_interval_2"
      enforcement_literal: 6
      interval: {
        start: { vars: 5 coeffs: 1 }
        end: { vars: 5 coeffs: 1 offset: 50 }
        size: { offset: 50 }
      }
    }
    constraints: {
      linear: {
        vars: [ 7, 0, 2 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ 0, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 7, 0, 2 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ 0, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 8, 0, 4 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ 10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 8, 0, 4 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ -10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 9, 2, 4 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ 10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 9, 2, 4 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ -10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 10, 1, 3 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ 20, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 10, 1, 3 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ -20, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 11, 1, 5 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ 10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 11, 1, 5 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ -10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 12, 3, 5 ]
        coeffs: [ 1, -2, 2 ]
        domain: [ -10, 9223372036854775807 ]
      }
    }
    constraints: {
      linear: {
        vars: [ 12, 3, 5 ]
        coeffs: [ 1, 2, -2 ]
        domain: [ 10, 9223372036854775807 ]
      }
    }
    objective: {
      vars: [ 7, 8, 9, 10, 11, 12 ]
      coeffs: [ 1, 1, 1, 1, 1, 1 ]
    }
  )pb");
  SatParameters params;
  params.set_num_workers(16);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 120);
}
TEST(PresolveCpModelTest, TableWithOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -6055696632510658248, 10 ] }
        variables { domain: [ 0, 10 ] }
        constraints {
          table {
            vars: [ 1, 0 ]
            values: [ 2, 0 ]
            negated: true
          }
        })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, ProdOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 5 ] }
        variables { domain: [ 0, 5 ] }
        constraints {
          int_prod {
            target { offset: -3652538342751591977 }
            exprs { offset: -3 }
            exprs { vars: 0 coeffs: 0 offset: -3243792610144686519 }
            exprs {}
            exprs { offset: -1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, ModuloNotCanonical) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 10 ] }
        variables { domain: [ -2000000000000000000, 10 ] }
        variables { domain: [ 0, 10 ] }
        constraints {
          int_mod {
            target { vars: 1 coeffs: 1 offset: -4 }
            exprs { vars: 0 coeffs: 0 }
            exprs { offset: 3 }
          }
        }
        search_strategy { variables: [ 0, 1 ] })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, CumulativeWithOverflow3) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 2, 33554434 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 4, 4 ] }
        variables { domain: [ 6, 18014398509481990 ] }
        constraints {
          interval {
            start {}
            end { vars: 2 coeffs: 1 }
            size { vars: 4 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 3 coeffs: 1 }
            end { vars: 5 coeffs: 1 }
            size { vars: 4 coeffs: 1 }
          }
        }
        constraints {
          cumulative {
            capacity { vars: 8 coeffs: 129 }
            intervals: [ 0, 1 ]
            demands { vars: 2 coeffs: 1 offset: 1 }
            demands { vars: 7 coeffs: 1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, CumulativeWithOverflow4) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 2, 33554434 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 4, 32772 ] }
        variables { domain: [ 6, 3848116990577877790 ] }
        constraints {
          interval {
            start {}
            end { vars: 2 coeffs: 1 }
            size { vars: 4 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 3 coeffs: 1 }
            end { vars: 5 coeffs: 1 }
            size { vars: 4 coeffs: 1 }
          }
        }
        constraints {
          cumulative {
            capacity { vars: 8 coeffs: 1 }
            intervals: [ 0, 1 ]
            demands { vars: 6 coeffs: 1 offset: 1 }
            demands { vars: 7 coeffs: 1 offset: 1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, FoundByFuzzing) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1024 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 2048 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          linear {
            vars: [ 2, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 3, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          linear {
            vars: [ 5, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 6, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {}
        constraints {
          linear {
            vars: [ 9, 7 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          linear {
            vars: [ 3, 1, 10 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 1 ]
              coeffs: [ 1 ]
              offset: 1
            }
            end {
              vars: [ 3 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 10 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          linear {
            vars: [ 1, 2, 11 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 2 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 1 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 11 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          linear {
            vars: [ 6, 4, 12 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 4 ]
              coeffs: [ 1 ]
              offset: 1
            }
            end {
              vars: [ 6 ]
              coeffs: [ 1 ]
              offset: 1
            }
            size {
              vars: [ 12 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          linear {
            vars: [ 4, 5, 13 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 5 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 4 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 13 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          linear {
            vars: [ 9, 7, 14 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 7 ]
              coeffs: [ 1 ]
              offset: 1
            }
            end {
              vars: [ 9 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 14 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          linear {
            vars: [ 7, 8, 15 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start {
              vars: [ 8 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 7 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 15 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {}
        constraints {
          linear {
            vars: [ 6, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          enforcement_literal: [ -17 ]
          linear {
            vars: [ 4, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 16 ]
          interval {
            start {
              vars: [ 1 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 1 ]
              coeffs: [ 1 ]
              offset: 1
            }
            size { offset: 1 }
          }
        }
        constraints {
          interval {
            start {
              vars: [ 4 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 4 ]
              coeffs: [ 1 ]
              offset: 1
            }
            size { offset: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 8, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 9, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          enforcement_literal: [ -18 ]
          linear {
            vars: [ 7, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 17 ]
          interval {
            start {
              vars: [ 4 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 4 ]
              coeffs: [ 1 ]
              offset: 1
            }
            size { offset: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 7 ]
            coeffs: [ 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 1 ]
            coeffs: [ 1 ]
            domain: [ 1, 1 ]
          }
        }
        constraints {
          linear {
            vars: [ 18, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity {
              vars: [ 18 ]
              coeffs: [ 1 ]
            }
            intervals: [ 7, 11, 15 ]
            demands { offset: 1 }
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          linear {
            vars: [ 19, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity {
              vars: [ 19 ]
              coeffs: [ 1 ]
            }
            intervals: [ 9, 13, 17 ]
            demands { offset: 1 }
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          cumulative {
            capacity {
              vars: [ 20 ]
              coeffs: [ 1 ]
            }
            intervals: [ 21, 26 ]
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          linear {
            vars: [ 21, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity {
              vars: [ 21 ]
              coeffs: [ 1 ]
            }
            intervals: [ 22 ]
            demands { offset: 1 }
          }
        }
        constraints {
          enforcement_literal: [ 22 ]
          linear {
            vars: [ 2, 3 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          enforcement_literal: [ 23 ]
          linear {
            vars: [ 5, 6 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          enforcement_literal: [ 24 ]
          linear {
            vars: [ 8, 9 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        objective {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, AllDifferentNotCanonical) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 1, 4294967306 ] }
        variables { domain: [ 1, 6 ] }
        variables { domain: [ 0, 10 ] }
        variables { domain: [ 1, 10000000 ] }
        constraints {
          all_diff {
            exprs { vars: 1 coeffs: 0 }
            exprs {}
            exprs { vars: 1 coeffs: 2 }
            exprs { vars: 0 coeffs: -1 }
          }
        })pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, HintGetBrokenByPresolve) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          enforcement_literal: [ -1 ]
          table { vars: 1 }
        }
        constraints {
          enforcement_literal: [ -1 ]
          table {
            values: [ 9223372036854775807, 1 ]
            exprs {
              vars: [ 0 ]
              coeffs: [ 1 ]
              offset: 3562345932446661909
            }
            exprs {
              vars: [ 1 ]
              coeffs: [ 1 ]
            }
          }
        }
        objective {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2 ]
        }
        solution_hint {
          vars: [ 0, 1 ]
          values: [ 1, 0 ]
        })pb");
  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, DisjunctiveFromFuzzing) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 3, 140737488355331 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 2, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 offset: -1 }
            size { vars: 2 coeffs: -1 offset: 2199023255554 }
          }
        }
        constraints {
          interval {
            start { vars: 5 coeffs: 1 }
            end { vars: 7 coeffs: 1 }
            size { vars: 6 coeffs: 1 }
          }
        }
        constraints { no_overlap { intervals: [ 0, 0, 1, 1 ] } }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, PresolveChangesFeasibility) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 1, 1 ] }
        constraints { cumulative { capacity { vars: 1 coeffs: -1 } } }
        solution_hint { vars: 1 values: 6277701416517650879 }
      )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, PresolveChangesFeasibility2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          enforcement_literal: -1
          bool_and { literals: 0 }
        }
        objective {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ -1, 2, 3, -4 ]
        }
        solution_hint {
          vars: [ 0, 1, 2, 3 ]
          values: [ 1, 0, 0, 1 ]
        }
        assumptions: -1
      )pb");
  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, HintContradictsAssumptions) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }  # x
        variables { domain: [ 0, 1 ] }  # y
        constraints { bool_or { literals: 0 } }
        constraints { bool_or { literals: [ -1, -2 ] } }
        solution_hint { vars: 1 values: 1 }
        assumptions: 1
      )pb");
  CpSolverResponse response = SolveWithParameters(cp_model, SatParameters());
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, CumulativeOutOfBoundsRead) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 10 ] }
        variables { domain: [ 0, 10 ] }
        constraints { cumulative { capacity { vars: 0 coeffs: -1 } } }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, InverseCrash) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 1, 1 ] }
        constraints { inverse { f_direct: 1 f_inverse: 1 } }
        solution_hint { vars: 1 values: -1 })pb");
  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, CumulativeOutOfBoundsReadFixedDemand) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 4, 4 ] }
        variables { domain: [ 6, 6 ] }
        constraints {
          interval {
            start {}
            end { vars: 2 coeffs: 1 offset: 1 }
            size { vars: 2 coeffs: 1 offset: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 3 coeffs: 1 }
            end { vars: 5 coeffs: 1 }
            size { vars: 4 coeffs: 1 }
          }
        }
        constraints {
          cumulative {
            capacity { vars: 8 coeffs: 36028797018963969 }
            intervals: [ 0, 1 ]
            demands { vars: 6 coeffs: 1 offset: -3 }
            demands { vars: 8 coeffs: 1 }
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, PresolveChangesFeasibilityMultiplication) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 2327064070896255483, 2327067369431138070 ] }
        variables { domain: [ 257, 1099511627786 ] }
        constraints {
          int_prod {
            target { vars: 0 coeffs: 1 offset: -6 }
            exprs { vars: 1 coeffs: 3 offset: 2327064070896254706 }
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, BadNoOverlap2d) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 2, 6 ] }
        constraints {
          enforcement_literal: 0
          bool_or {}
        }
        constraints {
          enforcement_literal: 1
          interval {
            start { vars: 0 coeffs: 1 }
            end { vars: 3 coeffs: 1 offset: -4607772983994847345 }
            size { vars: 2 coeffs: 1 }
          }
        }
        constraints { no_overlap_2d { x_intervals: 1 y_intervals: 1 } }
      )pb");
  SatParameters params;

  params.set_use_timetabling_in_no_overlap_2d(true);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NoOverlapLinearizationOverflow) {
  // The linear constraint passes PossibleIntegerOverflow() (6 + 3e18 +
  // 1611686018427387890 + 7 = kint64max / 2), but the big-M linearization of
  // its lower bound, (3e18 + 5) * (not(b0) + not(b4)) + x1 + x2 - x3 >= 0, can
  // overflow.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ -3000000000000000000, 1611686018427387890 ] }
        variables { domain: [ 2, 7 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          enforcement_literal: [ 0, 4 ]
          linear {
            vars: [ 1, 2, 3 ]
            coeffs: [ 1, 1, -1 ]
            domain: [ 0, 0 ]
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, TableHintBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 576460752303423489 ] }
        variables { domain: [ 0, 268435457 ] }
        variables { domain: [ 0, 576460752303423489 ] }
        constraints {
          table {
            vars: 1
            values: [ 17179869184, 1 ]
            negated: true
          }
        }
        solution_hint {
          vars: [ 0, 1, 2, 3 ]
          values: [ 1, 0, 0, 1 ]
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, LinearizationBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -4040617518406929344, 10 ] }
        variables { domain: [ 6, 10 ] }
        variables { domain: [ 0, 10 ] }
        variables { domain: [ 1, 10000000 ] }
        constraints {
          all_diff {
            exprs {
              vars: 1
              coeffs: 18014398509481986
              offset: -1252623043085079047
            }
            exprs { vars: 0 coeffs: -1 }
            exprs { vars: 0 coeffs: -1 offset: -7 }
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, DetectDuplicateColumnsOverflow) {
  // The objective range is kint64max / 2, but the definition x0 + x1 - x of the
  // variable x replacing the duplicate columns x0 and x1 would overflow.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -4611686018427387898, 0 ] }
        variables { domain: [ 0, 5 ] }
        variables { domain: [ 0, 5 ] }
        objective {
          vars: [ 0, 1 ]
          coeffs: [ 1, 1 ]
          domain: [ 1, 7666432986417144262 ]
        })pb");
  SatParameters params;

  params.set_log_search_progress(true);
  params.set_cp_model_presolve(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, TableExpandPreservesSolutionHint) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 18014398509481985 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          enforcement_literal: -1
          table {
            values: [ 9223372036854775807, 1, 0 ]
            exprs { vars: 1 coeffs: 1 }
          }
        }
        solution_hint {
          vars: [ 0, 1, 2, 3 ]
          values: [ 1, 0, 0, 1 ]
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, TableExpandPreservesSolutionHint2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1, 18014398509481985, 18014398509481985 ] }
        variables { domain: [ 0, 18014398509481985 ] }
        variables { domain: [ 0, 18014398509481985 ] }
        constraints {
          enforcement_literal: -1
          table {
            values: [ 9223372036854775807, 1, 0 ]
            exprs { vars: 1 coeffs: 1 }
          }
        }
        constraints {
          enforcement_literal: 0
          table {
            values: [ 9223372036854775807, 1, 0 ]
            exprs { vars: 1 coeffs: 1 }
          }
        }
        solution_hint {
          vars: [ 0, 1, 2, 3 ]
          values: [ 1, 0, 0, 1 ]
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, PresolveOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 4611686018427387903 ] }
        variables { domain: [ 0, 1 ] }
        variables {
          domain: [ 8, 12, 2986687222969572620, 2986687222969572620 ]
        }
        variables { domain: [ 2, 2 ] }
        constraints {
          int_prod {
            target { vars: 2 coeffs: 1 }
            exprs { vars: 1 coeffs: 1 offset: 1 }
            exprs { vars: 0 coeffs: 1 }
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, InverseBug) {
  // The domain of x2 is such that max(0, UB) - min(0, LB) <= kint64max / 2.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -3744721377111001386, 0 ] }
        variables { domain: [ 0, 3 ] }
        variables {
          domain: [ -1, 0, 4611686018427387902, 4611686018427387902 ]
        }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        constraints {
          inverse {
            f_direct: [ 0, 2, 4, 6 ]
            f_inverse: [ 1, 3, 5, 7 ]
          }
        }
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(true);
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, FuzzerCrash3) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1024 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 4 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 2048 ] }
        variables { domain: [ 0, 512 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          linear {
            vars: [ 2, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 3, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {}
        constraints {}
        constraints {
          linear {
            vars: [ 8, 7 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 9, 7 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {}
        constraints {
          interval {
            start { vars: 1 coeffs: 1 offset: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 10 coeffs: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 1, 2, 11 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start { vars: 2 coeffs: 1 }
            end { vars: 1 coeffs: 1 }
            size { vars: 11 coeffs: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 6, 4, 12 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          interval {
            start { vars: 4 coeffs: 1 offset: 1 }
            end { vars: 6 coeffs: 1 }
            size { vars: 12 coeffs: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 4, 5, 13 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start { vars: 5 coeffs: 1 }
            end { vars: 4 coeffs: 1 }
            size { vars: 13 coeffs: 1 }
          }
        }
        constraints {}
        constraints {
          interval {
            start { vars: 7 coeffs: 1 offset: 1 }
            end { vars: 9 coeffs: 1 }
            size { vars: 14 coeffs: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 7, 8, 15 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          interval {
            start { vars: 8 coeffs: 1 }
            end { vars: 7 coeffs: 1 }
            size { vars: 15 coeffs: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 5, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 6, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          enforcement_literal: -17
          linear {
            vars: [ 4, 1 ]
            coeffs: [ 1, -1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: 16
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 1 coeffs: 1 offset: 1 }
            size { offset: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 4 coeffs: 1 }
            end { vars: 4 coeffs: 1 offset: 1 }
            size { offset: 1 }
          }
        }
        constraints {
          linear {
            vars: [ 8, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          linear {
            vars: [ 9, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ 1, 9223372036854775807 ]
          }
        }
        constraints {
          enforcement_literal: -18
          linear {
            vars: [ 7, 4 ]
            coeffs: [ 1, -1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: 17
          interval {
            start { vars: 4 coeffs: 1 }
            end { vars: 4 coeffs: 1 offset: 4175356038966811637 }
            size { offset: 1 }
          }
        }
        constraints {
          linear {
            vars: 7
            coeffs: 1
            domain: [ 0, 0 ]
          }
        }
        constraints {}
        constraints {
          linear {
            vars: [ 18, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity { vars: 18 coeffs: 1 }
            intervals: [ 7, 11, 15 ]
            demands { offset: 1 }
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          linear {
            vars: [ 19, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity { vars: 19 coeffs: 1 }
            intervals: [ 9, 13, 17 ]
            demands { offset: 1 }
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          linear {
            vars: [ 20, 0 ]
            coeffs: [ 1, -2 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity { vars: 20 coeffs: 1 }
            intervals: [ 21, 26 ]
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        constraints {
          linear {
            vars: [ 21, 0 ]
            coeffs: [ 2, -1 ]
            domain: [ -9223372036854775808, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity { vars: 21 coeffs: 1 }
            intervals: 22
            demands { offset: 1 }
          }
        }
        constraints {
          enforcement_literal: 22
          linear {
            vars: [ 2, 3 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          enforcement_literal: 23
          linear {
            vars: [ 5, 6 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          enforcement_literal: 24
          linear {
            vars: [ 8, 9 ]
            coeffs: [ 1, -1 ]
            domain: [ -1, -1 ]
          }
        }
        objective { vars: 0 coeffs: 1 }
      )pb");
  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, PotentialOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables {
          domain: [
            2,
            2447234766972268842,
            3535826881723299506,
            4050838349900690071
          ]
        }
        variables {
          domain: [
            -2798048574462918627,
            2251799813685248,
            357364299240879354,
            1499017952464168848
          ]
        }
        variables { domain: [ 1, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          reservoir {
            max_level: 2
            time_exprs { vars: 0 coeffs: 1 }
            time_exprs { vars: 1 coeffs: 1 }
            active_literals: [ 2, 3 ]
            level_changes { offset: -1 }
            level_changes { offset: 1 }
          }
        }
      )pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, LinearizationOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6, 1495197974356070066, 1495197974356070067 ] }
        variables { domain: [ 0, 50 ] }
        constraints {
          linear {
            vars: [ 0, 2, 3 ]
            coeffs: [ 2, 4, -1 ]
            domain: [
              -896813501530156794,
              6343756879353628413,
              9223372036854775807,
              9223372036854775807
            ]
          }
        }
      )pb");
  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, LinearizationOverflow2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -1, 0 ] }
        variables { domain: [ 0, 5 ] }
        variables { domain: [ 0, 5 ] }
        variables { domain: [ 2, 8 ] }
        constraints {
          linear {
            vars: [ 1, 2 ]
            coeffs: [ 1, -1 ]
            domain: [
              3,
              1387315275818938588,
              9223372036854775807,
              9223372036854775807
            ]
          }
        }
      )pb");
  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, IntervalThatCanOverflow) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables {
          domain: [
            -2700435943562583052,
            122393683034791,
            1153604922529384902,
            1153604922529384903
          ]
        }
        variables { domain: [ 2, 2 ] }
        variables {
          domain: [ 5, 8198, 502515202656425278, 3082664781292582538 ]
        }
        variables { domain: [ 3, 6 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 3, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 }
          }
        }
        assumptions: -1
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::MODEL_INVALID);
}

TEST(PresolveCpModelTest, ProdPotentialOverflow) {
  // x2 = x1 * x0 with x0 Boolean: expanding it to x0 => (x1 - x2 == 0) would
  // create a constraint whose activity range exceeds kint64max / 2.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ -4611686018427387902, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 100 ] }
        constraints {
          int_prod {
            target { vars: 2 coeffs: 1 }
            exprs { vars: 1 coeffs: 1 }
            exprs { vars: 0 coeffs: 1 }
          }
        }
        assumptions: 0
      )pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, CumulativeCornerCase) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints { cumulative { capacity { vars: 1 coeffs: -1 } } }
        objective { vars: 1 offset: 1 coeffs: 1 }
        solution_hint {}
        assumptions: [ 1, -1 ]
      )pb");
  SatParameters params;

  params.set_linearization_level(2);

  params.set_cp_model_presolve(false);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, ReservoirTimeExprsNearOverflow) {
  // The range of each time expression is 2.2e18 < kint64max / 4, so the
  // range of the difference of two time expressions created by the reservoir
  // expansion is less than kint64max / 2.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -1100000000000000000, 1100000000000000000 ] }
        variables { domain: [ -1100000000000000000, 1100000000000000000 ] }
        constraints {
          reservoir {
            min_level: 0
            max_level: 1
            time_exprs { vars: 0 coeffs: 1 }
            time_exprs { vars: 1 coeffs: 1 }
            level_changes { offset: 1 }
            level_changes { offset: -1 }
          }
        }
      )pb");
  SatParameters params;
  params.set_log_search_progress(true);
  params.set_cp_model_presolve(true);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, ProdPotentialOverflow2) {
  // x2 = x1 * x0 with x1 fixed to 2: replacing it by an affine relation would
  // overflow since 2 * max(|x2|) >= kint64max / 2.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -2547768298502951547, 0 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ -4611686018427387902, 1 ] }
        constraints {
          int_prod {
            target { vars: 2 coeffs: 1 }
            exprs { vars: 1 coeffs: 1 }
            exprs { vars: 0 coeffs: 1 }
          }
        }
        solution_hint {})pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NoOverlap2dBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ -2, 19, 2185, 2185 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 808 ] }
        variables { domain: [ 3, 6 ] }
        variables { domain: [ 3, 3 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 4 coeffs: 1 }
            end { vars: 6 coeffs: 1 }
            size { vars: 5 coeffs: 1 }
          }
        }
        constraints { no_overlap_2d { x_intervals: 0 y_intervals: 1 } }
        assumptions: 0
      )pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NoOverlap2dBug2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ -58, 11, 3523, 3524 ] }
        variables { domain: [ 0, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 }
          }
        }
        constraints { no_overlap_2d { x_intervals: 0 y_intervals: 0 } }
        assumptions: 0)pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, LinMaxBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 4096 ] }
        variables { domain: [ -3013, 516, 680, 681 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 1, 4 ] }
        constraints {
          lin_max {
            exprs {
              vars: [ 0, 0 ]
              coeffs: [ 1, -1 ]
              offset: -4032
            }
          }
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, InverseBug2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 3 ] }
        constraints {
          lin_max {
            target { vars: 0 coeffs: -1 }
            exprs { vars: 1 coeffs: 1 offset: -1 }
          }
        }
        constraints {
          inverse {
            f_direct: [ 0, 2, 4, 6 ]
            f_inverse: [ 1, 3, 5, 7 ]
          }
        })pb");

  SatParameters params;

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, ElementBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 5 ] }
        variables { domain: [ -1298, -1, 4095, 4095 ] }
        constraints {
          element {
            linear_index { vars: 0 coeffs: 1 }
            linear_target { vars: 1 coeffs: -3 }
            exprs { offset: 1 }
            exprs { offset: 2 }
            exprs { offset: 3 }
            exprs { offset: 4 }
            exprs { offset: 5 }
            exprs { offset: 6 }
          }
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, AutomatonBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ -1, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          automaton {
            final_states: 3
            transition_tail: [ 0, 0, 1, 2, 1, 2 ]
            transition_head: [ 1, 2, 1, 2, 3, 3 ]
            transition_label: [ 0, 1, 0, 1, 1, 0 ]
            exprs { vars: 0 coeffs: 1 }
            exprs { vars: 1 coeffs: 1 }
            exprs { vars: 1 coeffs: -1 }
            exprs { vars: 2 coeffs: 1 }
            exprs { vars: 3 coeffs: 1 }
          }
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NoOverlapBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 0, 2, 2 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start {}
            end { vars: 0 coeffs: 1 }
            size { offset: 1 }
          }
        }
        constraints {
          enforcement_literal: 0
          interval {
            start {}
            end {}
            size { vars: 6 coeffs: 1 }
          }
        }
        constraints { no_overlap { intervals: [ 1, 0, 1, 0 ] } })pb");

  SatParameters params;

  params.set_debug_crash_if_presolve_breaks_hint(true);

  // Enable all fancy heuristics.
  params.set_linearization_level(2);
  params.set_use_try_edge_reasoning_in_no_overlap_2d(true);
  params.set_exploit_all_precedences(true);
  params.set_use_hard_precedences_in_cumulative(true);
  params.set_max_num_intervals_for_timetable_edge_finding(1000);
  params.set_use_overload_checker_in_cumulative(true);
  params.set_use_strong_propagation_in_disjunctive(true);
  params.set_use_timetable_edge_finding_in_cumulative(true);
  params.set_max_pairs_pairwise_reasoning_in_no_overlap_2d(50000);
  params.set_use_timetabling_in_no_overlap_2d(true);
  params.set_use_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_area_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_conservative_scale_overload_checker(true);
  params.set_use_dual_scheduling_heuristics(true);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, NoOverlapBug2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ -1558, 2, 2476, 3080 ] }
        variables { domain: [ -3998, 5, 3175, 3527 ] }
        variables { domain: [ 3, 38, 2329, 2922 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 5, 18, 402, 1493 ] }
        variables { domain: [ 258, 1534, 2025, 2026 ] }
        variables { domain: [ -4096, 1962, 2394, 3458 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 3, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 offset: 2 }
          }
        }
        constraints {
          enforcement_literal: 4
          interval {
            start { vars: 5 coeffs: 1 }
            end { vars: 7 coeffs: 1 }
            size { vars: 6 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 8 coeffs: 1 }
            end { vars: 10 coeffs: 1 }
            size { vars: 9 coeffs: 1 }
          }
        }
        constraints { no_overlap { intervals: [ 1, 0, 1, 2 ] } }
        constraints { bool_xor { literals: [ 0, 4 ] } }
        floating_point_objective { vars: 1 coeffs: 1 offset: 2 }
      )pb");

  SatParameters params;

  params.set_debug_crash_if_presolve_breaks_hint(true);

  // Enable all fancy heuristics.
  params.set_linearization_level(2);
  params.set_use_try_edge_reasoning_in_no_overlap_2d(true);
  params.set_exploit_all_precedences(true);
  params.set_use_hard_precedences_in_cumulative(true);
  params.set_max_num_intervals_for_timetable_edge_finding(1000);
  params.set_use_overload_checker_in_cumulative(true);
  params.set_use_strong_propagation_in_disjunctive(true);
  params.set_use_timetable_edge_finding_in_cumulative(true);
  params.set_max_pairs_pairwise_reasoning_in_no_overlap_2d(50000);
  params.set_use_timetabling_in_no_overlap_2d(true);
  params.set_use_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_area_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_conservative_scale_overload_checker(true);
  params.set_use_dual_scheduling_heuristics(true);

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, LinMaxBug2) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 2 ] }
        constraints {
          lin_max {
            target { vars: 0 coeffs: -1 }
            exprs { vars: 0 coeffs: -1 offset: -1 }
          }
        })pb");

  SatParameters params;
  params.set_cp_model_presolve(false);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, NoOverlap2dBug3) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ -3, 3, 3033, 3033 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 3, 6 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 3, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 offset: 2 }
          }
        }
        constraints {
          enforcement_literal: 4
          interval {
            start { vars: 5 coeffs: 1 }
            end { vars: 7 coeffs: 1 }
            size { vars: 6 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 8 coeffs: 1 }
            end { vars: 10 coeffs: 1 }
            size { vars: 9 coeffs: 1 }
          }
        }
        constraints {
          no_overlap_2d {
            x_intervals: [ 1, 1 ]
            y_intervals: [ 1, 1 ]
          }
        }
        constraints { bool_xor { literals: [ 0, 4 ] } })pb");

  SatParameters params;
  params.set_max_time_in_seconds(4.0);
  params.set_debug_crash_if_presolve_breaks_hint(true);

  // Enable all fancy heuristics.
  params.set_linearization_level(2);
  params.set_use_try_edge_reasoning_in_no_overlap_2d(true);
  params.set_exploit_all_precedences(true);
  params.set_use_hard_precedences_in_cumulative(true);
  params.set_max_num_intervals_for_timetable_edge_finding(1000);
  params.set_use_overload_checker_in_cumulative(true);
  params.set_use_strong_propagation_in_disjunctive(true);
  params.set_use_timetable_edge_finding_in_cumulative(true);
  params.set_max_pairs_pairwise_reasoning_in_no_overlap_2d(50000);
  params.set_use_timetabling_in_no_overlap_2d(true);
  params.set_use_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_area_energetic_reasoning_in_no_overlap_2d(true);
  params.set_use_conservative_scale_overload_checker(true);
  params.set_use_dual_scheduling_heuristics(true);
  params.set_maximum_regions_to_split_in_disconnected_no_overlap_2d(100);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, ObjectiveOverflow) {
  // The objective range is kint64max / 2. Shifting the cost
  // -1771410674732262910 of the singleton x0 to the other literals of the
  // exactly_one would increase it by 3 * 1771410674732262910, which
  // ShiftCostInExactlyOne() refuses.
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints { exactly_one { literals: [ 0, 1, 2, 3, 4 ] } }
        objective {
          vars: [ 1, 0 ]
          coeffs: [ 2840275343695124993, -1771410674732262910 ]
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_log_search_progress(true);
  params.set_linearization_level(2);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(StopSolveTest, StopBeforeStart) {
  CpModelProto model_proto;
  AddInterval(0, 2, 4, &model_proto);
  AddInterval(1, 2, 4, &model_proto);
  ConstraintProto* ct = model_proto.add_constraints();
  ct->mutable_cumulative()->add_intervals(0);
  ct->mutable_cumulative()->add_demands()->set_offset(3);
  ct->mutable_cumulative()->add_intervals(1);
  ct->mutable_cumulative()->add_demands()->set_offset(4);
  ct->mutable_cumulative()->mutable_capacity()->set_offset(6);

  Model model;
  StopSearch(&model);
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
}

TEST(PresolveCpModelTest, NoOverlap2DCumulativeRelaxationBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ -1353, 1143, 3041, 3042 ] }
        variables { domain: [ -2, 5, 1207, 1207 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 1, 4096 ] }
        variables { domain: [ 1, 4096 ] }
        variables { domain: [ 2, 6 ] }
        variables { domain: [ 1, 4096 ] }
        variables { domain: [ 3, 3 ] }
        variables { domain: [ 3, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 offset: 2 }
          }
        }
        constraints {
          enforcement_literal: 4
          interval {
            start { vars: 5 coeffs: 1 }
            end { vars: 7 coeffs: 1 }
            size { vars: 6 coeffs: 1 }
          }
        }
        constraints {
          interval {
            start { vars: 8 coeffs: 1 }
            end { vars: 10 coeffs: 1 }
            size { vars: 9 coeffs: 1 }
          }
        }
        constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
        constraints { no_overlap_2d {} }
        constraints { no_overlap_2d { x_intervals: 0 y_intervals: 0 } }
        objective {
          vars: [ 0, 1 ]
          coeffs: [ -1, -3237 ]
        }
        search_strategy {
          variables: 1
          domain_reduction_strategy: SELECT_UPPER_HALF
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  params.set_use_timetabling_in_no_overlap_2d(true);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), -9846954);
}

TEST(PresolveCpModelTest, ReservoirBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 3, 2805, 2923, 2923 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 1, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          reservoir {
            max_level: 2
            time_exprs { vars: 0 coeffs: 1 }
            time_exprs { vars: 1 coeffs: 1 }
            active_literals: [ 2, 3 ]
            level_changes { offset: -1 }
            level_changes { offset: 1 }
          }
        }
        search_strategy { variables: 0 }
        search_strategy {
          variable_selection_strategy: CHOOSE_MIN_DOMAIN_SIZE
          domain_reduction_strategy: SELECT_MAX_VALUE
          exprs { offset: -1 }
        }
        solution_hint {})pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, IntModBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ -1264, -1, 4095, 4096 ] }
        constraints {
          int_mod {
            target { offset: 1 }
            exprs { vars: 0 coeffs: 1 offset: -2607 }
            exprs { offset: 2780 }
          }
        })pb");

  SatParameters params;

  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, CumulativeBugWithEmptyInterval) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 37 ] }
        variables { domain: [ 1, 1 ] }
        variables { domain: [ 2, 2 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 1, 4 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 0, 0 ] }
        variables { domain: [ 0, 3 ] }
        variables { domain: [ 1, 1 ] }
        constraints {
          interval {
            start { offset: 2 }
            end { offset: 2 }
            size {}
          }
        }
        constraints {
          interval {
            start {
              vars: [ 3 ]
              coeffs: [ 1 ]
              offset: 1
            }
            end {
              vars: [ 5 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 7 ]
              coeffs: [ 1 ]
            }
          }
        }
        constraints {
          interval {
            start { offset: 1 }
            end {
              vars: [ 6 ]
              coeffs: [ 1 ]
            }
            size {
              vars: [ 6 ]
              coeffs: [ 1 ]
              offset: -1
            }
          }
        }
        constraints {
          linear {
            vars: [ 3, 5 ]
            coeffs: [ -1, 1 ]
            domain: [ 1, 4 ]
          }
        }
        constraints {
          linear {
            vars: [ 3, 5, 7 ]
            coeffs: [ 1, -1, 1 ]
            domain: [ -1, -1 ]
          }
        }
        constraints {
          linear {
            vars: [ 10, 5 ]
            coeffs: [ -1, 1 ]
            domain: [ 1, 4 ]
          }
        }
        constraints {
          linear {
            vars: [ 3, 6 ]
            coeffs: [ -1, 1 ]
            domain: [ 1, 4 ]
          }
        }
        constraints {
          linear {
            vars: [ 0, 9 ]
            coeffs: [ -1, 2 ]
            domain: [ -37, 0 ]
          }
        }
        constraints {
          cumulative {
            capacity {
              vars: [ 9 ]
              coeffs: [ 1 ]
            }
            intervals: [ 0, 1, 2 ]
            demands { offset: 1 }
            demands { offset: 1 }
            demands { offset: 2 }
          }
        }
        objective {
          vars: [ 0, 6 ]
          scaling_factor: 1
          coeffs: [ 1, -1 ]
          domain: [ -4, 37 ]
        }
      )pb");

  SatParameters params;
  params.set_max_time_in_seconds(4.0);
  params.set_debug_crash_if_presolve_breaks_hint(true);

  params.set_log_search_progress(true);
  params.set_linearization_level(2);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), 0);

  params.set_cp_model_presolve(false);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), 0);
}

TEST(PresolveCpModelTest, CumulativeBug3) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 1, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 6 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: -1 offset: 2 }
          }
        }
        constraints {
          cumulative {
            capacity { offset: 1 }
            intervals: 0
            demands { vars: 1 coeffs: 1 offset: 1 }
          }
        }
        objective { vars: 1 coeffs: -1 }
      )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), -6);

  params.set_cp_model_presolve(false);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), -6);
}

TEST(PresolveCpModelTest, CumulativeBug4) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ -920, -15, 1540, 1692 ] }
        variables { domain: [ 0, 6 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ -1, 0, 4096, 4096 ] }
        variables { domain: [ 0, 17 ] }
        constraints {
          enforcement_literal: 0
          interval {
            start { vars: 1 coeffs: 1 }
            end { vars: 3 coeffs: 1 }
            size { vars: 2 coeffs: 1 offset: 2 }
          }
        }
        constraints {
          enforcement_literal: 4
          interval {
            start { offset: 2 }
            end { vars: 6 coeffs: 1 }
            size { vars: 5 coeffs: 1 }
          }
        }
        constraints {
          cumulative {
            capacity { offset: 1 }
            intervals: 1
            demands { vars: 6 coeffs: 1 }
          }
        }
        constraints { bool_xor { literals: [ 0, 4 ] } }
      )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_cp_model_presolve(false);
  params.set_cp_model_probing_level(0);
  params.set_symmetry_level(0);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, AutomatonNonCanonical) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1 ] }
        constraints {
          automaton {
            final_states: [ 3 ]
            transition_tail: [ 0, 0, 1, 2, 1, 2 ]
            transition_head: [ 1, 2, 1, 2, 3, 3 ]
            transition_label: [ 0, 1, 0, 1, 1, 0 ]
            exprs {
              vars: [ 0 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 1 ]
              coeffs: [ 0 ]
            }
            exprs {
              vars: [ 2 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 3 ]
              coeffs: [ 1 ]
            }
          }
        })pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_cp_model_presolve(false);
  params.set_cp_model_probing_level(0);
  params.set_symmetry_level(0);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, SolutionCrushBug) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 0, 2 ] }
        variables { domain: [ 0, 2 ] }
        constraints {
          int_mod {
            target {}
            exprs { offset: -1 }
            exprs { vars: 1 coeffs: 1 offset: 2647 }
          }
        }
        constraints { at_most_one {} }
        floating_point_objective { vars: 0 coeffs: 1 offset: 5.12549424074614 }
      )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_cp_model_presolve(false);
  params.set_cp_model_probing_level(0);
  params.set_symmetry_level(0);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);

  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(CpModelSolverTest, LratProofIsValidForRandom3Sat) {
  SatParameters params;
  params.set_num_workers(8);
  params.set_cp_model_presolve(false);
  params.set_inprocessing_use_sat_sweeping(false);
  params.set_symmetry_level(1);
  params.set_linearization_level(1);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);

  int num_infeasible = 0;
  for (int i = 0; i < 100; ++i) {
    const int kNumVariables = 100;
    CpModelProto model_proto = Random3SatProblem(kNumVariables);

    CpSolverResponse response = SolveWithParameters(model_proto, params);
    if (response.status() == CpSolverStatus::INFEASIBLE) {
      ++num_infeasible;
    }
  }
  LOG(INFO) << "num_infeasible: " << num_infeasible;
  EXPECT_GT(num_infeasible, 0);
}

class MockCountingSubsolver : public SubSolver {
 public:
  MockCountingSubsolver(std::atomic<int>* task_count,
                        std::atomic<int>* sync_count)
      : SubSolver("mock_counting", SubSolver::HELPER),
        task_count_(task_count),
        sync_count_(sync_count) {}

  void Synchronize() override { ++(*sync_count_); }

  bool TaskIsAvailable() override { return !task_generated_.load(); }

  std::function<void()> GenerateTask(int64_t /*task_id*/) override {
    task_generated_.store(true);
    return [this]() { ++(*task_count_); };
  }

 private:
  std::atomic<int>* const task_count_;
  std::atomic<int>* const sync_count_;
  std::atomic<bool> task_generated_{false};
};

TEST(CpModelSolverTest, AddSubsolverGeneratesAndRunsTask) {
  std::atomic<int> task_count{0};
  std::atomic<int> sync_count{0};
  const CpModelProto model_proto = Random3SatProblem(100, 3);
  Model model;
  SatParameters params;
  params.set_num_workers(16);
  params.set_interleave_search(true);
  params.set_cp_model_presolve(false);
  model.Add(NewSatParameters(params));
  model.Add(NewSubsolver([&task_count, &sync_count](SharedClasses* /*shared*/) {
    return std::make_unique<MockCountingSubsolver>(&task_count, &sync_count);
  }));

  const CpSolverResponse response = SolveCpModel(model_proto, &model);

  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_GT(task_count.load(), 0);
  EXPECT_GT(sync_count.load(), 0);
}

TEST(SolveCpModelTest, ElementWithUnusedTargetAndUnfixedExpression) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -4096, 4096 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: -2
      element {
        index: 3
        target: 2
        vars: [ 0, 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: -4
      bool_or { literals: [ -2, -1 ] }
    }
    floating_point_objective { offset: -1.9094753488048646 }
  )pb");

  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest,
     RelaxationInducedNeighborhoodGeneratorUnsatModel16Threads) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ -686, 234, 702, 703 ] }
    constraints {
      element {
        index: 0
        target: 0
        vars: [
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
          0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
        ]
      }
    }
    objective {
      vars: [ 0, 0, 0, 0 ]
      scaling_factor: -7.4796082507053793e+18
      coeffs: [ -4096, -1, -1358, -1 ]
      domain: [ 1, 9223372036854775807 ]
    }
  )pb");

  SatParameters params;
  params.set_num_workers(16);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(2);
  params.set_max_time_in_seconds(1.0);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest,
     InnerObjectiveLowerBoundMatchesObjectiveWhenOptimal16Threads) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 8 ]
      }
    }
    constraints {
      element {
        target: 3
        vars: [ 0, 1, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 6 ]
      }
    }
    constraints { inverse {} }
    objective {
      vars: [ 0, 1, 2, 1, 3 ]
      scaling_factor: 4.376525474779716e+19
      coeffs: [ -1, -2, -3, -2144, -4 ]
    }
  )pb");

  SatParameters params;
  params.set_num_workers(16);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(2);
  params.set_absolute_gap_limit(0);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_lower_bound(), -6454);
}

TEST(SolveCpModelTest, CumulativeNegativeCapacity16Threads) {
  const CpModelProto pigeonhole = PigeonholeProblem(10);
  CpModelProto model_proto;
  model_proto.mutable_variables()->CopyFrom(pigeonhole.variables());
  const int x0 = AddVariable(0, 1, &model_proto);
  const int x1 = AddVariable(0, 1, &model_proto);

  // Cumulative constraint enforced by ~x1 with 0 intervals and
  // capacity = 10*x0 - 5. At (x0, x1) = (0, 0), ~x1 is true and capacity = -5 <
  // 0.
  auto* cumu_ct = model_proto.add_constraints();
  cumu_ct->add_enforcement_literal(-x1 - 1);
  auto* cumu = cumu_ct->mutable_cumulative();
  cumu->mutable_capacity()->add_vars(x0);
  cumu->mutable_capacity()->add_coeffs(10);
  cumu->mutable_capacity()->set_offset(-5);

  // Add *two* infeasible pigeonhole subproblems over the same base variables,
  // enforced by x0 and x1 respectively, so any state with x0=0 and x1=0 has 0
  // clause violations regardless of the pigeon variables, while proving UNSAT
  // when x0=1 or x1=1 takes longer than ViolationLsSolver takes to start.
  for (const int neg_lit : {-x0 - 1, -x1 - 1}) {
    for (const ConstraintProto& ct : pigeonhole.constraints()) {
      ConstraintProto* clause = model_proto.add_constraints();
      *clause = ct;
      clause->mutable_bool_or()->add_literals(neg_lit);
    }
  }

  SatParameters params;
  params.set_num_workers(16);
  params.set_cp_model_presolve(false);
  params.set_max_time_in_seconds(0.3);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_THAT(response.status(),
              AnyOf(CpSolverStatus::INFEASIBLE, CpSolverStatus::UNKNOWN));
}

TEST(CpModelTest, RaceConditionOnLinearPropagator) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        variables { domain: [ 48, 66 ] }  # start1
        variables { domain: [ 54, 72 ] }  # end1
        variables { domain: [ 58, 76 ] }  # start2
        variables { domain: [ 64, 82 ] }  # end2
        variables { domain: [ 68, 86 ] }  # start3
        variables { domain: [ 74, 92 ] }  # end3
        variables { domain: [ 0, 1 ] }    # arc12
        variables { domain: [ 0, 22 ] }   # gap12
        variables { domain: [ 0, 1 ] }    # arc13
        variables { domain: [ 0, 32 ] }   # gap13
        variables { domain: [ 0, 1 ] }    # arc21
        variables { domain: [ 0, 2 ] }    # gap21
        variables { domain: [ 0, 1 ] }    # arc23
        variables { domain: [ 0, 22 ] }   # gap23
        variables { domain: [ 0, 1 ] }    # arc32
        variables { domain: [ 0, 2 ] }    # gap32
        variables { domain: [ 0, 1 ] }    # arc01
        variables { domain: [ 0, 1 ] }    # arc02
        variables { domain: [ 0, 1 ] }    # arc20
        variables { domain: [ 0, 1 ] }    # arc30
        constraints {
          name: "task1"
          interval {
            start {
              vars: [ 0 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 1 ]
              coeffs: [ 1 ]
            }
            size { offset: 6 }
          }
        }
        constraints {
          name: "task2"
          interval {
            start {
              vars: [ 2 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 3 ]
              coeffs: [ 1 ]
            }
            size { offset: 6 }
          }
        }
        constraints {
          name: "task3"
          interval {
            start {
              vars: [ 4 ]
              coeffs: [ 1 ]
            }
            end {
              vars: [ 5 ]
              coeffs: [ 1 ]
            }
            size { offset: 6 }
          }
        }
        constraints {
          enforcement_literal: [ 6 ]
          linear {
            vars: [ 1, 2, 7 ]
            coeffs: [ 1, -1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 8 ]
          linear {
            vars: [ 1, 4, 9 ]
            coeffs: [ 1, -1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 10 ]
          linear {
            vars: [ 0, 3, 11 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 12 ]
          linear {
            vars: [ 3, 4, 13 ]
            coeffs: [ 1, -1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints {
          enforcement_literal: [ 14 ]
          linear {
            vars: [ 2, 5, 15 ]
            coeffs: [ -1, 1, 1 ]
            domain: [ 0, 0 ]
          }
        }
        constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
        constraints {
          circuit {
            tails: [ 1, 1, 2, 2, 3, 0, 0, 2, 3 ]
            heads: [ 2, 3, 1, 3, 2, 1, 2, 0, 0 ]
            literals: [ 6, 8, 10, 12, 14, 16, 17, 18, 19 ]
          }
        }
        objective {
          vars: [
            0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19
          ]
          scaling_factor: 1
          coeffs: [ 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1 ]
        }
        solution_hint {
          vars: [ 0, 1, 2, 3, 4, 5, 7, 9, 11, 13, 15 ]
          values: [ 64, 70, 58, 64, 70, 76, 0, 0, 0, 0, 0 ]
        }
      )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_cp_model_presolve(true);
  params.set_num_workers(6);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest, ExactFloatingPointObjectiveBoundsAndValue) {
  // At x = 1, y = 1, the infinite-precision objective value is
  // double(0.1) + double(0.2), which is strictly between rounded_down and
  // rounded_up = (0.1 + 0.2). The reported best_objective_bound and
  // objective_value bracket the true infinite-precision value conservatively.
  const double rounded_up = 0.1 + 0.2;
  const double rounded_down =
      std::nextafter(rounded_up, -std::numeric_limits<double>::infinity());

  for (const bool maximize : {false, true}) {
    for (const bool presolve : {false, true}) {
      CpModelProto model_proto = ParseTestProto(R"pb(
        variables { domain: [ 1, 10 ] }
        variables { domain: [ 1, 10 ] }
        constraints {
          linear {
            vars: [ 0, 1 ]
            coeffs: [ 1, 1 ]
            domain: [ 2, 2 ]
          }
        }
        floating_point_objective {
          vars: [ 0, 1 ]
          coeffs: [ 0.1, 0.2 ]
        }
      )pb");
      model_proto.mutable_floating_point_objective()->set_maximize(maximize);

      SatParameters params;
      params.set_cp_model_presolve(presolve);
      const CpSolverResponse response =
          SolveWithParameters(model_proto, params);
      ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      if (maximize) {
        EXPECT_EQ(response.objective_value(), rounded_down);
        EXPECT_EQ(response.best_objective_bound(), rounded_up);
      } else {
        EXPECT_EQ(response.objective_value(), rounded_up);
        EXPECT_EQ(response.best_objective_bound(), rounded_down);
      }
    }
  }
}

TEST(SolveCpModelTest, ExactFloatingPointObjectiveBoundWhenUnknownStatus) {
  const double rounded_up = 0.1 + 0.2;
  const double rounded_down =
      std::nextafter(rounded_up, -std::numeric_limits<double>::infinity());

  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 20 ]
      }
    }
    floating_point_objective {
      vars: [ 0, 1 ]
      coeffs: [ 0.1, 0.2 ]
      maximize: false
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_stop_after_presolve(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  ASSERT_EQ(response.status(), CpSolverStatus::UNKNOWN);
  EXPECT_TRUE(response.solution().empty());
  EXPECT_EQ(response.best_objective_bound(), rounded_down);
}

TEST(SolveCpModelTest, FloatingPointObjectiveWithFractionalOffset) {
  // Offset 0.1 makes 1.0 + 0.1 round up in IEEE 754 double, so the response
  // must bracket the true objective.
  const double rounded_up = 1.0 + 0.1;
  const double rounded_down =
      std::nextafter(rounded_up, -std::numeric_limits<double>::infinity());

  for (const bool maximize : {false, true}) {
    for (const bool presolve : {false, true}) {
      CpModelProto model_proto = ParseTestProto(R"pb(
        variables { domain: [ 1, 100 ] }
        floating_point_objective {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          offset: 0.1
        }
      )pb");
      if (maximize) {
        model_proto.mutable_variables(0)->set_domain(0, -100);
        model_proto.mutable_variables(0)->set_domain(1, 1);
      }
      model_proto.mutable_floating_point_objective()->set_maximize(maximize);

      SatParameters params;
      params.set_cp_model_presolve(presolve);
      const CpSolverResponse response =
          SolveWithParameters(model_proto, params);
      ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      if (maximize) {
        EXPECT_EQ(response.objective_value(), rounded_down);
        EXPECT_EQ(response.best_objective_bound(), rounded_up);
      } else {
        EXPECT_EQ(response.objective_value(), rounded_up);
        EXPECT_EQ(response.best_objective_bound(), rounded_down);
      }
    }
  }
}

TEST(SolveCpModelTest, PostsolveLinMaxWithVariableRemovedInSatPresolve) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs {
          vars: [ 1, 2, 3 ]
          coeffs: [ 6, -2, 5 ]
          offset: -8
        }
        exprs {}
      }
    }
    constraints { bool_or { literals: [ -3, 1, 3 ] } }
    constraints { bool_or { literals: [ 2, 1, 3 ] } }
    constraints { bool_or { literals: [ -2, -4, 4 ] } }
    constraints { bool_or { literals: [ -5, 1, 3 ] } }
    constraints {
      linear {
        vars: [ 5, 6 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_probing_level(0);
  params.set_symmetry_level(0);
  params.set_find_big_linear_overlap(false);
  params.set_find_clauses_that_are_exactly_one(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(SolveCpModelTest,
     FloatingPointObjectiveBoundWithRoundedToZeroCoefficient) {
  // With mip_max_objective_activity_exponent = 10, var 1's floating-point
  // objective coefficient (1.0) rounds to 0 in the integer objective, and dual
  // bound strengthening fixes var 1 to its upper bound (1000) during presolve.
  // The true optimal objective is 1.0 (at var 0 = 0, var 1 = 1), so
  // best_objective_bound must remain a valid lower bound (<= 1.0).
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1000 ] }
    variables { domain: [ 0, 1000 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 2000 ]
      }
    }
    floating_point_objective {
      vars: [ 0, 1 ]
      coeffs: [ 1000000.0, 1.0 ]
      maximize: false
    }
  )pb");
  SatParameters params;
  params.set_mip_max_objective_activity_exponent(10);
  params.set_mip_compute_true_objective_bound(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_LE(response.best_objective_bound(), 1.0);
}

TEST(SolveCpModelTest,
     FloatingPointObjectiveCallbacksReportTrueBoundsAndObjectives) {
  // With mip_max_objective_activity_exponent = 11 (max activity 2048),
  // scaling_factor is 1.0, so var 1's coefficient (0.6) rounds up to 1 in the
  // integer objective.
  // At the optimal solution (var 0 = 0, var 1 = 1000), the raw integer-scaled
  // objective bound is 1000.0, whereas the true floating-point objective is
  // 600.0. Solution and best-bound callbacks must report corrected bounds and
  // true floating-point objective values.
  for (const bool maximize : {false, true}) {
    for (const bool cp_model_presolve : {false, true}) {
      CpModelProto model_proto = ParseTestProto(R"pb(
        variables { domain: [ 0, 1 ] }
        variables { domain: [ 0, 1000 ] }
        constraints {
          linear {
            vars: [ 0, 1 ]
            coeffs: [ 1000, 1 ]
            domain: [ 1000, 2000 ]
          }
        }
        floating_point_objective {
          vars: [ 0, 1 ]
          coeffs: [ 1200.0, 0.6 ]
          maximize: false
        }
      )pb");
      if (maximize) {
        auto* float_obj = model_proto.mutable_floating_point_objective();
        float_obj->set_maximize(true);
        float_obj->set_coeffs(0, -1200.0);
        float_obj->set_coeffs(1, -0.6);
      }

      Model model;
      SatParameters* params = model.GetOrCreate<SatParameters>();
      params->set_mip_max_objective_activity_exponent(11);
      params->set_mip_compute_true_objective_bound(true);
      params->set_cp_model_presolve(cp_model_presolve);
      params->set_num_workers(1);

      int num_solution_callbacks = 0;
      std::vector<double> best_bound_updates;
      model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& resp) {
        ++num_solution_callbacks;
        ASSERT_TRUE(resp.has_integer_objective());
        EXPECT_EQ(
            resp.inner_objective_value(),
            ComputeInnerObjective(resp.integer_objective(), resp.solution()));
        EXPECT_LE(resp.inner_objective_lower_bound(),
                  resp.inner_objective_value());
        const double expected_obj =
            (maximize ? -1.0 : 1.0) *
            (1200.0 * resp.solution(0) + 0.6 * resp.solution(1));
        EXPECT_DOUBLE_EQ(resp.objective_value(), expected_obj);
        if (maximize) {
          EXPECT_GE(resp.best_objective_bound(), -600.0);
          EXPECT_GE(resp.best_objective_bound(), resp.objective_value());
        } else {
          EXPECT_LE(resp.best_objective_bound(), 600.0);
          EXPECT_LE(resp.best_objective_bound(), resp.objective_value());
        }
      }));
      model.Add(NewBestBoundCallback(
          [&](double bound) { best_bound_updates.push_back(bound); }));

      const CpSolverResponse response = SolveCpModel(model_proto, &model);
      ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      EXPECT_GT(num_solution_callbacks, 0);
      ASSERT_TRUE(response.has_integer_objective());
      EXPECT_EQ(response.inner_objective_value(),
                ComputeInnerObjective(response.integer_objective(),
                                      response.solution()));
      EXPECT_EQ(response.inner_objective_value(),
                response.inner_objective_lower_bound());
      if (maximize) {
        EXPECT_DOUBLE_EQ(response.objective_value(), -600.0);
        EXPECT_GE(response.best_objective_bound(), -600.0);
        for (const double bound : best_bound_updates) {
          EXPECT_GE(bound, -600.0);
        }
      } else {
        EXPECT_DOUBLE_EQ(response.objective_value(), 600.0);
        EXPECT_LE(response.best_objective_bound(), 600.0);
        for (const double bound : best_bound_updates) {
          EXPECT_LE(bound, 600.0);
        }
      }
    }
  }
}

TEST(SolveCpModelTest, LnsPresolveTimeoutAdvancesDeterministicTime) {
  constexpr int kNumVars = 40;
  CpModelProto model_proto;
  auto* objective = model_proto.mutable_objective();
  auto* hint = model_proto.mutable_solution_hint();
  LinearConstraintProto* knapsack_a =
      model_proto.add_constraints()->mutable_linear();
  LinearConstraintProto* knapsack_b =
      model_proto.add_constraints()->mutable_linear();
  int64_t sum_a = 0;
  int64_t sum_b = 0;
  for (int i = 0; i < kNumVars; ++i) {
    AddVariable(0, 1, &model_proto);
    objective->add_vars(i);
    objective->add_coeffs(i + 1);
    hint->add_vars(i);
    hint->add_values(1);

    const int64_t coeff_a = i + 2;
    const int64_t coeff_b = (i % 5) + 1;
    knapsack_a->add_vars(i);
    knapsack_a->add_coeffs(coeff_a);
    sum_a += coeff_a;
    knapsack_b->add_vars(i);
    knapsack_b->add_coeffs(coeff_b);
    sum_b += coeff_b;
  }
  knapsack_a->add_domain(sum_a / 2);
  knapsack_a->add_domain(sum_a);
  knapsack_b->add_domain(sum_b / 2);
  knapsack_b->add_domain(sum_b);

  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_symmetry_level(0);
  params.set_num_workers(1);
  params.set_interleave_search(true);
  params.add_filter_subsolvers("lns_rnd_var");
  params.set_lns_initial_deterministic_limit(1e-9);
  params.set_max_deterministic_time(1e-4);
  params.set_log_search_progress(true);
  params.set_log_to_response(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::FEASIBLE);
  EXPECT_GE(response.deterministic_time(), 1e-4);
  EXPECT_THAT(response.solve_log(),
              ::testing::ContainsRegex("'lns_rnd_var': +0/[1-9]"));
}

CpModelProto CreateJumpVsVlsOptimizationModel() {
  // 1 integer variable x in [0, 5] and 5 booleans y_i in [0, 1].
  // Constraint: x + sum(y_i) >= 5.
  // Objective: minimize 2 * x + sum(y_i).
  // From all zeros, jumping x -> 5 immediately satisfies the constraint
  // (obj=10), whereas VLS can improve the objective down to 5 (x=0, y_i=1).
  CpModelProto model_proto;
  const int x = AddVariable(0, 5, &model_proto);
  LinearConstraintProto* ct = model_proto.add_constraints()->mutable_linear();
  ct->add_vars(x);
  ct->add_coeffs(1);
  ct->add_domain(5);
  ct->add_domain(10);

  auto* obj = model_proto.mutable_objective();
  obj->add_vars(x);
  obj->add_coeffs(2);

  for (int i = 0; i < 5; ++i) {
    const int y = AddVariable(0, 1, &model_proto);
    ct->add_vars(y);
    ct->add_coeffs(1);
    obj->add_vars(y);
    obj->add_coeffs(1);
  }
  return model_proto;
}

TEST(SolveCpModelTest, ViolationLsFindsAndImprovesSolutions) {
  const CpModelProto model_proto = CreateJumpVsVlsOptimizationModel();

  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_use_ls_only(true);
  params.set_num_workers(1);
  params.set_random_seed(1);
  // Keep the seed deterministic in tests; otherwise LS can find the global
  // optimum (obj=5) as #1, leaving no improving solution #2 to assert on.
  params.set_use_absl_random(false);
  params.set_permute_variable_randomly(false);
  params.set_feasibility_jump_batch_dtime(0.005);
  params.set_max_deterministic_time(0.5);
  params.set_log_search_progress(true);

  Model model;
  model.Add(NewSatParameters(params));
  std::string log;
  model.GetOrCreate<SolverLogger>()->AddInfoLoggingCallback(
      [&log](const std::string& message) {
        absl::StrAppend(&log, message, "\n");
      });

  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::FEASIBLE);
  EXPECT_LT(response.objective_value(), 10.0);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));

  EXPECT_THAT(log, ::testing::HasSubstr("1 interleaved subsolver: [ls]"));
  EXPECT_THAT(log,
              ::testing::Not(::testing::HasSubstr("first solution subsolver")));
  EXPECT_THAT(log, ::testing::ContainsRegex("#1 .* ls_"));
  EXPECT_THAT(log, ::testing::ContainsRegex("#[2-9][0-9]* .* ls_"));
  EXPECT_THAT(log, ::testing::ContainsRegex("LS stats[\\s\\S]*'ls_"));
  EXPECT_THAT(log, ::testing::ContainsRegex("Task timing[\\s\\S]*'ls'"));
}

TEST(SolveCpModelTest, ViolationLsPureSatisfactionStopsAfterFirstSolution) {
  CpModelProto model_proto;
  LinearConstraintProto* ct = model_proto.add_constraints()->mutable_linear();
  for (int i = 0; i < 10; ++i) {
    ct->add_vars(AddVariable(0, 1, &model_proto));
    ct->add_coeffs(1);
  }
  ct->add_domain(5);
  ct->add_domain(10);

  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_use_ls_only(true);
  params.set_num_workers(1);
  params.set_log_search_progress(true);
  params.set_log_to_response(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
  EXPECT_THAT(response.solve_log(), ::testing::ContainsRegex("#1 .* ls_"));
}

TEST(SolveCpModelTest, ViolationLsStopsAfterFirstSolutionWhenUseLnsOnly) {
  const CpModelProto model_proto = CreateJumpVsVlsOptimizationModel();

  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_use_lns_only(true);
  params.set_num_workers(2);
  params.set_interleave_search(true);
  params.set_random_seed(1);
  params.set_feasibility_jump_batch_dtime(0.005);
  params.set_max_deterministic_time(0.5);
  params.set_log_search_progress(true);
  params.set_log_to_response(true);

  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_THAT(response.status(),
              AnyOf(CpSolverStatus::FEASIBLE, CpSolverStatus::OPTIMAL));
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
  EXPECT_THAT(response.solve_log(),
              ::testing::ContainsRegex("interleaved subsolvers?: \\[.*ls\\]"));
  EXPECT_THAT(response.solve_log(),
              ::testing::Not(::testing::ContainsRegex("#[2-9][0-9]* .* ls_")));
}

TEST(SolveCpModelTest,
     UseFeasibilityJumpAndNumViolationLsControlPhasesIndependently) {
  const CpModelProto model_proto = CreateJumpVsVlsOptimizationModel();

  // num_violation_ls = 0 with use_feasibility_jump = true: finds the first
  // solution with ls and then stops LS.
  {
    SatParameters params;
    params.set_cp_model_presolve(false);
    params.set_use_ls_only(true);
    params.set_num_workers(1);
    params.set_use_feasibility_jump(true);
    params.set_num_violation_ls(0);
    params.set_feasibility_jump_batch_dtime(0.005);
    params.set_max_deterministic_time(0.5);
    params.set_log_search_progress(true);
    params.set_log_to_response(true);

    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::FEASIBLE);
    EXPECT_THAT(response.solve_log(), ::testing::ContainsRegex("#1 .* ls_"));
    EXPECT_THAT(
        response.solve_log(),
        ::testing::Not(::testing::ContainsRegex("#[2-9][0-9]* .* ls_")));
  }

  // use_feasibility_jump = false with num_violation_ls = 1 in LS-only mode:
  // pre-incumbent LS is disabled so no initial solution is found.
  {
    SatParameters params;
    params.set_cp_model_presolve(false);
    params.set_use_ls_only(true);
    params.set_num_workers(1);
    params.set_use_feasibility_jump(false);
    params.set_num_violation_ls(1);
    params.set_max_deterministic_time(0.1);
    params.set_log_search_progress(true);
    params.set_log_to_response(true);

    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
    EXPECT_THAT(response.solve_log(),
                ::testing::Not(::testing::ContainsRegex("#[0-9]+ .* ls_")));
  }
}

TEST(CpModelSolverTest, NonAffineReservoirLevelChangeOverflowRegression) {
  // Regression test for b/593860441: a non-affine reservoir level_change with
  // span > kint64max / 4 must be rejected as MODEL_INVALID instead of creating
  // an overflowing defining linear constraint in ModelCopy.
  const CpModelProto invalid_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -3274142503075311510
        max_level: 16777217
        time_exprs { offset: -1 }
        time_exprs { vars: 1 coeffs: 1313888750392469050 }
        level_changes { offset: -1 }
        level_changes {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2638149729134125824 ]
          offset: -621023727062911719
        }
      }
    }
  )pb");
  EXPECT_EQ(Solve(invalid_model).status(), CpSolverStatus::MODEL_INVALID);

  // At the exact kint64max / 4 boundary (2305843009213693951), expansion and
  // presolve must succeed without overflowing.
  const CpModelProto valid_boundary_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1000000
        max_level: 1000000
        time_exprs { offset: -1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { offset: -1 }
        level_changes {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2305843009213693950 ]
        }
      }
    }
  )pb");
  const CpSolverResponse response = Solve(valid_boundary_model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(valid_boundary_model, response.solution()));
}

TEST(SolveCpModelTest, ViolationLsIntModTargetEqualsModulo) {
  CpModelProto model_proto;
  {
    auto* var = model_proto.add_variables();
    var->set_name("x");
    var->add_domain(1);
    var->add_domain(2);
  }
  {
    auto* ct = model_proto.add_constraints()->mutable_int_mod();
    ct->mutable_target()->add_vars(0);
    ct->mutable_target()->add_coeffs(1);
    ct->add_exprs()->set_offset(1);
    ct->add_exprs()->set_offset(1);
  }

  SatParameters params;
  params.set_num_workers(1);
  params.set_use_ls_only(true);
  params.set_cp_model_presolve(false);
  params.set_max_deterministic_time(0.5);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
}

TEST(SolveCpModelTest,
     InterleaveSearchProbingLbTreeAndObjectiveLbDeterministic) {
  // Small optimization model with enough combinatorial structure to exercise
  // multiple interleaved chunks across probing_search, lb_tree_search, and
  // objective_lb_search without being closed in presolve.
  CpModelProto model_proto;
  constexpr int kNumVars = 12;
  for (int i = 0; i < kNumVars; ++i) {
    AddVariable(0, 5, &model_proto);
  }
  for (int i = 0; i < kNumVars; ++i) {
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(i);
    lin->add_coeffs(1);
    lin->add_vars((i + 1) % kNumVars);
    lin->add_coeffs(1);
    lin->add_vars((i + 2) % kNumVars);
    lin->add_coeffs(1);
    lin->add_domain(6);
    lin->add_domain(15);
  }
  auto* obj = model_proto.mutable_objective();
  for (int i = 0; i < kNumVars; ++i) {
    obj->add_vars(i);
    obj->add_coeffs(i + 1);
  }

  for (const std::string& subsolver :
       {"probing", "lb_tree_search", "lb_tree_search_no_lp",
        "objective_lb_search", "objective_lb_search_no_lp"}) {
    auto run = [&](int num_workers) {
      SatParameters params;
      params.set_interleave_search(true);
      params.set_interleave_batch_size(4);
      params.set_num_workers(num_workers);
      params.set_use_absl_random(false);
      params.set_permute_variable_randomly(false);
      params.set_random_seed(42);
      params.set_max_deterministic_time(10.0);
      params.set_cp_model_presolve(false);
      params.set_use_lns(false);
      params.add_ignore_subsolvers("ls*");
      params.add_ignore_subsolvers("fj*");
      params.add_ignore_subsolvers("fs*");
      params.add_subsolvers(subsolver);
      if (subsolver == "probing") {
        // Pair probing with default_lp so the model is solved while probing
        // runs interleaved chunks alongside it (and never hangs).
        params.add_subsolvers("default_lp");
      }
      return SolveWithParameters(model_proto, params);
    };

    // Compare two multi-worker counts (both with always_synchronize=false and
    // identical subsolver portfolios).
    const CpSolverResponse r2 = run(/*num_workers=*/2);
    const CpSolverResponse r4 = run(/*num_workers=*/4);
    EXPECT_EQ(r2.status(), CpSolverStatus::OPTIMAL) << subsolver;
    EXPECT_EQ(r4.status(), r2.status()) << subsolver;
    EXPECT_EQ(r4.objective_value(), r2.objective_value()) << subsolver;
    EXPECT_EQ(r4.best_objective_bound(), r2.best_objective_bound())
        << subsolver;
    EXPECT_EQ(r4.num_conflicts(), r2.num_conflicts()) << subsolver;
    EXPECT_EQ(r4.num_branches(), r2.num_branches()) << subsolver;
    EXPECT_EQ(r4.deterministic_time(), r2.deterministic_time()) << subsolver;
    EXPECT_THAT(r4.solution(), ::testing::ElementsAreArray(r2.solution()))
        << subsolver;
    EXPECT_TRUE(SolutionIsFeasible(model_proto, r2.solution())) << subsolver;
    if (subsolver == "lb_tree_search" || subsolver == "lb_tree_search_no_lp") {
      // Ensure LbTreeSearch exits promptly on an optimal dive instead of
      // spinning until the 3.0-dtime chunk expires.
      EXPECT_LT(r4.deterministic_time(), 2.0) << subsolver;
    }
  }
}

TEST(SolveCpModelTest, InterleaveSearchProbingAloneTerminatesOnSmallModel) {
  // Case 1: small satisfiable model with shaving disabled (0.0) reaches a
  // zero-progress fixed point and pauses instead of spinning.
  {
    CpModelProto model_proto;
    for (int i = 0; i < 4; ++i) {
      AddVariable(0, 1, &model_proto);
    }
    auto* clause = model_proto.add_constraints()->mutable_bool_or();
    clause->add_literals(0);
    clause->add_literals(1);

    SatParameters params;
    params.set_interleave_search(true);
    params.set_num_workers(2);
    params.set_interleave_batch_size(2);
    params.set_use_absl_random(false);
    params.set_permute_variable_randomly(false);
    params.set_max_deterministic_time(0.5);
    params.set_cp_model_presolve(false);
    params.set_shaving_deterministic_time_in_probing_search(0.0);
    params.set_use_lns(false);
    params.add_ignore_subsolvers("ls*");
    params.add_ignore_subsolvers("fj*");
    params.add_subsolvers("probing");

    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_NE(response.status(), CpSolverStatus::INFEASIBLE);
    EXPECT_LT(response.deterministic_time(), 0.1);
  }

  // Case 2: all-fixed model exhausts all candidate lists (IsDone) without
  // burning fake deterministic time.
  {
    CpModelProto model_proto;
    for (int i = 0; i < 4; ++i) {
      AddVariable(1, 1, &model_proto);
    }

    SatParameters params;
    params.set_interleave_search(true);
    params.set_num_workers(2);
    params.set_interleave_batch_size(2);
    params.set_use_absl_random(false);
    params.set_permute_variable_randomly(false);
    params.set_max_deterministic_time(0.5);
    params.set_cp_model_presolve(false);
    params.set_use_lns(false);
    params.add_ignore_subsolvers("ls*");
    params.add_ignore_subsolvers("fj*");
    params.add_subsolvers("probing");

    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_NE(response.status(), CpSolverStatus::INFEASIBLE);
    EXPECT_LT(response.deterministic_time(), 0.1);
  }
}

TEST(SolveCpModelTest, InterleaveSearchObjectiveShavingDeterministic) {
  CpModelProto model_proto;
  constexpr int kNumVars = 12;
  for (int i = 0; i < kNumVars; ++i) {
    AddVariable(0, 4, &model_proto);
  }
  for (int i = 0; i < kNumVars; ++i) {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(i);
    lin->add_coeffs(1);
    lin->add_vars((i + 1) % kNumVars);
    lin->add_coeffs(1);
    lin->add_vars((i + 3) % kNumVars);
    lin->add_coeffs(1);
    lin->add_domain(5);
    lin->add_domain(12);
  }
  auto* obj = model_proto.mutable_objective();
  for (int i = 0; i < kNumVars; ++i) {
    obj->add_vars(i);
    obj->add_coeffs(i + 1);
  }

  for (const std::string& subsolver :
       {"objective_shaving", "objective_shaving_no_lp"}) {
    auto run = [&]() {
      SatParameters params;
      params.set_interleave_search(true);
      params.set_interleave_batch_size(4);
      params.set_num_workers(4);
      params.set_use_absl_random(false);
      params.set_permute_variable_randomly(false);
      params.set_random_seed(42);
      params.set_max_deterministic_time(10.0);
      params.set_cp_model_presolve(false);
      params.set_use_lns(false);
      params.add_ignore_subsolvers("ls*");
      params.add_ignore_subsolvers("fj*");
      params.add_subsolvers(subsolver);
      return SolveWithParameters(model_proto, params);
    };

    const CpSolverResponse r1 = run();
    const CpSolverResponse r2 = run();
    EXPECT_EQ(r1.status(), CpSolverStatus::OPTIMAL) << subsolver;
    EXPECT_EQ(r2.status(), r1.status()) << subsolver;
    EXPECT_EQ(r2.objective_value(), r1.objective_value()) << subsolver;
    EXPECT_EQ(r2.best_objective_bound(), r1.best_objective_bound())
        << subsolver;
    EXPECT_EQ(r2.num_conflicts(), r1.num_conflicts()) << subsolver;
    EXPECT_EQ(r2.num_branches(), r1.num_branches()) << subsolver;
    EXPECT_EQ(r2.deterministic_time(), r1.deterministic_time()) << subsolver;
    EXPECT_THAT(r2.solution(), ::testing::ElementsAreArray(r1.solution()))
        << subsolver;
    EXPECT_TRUE(SolutionIsFeasible(model_proto, r1.solution())) << subsolver;
  }
}

#else
static_assert(!operations_research::kTargetOsSupportsThreads);
#endif  // defined(ORTOOLS_TARGET_OS_SUPPORTS_THREADS)

TEST(LoadCpModelTest, LargeMultiEnforcedBoolAndEnumeratesExactSolutions) {
  constexpr int kNumEnforcements = 5;
  constexpr int kNumNegatedRhs = 30;
  CpModelProto model_proto;
  for (int i = 0; i < kNumEnforcements; ++i) {
    AddVariable(0, 1, &model_proto);
  }
  ConstraintProto* exo = model_proto.add_constraints();
  for (int j = 0; j <= kNumNegatedRhs; ++j) {
    exo->mutable_exactly_one()->add_literals(AddVariable(0, 1, &model_proto));
  }

  // expanded_literals = (5 + 1) * 30 = 180,
  // encoded_literals = (5 + 1) + 2 * (5 + 30) = 76, diff = 104 > 100.
  ConstraintProto* bool_and = model_proto.add_constraints();
  for (int i = 0; i < kNumEnforcements; ++i) {
    bool_and->add_enforcement_literal(i);
  }
  for (int j = 0; j < kNumNegatedRhs; ++j) {
    bool_and->mutable_bool_and()->add_literals(-(kNumEnforcements + j + 1));
  }

  for (const bool presolve : {false, true}) {
    Model model;
    SatParameters params;
    params.set_enumerate_all_solutions(true);
    params.set_keep_all_feasible_solutions_in_presolve(true);
    params.set_cp_model_presolve(presolve);
    model.Add(NewSatParameters(params));

    int num_solutions = 0;
    model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& r) {
      ++num_solutions;
      EXPECT_TRUE(SolutionIsFeasible(model_proto, r.solution()));
    }));

    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    // (2^5 - 1) * 31 + 1 = 962 exact solutions; one-sided channelling of the
    // auxiliary Boolean at load time would overcount inactive assignments.
    EXPECT_EQ(num_solutions, 962) << "presolve=" << presolve;
  }
}

TEST(LoadCpModelTest, LargeMultiEnforcedBoolAndOptimizationMatchesPresolve) {
  constexpr int kNumEnforcements = 6;
  constexpr int kNumRhs = 30;
  CpModelProto model_proto;
  auto* objective = model_proto.mutable_objective();
  for (int i = 0; i < kNumEnforcements; ++i) {
    AddVariable(0, 1, &model_proto);
    objective->add_vars(i);
    objective->add_coeffs(-100);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    const int var = AddVariable(0, 1, &model_proto);
    objective->add_vars(var);
    objective->add_coeffs(j + 1);
  }

  ConstraintProto* bool_and = model_proto.add_constraints();
  for (int i = 0; i < kNumEnforcements; ++i) {
    bool_and->add_enforcement_literal(i);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    bool_and->mutable_bool_and()->add_literals(kNumEnforcements + j);
  }

  // Cap at most 20 of the 30 RHS variables to 1 so activating all 6
  // enforcements is infeasible, forcing the optimum to activate 5 of 6 (-500).
  LinearConstraintProto* cap = model_proto.add_constraints()->mutable_linear();
  for (int j = 0; j < kNumRhs; ++j) {
    cap->add_vars(kNumEnforcements + j);
    cap->add_coeffs(1);
  }
  cap->add_domain(0);
  cap->add_domain(20);

  for (const bool presolve : {false, true}) {
    SatParameters params;
    params.set_cp_model_presolve(presolve);
    params.set_num_workers(1);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_DOUBLE_EQ(response.objective_value(), -500.0);
    EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
  }
}

TEST(SolveCpModelTest, MaxHsPropagatesInfeasibleHittingSetSubmodel) {
  CpModelProto m;
  auto* cap = m.add_constraints()->mutable_linear();
  cap->add_domain(0);
  cap->add_domain(2);
  for (int i = 0; i < 5; ++i) {
    AddVariable(0, 1, &m);
    m.mutable_objective()->add_vars(i);
    m.mutable_objective()->add_coeffs(1);
    cap->add_vars(i);
    cap->add_coeffs(1);
  }
  for (int a = 0; a < 5; ++a) {
    for (int b = a + 1; b < 5; ++b) {
      for (int c = b + 1; c < 5; ++c) {
        auto* ct = m.add_constraints()->mutable_bool_or();
        for (int v : {a, b, c}) ct->add_literals(v);
      }
    }
  }
  SatParameters params;
  params.set_num_workers(1);
  params.set_optimize_with_core(true);
  params.set_optimize_with_max_hs(true);
  const CpSolverResponse response = SolveWithParameters(m, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, NoOverlapZeroSizeAndDuplicatesWithoutPresolve) {
  // Two intervals that can both have size 0 at the same time point, plus a
  // duplicate interval in no_overlap, solved with cp_model_presolve=false and
  // a loaded debug solution.
  CpModelProto m;
  const int s_a = AddVariable(0, 6, &m);
  const int e_a = AddVariable(0, 6, &m);
  const int d_a = AddVariable(0, 4, &m);
  const int s_b = AddVariable(0, 6, &m);
  const int e_b = AddVariable(0, 6, &m);
  const int d_b = AddVariable(0, 4, &m);

  auto add_var_interval = [&](int s, int d, int e) {
    const int idx = m.constraints_size();
    IntervalConstraintProto* itv = m.add_constraints()->mutable_interval();
    itv->mutable_start()->add_vars(s);
    itv->mutable_start()->add_coeffs(1);
    itv->mutable_size()->add_vars(d);
    itv->mutable_size()->add_coeffs(1);
    itv->mutable_end()->add_vars(e);
    itv->mutable_end()->add_coeffs(1);
    return idx;
  };
  const int itv_a = add_var_interval(s_a, d_a, e_a);
  const int itv_b = add_var_interval(s_b, d_b, e_b);

  // Duplicate interval in no_overlap forces d_a == 0 (s_a == e_a).
  auto* dup_no_overlap = m.add_constraints()->mutable_no_overlap();
  dup_no_overlap->add_intervals(itv_a);
  dup_no_overlap->add_intervals(itv_a);

  // Second no_overlap between itv_b and itv_a where both end up at [3, 3].
  auto* pair_no_overlap = m.add_constraints()->mutable_no_overlap();
  pair_no_overlap->add_intervals(itv_b);
  pair_no_overlap->add_intervals(itv_a);

  // Force s_a >= 3, e_a <= 3, s_b >= 3, e_b <= 3 via objective:
  // minimize e_a + e_b - 2 * s_a - 2 * s_b + d_b, subject to s_a <= 3, s_b <= 3
  // and e_a >= 3, e_b >= 3 -> unique optimum at s_a=e_a=s_b=e_b=3, d_a=d_b=0.
  auto add_bounds_ct = [&](int var, int64_t lb, int64_t ub) {
    auto* lin = m.add_constraints()->mutable_linear();
    lin->add_vars(var);
    lin->add_coeffs(1);
    lin->add_domain(lb);
    lin->add_domain(ub);
  };
  add_bounds_ct(s_a, 0, 3);
  add_bounds_ct(e_a, 3, 6);
  add_bounds_ct(s_b, 0, 3);
  add_bounds_ct(e_b, 3, 6);

  auto* obj = m.mutable_objective();
  for (const auto [v, c] : std::vector<std::pair<int, int64_t>>{
           {e_a, 1}, {e_b, 1}, {s_a, -2}, {s_b, -2}, {d_b, 1}}) {
    obj->add_vars(v);
    obj->add_coeffs(c);
  }

  SatParameters params;
  params.set_num_workers(1);
  Model model_with_presolve;
  *model_with_presolve.GetOrCreate<SatParameters>() = params;
  const CpSolverResponse response = SolveCpModel(m, &model_with_presolve);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_DOUBLE_EQ(response.objective_value(), -6.0);

  Model model_without_presolve;
  model_without_presolve.GetOrCreate<SharedResponseManager>()
      ->LoadDebugSolution(response.solution());
  params.set_cp_model_presolve(false);
  *model_without_presolve.GetOrCreate<SatParameters>() = params;
  const CpSolverResponse response_no_presolve =
      SolveCpModel(m, &model_without_presolve);
  ASSERT_EQ(response_no_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_DOUBLE_EQ(response_no_presolve.objective_value(), -6.0);
  EXPECT_TRUE(SolutionIsFeasible(m, response_no_presolve.solution()));
}

TEST(SolveCpModelTest, DuplicatePositiveSizeIntervalInCombinedNoOverlap) {
  CpModelProto m;
  const int itv0 = AddInterval(0, 2, 10, &m);
  const int itv1 = AddInterval(0, 2, 10, &m);
  const int itv2 = AddInterval(0, 2, 10, &m);

  // 4 entries (> 2) so CombinedDisjunctive is used when presolve is disabled,
  // with itv0 duplicated and having positive size 2.
  auto* no_overlap = m.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(itv0);
  no_overlap->add_intervals(itv0);
  no_overlap->add_intervals(itv1);
  no_overlap->add_intervals(itv2);

  for (const bool presolve : {true, false}) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_cp_model_presolve(presolve);
    params.set_use_strong_propagation_in_disjunctive(false);
    const CpSolverResponse response = SolveWithParameters(m, params);
    EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE)
        << "presolve=" << presolve;
  }
}

TEST(SolveCpModelTest, EnforcedNoOverlapDoesNotLeakUnconditionalPrecedences) {
  CpModelProto m;
  const int enf = AddVariable(0, 1, &m);
  const int itv0 = AddInterval(0, 5, 6, &m);
  const int itv1 = AddInterval(0, 5, 6, &m);
  const int itv2 = AddInterval(0, 5, 6, &m);

  ConstraintProto* ct = m.add_constraints();
  ct->add_enforcement_literal(enf);
  ct->mutable_no_overlap()->add_intervals(itv0);
  ct->mutable_no_overlap()->add_intervals(itv1);
  ct->mutable_no_overlap()->add_intervals(itv2);

  // Reward activating enf if possible, though enf=1 is infeasible because three
  // intervals of size 5 cannot fit in [0, 6]. enf=0 must remain feasible.
  m.mutable_objective()->add_vars(enf);
  m.mutable_objective()->add_coeffs(-1);

  for (const bool presolve : {true, false}) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_cp_model_presolve(presolve);
    const CpSolverResponse response = SolveWithParameters(m, params);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL)
        << "presolve=" << presolve;
    EXPECT_DOUBLE_EQ(response.objective_value(), 0.0)
        << "presolve=" << presolve;
    EXPECT_TRUE(SolutionIsFeasible(m, response.solution()));
  }
}

TEST(SolveCpModelTest, PresolveCircuitSingletonFixesIncidentSelfLoop) {
  CpModelProto m;
  AddVariable(0, 1, &m);
  AddVariable(0, 1, &m);
  AddVariable(0, 1, &m);
  AddVariable(0, 50, &m);

  ConstraintProto* lin_ct = m.add_constraints();
  lin_ct->add_enforcement_literal(1);
  lin_ct->add_enforcement_literal(1);
  LinearConstraintProto* lin = lin_ct->mutable_linear();
  lin->add_vars(0);
  lin->add_vars(3);
  lin->add_coeffs(1);
  lin->add_coeffs(-4096);
  lin->add_domain(int64_t{-8796093022209});
  lin->add_domain(6);

  CircuitConstraintProto* circuit = m.add_constraints()->mutable_circuit();
  struct Arc {
    int tail;
    int head;
    int lit;
  };
  for (const Arc arc : {Arc{2147483647, -1, -3}, Arc{-1, 2147483647, -3},
                        Arc{-1, 2147483647, -1}, Arc{-1, -1, -2}, Arc{0, 0, 0},
                        Arc{-1, 0, -1}, Arc{-1, 2147483647, -1}}) {
    circuit->add_tails(arc.tail);
    circuit->add_heads(arc.head);
    circuit->add_literals(arc.lit);
  }

  FloatObjectiveProto* obj = m.mutable_floating_point_objective();
  obj->add_vars(2);
  obj->add_coeffs(-1.6329101671064191e+19);
  obj->set_offset(-8.2406890687576834e+19);

  SatParameters params;
  params.set_num_workers(1);
  Model model_with_presolve;
  *model_with_presolve.GetOrCreate<SatParameters>() = params;
  const CpSolverResponse response = SolveCpModel(m, &model_with_presolve);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(m, response.solution()));
  EXPECT_EQ(response.solution(0), 1);
  EXPECT_EQ(response.solution(1), 1);
  EXPECT_EQ(response.solution(2), 0);

  Model model_without_presolve;
  model_without_presolve.GetOrCreate<SharedResponseManager>()
      ->LoadDebugSolution(response.solution());
  params.set_cp_model_presolve(false);
  *model_without_presolve.GetOrCreate<SatParameters>() = params;
  const CpSolverResponse response_no_presolve =
      SolveCpModel(m, &model_without_presolve);
  ASSERT_EQ(response_no_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(m, response_no_presolve.solution()));
}

TEST(SolveCpModelTest, InnerObjectiveValueWithPresolveTransformations) {
  // Exercises presolve variable fixing (x0 = x1 = 2 via binary constraints,
  // introducing integer_before_offset after floating-point objective scaling),
  // objective GCD division (remaining terms 4*x2 + 6*x3 have GCD = 2), and
  // free-variable polishing (x4 in [2, 5]).
  for (const bool use_float_objective : {false, true}) {
    for (const bool maximize : {false, true}) {
      for (const bool cp_model_presolve : {false, true}) {
        SCOPED_TRACE(absl::StrCat("use_float_objective=", use_float_objective,
                                  " maximize=", maximize,
                                  " cp_model_presolve=", cp_model_presolve));
        CpModelProto model_proto;
        AddVariable(0, 10, &model_proto);
        AddVariable(0, 10, &model_proto);
        AddVariable(0, 5, &model_proto);
        AddVariable(0, 5, &model_proto);
        AddVariable(2, 5, &model_proto);
        {
          LinearConstraintProto* linear =
              model_proto.add_constraints()->mutable_linear();
          linear->add_vars(0);
          linear->add_vars(1);
          linear->add_coeffs(1);
          linear->add_coeffs(1);
          linear->add_domain(4);
          linear->add_domain(4);
        }
        {
          LinearConstraintProto* linear =
              model_proto.add_constraints()->mutable_linear();
          linear->add_vars(0);
          linear->add_vars(1);
          linear->add_coeffs(1);
          linear->add_coeffs(-1);
          linear->add_domain(0);
          linear->add_domain(0);
        }
        {
          LinearConstraintProto* linear =
              model_proto.add_constraints()->mutable_linear();
          linear->add_vars(2);
          linear->add_vars(3);
          linear->add_coeffs(1);
          linear->add_coeffs(1);
          linear->add_domain(3);
          linear->add_domain(10);
        }
        {
          PartialVariableAssignment* hint = model_proto.mutable_solution_hint();
          for (int v = 0; v < 5; ++v) hint->add_vars(v);
          hint->add_values(2);
          hint->add_values(2);
          hint->add_values(4);
          hint->add_values(4);
          hint->add_values(2);
        }
        if (maximize) {
          model_proto.mutable_solution_hint()->set_values(2, 2);
          model_proto.mutable_solution_hint()->set_values(3, 2);
          model_proto.mutable_solution_hint()->set_values(4, 5);
        }

        const int64_t sign = maximize ? -1 : 1;
        if (use_float_objective) {
          FloatObjectiveProto* float_obj =
              model_proto.mutable_floating_point_objective();
          float_obj->set_maximize(maximize);
          float_obj->set_offset(5.0);
          for (int v = 0; v < 5; ++v) float_obj->add_vars(v);
          float_obj->add_coeffs(1.5);
          float_obj->add_coeffs(2.5);
          float_obj->add_coeffs(2.0);
          float_obj->add_coeffs(3.0);
          float_obj->add_coeffs(1.0);
        } else {
          CpObjectiveProto* int_obj = model_proto.mutable_objective();
          int_obj->set_offset(sign * 10.0);
          int_obj->set_scaling_factor(maximize ? -2.0 : 2.0);
          for (int v = 0; v < 5; ++v) int_obj->add_vars(v);
          int_obj->add_coeffs(sign * 3);
          int_obj->add_coeffs(sign * 5);
          int_obj->add_coeffs(sign * 4);
          int_obj->add_coeffs(sign * 6);
          int_obj->add_coeffs(sign * 2);
        }

        Model model;
        SatParameters* params = model.GetOrCreate<SatParameters>();
        params->set_cp_model_presolve(cp_model_presolve);
        params->set_num_workers(1);

        std::vector<int64_t> callback_inner_objectives;
        model.Add(
            NewFeasibleSolutionObserver([&](const CpSolverResponse& resp) {
              const CpObjectiveProto& expected_int_obj =
                  use_float_objective ? resp.integer_objective()
                                      : model_proto.objective();
              EXPECT_EQ(
                  resp.inner_objective_value(),
                  ComputeInnerObjective(expected_int_obj, resp.solution()));
              EXPECT_LE(resp.inner_objective_lower_bound(),
                        resp.inner_objective_value());
              callback_inner_objectives.push_back(resp.inner_objective_value());
            }));

        const CpSolverResponse response = SolveCpModel(model_proto, &model);
        ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
        if (cp_model_presolve) {
          EXPECT_GE(callback_inner_objectives.size(), 1);
        } else {
          EXPECT_GE(callback_inner_objectives.size(), 2);
        }
        for (int i = 1; i < callback_inner_objectives.size(); ++i) {
          EXPECT_LT(callback_inner_objectives[i],
                    callback_inner_objectives[i - 1])
              << "at callback index " << i;
        }

        const CpObjectiveProto& expected_int_obj =
            use_float_objective ? response.integer_objective()
                                : model_proto.objective();
        EXPECT_EQ(response.inner_objective_value(),
                  ComputeInnerObjective(expected_int_obj, response.solution()));
        EXPECT_EQ(response.inner_objective_value(),
                  response.inner_objective_lower_bound());
        if (!use_float_objective) {
          // Minimize optimal is [2, 2, 3, 0, 2] -> 32.
          // Maximize optimal is [2, 2, 5, 5, 5] -> -76.
          EXPECT_EQ(response.inner_objective_value(), maximize ? -76 : 32);
        }
      }
    }
  }
}

TEST(SolveCpModelTest, InnerObjectiveValueUnsetWithoutSolutionOrObjective) {
  // 1. Pure feasibility model: has a solution, no objective.
  {
    CpModelProto sat_model;
    AddVariable(1, 5, &sat_model);
    const CpSolverResponse response = Solve(sat_model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.inner_objective_value(), 0);
  }

  for (const bool use_float_objective : {false, true}) {
    SCOPED_TRACE(absl::StrCat("use_float_objective=", use_float_objective));

    // 2. Infeasible optimization model.
    {
      CpModelProto unsat_model;
      AddVariable(5, 10, &unsat_model);
      LinearConstraintProto* linear =
          unsat_model.add_constraints()->mutable_linear();
      linear->add_vars(0);
      linear->add_coeffs(1);
      linear->add_domain(0);
      linear->add_domain(2);
      if (use_float_objective) {
        unsat_model.mutable_floating_point_objective()->add_vars(0);
        unsat_model.mutable_floating_point_objective()->add_coeffs(2.5);
      } else {
        unsat_model.mutable_objective()->add_vars(0);
        unsat_model.mutable_objective()->add_coeffs(3);
      }
      const CpSolverResponse response = Solve(unsat_model);
      ASSERT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
      EXPECT_EQ(response.inner_objective_value(), 0);
    }

    // 3. UNKNOWN status (stopped after presolve before finding any solution).
    {
      CpModelProto unknown_model;
      AddVariable(2, 10, &unknown_model);
      AddVariable(2, 10, &unknown_model);
      LinearConstraintProto* linear =
          unknown_model.add_constraints()->mutable_linear();
      linear->add_vars(0);
      linear->add_vars(1);
      linear->add_coeffs(1);
      linear->add_coeffs(1);
      linear->add_domain(6);
      linear->add_domain(15);
      if (use_float_objective) {
        unknown_model.mutable_floating_point_objective()->add_vars(0);
        unknown_model.mutable_floating_point_objective()->add_vars(1);
        unknown_model.mutable_floating_point_objective()->add_coeffs(1.5);
        unknown_model.mutable_floating_point_objective()->add_coeffs(2.5);
      } else {
        unknown_model.mutable_objective()->add_vars(0);
        unknown_model.mutable_objective()->add_vars(1);
        unknown_model.mutable_objective()->add_coeffs(3);
        unknown_model.mutable_objective()->add_coeffs(5);
      }
      SatParameters params;
      params.set_stop_after_presolve(true);
      const CpSolverResponse response =
          SolveWithParameters(unknown_model, params);
      ASSERT_EQ(response.status(), CpSolverStatus::UNKNOWN);
      EXPECT_EQ(response.inner_objective_value(), 0);
    }
  }
}

TEST(SolveCpModelTest,
     TightenedDomainsContainSolutionWithStrictlyBetterInnerObjective) {
  for (const bool use_float_objective : {false, true}) {
    for (const bool maximize : {false, true}) {
      for (const bool cp_model_presolve : {false, true}) {
        SCOPED_TRACE(absl::StrCat("use_float_objective=", use_float_objective,
                                  " maximize=", maximize,
                                  " cp_model_presolve=", cp_model_presolve));
        CpModelProto model_proto;
        AddVariable(0, 4, &model_proto);
        AddVariable(0, 4, &model_proto);
        AddVariable(0, 4, &model_proto);
        {
          LinearConstraintProto* linear =
              model_proto.add_constraints()->mutable_linear();
          linear->add_vars(0);
          linear->add_vars(1);
          linear->add_vars(2);
          linear->add_coeffs(1);
          linear->add_coeffs(1);
          linear->add_coeffs(1);
          linear->add_domain(4);
          linear->add_domain(12);
        }
        {
          LinearConstraintProto* linear =
              model_proto.add_constraints()->mutable_linear();
          linear->add_vars(0);
          linear->add_vars(1);
          linear->add_coeffs(2);
          linear->add_coeffs(1);
          linear->add_domain(0);
          linear->add_domain(6);
        }
        {
          PartialVariableAssignment* hint = model_proto.mutable_solution_hint();
          hint->add_vars(0);
          hint->add_vars(1);
          hint->add_vars(2);
          hint->add_values(2);
          hint->add_values(2);
          hint->add_values(4);
        }
        if (maximize) {
          model_proto.mutable_solution_hint()->set_values(0, 1);
          model_proto.mutable_solution_hint()->set_values(1, 1);
          model_proto.mutable_solution_hint()->set_values(2, 2);
        }

        if (use_float_objective) {
          FloatObjectiveProto* float_obj =
              model_proto.mutable_floating_point_objective();
          float_obj->set_maximize(maximize);
          float_obj->add_vars(0);
          float_obj->add_vars(1);
          float_obj->add_vars(2);
          float_obj->add_coeffs(0.3);
          float_obj->add_coeffs(0.2);
          float_obj->add_coeffs(0.1);
        } else {
          CpObjectiveProto* int_obj = model_proto.mutable_objective();
          int_obj->set_scaling_factor(maximize ? -1.0 : 1.0);
          const int64_t sign = maximize ? -1 : 1;
          int_obj->add_vars(0);
          int_obj->add_vars(1);
          int_obj->add_vars(2);
          int_obj->add_coeffs(sign * 3);
          int_obj->add_coeffs(sign * 2);
          int_obj->add_coeffs(sign * 1);
        }

        auto check_tightened_domains = [&](const CpSolverResponse& resp) {
          ASSERT_EQ(resp.tightened_variables_size(), 3);
          const CpObjectiveProto& int_obj = use_float_objective
                                                ? resp.integer_objective()
                                                : model_proto.objective();
          EXPECT_EQ(resp.inner_objective_value(),
                    ComputeInnerObjective(int_obj, resp.solution()));
          const Domain d0 = ReadDomainFromProto(resp.tightened_variables(0));
          const Domain d1 = ReadDomainFromProto(resp.tightened_variables(1));
          const Domain d2 = ReadDomainFromProto(resp.tightened_variables(2));

          int num_strictly_better = 0;
          int num_strictly_better_in_tightened = 0;
          for (int64_t v0 = 0; v0 <= 4; ++v0) {
            for (int64_t v1 = 0; v1 <= 4; ++v1) {
              for (int64_t v2 = 0; v2 <= 4; ++v2) {
                if (v0 + v1 + v2 < 4 || 2 * v0 + v1 > 6) continue;
                const int64_t cand_int_obj =
                    ComputeInnerObjective(int_obj, {v0, v1, v2});
                if (cand_int_obj < resp.inner_objective_value()) {
                  ++num_strictly_better;
                  if (d0.Contains(v0) && d1.Contains(v1) && d2.Contains(v2)) {
                    ++num_strictly_better_in_tightened;
                  }
                }
              }
            }
          }
          ASSERT_GT(num_strictly_better, 0);
          EXPECT_GT(num_strictly_better_in_tightened, 0);
        };

        Model model;
        SatParameters* params = model.GetOrCreate<SatParameters>();
        params->set_cp_model_presolve(cp_model_presolve);
        params->set_fill_tightened_domains_in_response(true);
        params->set_keep_all_feasible_solutions_in_presolve(true);
        params->set_stop_after_first_solution(true);
        params->set_num_workers(1);

        int num_callbacks = 0;
        model.Add(
            NewFeasibleSolutionObserver([&](const CpSolverResponse& resp) {
              ++num_callbacks;
              check_tightened_domains(resp);
            }));

        const CpSolverResponse response = SolveCpModel(model_proto, &model);
        ASSERT_EQ(response.status(), CpSolverStatus::FEASIBLE);
        EXPECT_EQ(num_callbacks, 1);
        check_tightened_domains(response);
      }
    }
  }
}

// Build CpModelProto programmatically rather than via ParseTextProtoOrDie so
// tests outside ORTOOLS_TARGET_OS_SUPPORTS_THREADS compile with LITE_RUNTIME on
// WASM and Android.
TEST(SolveCpModelTest, ReservoirOverflowMatchesWithoutPresolve) {
  CpModelProto cp_model;
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 50, &cp_model);

  ReservoirConstraintProto* reservoir =
      cp_model.add_constraints()->mutable_reservoir();
  reservoir->set_min_level(-1);
  reservoir->set_max_level(5);
  LinearExpressionProto* t0 = reservoir->add_time_exprs();
  t0->add_vars(1);
  t0->add_coeffs(-1);
  t0->set_offset(-1);
  reservoir->add_time_exprs()->set_offset(1);
  reservoir->add_active_literals(0);
  reservoir->add_active_literals(-3);
  reservoir->add_level_changes()->set_offset(1);
  reservoir->add_level_changes()->set_offset(int64_t{-4611686018427387903});

  SatParameters params;
  params.set_num_workers(1);
  EXPECT_EQ(SolveWithParameters(cp_model, params).status(),
            CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(false);
  EXPECT_EQ(SolveWithParameters(cp_model, params).status(),
            CpSolverStatus::MODEL_INVALID);
}

TEST(SolveCpModelTest, EnforcedLinMaxRelaxationOverflow) {
  // The range of x0 - 1 and -x0 - 1 is 2 * 2305843009213693951 + 1 =
  // kint64max / 2.
  CpModelProto cp_model;
  AddVariable(int64_t{-2305843009213693951}, int64_t{2305843009213693951},
              &cp_model);
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 1, &cp_model);

  ConstraintProto* lin_ct = cp_model.add_constraints();
  lin_ct->add_enforcement_literal(1);
  LinearConstraintProto* lin = lin_ct->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(1);
  lin->add_domain(0);
  lin->add_domain(0);

  for (const int64_t coeff : {int64_t{1}, int64_t{-1}}) {
    ConstraintProto* max_ct = cp_model.add_constraints();
    for (const int lit : {1, 2, -3, 3}) {
      max_ct->add_enforcement_literal(lit);
    }
    LinearArgumentProto* lin_max = max_ct->mutable_lin_max();
    lin_max->mutable_target()->add_vars(0);
    lin_max->mutable_target()->add_coeffs(coeff);
    lin_max->mutable_target()->set_offset(-1);
    lin_max->add_exprs()->set_offset(int64_t{4611686018427387903});
  }

  EXPECT_THAT(ValidateCpModel(cp_model),
              ::testing::HasSubstr("Possible overflow in linear expression"));
  SatParameters params;
  params.set_num_workers(1);
  params.set_linearization_level(2);
  EXPECT_EQ(SolveWithParameters(cp_model, params).status(),
            CpSolverStatus::MODEL_INVALID);
  params.set_cp_model_presolve(false);
  EXPECT_EQ(SolveWithParameters(cp_model, params).status(),
            CpSolverStatus::MODEL_INVALID);
}

TEST(SolveCpModelTest, EnforcedReservoirEncodingPostsolveNoOverflow) {
  CpModelProto cp_model;
  for (int i = 0; i < 5; ++i) {
    AddVariable(0, 1, &cp_model);
  }
  AddVariable(-100, 100, &cp_model);

  ConstraintProto* exo_ct = cp_model.add_constraints();
  exo_ct->add_enforcement_literal(-2);
  for (const int lit : {-5, 0, 1, 2, 0, 0}) {
    exo_ct->mutable_exactly_one()->add_literals(lit);
  }

  ConstraintProto* res_ct = cp_model.add_constraints();
  res_ct->add_enforcement_literal(1);
  ReservoirConstraintProto* reservoir = res_ct->mutable_reservoir();
  reservoir->set_min_level(int64_t{-354243663943431788});
  reservoir->set_max_level(int64_t{1498667567261978554});
  reservoir->add_time_exprs()->set_offset(1);
  reservoir->add_active_literals(-1);
  LinearExpressionProto* change = reservoir->add_level_changes();
  change->add_vars(5);
  change->add_coeffs(-1);
  change->set_offset(int64_t{-4611615649683210239});

  cp_model.mutable_floating_point_objective();

  ASSERT_EQ(ValidateCpModel(cp_model), "");
  SatParameters params;
  params.set_num_workers(1);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, response.solution()));

  params.set_cp_model_presolve(false);
  const CpSolverResponse response_no_presolve =
      SolveWithParameters(cp_model, params);
  ASSERT_EQ(response_no_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, response_no_presolve.solution()));
}

TEST(SolveCpModelTest, SchedulingUpperBoundsScalingOverflow) {
  CpModelProto cp_model;
  AddVariable(0, 20, &cp_model);
  AddVariable(0, 20, &cp_model);
  AddVariable(0, 1, &cp_model);
  AddVariable(0, 1, &cp_model);

  for (const int v : {0, 1}) {
    IntervalConstraintProto* interval =
        cp_model.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(v);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_size()->set_offset(5);
    interval->mutable_end()->add_vars(v);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(5);
  }
  {
    IntervalConstraintProto* interval =
        cp_model.add_constraints()->mutable_interval();
    interval->mutable_start()->set_offset(0);
    interval->mutable_size()->add_vars(2);
    interval->mutable_size()->add_coeffs(134217729);
    interval->mutable_size()->set_offset(10);
    interval->mutable_end()->add_vars(2);
    interval->mutable_end()->add_coeffs(134217729);
    interval->mutable_end()->set_offset(10);
  }

  NoOverlapConstraintProto* m0 =
      cp_model.add_constraints()->mutable_no_overlap();
  m0->add_intervals(0);
  m0->add_intervals(1);
  NoOverlapConstraintProto* m1 =
      cp_model.add_constraints()->mutable_no_overlap();
  m1->add_intervals(2);
  m1->add_intervals(0);

  {
    LinearConstraintProto* lin = cp_model.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(-100);
    lin->add_domain(-5);
  }
  {
    LinearConstraintProto* lin = cp_model.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(1);
    lin->add_vars(3);
    lin->add_coeffs(int64_t{-1868203835195824240});
    lin->add_domain(int64_t{-1868203835195824240});
    lin->add_domain(int64_t{100000000000});
  }

  ASSERT_EQ(ValidateCpModel(cp_model), "");
  SatParameters params;
  params.set_num_workers(1);
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, response.solution()));
}

TEST(SolveCpModelTest, LinMaxRelaxationLargeOffsets) {
  CpModelProto cp_model;
  AddVariable(0, int64_t{1500000000000000000}, &cp_model);  // target
  AddVariable(0, 1, &cp_model);                             // b0
  AddVariable(0, 1, &cp_model);                             // b1
  AddVariable(0, 1, &cp_model);                             // b2
  AddVariable(0, 1, &cp_model);                             // b3

  LinearArgumentProto* lin_max = cp_model.add_constraints()->mutable_lin_max();
  lin_max->mutable_target()->add_vars(0);
  lin_max->mutable_target()->add_coeffs(1);
  {
    LinearExpressionProto* expr = lin_max->add_exprs();
    expr->add_vars(1);
    expr->add_coeffs(int64_t{-750000000000000000});
  }
  for (const int var : {2, 3, 4}) {
    LinearExpressionProto* expr = lin_max->add_exprs();
    expr->add_vars(var);
    expr->add_coeffs(int64_t{-750000000000000000});
    expr->set_offset(int64_t{2000000000000000000});
  }

  ASSERT_EQ(ValidateCpModel(cp_model), "");
  SatParameters params;
  params.set_num_workers(1);
  params.set_linearization_level(2);
  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, response.solution()));

  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, response.solution()));
}

TEST(SolveCpModelTest, NoOverlapReasonLargeIntervalOffsets) {
  constexpr int64_t kOffset = int64_t{4000000000000000000};
  CpModelProto cp_model;
  AddVariable(4, 5, &cp_model);  // 0: y1 (forces end_0 >= 4)
  AddVariable(0, 5, &cp_model);  // 1: s1
  AddVariable(kOffset - 5, kOffset + 5, &cp_model);    // 2: x1
  AddVariable(-kOffset - 5, -kOffset + 5, &cp_model);  // 3: x2
  AddVariable(0, 5, &cp_model);                        // 4: s2
  AddVariable(1, 2, &cp_model);  // 5: y2 (forces start_1 <= 2)

  {
    IntervalConstraintProto* interval =
        cp_model.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(0);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_start()->set_offset(-kOffset);
    interval->mutable_size()->add_vars(1);
    interval->mutable_size()->add_coeffs(1);
    interval->mutable_size()->set_offset(kOffset);
    interval->mutable_end()->add_vars(2);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(-kOffset);
  }
  {
    IntervalConstraintProto* interval =
        cp_model.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(3);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_start()->set_offset(kOffset);
    interval->mutable_size()->add_vars(4);
    interval->mutable_size()->add_coeffs(1);
    interval->mutable_size()->set_offset(kOffset);
    interval->mutable_end()->add_vars(5);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(kOffset);
  }

  NoOverlapConstraintProto* no_overlap =
      cp_model.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(0);
  no_overlap->add_intervals(1);

  ASSERT_EQ(ValidateCpModel(cp_model), "");
  SatParameters params;
  params.set_num_workers(1);
  params.set_cp_model_presolve(false);
  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);

  params.set_cp_model_presolve(true);
  response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(LoadCpModelTest, FloatingPointObjectiveWithExpiredLimit) {
  CpModelProto cp_model;
  for (int i = 0; i < 20; ++i) {
    IntegerVariableProto* var = cp_model.add_variables();
    var->add_domain(2);
    var->add_domain(10);
  }
  FloatObjectiveProto* obj = cp_model.mutable_floating_point_objective();
  obj->add_vars(12);
  obj->add_coeffs(1.5);

  // Already expired before initial copy: stops in CopyInputProto().
  SatParameters params;
  params.set_max_time_in_seconds(0.0);
  {
    Model model;
    model.Add(NewSatParameters(params));
    std::vector<double> callback_bounds;
    model.Add(NewBestBoundCallback(
        [&](const double bound) { callback_bounds.push_back(bound); }));
    const CpSolverResponse expired_before_copy = SolveCpModel(cp_model, &model);
    EXPECT_EQ(expired_before_copy.status(), CpSolverStatus::UNKNOWN);
    EXPECT_EQ(expired_before_copy.best_objective_bound(), 3.0);
    EXPECT_EQ(expired_before_copy.objective_value(), 15.0);
    EXPECT_THAT(callback_bounds, testing::ElementsAre(3.0));
  }

  // Same for maximization floating-point objective.
  obj->set_maximize(true);
  {
    Model model;
    model.Add(NewSatParameters(params));
    std::vector<double> callback_bounds;
    model.Add(NewBestBoundCallback(
        [&](const double bound) { callback_bounds.push_back(bound); }));
    const CpSolverResponse max_expired_before_copy =
        SolveCpModel(cp_model, &model);
    EXPECT_EQ(max_expired_before_copy.status(), CpSolverStatus::UNKNOWN);
    EXPECT_EQ(max_expired_before_copy.best_objective_bound(), 15.0);
    EXPECT_EQ(max_expired_before_copy.objective_value(), 3.0);
    EXPECT_THAT(callback_bounds, testing::ElementsAre(15.0));
  }
  obj->set_maximize(false);

  // Expires during initial copy: enters Presolve(), scales the floating-point
  // objective, then aborts before objective canonicalization.
  params.clear_max_time_in_seconds();
  params.set_max_deterministic_time(1e-9);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(response.best_objective_bound(), 3.0);
  EXPECT_EQ(response.objective_value(), 15.0);

  // Verify outward rounding when the exact real sum is not representable in
  // IEEE-754 double (`1.0 - 2^-60 * x` with `x in [1, 2]`).
  CpModelProto rounding_model;
  IntegerVariableProto* rvar = rounding_model.add_variables();
  rvar->add_domain(1);
  rvar->add_domain(2);
  FloatObjectiveProto* robj = rounding_model.mutable_floating_point_objective();
  robj->add_vars(0);
  robj->add_coeffs(-std::ldexp(1.0, -60));
  robj->set_offset(1.0);
  params.clear_max_deterministic_time();
  params.set_max_time_in_seconds(0.0);
  const CpSolverResponse min_rounded =
      SolveWithParameters(rounding_model, params);
  EXPECT_EQ(min_rounded.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(min_rounded.best_objective_bound(),
            std::nextafter(1.0, -std::numeric_limits<double>::infinity()));
  EXPECT_EQ(min_rounded.objective_value(), 1.0);

  robj->set_maximize(true);
  const CpSolverResponse max_rounded =
      SolveWithParameters(rounding_model, params);
  EXPECT_EQ(max_rounded.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(max_rounded.best_objective_bound(), 1.0);
  EXPECT_EQ(max_rounded.objective_value(),
            std::nextafter(1.0, -std::numeric_limits<double>::infinity()));
}

TEST(LoadCpModelTest, IntegerObjectiveExpiredBeforeCopyHasImpliedBounds) {
  CpModelProto cp_model;
  IntegerVariableProto* var = cp_model.add_variables();
  var->add_domain(-10);
  var->add_domain(10);
  CpObjectiveProto* obj = cp_model.mutable_objective();
  obj->add_vars(0);
  obj->add_coeffs(1);

  SatParameters params;
  params.set_max_time_in_seconds(0.0);
  {
    Model model;
    model.Add(NewSatParameters(params));
    std::vector<double> callback_bounds;
    model.Add(NewBestBoundCallback(
        [&](const double bound) { callback_bounds.push_back(bound); }));
    const CpSolverResponse min_response = SolveCpModel(cp_model, &model);
    EXPECT_EQ(min_response.status(), CpSolverStatus::UNKNOWN);
    EXPECT_EQ(min_response.best_objective_bound(), -10.0);
    EXPECT_EQ(min_response.objective_value(), 10.0);
    EXPECT_EQ(min_response.inner_objective_lower_bound(), -10);
    EXPECT_THAT(callback_bounds, testing::ElementsAre(-10.0));
  }

  obj->set_scaling_factor(-1.0);
  const CpSolverResponse max_response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(max_response.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(max_response.best_objective_bound(), 10.0);
  EXPECT_EQ(max_response.objective_value(), -10.0);
  EXPECT_EQ(max_response.inner_objective_lower_bound(), -10);

  // When the input integer objective specifies a domain, intersect the implied
  // activity with it (with offset and scaling, ignoring internal `integer_*`
  // fields).
  obj->add_domain(3);
  obj->add_domain(7);
  obj->set_offset(2.0);
  obj->set_scaling_factor(5.0);
  obj->set_integer_before_offset(999);
  obj->set_integer_after_offset(555);
  obj->set_integer_scaling_factor(777);
  const CpSolverResponse bounded_min = SolveWithParameters(cp_model, params);
  EXPECT_EQ(bounded_min.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(bounded_min.best_objective_bound(), 25.0);
  EXPECT_EQ(bounded_min.objective_value(), 45.0);
  EXPECT_EQ(bounded_min.inner_objective_lower_bound(), 3);

  obj->set_scaling_factor(-5.0);
  const CpSolverResponse bounded_max = SolveWithParameters(cp_model, params);
  EXPECT_EQ(bounded_max.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(bounded_max.best_objective_bound(), -25.0);
  EXPECT_EQ(bounded_max.objective_value(), -45.0);
  EXPECT_EQ(bounded_max.inner_objective_lower_bound(), 3);

  // Tighter variable domain `[5, 10]` narrows the declared domain `[3, 7]` to
  // `[5, 7]`.
  var->set_domain(0, 5);
  obj->set_scaling_factor(5.0);
  const CpSolverResponse tightened_min = SolveWithParameters(cp_model, params);
  EXPECT_EQ(tightened_min.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(tightened_min.best_objective_bound(), 35.0);
  EXPECT_EQ(tightened_min.objective_value(), 45.0);
  EXPECT_EQ(tightened_min.inner_objective_lower_bound(), 5);
}

TEST(LoadCpModelTest,
     IntegerObjectiveTimeoutDuringPresolveReturnsValidFiniteBounds) {
  // Minimize `2 * x + 3 * y + 10` (scaled by `1.0`, true optimum `10.0` at
  // `x = 0, y = 0`) with 400 constraints so a small deterministic time limit
  // expires mid-presolve after `PropagateObjective()` writes the finite
  // objective domain `[0, 3'002'000]` to `presolved_model_proto_`.
  CpModelProto cp_model;
  IntegerVariableProto* x = cp_model.add_variables();
  x->add_domain(0);
  x->add_domain(1000);
  IntegerVariableProto* y = cp_model.add_variables();
  y->add_domain(0);
  y->add_domain(1'000'000);
  for (int i = 0; i < 400; ++i) {
    IntegerVariableProto* z = cp_model.add_variables();
    z->add_domain(0);
    z->add_domain(10);
    LinearConstraintProto* ct = cp_model.add_constraints()->mutable_linear();
    ct->add_vars(0);
    ct->add_coeffs(1);
    ct->add_vars(1);
    ct->add_coeffs(1);
    ct->add_vars(i + 2);
    ct->add_coeffs(1);
    ct->add_domain(0);
    ct->add_domain(2'000'000);
  }
  CpObjectiveProto* obj = cp_model.mutable_objective();
  obj->add_vars(0);
  obj->add_coeffs(2);
  obj->add_vars(1);
  obj->add_coeffs(3);
  obj->set_offset(10.0);

  bool hit_finite_presolve_timeout = false;
  for (double dtime = 1e-9; dtime <= 1.0; dtime *= 2.0) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_max_deterministic_time(dtime);

    Model model;
    model.Add(NewSatParameters(params));
    bool presolve_ended_empty = false;
    model.GetOrCreate<SharedResponseManager>()->AddStatusChangeCallback(
        [&](const SolverStatusChangeInfo& info) {
          if (info.presolve_ended && info.num_variables == 0 &&
              info.num_constraints == 0) {
            presolve_ended_empty = true;
          }
        });
    model.Add(NewBestBoundCallback([dtime](const double bound) {
      EXPECT_LE(bound, 10.0) << "Invalid callback bound at dtime=" << dtime;
    }));
    const CpSolverResponse response = SolveCpModel(cp_model, &model);
    if (presolve_ended_empty && response.status() == CpSolverStatus::UNKNOWN) {
      hit_finite_presolve_timeout = true;
      EXPECT_EQ(response.best_objective_bound(), 10.0);
      EXPECT_EQ(response.objective_value(), 3'002'010.0);
      EXPECT_EQ(response.inner_objective_lower_bound(), 0);
    }
    EXPECT_LE(response.best_objective_bound(), 10.0)
        << "Invalid response bound at dtime=" << dtime;
  }
  EXPECT_TRUE(hit_finite_presolve_timeout);

  // Maximization (`scaling_factor = -2.0`, true optimum `-20.0`).
  obj->set_scaling_factor(-2.0);
  bool hit_finite_max_presolve_timeout = false;
  for (double dtime = 1e-9; dtime <= 1.0; dtime *= 2.0) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_max_deterministic_time(dtime);

    Model model;
    model.Add(NewSatParameters(params));
    bool presolve_ended_empty = false;
    model.GetOrCreate<SharedResponseManager>()->AddStatusChangeCallback(
        [&](const SolverStatusChangeInfo& info) {
          if (info.presolve_ended && info.num_variables == 0 &&
              info.num_constraints == 0) {
            presolve_ended_empty = true;
          }
        });
    model.Add(NewBestBoundCallback([dtime](const double bound) {
      EXPECT_GE(bound, -20.0)
          << "Invalid max callback bound at dtime=" << dtime;
    }));
    const CpSolverResponse response = SolveCpModel(cp_model, &model);
    if (presolve_ended_empty && response.status() == CpSolverStatus::UNKNOWN) {
      hit_finite_max_presolve_timeout = true;
      EXPECT_EQ(response.best_objective_bound(), -20.0);
      EXPECT_EQ(response.objective_value(), -6'004'020.0);
      EXPECT_EQ(response.inner_objective_lower_bound(), 0);
    }
    EXPECT_GE(response.best_objective_bound(), -20.0)
        << "Invalid max response bound at dtime=" << dtime;
  }
  EXPECT_TRUE(hit_finite_max_presolve_timeout);
}

TEST(LoadCpModelTest,
     FloatingPointObjectiveTimeoutDuringPresolveReturnsValidBound) {
  // Minimize `-0.4 * x + 1.0 * y + 400.0` with `x in [0, 1000]` and
  // `y in [0, 1'000'000]`. The true optimum is `0.0` at `x = 1000, y = 0`.
  // With `mip_max_objective_activity_exponent = 20`, scaling rounds `-0.4` to
  // `0` and keeps `1 * y + 400.0`, whose uncorrected integer objective lower
  // bound is `400.0 > 0.0`.
  CpModelProto cp_model;
  IntegerVariableProto* x = cp_model.add_variables();
  x->add_domain(0);
  x->add_domain(1000);
  IntegerVariableProto* y = cp_model.add_variables();
  y->add_domain(0);
  y->add_domain(1'000'000);
  // Add constraints so the main presolve loop runs after `PropagateObjective()`
  // writes the scaled objective domain to `presolved_model_proto_`, allowing a
  // small deterministic time limit to expire mid-presolve.
  for (int i = 0; i < 400; ++i) {
    IntegerVariableProto* z = cp_model.add_variables();
    z->add_domain(0);
    z->add_domain(10);
    LinearConstraintProto* ct = cp_model.add_constraints()->mutable_linear();
    ct->add_vars(0);
    ct->add_coeffs(1);
    ct->add_vars(1);
    ct->add_coeffs(1);
    ct->add_vars(i + 2);
    ct->add_coeffs(1);
    ct->add_domain(0);
    ct->add_domain(2'000'000);
  }
  FloatObjectiveProto* obj = cp_model.mutable_floating_point_objective();
  obj->add_vars(0);
  obj->add_coeffs(-0.4);
  obj->add_vars(1);
  obj->add_coeffs(1.0);
  obj->set_offset(400.0);

  bool hit_presolve_timeout = false;
  for (double dtime = 1e-9; dtime <= 1.0; dtime *= 2.0) {
    SatParameters params;
    params.set_mip_compute_true_objective_bound(true);
    params.set_mip_max_objective_activity_exponent(20);
    params.set_num_workers(1);
    params.set_max_deterministic_time(dtime);

    Model model;
    model.Add(NewSatParameters(params));
    bool presolve_ended_empty = false;
    model.GetOrCreate<SharedResponseManager>()->AddStatusChangeCallback(
        [&](const SolverStatusChangeInfo& info) {
          if (info.presolve_ended && info.num_variables == 0 &&
              info.num_constraints == 0) {
            presolve_ended_empty = true;
          }
        });
    model.Add(NewBestBoundCallback([dtime](const double bound) {
      EXPECT_LE(bound, 0.0) << "Invalid callback bound at dtime=" << dtime;
    }));
    const CpSolverResponse response = SolveCpModel(cp_model, &model);
    if (presolve_ended_empty && response.status() == CpSolverStatus::UNKNOWN) {
      hit_presolve_timeout = true;
      EXPECT_TRUE(std::isfinite(response.best_objective_bound()))
          << "Expected finite implied bound on presolve timeout at dtime="
          << dtime;
      EXPECT_LE(response.best_objective_bound(), 0.0);
      EXPECT_GT(response.best_objective_bound(), -1e-9);
      EXPECT_EQ(response.objective_value(), 1'000'400.0)
          << "Expected finite implied objective on presolve timeout at dtime="
          << dtime;
    }
    EXPECT_THAT(response.status(), testing::AnyOf(CpSolverStatus::UNKNOWN,
                                                  CpSolverStatus::FEASIBLE,
                                                  CpSolverStatus::OPTIMAL));
    EXPECT_LE(response.best_objective_bound(), 0.0)
        << "Invalid response bound at dtime=" << dtime
        << ", presolve_ended_empty=" << presolve_ended_empty;
  }
  EXPECT_TRUE(hit_presolve_timeout);

  // Also check maximization (`0.4 * x - 1.0 * y - 400.0`, true optimum `0.0`,
  // uncorrected scaled upper bound `-400.0 < 0.0`).
  obj->set_coeffs(0, 0.4);
  obj->set_coeffs(1, -1.0);
  obj->set_offset(-400.0);
  obj->set_maximize(true);
  bool hit_max_presolve_timeout = false;
  for (double dtime = 1e-9; dtime <= 1.0; dtime *= 2.0) {
    SatParameters params;
    params.set_mip_compute_true_objective_bound(true);
    params.set_mip_max_objective_activity_exponent(20);
    params.set_num_workers(1);
    params.set_max_deterministic_time(dtime);

    Model model;
    model.Add(NewSatParameters(params));
    bool presolve_ended_empty = false;
    model.GetOrCreate<SharedResponseManager>()->AddStatusChangeCallback(
        [&](const SolverStatusChangeInfo& info) {
          if (info.presolve_ended && info.num_variables == 0 &&
              info.num_constraints == 0) {
            presolve_ended_empty = true;
          }
        });
    model.Add(NewBestBoundCallback([dtime](const double bound) {
      EXPECT_GE(bound, 0.0) << "Invalid max callback bound at dtime=" << dtime;
    }));
    const CpSolverResponse response = SolveCpModel(cp_model, &model);
    if (presolve_ended_empty && response.status() == CpSolverStatus::UNKNOWN) {
      hit_max_presolve_timeout = true;
      EXPECT_TRUE(std::isfinite(response.best_objective_bound()));
      EXPECT_GE(response.best_objective_bound(), 0.0);
      EXPECT_LT(response.best_objective_bound(), 1e-9);
      EXPECT_EQ(response.objective_value(), -1'000'400.0);
    }
    EXPECT_GE(response.best_objective_bound(), 0.0)
        << "Invalid max response bound at dtime=" << dtime
        << ", presolve_ended_empty=" << presolve_ended_empty;
  }
  EXPECT_TRUE(hit_max_presolve_timeout);
}

TEST(LoadCpModelTest, PresolveSkipsFinalizationOnExpiredLimit) {
  CpModelProto cp_model;
  for (int i = 0; i < 10; ++i) {
    IntegerVariableProto* var = cp_model.add_variables();
    var->add_domain(2);
    var->add_domain(10);
  }
  CpObjectiveProto* obj = cp_model.mutable_objective();
  obj->add_vars(0);
  obj->add_coeffs(3);

  SatParameters params;
  params.set_max_deterministic_time(1e-9);
  const CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(response.best_objective_bound(), 6.0);
  EXPECT_EQ(response.objective_value(), 30.0);

  params.set_fill_tightened_domains_in_response(true);
  const CpSolverResponse response_with_domains =
      SolveWithParameters(cp_model, params);
  EXPECT_EQ(response_with_domains.status(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(response_with_domains.tightened_variables_size(), 0);
}

TEST(SolveCpModelTest, TimeTableEdgeFindingLargeHorizonCapacityOverflow) {
  // Regression test for https://github.com/google/or-tools/issues/5672.
  // max_demand * H <= INT64_MAX, but capacity * H > INT64_MAX.
  constexpr int64_t kHorizon = 6248110797LL;
  constexpr int64_t kCapacity = 2147483647LL;
  const std::vector<std::pair<int64_t, int64_t>> tasks = {
      {748103, 731363471},
      {590310, 687781569},
      {739147, 1273983580},
  };

  CpModelProto model_proto;
  const int makespan = AddVariable(0, kHorizon, &model_proto);
  std::vector<int> interval_indices;
  for (int i = 0; i < tasks.size(); ++i) {
    const auto [dur, dem] = tasks[i];
    const int s = AddVariable(0, kHorizon - dur - i, &model_proto);
    const int e = AddVariable(dur, kHorizon, &model_proto);

    const int interval_idx = model_proto.constraints_size();
    IntervalConstraintProto* interval =
        model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(s);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_size()->set_offset(dur);
    interval->mutable_end()->add_vars(e);
    interval->mutable_end()->add_coeffs(1);
    interval_indices.push_back(interval_idx);

    LinearConstraintProto* makespan_ct =
        model_proto.add_constraints()->mutable_linear();
    makespan_ct->add_vars(makespan);
    makespan_ct->add_coeffs(1);
    makespan_ct->add_vars(e);
    makespan_ct->add_coeffs(-1);
    makespan_ct->add_domain(0);
    makespan_ct->add_domain(kHorizon);
  }
  CumulativeConstraintProto* cumulative =
      model_proto.add_constraints()->mutable_cumulative();
  cumulative->mutable_capacity()->set_offset(kCapacity);
  for (int i = 0; i < tasks.size(); ++i) {
    cumulative->add_intervals(interval_indices[i]);
    cumulative->add_demands()->set_offset(tasks[i].second);
  }
  model_proto.mutable_objective()->add_vars(makespan);
  model_proto.mutable_objective()->add_coeffs(1);

  for (const int num_workers : {1, 8}) {
    SatParameters params;
    params.set_num_workers(num_workers);
    params.set_random_seed(42);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL)
        << "num_workers=" << num_workers;
    EXPECT_EQ(response.objective_value(), 1329457.0)
        << "num_workers=" << num_workers;
  }
}

TEST(SolveCpModelTest, NoOverlap2DSplitOptionalBoxHint) {
  // Regression test for https://github.com/google/or-tools/issues/5685.
  // Splitting a NoOverlap2D with fixed-box partitions into optional regions
  // must preserve complete feasible hints for optional boxes (both when x and y
  // have distinct presence literals and when a box is hinted absent).
  auto build_model = [](int px_val, int py_val) {
    CpModelProto model_proto;
    const int x = AddVariable(0, 7, &model_proto);
    const int y = AddVariable(0, 4, &model_proto);
    const int px = AddVariable(0, 1, &model_proto);
    const int py = AddVariable(0, 1, &model_proto);
    const int u = AddVariable(0, 7, &model_proto);
    const int v = AddVariable(0, 4, &model_proto);

    auto add_fixed_size_interval = [&](int start_var, int64_t size,
                                       int enf_lit) {
      const int idx = model_proto.constraints_size();
      ConstraintProto* ct = model_proto.add_constraints();
      if (enf_lit >= 0) {
        ct->add_enforcement_literal(enf_lit);
      }
      IntervalConstraintProto* interval = ct->mutable_interval();
      interval->mutable_start()->add_vars(start_var);
      interval->mutable_start()->add_coeffs(1);
      interval->mutable_size()->set_offset(size);
      interval->mutable_end()->add_vars(start_var);
      interval->mutable_end()->add_coeffs(1);
      interval->mutable_end()->set_offset(size);
      return idx;
    };
    auto add_const_interval = [&](int64_t start, int64_t size) {
      const int idx = model_proto.constraints_size();
      IntervalConstraintProto* interval =
          model_proto.add_constraints()->mutable_interval();
      interval->mutable_start()->set_offset(start);
      interval->mutable_size()->set_offset(size);
      interval->mutable_end()->set_offset(start + size);
      return idx;
    };

    const int ix = add_fixed_size_interval(x, 2, px);
    const int iy = add_fixed_size_interval(y, 2, py);
    const int jx = add_fixed_size_interval(u, 2, -1);
    const int jy = add_fixed_size_interval(v, 2, -1);
    const int wall_x = add_const_interval(4, 1);
    const int wall_y = add_const_interval(0, 6);

    NoOverlap2DConstraintProto* no_overlap_2d =
        model_proto.add_constraints()->mutable_no_overlap_2d();
    no_overlap_2d->add_x_intervals(ix);
    no_overlap_2d->add_x_intervals(jx);
    no_overlap_2d->add_x_intervals(wall_x);
    no_overlap_2d->add_y_intervals(iy);
    no_overlap_2d->add_y_intervals(jy);
    no_overlap_2d->add_y_intervals(wall_y);

    PartialVariableAssignment* hint = model_proto.mutable_solution_hint();
    for (const auto [var, val] :
         std::vector<std::pair<int, int64_t>>{{x, 0},
                                              {y, 0},
                                              {px, px_val},
                                              {py, py_val},
                                              {u, (px_val && py_val) ? 5 : 0},
                                              {v, 0}}) {
      hint->add_vars(var);
      hint->add_values(val);
    }
    return model_proto;
  };

  for (const bool keep_all : {false, true}) {
    for (const auto [px_val, py_val] :
         std::vector<std::pair<int, int>>{{0, 0}, {0, 1}, {1, 0}, {1, 1}}) {
      SatParameters params;
      params.set_num_workers(1);
      params.set_maximum_regions_to_split_in_disconnected_no_overlap_2d(8);
      params.set_keep_all_feasible_solutions_in_presolve(keep_all);
      params.set_debug_crash_if_presolve_breaks_hint(true);
      const CpSolverResponse response =
          SolveWithParameters(build_model(px_val, py_val), params);
      EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL)
          << "keep_all=" << keep_all << " px=" << px_val << " py=" << py_val;
    }
  }
}

TEST(SolveCpModelTest, InterleaveSearchWithHintInfeasibleDuringLoading) {
  // Regression test for https://github.com/google/or-tools/issues/5687.
  // 9 exams, 4 slots, 2 seats per slot (pigeonhole, infeasible) with a partial
  // hint. With interleave_search and multiple workers, a worker can prove
  // infeasibility during LoadCpModel() before SearchHeuristics::fixed_search is
  // initialized and before the status is synchronized.
  constexpr int kExams = 9;
  constexpr int kSlots = 4;
  constexpr int kSeats = 2;
  constexpr int kHints = 3;

  CpModelProto model_proto;
  std::vector<std::vector<int>> x(kExams, std::vector<int>(kSlots));
  std::vector<int> slot_of(kExams);
  for (int e = 0; e < kExams; ++e) {
    slot_of[e] = AddVariable(0, kSlots - 1, &model_proto);
    ConstraintProto* exactly_one = model_proto.add_constraints();
    LinearConstraintProto* link =
        model_proto.add_constraints()->mutable_linear();
    link->add_vars(slot_of[e]);
    link->add_coeffs(-1);
    link->add_domain(0);
    link->add_domain(0);
    for (int s = 0; s < kSlots; ++s) {
      x[e][s] = AddVariable(0, 1, &model_proto);
      exactly_one->mutable_exactly_one()->add_literals(x[e][s]);
      if (s > 0) {
        link->add_vars(x[e][s]);
        link->add_coeffs(s);
      }
    }
  }
  for (int s = 0; s < kSlots; ++s) {
    LinearConstraintProto* cap =
        model_proto.add_constraints()->mutable_linear();
    for (int e = 0; e < kExams; ++e) {
      cap->add_vars(x[e][s]);
      cap->add_coeffs(1);
    }
    cap->add_domain(0);
    cap->add_domain(kSeats);
  }
  for (int e = 0; e < kHints; ++e) {
    model_proto.mutable_solution_hint()->add_vars(slot_of[e]);
    model_proto.mutable_solution_hint()->add_values(e % kSlots);
  }

  for (const bool repair_hint : {false, true}) {
    for (const int num_workers : {2, 8}) {
      SatParameters params;
      params.set_num_workers(num_workers);
      params.set_interleave_search(true);
      params.set_repair_hint(repair_hint);
      const CpSolverResponse response =
          SolveWithParameters(model_proto, params);
      EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE)
          << "repair_hint=" << repair_hint << " num_workers=" << num_workers;
    }
  }
}

TEST(SolveCpModelTest, FixedSearchWithSharedObjectiveBounds) {
  CpModelProto model_proto;
  auto add_var = [&](const char* name, int64_t lb, int64_t ub) {
    auto* var = model_proto.add_variables();
    var->set_name(name);
    var->add_domain(lb);
    var->add_domain(ub);
  };
  add_var("x", -3, -2);
  add_var("y", 1, 3);
  add_var("a", 0, 1);
  add_var("b", 0, 1);

  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(2);
    interval->mutable_start()->set_offset(2);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(2);
    interval->mutable_end()->set_offset(4);
    interval->mutable_size()->set_offset(2);
  }
  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* no_overlap = model_proto.add_constraints()->mutable_no_overlap();
    no_overlap->add_intervals(0);
    no_overlap->add_intervals(1);
  }
  {
    auto* linear = model_proto.add_constraints()->mutable_linear();
    linear->add_vars(0);
    linear->add_vars(1);
    linear->add_coeffs(1);
    linear->add_coeffs(1);
    linear->add_domain(-1);
    linear->add_domain(std::numeric_limits<int64_t>::max());
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(2);
    auto* linear = ct->mutable_linear();
    linear->add_vars(0);
    linear->add_coeffs(1);
    linear->add_domain(-2);
    linear->add_domain(-2);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(3);
    auto* linear = ct->mutable_linear();
    linear->add_vars(1);
    linear->add_coeffs(1);
    linear->add_domain(3);
    linear->add_domain(3);
  }
  auto* obj = model_proto.mutable_objective();
  obj->add_vars(0);
  obj->add_vars(1);
  obj->add_coeffs(1);
  obj->add_coeffs(4294967296);

  SatParameters params;
  params.set_num_workers(1);
  params.set_interleave_search(true);
  params.add_subsolvers("fixed");
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 4294967294);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
}

TEST(SolveCpModelTest, ViolationLsEnforcedCumulative) {
  CpModelProto model_proto;
  {
    auto* b = model_proto.add_variables();
    b->set_name("b");
    b->add_domain(0);
    b->add_domain(1);
    auto* cap = model_proto.add_variables();
    cap->set_name("capacity");
    cap->add_domain(0);
    cap->add_domain(1);
    auto* x = model_proto.add_variables();
    x->set_name("x");
    x->add_domain(0);
    x->add_domain(2);
  }
  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(2);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(2);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(0);
    auto* cumul = ct->mutable_cumulative();
    cumul->mutable_capacity()->add_vars(1);
    cumul->mutable_capacity()->add_coeffs(1);
    cumul->add_intervals(0);
    cumul->add_demands()->set_offset(1);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(-1);
    auto* all_diff = ct->mutable_all_diff();
    all_diff->add_exprs();
    auto* expr = all_diff->add_exprs();
    expr->add_vars(2);
    expr->add_coeffs(1);
  }

  SatParameters params;
  params.set_num_workers(1);
  params.set_use_ls_only(true);
  params.set_cp_model_presolve(false);
  params.set_max_deterministic_time(0.5);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
}

TEST(SolveCpModelTest, OptimizeWithCoreAndDynamicPrecedenceInCumulative) {
  CpModelProto model_proto;
  {
    auto* x = model_proto.add_variables();
    x->set_name("x");
    x->add_domain(0);
    x->add_domain(0);
    x->add_domain(2);
    x->add_domain(2);
    auto* c = model_proto.add_variables();
    c->set_name("c");
    c->add_domain(1);
    c->add_domain(2);
  }
  for (int i = 0; i < 2; ++i) {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(0);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(0);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* cumul = model_proto.add_constraints()->mutable_cumulative();
    cumul->mutable_capacity()->add_vars(1);
    cumul->mutable_capacity()->add_coeffs(1);
    cumul->add_intervals(0);
    cumul->add_intervals(1);
    cumul->add_demands()->set_offset(1);
    auto* d1 = cumul->add_demands();
    d1->add_vars(1);
    d1->add_coeffs(1);
  }
  auto* obj = model_proto.mutable_objective();
  obj->add_vars(1);
  obj->add_coeffs(1);

  SatParameters params;
  params.set_num_workers(1);
  params.set_use_dynamic_precedence_in_cumulative(true);
  params.set_optimize_with_core(true);
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(SolveCpModelTest, LnsFragmentDropsFixedTrueIntervalEnforcement) {
  CpModelProto model_proto;
  {
    auto* b = model_proto.add_variables();
    b->set_name("b");
    b->add_domain(0);
    b->add_domain(1);
    auto* x = model_proto.add_variables();
    x->set_name("x");
    x->add_domain(-1);
    x->add_domain(0);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(-1);
    auto* interval = ct->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_size()->add_vars(1);
    interval->mutable_size()->add_coeffs(1);
  }
  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_size();
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(-1);
    auto* linear = ct->mutable_linear();
    linear->add_vars(1);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(std::numeric_limits<int64_t>::max());
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(-1);
    auto* linear = ct->mutable_linear();
    linear->add_vars(1);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(0);
  }
  {
    auto* no_overlap = model_proto.add_constraints()->mutable_no_overlap();
    no_overlap->add_intervals(0);
    no_overlap->add_intervals(1);
  }
  auto* obj = model_proto.mutable_objective();
  obj->add_vars(0);
  obj->add_vars(1);
  obj->add_coeffs(1);
  obj->add_coeffs(1);
  obj->set_scaling_factor(1.0);

  SatParameters params;
  params.set_num_workers(4);
  params.set_use_lns_only(true);
  params.set_max_deterministic_time(1.0);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
}

TEST(SolveCpModelTest, EnforcedRoutesWithRemovedDimensionVar) {
  // Duplicate routes constraints enforced by `e` and `~e` trigger
  // SetEnforcementLiterals() -> ModifyConstraint() after singleton-column
  // presolve has removed an auto-detected dimension variable (`t0`/`t2`).
  CpModelProto model_proto;
  const int e = AddVariable(0, 1, &model_proto);
  const int arc_01 = AddVariable(0, 1, &model_proto);
  const int arc_12 = AddVariable(0, 1, &model_proto);
  const int arc_20 = AddVariable(0, 1, &model_proto);
  const int t0 = AddVariable(0, 10, &model_proto);
  const int t1 = AddVariable(0, 10, &model_proto);
  const int t2 = AddVariable(0, 10, &model_proto);

  for (const int enf_lit : {e, NegatedRef(e)}) {
    ConstraintProto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(enf_lit);
    RoutesConstraintProto* routes = ct->mutable_routes();
    routes->add_tails(0);
    routes->add_heads(1);
    routes->add_literals(arc_01);
    routes->add_tails(1);
    routes->add_heads(2);
    routes->add_literals(arc_12);
    routes->add_tails(2);
    routes->add_heads(0);
    routes->add_literals(arc_20);
  }
  const int arc_lits[2] = {arc_01, arc_12};
  const int times[3] = {t0, t1, t2};
  for (int i = 0; i < 2; ++i) {
    ConstraintProto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(arc_lits[i]);
    LinearConstraintProto* linear = ct->mutable_linear();
    linear->add_vars(times[i + 1]);
    linear->add_vars(times[i]);
    linear->add_coeffs(1);
    linear->add_coeffs(-1);
    linear->add_domain(1);
    linear->add_domain(10);
  }

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
}

TEST(SolveCpModelTest, ObserverAndFinalSolutionStayBestAfterLinMaxPostsolve) {
  // Minimize a + 3*b with a = max(0, x - 2), b = max(0, y - 2), and two
  // non-overlapping length-3 intervals at x, y in [0, 10].
  // ExpandLinMaxInObjective() relaxes a and b to >= max(...) and records the
  // lin_max constraints for postsolve, so an earlier presolved incumbent with
  // larger presolved cost can polish to a strictly better original cost (1)
  // than a later presolved incumbent (3).
  CpModelProto model_proto;
  const int x = AddVariable(0, 10, &model_proto);
  const int y = AddVariable(0, 10, &model_proto);
  const int a = AddVariable(0, 8, &model_proto);
  const int b = AddVariable(0, 8, &model_proto);
  auto add_interval = [&](int start_var) {
    const int idx = model_proto.constraints_size();
    IntervalConstraintProto* iv =
        model_proto.add_constraints()->mutable_interval();
    iv->mutable_start()->add_vars(start_var);
    iv->mutable_start()->add_coeffs(1);
    iv->mutable_end()->add_vars(start_var);
    iv->mutable_end()->add_coeffs(1);
    iv->mutable_end()->set_offset(3);
    iv->mutable_size()->set_offset(3);
    return idx;
  };
  const int iv_x = add_interval(x);
  const int iv_y = add_interval(y);
  NoOverlapConstraintProto* no_overlap =
      model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(iv_x);
  no_overlap->add_intervals(iv_y);
  auto add_lin_max = [&](int target_var, int var) {
    LinearArgumentProto* lm = model_proto.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(target_var);
    lm->mutable_target()->add_coeffs(1);
    lm->add_exprs();
    LinearExpressionProto* expr = lm->add_exprs();
    expr->add_vars(var);
    expr->add_coeffs(1);
    expr->set_offset(-2);
  };
  add_lin_max(a, x);
  add_lin_max(b, y);
  CpObjectiveProto* obj = model_proto.mutable_objective();
  obj->add_vars(a);
  obj->add_coeffs(1);
  obj->add_vars(b);
  obj->add_coeffs(3);
  obj->set_scaling_factor(1);
  DecisionStrategyProto* strat_b = model_proto.add_search_strategy();
  strat_b->set_domain_reduction_strategy(
      DecisionStrategyProto::SELECT_MAX_VALUE);
  strat_b->add_exprs()->add_vars(b);
  strat_b->mutable_exprs(0)->add_coeffs(1);
  DecisionStrategyProto* strat_y = model_proto.add_search_strategy();
  strat_y->set_domain_reduction_strategy(
      DecisionStrategyProto::SELECT_MIN_VALUE);
  strat_y->add_exprs()->add_vars(y);
  strat_y->mutable_exprs(0)->add_coeffs(1);

  auto make_params = []() {
    SatParameters params;
    params.set_num_workers(1);
    params.set_random_seed(19);
    params.set_search_branching(SatParameters::FIXED_SEARCH);
    params.set_linearization_level(0);
    params.set_cp_model_probing_level(0);
    return params;
  };

  // Full solve: observer receives strictly improving postsolved objectives.
  {
    Model model;
    model.Add(NewSatParameters(make_params()));
    std::vector<int64_t> observed_costs;
    model.Add(
        NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
          ASSERT_EQ(response.solution_size(), 4);
          const int64_t cost = response.solution(2) + 3 * response.solution(3);
          EXPECT_EQ(response.objective_value(), cost);
          EXPECT_EQ(response.inner_objective_value(), cost);
          if (!observed_costs.empty()) {
            EXPECT_LT(cost, observed_costs.back());
          }
          observed_costs.push_back(cost);
        }));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.objective_value(), 1);
    ASSERT_FALSE(observed_costs.empty());
    EXPECT_EQ(observed_costs.back(), 1);
  }

  // Early stop after a few presolved solutions (simulating a time limit):
  // final returned solution must never be worse than the best observed one.
  for (const int stop_after : {1, 2, 3, 5}) {
    Model model;
    model.Add(NewSatParameters(make_params()));
    auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
    auto* shared_response = model.GetOrCreate<SharedResponseManager>();
    int presolved_solutions = 0;
    shared_response->AddStatusChangeCallback(
        [&](const SolverStatusChangeInfo& info) {
          if (info.new_best_solution && ++presolved_solutions >= stop_after) {
            shared_time_limit->Stop();
          }
        });
    std::vector<int64_t> observed_costs;
    model.Add(
        NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
          const int64_t cost = response.solution(2) + 3 * response.solution(3);
          if (!observed_costs.empty()) {
            EXPECT_LT(cost, observed_costs.back());
          }
          observed_costs.push_back(cost);
        }));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_THAT(response.status(),
                AnyOf(CpSolverStatus::FEASIBLE, CpSolverStatus::OPTIMAL));
    ASSERT_FALSE(observed_costs.empty());
    EXPECT_EQ(response.solution(2) + 3 * response.solution(3),
              observed_costs.back());
    EXPECT_EQ(response.objective_value(), observed_costs.back());
    EXPECT_EQ(response.inner_objective_value(), observed_costs.back());
  }
}

TEST(SolveCpModelTest, ExpandLinMaxInObjectivePolisherNegatedAndPermuted) {
  // Maximize a + 3*b (i.e. minimize -a - 3*b) where
  //   -a = max(0, x - 2)  (so a = -max(0, x - 2) in [-8, 0]),
  //   -b = max(0, y - 2, u - 10)  (u in [0, 5] is subsumed and unused),
  // with two non-overlapping length-3 intervals at x, y in [0, 10].
  CpModelProto model_proto;
  const int x = AddVariable(0, 10, &model_proto);
  const int y = AddVariable(0, 10, &model_proto);
  const int a = AddVariable(-8, 0, &model_proto);
  const int b = AddVariable(-8, 0, &model_proto);
  const int u = AddVariable(0, 5, &model_proto);

  auto add_interval = [&](int start_var) {
    const int idx = model_proto.constraints_size();
    IntervalConstraintProto* iv =
        model_proto.add_constraints()->mutable_interval();
    iv->mutable_start()->add_vars(start_var);
    iv->mutable_start()->add_coeffs(1);
    iv->mutable_end()->add_vars(start_var);
    iv->mutable_end()->add_coeffs(1);
    iv->mutable_end()->set_offset(3);
    iv->mutable_size()->set_offset(3);
    return idx;
  };
  const int iv_x = add_interval(x);
  const int iv_y = add_interval(y);
  NoOverlapConstraintProto* no_overlap =
      model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(iv_x);
  no_overlap->add_intervals(iv_y);

  // -a = max(0, x - 2)
  {
    LinearArgumentProto* lm = model_proto.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(a);
    lm->mutable_target()->add_coeffs(-1);
    lm->add_exprs();
    LinearExpressionProto* expr = lm->add_exprs();
    expr->add_vars(x);
    expr->add_coeffs(1);
    expr->set_offset(-2);
  }
  // -b = max(0, y - 2, u - 10)
  {
    LinearArgumentProto* lm = model_proto.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(b);
    lm->mutable_target()->add_coeffs(-1);
    lm->add_exprs();
    LinearExpressionProto* expr1 = lm->add_exprs();
    expr1->add_vars(y);
    expr1->add_coeffs(1);
    expr1->set_offset(-2);
    LinearExpressionProto* expr2 = lm->add_exprs();
    expr2->add_vars(u);
    expr2->add_coeffs(1);
    expr2->set_offset(-10);
  }

  CpObjectiveProto* obj = model_proto.mutable_objective();
  obj->add_vars(a);
  obj->add_coeffs(-1);
  obj->add_vars(b);
  obj->add_coeffs(-3);
  obj->set_scaling_factor(1);

  for (const int seed : {1, 7, 19}) {
    Model model;
    SatParameters params;
    params.set_num_workers(1);
    params.set_random_seed(seed);
    params.set_permute_variable_randomly(true);
    params.set_linearization_level(0);
    params.set_cp_model_probing_level(0);
    model.Add(NewSatParameters(params));

    std::vector<int64_t> observed_costs;
    model.Add(
        NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
          ASSERT_EQ(response.solution_size(), 5);
          const int64_t cost = -response.solution(2) - 3 * response.solution(3);
          EXPECT_EQ(response.objective_value(), cost);
          EXPECT_EQ(response.inner_objective_value(), cost);
          if (!observed_costs.empty()) {
            EXPECT_LT(cost, observed_costs.back());
          }
          observed_costs.push_back(cost);
        }));
    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.objective_value(), 1);
    EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
    ASSERT_FALSE(observed_costs.empty());
    EXPECT_EQ(observed_costs.back(), 1);
  }
}

TEST(SolveCpModelTest, ExpandLinMaxInObjectiveWithTargetOffset) {
  // target + 5 = max(0, x) with target, x in [0, 10], minimize target.
  // Because target + 5 in [5, 15] does not cover 0, the target cannot be
  // relaxed without preserving target >= 0; solving must stay feasible with
  // target = 0, x = 0.
  CpModelProto model_proto;
  const int x = AddVariable(0, 10, &model_proto);
  const int target = AddVariable(0, 10, &model_proto);
  LinearArgumentProto* lm = model_proto.add_constraints()->mutable_lin_max();
  lm->mutable_target()->add_vars(target);
  lm->mutable_target()->add_coeffs(1);
  lm->mutable_target()->set_offset(5);
  lm->add_exprs();
  LinearExpressionProto* expr = lm->add_exprs();
  expr->add_vars(x);
  expr->add_coeffs(1);
  model_proto.mutable_objective()->add_vars(target);
  model_proto.mutable_objective()->add_coeffs(1);

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
  EXPECT_EQ(response.objective_value(), 0);
}

TEST(SolveCpModelTest, ExpandLinMaxInObjectiveSelfReferentialTarget) {
  // target = max(target, x) with target in [0, 10], x in [-5, 5], minimize
  // target. When x = -5, polishing target must clamp at MinOf(target) = 0
  // rather than setting target = -5 (out of domain).
  CpModelProto model_proto;
  const int x = AddVariable(-5, 5, &model_proto);
  const int target = AddVariable(0, 10, &model_proto);
  LinearArgumentProto* lm = model_proto.add_constraints()->mutable_lin_max();
  lm->mutable_target()->add_vars(target);
  lm->mutable_target()->add_coeffs(1);
  LinearExpressionProto* self_expr = lm->add_exprs();
  self_expr->add_vars(target);
  self_expr->add_coeffs(1);
  LinearExpressionProto* x_expr = lm->add_exprs();
  x_expr->add_vars(x);
  x_expr->add_coeffs(1);
  model_proto.mutable_objective()->add_vars(target);
  model_proto.mutable_objective()->add_coeffs(1);

  for (const int seed : {1, 7, 19}) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_random_seed(seed);
    params.set_cp_model_probing_level(0);
    params.set_linearization_level(0);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
    EXPECT_EQ(response.objective_value(), 0);
  }
}

TEST(SolveCpModelTest, ExpandLinMaxInObjectiveRandomizedAdversarial) {
  // Stress-test ExpandLinMaxInObjective() + presolved-solution polishing across
  // random models combining positive/negative targets, offsets, domain holes,
  // self-referential target exprs, affine-related vars, unique removable vars,
  // random variable permutations, and multi-worker interleaved search.
  std::seed_seq seed{1, 2, 3, 4};
  absl::BitGen rng(seed);
  for (int trial = 0; trial < 40; ++trial) {
    bool has_unique_var = false;
    CpModelProto model_proto;
    const int num_base_vars = 4;
    for (int i = 0; i < num_base_vars; ++i) {
      const int64_t lb = absl::Uniform<int64_t>(rng, -5, 3);
      const int64_t ub = lb + absl::Uniform<int64_t>(rng, 2, 8);
      AddVariable(lb, ub, &model_proto);
    }
    // Add a couple of coupling linear constraints so base vars aren't trivial.
    for (int c = 0; c < 2; ++c) {
      LinearConstraintProto* lin =
          model_proto.add_constraints()->mutable_linear();
      for (int i = 0; i < num_base_vars; ++i) {
        const int64_t coeff = absl::Uniform<int64_t>(rng, -2, 3);
        if (coeff != 0) {
          lin->add_vars(i);
          lin->add_coeffs(coeff);
        }
      }
      lin->add_domain(absl::Uniform<int64_t>(rng, -5, 5));
      lin->add_domain(std::numeric_limits<int64_t>::max());
    }

    // Add 2 objective lin_max constraints with varied structures.
    CpObjectiveProto* obj = model_proto.mutable_objective();
    obj->set_scaling_factor(1);
    for (int m = 0; m < 2; ++m) {
      const int64_t target_coeff = absl::Bernoulli(rng, 0.5) ? 1 : -1;
      const int64_t target_offset = absl::Uniform<int64_t>(rng, -4, 5);
      const int target_var = AddVariable(-30, 30, &model_proto);
      LinearArgumentProto* lm =
          model_proto.add_constraints()->mutable_lin_max();
      lm->mutable_target()->add_vars(target_var);
      lm->mutable_target()->add_coeffs(target_coeff);
      lm->mutable_target()->set_offset(target_offset);

      if (absl::Bernoulli(rng, 0.25)) {
        // Self-referential expr == target.
        *lm->add_exprs() = lm->target();
      }
      const int num_exprs = absl::Uniform<int>(rng, 2, 5);
      for (int e = 0; e < num_exprs; ++e) {
        LinearExpressionProto* expr = lm->add_exprs();
        expr->set_offset(absl::Uniform<int64_t>(rng, -5, 6));
        const int num_terms = absl::Uniform<int>(rng, 0, 3);
        for (int t = 0; t < num_terms; ++t) {
          const int v = absl::Uniform<int>(rng, 0, num_base_vars);
          const int64_t c = absl::Uniform<int64_t>(rng, -2, 3);
          if (c != 0) {
            expr->add_vars(v);
            expr->add_coeffs(c);
          }
        }
      }
      // Optionally add an expr containing a unique variable (which
      // PresolveLinear may remove non-affinely).
      if (absl::Bernoulli(rng, 0.3)) {
        has_unique_var = true;
        const int unique_var = AddVariable(0, 5, &model_proto);
        LinearExpressionProto* expr = lm->add_exprs();
        expr->add_vars(absl::Uniform<int>(rng, 0, num_base_vars));
        expr->add_coeffs(1);
        expr->add_vars(unique_var);
        expr->add_coeffs(absl::Bernoulli(rng, 0.5) ? 1 : -1);
      }

      const int64_t obj_weight = absl::Uniform<int64_t>(rng, 1, 5);
      obj->add_vars(target_var);
      obj->add_coeffs(target_coeff * obj_weight);
    }

    ASSERT_EQ(ValidateCpModel(model_proto), "");

    // Solve without presolve as ground truth.
    SatParameters no_presolve_params;
    no_presolve_params.set_cp_model_presolve(false);
    no_presolve_params.set_num_workers(1);
    const CpSolverResponse ref =
        SolveWithParameters(model_proto, no_presolve_params);

    // Solve with presolve + observer + random variable permutation.
    Model model;
    SatParameters params;
    const bool use_parallel =
        operations_research::kTargetOsSupportsThreads && (trial % 2 != 0);
    params.set_num_workers(use_parallel ? 4 : 1);
    params.set_interleave_search(use_parallel);
    params.set_random_seed(trial + 1);
    params.set_permute_variable_randomly(trial % 3 == 0);
    params.set_cp_model_probing_level(0);
    model.Add(NewSatParameters(params));

    std::vector<int64_t> observed_objectives;
    model.Add(
        NewFeasibleSolutionObserver([&](const CpSolverResponse& response) {
          EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
          const int64_t actual = ComputeInnerObjective(model_proto.objective(),
                                                       response.solution());
          EXPECT_EQ(response.inner_objective_value(), actual);
          EXPECT_EQ(response.objective_value(), actual);
          if (!has_unique_var && !observed_objectives.empty()) {
            EXPECT_LT(actual, observed_objectives.back());
          }
          observed_objectives.push_back(actual);
        }));

    const CpSolverResponse response = SolveCpModel(model_proto, &model);
    EXPECT_EQ(response.status(), ref.status());
    if (ref.status() == CpSolverStatus::OPTIMAL) {
      EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
      EXPECT_EQ(
          ComputeInnerObjective(model_proto.objective(), response.solution()),
          ComputeInnerObjective(model_proto.objective(), ref.solution()));
      ASSERT_FALSE(observed_objectives.empty());
      if (!has_unique_var) {
        EXPECT_EQ(observed_objectives.back(), response.inner_objective_value());
      }
    }
  }
}

TEST(SolveCpModelTest, NoOverlapDuplicateOptionalIntervalsSameLiteral) {
  // Two optional intervals sharing enforcement literal `x`, both duplicated in
  // the same no_overlap. Unperforming the first duplicate sets `x = 0`; the
  // second duplicate becomes inactive and must not have its size fixed to 0.
  CpModelProto model_proto;
  const int x = AddVariable(0, 1, &model_proto);
  const int s = AddVariable(0, 3, &model_proto);

  const int iv0_idx = model_proto.constraints_size();
  auto* ct0 = model_proto.add_constraints();
  ct0->add_enforcement_literal(x);
  auto* iv0 = ct0->mutable_interval();
  iv0->mutable_start();
  iv0->mutable_end()->set_offset(1);
  iv0->mutable_size()->set_offset(1);

  const int iv1_idx = model_proto.constraints_size();
  auto* ct1 = model_proto.add_constraints();
  ct1->add_enforcement_literal(x);
  auto* iv1 = ct1->mutable_interval();
  iv1->mutable_start()->set_offset(5);
  iv1->mutable_end()->add_vars(s);
  iv1->mutable_end()->add_coeffs(1);
  iv1->mutable_end()->set_offset(5);
  iv1->mutable_size()->add_vars(s);
  iv1->mutable_size()->add_coeffs(1);

  auto* no_overlap = model_proto.add_constraints()->mutable_no_overlap();
  no_overlap->add_intervals(iv0_idx);
  no_overlap->add_intervals(iv0_idx);
  no_overlap->add_intervals(iv1_idx);
  no_overlap->add_intervals(iv1_idx);

  auto* obj = model_proto.mutable_objective();
  obj->add_vars(s);
  obj->add_coeffs(-1);

  for (const bool presolve : {true, false}) {
    SatParameters params;
    params.set_num_workers(1);
    params.set_cp_model_presolve(presolve);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.objective_value(), -3.0) << "presolve=" << presolve;
    EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
