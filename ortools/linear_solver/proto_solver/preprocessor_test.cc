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

#include "ortools/linear_solver/proto_solver/preprocessor.h"

#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/glop/preprocessor_testing.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/linear_solver/proto_solver/singleton_presolve.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_parser.h"
#include "ortools/lp_data/lp_test_utils.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/proto_utils.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTextProtoOrDie;
using ::operations_research::glop::ColIndex;
using ::operations_research::glop::DenseRow;
using ::operations_research::glop::Fractional;
using ::operations_research::glop::GlopParameters;
using ::operations_research::glop::kInfinity;
using ::operations_research::glop::LinearProgram;
using ::operations_research::glop::Preprocessor;
using ::operations_research::glop::ProblemSolution;
using ::operations_research::glop::RowIndex;
using ::operations_research::glop::StrictITIVector;
using ::testing::ElementsAre;
using ::testing::EqualsProto;
using ::testing::IsEmpty;

const double kTolerance = 1e-6;

void ExpectLinearProgramMatches(
    const LinearProgram& linear_program,
    absl::string_view expected_preprocessed_problem) {
  LinearProgram expected_program;
  ASSERT_TRUE(ParseLp(expected_preprocessed_problem, &expected_program));
  EXPECT_EQ(expected_program.IsMaximizationProblem(),
            linear_program.IsMaximizationProblem());
  EXPECT_EQ(expected_program.num_variables(), linear_program.num_variables());
  EXPECT_EQ(expected_program.num_constraints(),
            linear_program.num_constraints());

  // Variable quantities.
  for (ColIndex col(0); col < expected_program.num_variables(); ++col) {
    SCOPED_TRACE(
        absl::StrCat("Variable name: ", linear_program.GetVariableName(col)));
    SCOPED_TRACE(absl::StrCat("Variable index: ", col.value()));
    EXPECT_NEAR(expected_program.objective_coefficients()[col],
                linear_program.objective_coefficients()[col], kTolerance);
    if (expected_program.variable_lower_bounds()[col] != -kInfinity) {
      EXPECT_NEAR(expected_program.variable_lower_bounds()[col],
                  linear_program.variable_lower_bounds()[col], kTolerance);
    } else {
      EXPECT_EQ(expected_program.variable_lower_bounds()[col],
                linear_program.variable_lower_bounds()[col]);
    }
    if (expected_program.variable_upper_bounds()[col] != kInfinity) {
      EXPECT_NEAR(expected_program.variable_upper_bounds()[col],
                  linear_program.variable_upper_bounds()[col], kTolerance);
    } else {
      EXPECT_EQ(expected_program.variable_upper_bounds()[col],
                linear_program.variable_upper_bounds()[col]);
    }
    EXPECT_TRUE(linear_program.GetSparseColumn(col).IsEqualTo(
        expected_program.GetSparseColumn(col)));
    // Check integrality.
    EXPECT_EQ(expected_program.IsVariableInteger(col),
              linear_program.IsVariableInteger(col));
  }
  EXPECT_EQ(expected_program.objective_offset(),
            linear_program.objective_offset());

  // Row quantities.
  EXPECT_EQ(expected_program.num_constraints(),
            linear_program.num_constraints());
  for (RowIndex row(0); row < expected_program.num_constraints(); ++row) {
    SCOPED_TRACE(absl::StrCat("Constraint name: ",
                              linear_program.GetConstraintName(row)));
    SCOPED_TRACE(absl::StrCat("Constraint index: ", row.value()));
    if (expected_program.constraint_lower_bounds()[row] != -kInfinity) {
      EXPECT_NEAR(expected_program.constraint_lower_bounds()[row],
                  linear_program.constraint_lower_bounds()[row], kTolerance);
    } else {
      EXPECT_EQ(expected_program.constraint_lower_bounds()[row],
                linear_program.constraint_lower_bounds()[row]);
    }
    if (expected_program.constraint_upper_bounds()[row] != kInfinity) {
      EXPECT_NEAR(expected_program.constraint_upper_bounds()[row],
                  linear_program.constraint_upper_bounds()[row], kTolerance);
    } else {
      EXPECT_EQ(expected_program.constraint_upper_bounds()[row],
                linear_program.constraint_upper_bounds()[row]);
    }
  }
}

void CheckMipPreprocessorBehavior(
    absl::string_view input_problem,
    absl::string_view expected_preprocessed_problem,
    const DenseRow& expected_solution, Preprocessor* preprocessor,
    Fractional initial_solution_value = 0.0) {
  ASSERT_NE(preprocessor, nullptr);

  // Initialize linear_program to the input_problem and preprocess it.
  LinearProgram linear_program;
  std::unique_ptr<TimeLimit> time_limit = TimeLimit::Infinite();
  ASSERT_TRUE(ParseLp(input_problem, &linear_program));
  preprocessor->SetTimeLimit(time_limit.get());
  EXPECT_THAT(preprocessor->Run(&linear_program),
              glop::PreprocessorResultIs(/*postsolve_is_needed=*/false,
                                         /*status=*/std::nullopt));

  // Check the preprocessor output.
  ExpectLinearProgramMatches(linear_program, expected_preprocessed_problem);

  // Solutions. Verify we can recover a solution multiple times.
  for (int i = 0; i < 5; ++i) {
    const ColIndex num_cols(linear_program.num_variables());
    const RowIndex num_rows(linear_program.num_constraints());
    glop::SolveStatus solve_status = glop::OptimalSolveStatus();
    ProblemSolution solution(num_rows, num_cols);
    for (ColIndex col(0); col < num_cols; ++col) {
      solution.primal_values[col] = initial_solution_value;
    }
    preprocessor->RecoverSolution(solve_status, &solution);
    EXPECT_THAT(solution.primal_values,
                glop::FractionalVectorComparable(expected_solution));
  }
}

// Returns the model seen by `wrapper` as an MPModelProto. All its constraints
// must be unenforced.
MPModelProto ToMPModelProto(const sat::MipModelProtoWrapper& wrapper) {
  MPModelProto result;
  if (!wrapper.name().empty()) result.set_name(wrapper.name());
  if (wrapper.objective_offset() != 0.0) {
    result.set_objective_offset(wrapper.objective_offset());
  }
  for (int v = 0; v < wrapper.num_variables(); ++v) {
    const sat::MipVariableProto& var = wrapper.variables(v);
    MPVariableProto* mp_var = result.add_variable();
    mp_var->set_lower_bound(var.lower_bound());
    mp_var->set_upper_bound(var.upper_bound());
    mp_var->set_objective_coefficient(var.objective_coefficient());
    mp_var->set_is_integer(var.is_integer());
    if (!var.name().empty()) mp_var->set_name(var.name());
  }
  for (int c = 0; c < wrapper.num_constraints(); ++c) {
    const sat::EnforcedLinearConstraintProto& ct = wrapper.constraints(c);
    CHECK(ct.enforcement_vars().empty());
    MPConstraintProto* mp_ct = result.add_constraint();
    if (!ct.name().empty()) mp_ct->set_name(ct.name());
    mp_ct->set_lower_bound(ct.lower_bound());
    mp_ct->set_upper_bound(ct.upper_bound());
    mp_ct->mutable_var_index()->Add(ct.vars().begin(), ct.vars().end());
    mp_ct->mutable_coefficient()->Add(ct.coeffs().begin(), ct.coeffs().end());
  }
  return result;
}

void CheckMakeBoundsIntegerBehavior(
    absl::string_view input_problem,
    absl::string_view expected_preprocessed_problem,
    Fractional integer_solution_tolerance) {
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(input_problem, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  for (int c = 0; c < wrapper.num_constraints(); ++c) {
    wrapper.mutable_constraints(c)->set_tolerance(integer_solution_tolerance);
  }
  EXPECT_TRUE(MakeBoundsInteger(&wrapper));
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);

  ExpectLinearProgramMatches(linear_program, expected_preprocessed_problem);
}

// --------------------------------------------------------
// MakeBoundsInteger
// --------------------------------------------------------

TEST(IntegerBoundsPreprocessorTest, MakeColBoundsInteger1) {
  const Fractional integer_solution_tolerance = 1e-3;
  const std::string kLinearProgram =
      "0.5 <= x1 <= 1.5;"
      "0 <= x2 <= 1;"
      "1e-3 <= x3 <= 1;"
      "2e-3 <= x4 <= 1;"
      "-1 <= x5 <= -1e-3;"
      "-1 <= x6 <= -2e-3;"
      "0.5 <= x7 <= 1.5;"
      "int x1, x2, x3, x4, x5, x6";
  const std::string kOutputProgram =
      "x1 = 1;"
      "0 <= x2 <= 1;"
      "x3 = 1;"
      "x4 = 1;"
      "x5 = -1;"
      "x6 = -1;"
      "0.5 <= x7 <= 1.5;"  // Non-integer variable has the same bounds.
      "int x1, x2, x3, x4, x5, x6";
  CheckMakeBoundsIntegerBehavior(kLinearProgram, kOutputProgram,
                                 integer_solution_tolerance);
}

TEST(IntegerBoundsPreprocessorTest, MakeColBoundsInteger2) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0.5 <= x <= 0.8;"
              "int x",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_FALSE(MakeBoundsInteger(&wrapper));
}

TEST(IntegerBoundsPreprocessorTest, MakeRowBoundsInteger1) {
  const Fractional integer_solution_tolerance = 1e-3;
  const std::string kLinearProgram =
      "0.5 <= x1 + 2 x2 <= 1.5;"
      "1e-3 <= x1 + 2 x2 <= 1;"
      "2e-3 <= x1 + 2 x2 <= 1;"
      "-1 <= x1 + 2 x2 <= -1e-3;"
      "-1 <= x1 + 2 x2 <= -2e-3;"
      "0.5 <= x1 + 2.5 x2 <= 1.5;"
      "0.5 <= x1 + x3 <= 1.5;"
      "int x1, x2";
  const std::string kOutputProgram =
      "x1 + 2 x2 = 1;"
      "0 <= x1 + 2 x2 <= 1;"
      "x1 + 2 x2 = 1;"
      "-1 <= x1 + 2 x2 <= 0;"
      "x1 + 2 x2 = -1;"
      "0.5 <= x1 + 2.5 x2 <= 1.5;"  // Non-integer coefficient or non-integer
      "0.5 <= x1 + x3 <= 1.5;"      // variable -> bounds remain the same.
      "int x1, x2";
  CheckMakeBoundsIntegerBehavior(kLinearProgram, kOutputProgram,
                                 integer_solution_tolerance);
}

TEST(IntegerBoundsPreprocessorTest, MakeRowBoundsInteger2) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0.5 <= x1 + x2 <= 0.8;"
              "int x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-6);
  EXPECT_FALSE(MakeBoundsInteger(&wrapper));
}

TEST(IntegerBoundsPreprocessorTest,
     MakeRowBoundsIntegerSpendsExactOutwardRelaxation) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 + 2 x2 <= 1;"
              "0.5 <= x1 + 2 x2 <= 1.5;"
              "3e-4 <= x1 + 2 x2 <= 1.9994;"
              "1e-3 <= x1 + 2 x2 <= 1;"
              "1 <= x1 + 2 x2 <= 2;"
              "int x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-3);
  wrapper.mutable_constraints(1)->set_tolerance(1e-3);
  wrapper.mutable_constraints(2)->set_tolerance(1e-3);
  wrapper.mutable_constraints(3)->set_tolerance(0.0);
  // Half-ULP boundary above 1.0: `old_lb = 1 + 2^-52` and `tol = 2^-53`.
  // Naive IEEE-754 rounds `old_lb - tol` to even (`1.0`), whereas in exact
  // arithmetic `old_lb - tol = 1 + 2^-53 > 1.0`.
  const double half_ulp_lb = std::nextafter(1.0, 2.0);
  const double half_ulp_tol = std::ldexp(1.0, -53);
  ASSERT_EQ(half_ulp_lb - half_ulp_tol, 1.0);
  wrapper.mutable_constraints(4)->set_lower_bound(half_ulp_lb);
  wrapper.mutable_constraints(4)->set_tolerance(half_ulp_tol);

  ASSERT_TRUE(MakeBoundsInteger(&wrapper));

  // Row 0 relaxes 1e-3 down to 0, spending its entire 1e-3 budget.
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 0.0);

  // Row 1 tightens [0.5, 1.5] inward to [1, 1], spending zero budget.
  EXPECT_EQ(wrapper.constraints(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 1e-3);

  // Row 2 relaxes both sides outward to [0, 2], spending max(3e-4, 6e-4) so the
  // new outer region stays inside the original outer region.
  EXPECT_EQ(wrapper.constraints(2).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.constraints(2).upper_bound(), 2.0);
  const double tol2 = wrapper.constraints(2).tolerance();
  EXPECT_GT(tol2, 0.0);
  EXPECT_LT(tol2, 1e-3);
  EXPECT_TRUE(TightSum().Add(0.0).Add(-tol2).Add(-3e-4).Add(1e-3) >= 0.0);
  EXPECT_TRUE(TightSum().Add(2.0).Add(tol2).Add(-1.9994).Add(-1e-3) <= 0.0);

  // Row 3 has zero row budget even though `constraint_tolerance` is 1e-3, so
  // its lower bound tightens inward to 1 instead of relaxing to 0.
  EXPECT_EQ(wrapper.constraints(3).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(3).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(3).tolerance(), 0.0);

  // Row 4: relaxing `1 + 2^-52` to `1` would spend `2^-52 > 2^-53`; ExactSumUb
  // snaps inward to `2` instead and preserves `half_ulp_tol`.
  EXPECT_EQ(wrapper.constraints(4).lower_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(4).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(4).tolerance(), half_ulp_tol);
}

TEST(IntegerBoundsPreprocessorTest,
     MakeRowBoundsIntegerHandlesEnforcedAndInfeasibleRows) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0 <= b <= 1;"
              "0.5 <= x1 + x2 <= 0.8;"
              "int b, x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-6);

  // Unconditional crossing integer bounds prove infeasibility.
  sat::MipModelProtoWrapper unconditional = wrapper;
  EXPECT_FALSE(MakeBoundsInteger(&unconditional));

  // Enforced crossing integer bounds leave the row and its tolerance untouched.
  sat::AddEnforcement(0, 1, wrapper.mutable_constraints(0));
  EXPECT_TRUE(MakeBoundsInteger(&wrapper));
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 0.5);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 0.8);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-6);
}

TEST(IntegerBoundsPreprocessorTest,
     MakeBoundsIntegerZeroRowTolerancesNeverRelaxOrSpend) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 <= 1.999;"
              "1e-3 <= x2 <= 1.999;"
              "1e-3 <= x1 + x2 <= 3.999;"
              "int x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  ASSERT_TRUE(MakeBoundsInteger(&wrapper));
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 0.0);

  // With zero row tolerance, bounds tighten strictly inward and detect
  // infeasibility.
  LinearProgram infeasible_lp;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 + x2 <= 0.999;"
              "int x1, x2",
              &infeasible_lp));
  MPModelProto infeasible_proto;
  glop::LinearProgramToMPModelProto(infeasible_lp, &infeasible_proto);
  sat::MipModelProtoWrapper infeasible_wrapper(std::move(infeasible_proto),
                                               nullptr);
  EXPECT_FALSE(MakeBoundsInteger(&infeasible_wrapper));
}

TEST(IntegerBoundsPreprocessorTest,
     MakeBoundsIntegerUsesPerConstraintToleranceBudget) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 <= 2;"
              "0 <= x2 <= 2;"
              "1e-3 <= x1 + x2 <= 2;"
              "1e-6 <= x1 + x2 <= 2;"
              "1e-6 <= x1 + x2 <= 2;"
              "int x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-6);
  wrapper.mutable_constraints(1)->set_tolerance(1e-3);
  wrapper.mutable_constraints(2)->set_tolerance(1e-6);

  ASSERT_TRUE(MakeBoundsInteger(&wrapper));

  // Variable x1 always tightens strictly inward to [1, 2] with no outer
  // relaxation.
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 2.0);

  // Row 0's lower bound 1e-3 exceeds its `ct.tolerance()` (1e-6), so it
  // tightens inward to 1 without spending its budget.
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-6);

  // Row 1 relaxes outward by 1e-6 and deducts 1e-6 from its 1e-3 budget.
  EXPECT_EQ(wrapper.constraints(1).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 2.0);
  const double tol1 = wrapper.constraints(1).tolerance();
  EXPECT_GT(tol1, 0.0);
  EXPECT_LT(tol1, 1e-3);
  EXPECT_TRUE(TightSum().Add(tol1).Add(1e-6).Add(-1e-3) <= 0.0);

  // Row 2 relaxes outward by 1e-6, exhausting its 1e-6 budget.
  EXPECT_EQ(wrapper.constraints(2).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.constraints(2).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(2).tolerance(), 0.0);

  // A second call cannot relax row 2 again because its budget is exhausted.
  wrapper.mutable_constraints(2)->set_lower_bound(1e-6);
  ASSERT_TRUE(MakeBoundsInteger(&wrapper));
  EXPECT_EQ(wrapper.constraints(2).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(2).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(2).tolerance(), 0.0);
}

TEST(BoundPropagationPreprocessorTest, AlmostInfeasibleMerge) {
  const std::string kLinearProgram =
      "x1 <= 0;"
      "r1: x1 >= 1e-10;"
      "int x1;";
  const std::string kOutputProgram =
      "r1: x1 >= 1e-10;"
      "x1 = 0;"
      "int x1;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_EQ(ExactBoundPropagate(sat::SatParameters(), &wrapper),
            MipPresolveStatus::kReduced);
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);
  ExpectLinearProgramMatches(linear_program, kOutputProgram);
}

TEST(BoundPropagationPreprocessorTest, ExactPresolveDualRestrictionOnIntegers) {
  // With a non-zero objective (min x - 10 b), `b` cannot be fixed to 0 by dual
  // reasoning, so `b == 1 => 2*x >= 5` stays active and only the upper bound of
  // `x` tightens to `ceil(2.5) = 3` (not `floor(2.5) = 2`), leaving `[0, 3]`.
  {
    LinearProgram linear_program;
    ASSERT_TRUE(
        ParseLp("min: x - 10 b;"
                "0 <= b <= 1;"
                "0 <= x <= 10;"
                "int b, x;"
                "r1: 2 x >= 5;",
                &linear_program));
    MPModelProto model_proto;
    glop::LinearProgramToMPModelProto(linear_program, &model_proto);
    sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
    // Variables: x = 0, b = 1.
    sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));

    MipPostsolveChain postsolve;
    EXPECT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 3.0);
  }
  // When `b` has zero objective, dual reasoning fixes `b = 0` and clears `r1`;
  // `ExactBoundPropagate()` stops with `x in [0, 3]`, while `ExactPresolve()`
  // also runs `PresolveTrivialConstraints()`, fixing the now-empty `x` to `[0,
  // 0]`.
  {
    LinearProgram linear_program;
    ASSERT_TRUE(
        ParseLp("min: x;"
                "0 <= b <= 1;"
                "0 <= x <= 10;"
                "int b, x;"
                "r1: 2 x >= 5;",
                &linear_program));
    MPModelProto model_proto;
    glop::LinearProgramToMPModelProto(linear_program, &model_proto);
    sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
    // Variables: x = 0, b = 1.
    sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));

    sat::MipModelProtoWrapper prop_only = wrapper;
    EXPECT_EQ(ExactBoundPropagate(sat::SatParameters(), &prop_only),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(prop_only.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(prop_only.variables(0).upper_bound(), 3.0);

    MipPostsolveChain postsolve;
    EXPECT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
  }
  // With zero objective, dual reasoning restricts the upper bound of integer x
  // to ceil(2.5) = 3 and raises the lower bound up to 3 (no upper-bound
  // constraint blocks increasing x), fixing x to [3, 3].
  {
    LinearProgram linear_program;
    ASSERT_TRUE(
        ParseLp("0 <= b <= 1;"
                "0 <= x <= 10;"
                "int b, x;"
                "r1: 2 x >= 5;",
                &linear_program));
    MPModelProto model_proto;
    glop::LinearProgramToMPModelProto(linear_program, &model_proto);
    sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
    sat::AddEnforcement(0, 1, wrapper.mutable_constraints(0));

    MipPostsolveChain postsolve;
    EXPECT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.variables(1).lower_bound(), 3.0);
    EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  }
}

TEST(BoundPropagationPreprocessorTest, ExactPresolveDetectsUnblockedRays) {
  // Unblocked ray on a non-empty column (`x + y >= 1` with `y in [-inf, 1]` and
  // `x >= 0`, `min -x`) is detected directly by `ExactBoundPropagate()`.
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          variables { lower_bound: 0.0 objective_coefficient: -1.0 }
          variables { upper_bound: 1.0 }
          constraints {
            vars: [ 0, 1 ]
            coeffs: [ 1.0, 1.0 ]
            lower_bound: 1.0
          }
        )pb"));
    EXPECT_EQ(ExactBoundPropagate(sat::SatParameters(), &wrapper),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  // Unblocked ray with a large finite lower bound is still detected.
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          variables { lower_bound: 2e7 objective_coefficient: -1.0 }
          variables { upper_bound: 1.0 }
          constraints {
            vars: [ 0, 1 ]
            coeffs: [ 1.0, 1.0 ]
            lower_bound: 2e7
          }
        )pb"));
    MipPostsolveChain postsolve;
    EXPECT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  // Widening a finite `DBL_MAX` bound by `mip_tight_precision > 0` must not
  // overflow to `+inf` and falsely report an unblocked ray.
  {
    sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
      variables { lower_bound: 0.0 objective_coefficient: -1.0 }
    )pb");
    proto.mutable_variables(0)->set_upper_bound(
        std::numeric_limits<double>::max());
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(proto);
    sat::SatParameters params;
    params.set_mip_tight_precision(1e-6);
    EXPECT_EQ(ExactBoundPropagate(params, &wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.variables(0).lower_bound(),
              std::numeric_limits<double>::max());
    EXPECT_EQ(wrapper.variables(0).upper_bound(),
              std::numeric_limits<double>::max());
  }
  // ExactBoundPropagate() relaxes constraint bounds by `mip_tight_precision`
  // but does not relax variable bounds.
  {
    sat::SatParameters params;
    params.set_mip_tight_precision(1e-9);
    // Violation 1.5e-9 > constraint_tolerance (1e-9): proven infeasible.
    sat::MipModelProtoWrapper infeasible =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          variables { lower_bound: 0.5 upper_bound: 5.0 }
          constraints {
            vars: [ 0 ]
            coeffs: [ 1.0 ]
            upper_bound: 0.4999999985
          }
        )pb"));
    EXPECT_EQ(ExactBoundPropagate(params, &infeasible),
              MipPresolveStatus::kInfeasible);
    // Violation 0.5e-9 < constraint_tolerance (1e-9): survives propagation.
    sat::MipModelProtoWrapper feasible =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          variables { lower_bound: 0.5 upper_bound: 5.0 }
          constraints {
            vars: [ 0 ]
            coeffs: [ 1.0 ]
            upper_bound: 0.4999999995
          }
        )pb"));
    EXPECT_EQ(ExactBoundPropagate(params, &feasible),
              MipPresolveStatus::kReduced);
  }
  // When propagation proves infeasibility, `ExactBoundPropagate()` retries
  // with each constraint's `tolerance()` budget regardless of
  // `mip_tight_precision`.
  {
    const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
      variables { lower_bound: 0 upper_bound: 10 is_integer: true }
      variables { lower_bound: 0 upper_bound: 10 is_integer: true }
      constraints {
        vars: [ 0, 1 ]
        coeffs: [ 100000000.1, 1.0 ]
        lower_bound: 300000000.3
        upper_bound: 300000000.3
        tolerance: 1e-6
      }
      constraints {
        vars: [ 0, 1 ]
        coeffs: [ 1.0, 1.0 ]
        upper_bound: 5.0
        tolerance: 1e-6
      }
    )pb");
    // Both `mip_tight_precision = 1e-9` and `mip_tight_precision = 0.0` fail
    // the first pass on the 2.98e-8 residual, then recover `(x=3, y=0)` on the
    // per-constraint tolerance retry.
    for (const double tight_precision : {1e-9, 0.0}) {
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(proto);
      sat::SatParameters params;
      params.set_mip_tight_precision(tight_precision);
      EXPECT_EQ(ExactBoundPropagate(params, &wrapper, /*logger=*/nullptr),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(wrapper.variables(0).lower_bound(), 3.0);
      EXPECT_EQ(wrapper.variables(0).upper_bound(), 3.0);
      EXPECT_EQ(wrapper.variables(1).lower_bound(), 0.0);
      EXPECT_EQ(wrapper.variables(1).upper_bound(), 0.0);
    }
    // With zero per-constraint tolerance, no retry relaxes the constraint.
    {
      sat::MipModelProto zero_tol_proto = proto;
      zero_tol_proto.mutable_constraints(0)->set_tolerance(0.0);
      zero_tol_proto.mutable_constraints(1)->set_tolerance(0.0);
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(zero_tol_proto);
      sat::SatParameters params;
      params.set_mip_tight_precision(1e-9);
      EXPECT_EQ(ExactBoundPropagate(params, &wrapper),
                MipPresolveStatus::kInfeasible);
    }
    // A residual exceeding `ct.tolerance()` still proves infeasibility.
    {
      sat::MipModelProto tight_proto = proto;
      tight_proto.mutable_constraints(0)->set_tolerance(1e-8);
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(tight_proto);
      sat::SatParameters params;
      params.set_mip_tight_precision(1e-9);
      EXPECT_EQ(ExactBoundPropagate(params, &wrapper, /*logger=*/nullptr),
                MipPresolveStatus::kInfeasible);
    }
  }
}

TEST(BoundPropagationPreprocessorTest, ExactPresolveRemovesTrivialConstraints) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: -x - y - z;"
              "0 <= b <= 1;"
              "0 <= x <= 2;"
              "y >= 0;"
              "0 <= z <= 0.101;"
              "int b, x, y;"
              "r_tighten: x + y <= 3;"
              "r_trivial: y + z <= 3.5;"
              "r_enforced_trivial: y + z >= 0;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: x = 0, y = 1, z = 2, b = 3.
  sat::AddEnforcement(3, 1, wrapper.mutable_constraints(2));
  wrapper.mutable_constraints(1)->set_tolerance(1e-5);

  const sat::SatParameters params;
  ASSERT_EQ(ExactBoundPropagate(params, &wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  // Primal propagation tightens ub(y) to 3 and dual reasoning raises lb(y) to
  // 3 - ub(x) = 1, giving y in [1, 3]. r_tighten remains active (max activity
  // 2 + 3 = 5 > 3), whereas using the exact z upper bound 0.101 (rather than
  // ceil(0.101) = 1), y + z <= 3.5 has max activity 3.101 <= 3.5 and becomes
  // trivial, as does the enforced constraint y + z >= 0, so both are removed
  // by PresolveTrivialConstraints().
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  ASSERT_EQ(wrapper.num_constraints(), 1);
  EXPECT_EQ(wrapper.constraints(0).name(), "r_tighten");
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);
  // Both z and b became empty columns and were fixed by
  // PresolveTrivialConstraints().
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 0.101);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 0.101);
  EXPECT_EQ(wrapper.variables(3).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(3).upper_bound(), 0.0);

  // ShiftToZeroAndMarkAsIntegerUnusedVariables() still shifts fixed unused z
  // to zero and marks it integer.
  EXPECT_THAT(ShiftToZeroAndMarkAsIntegerUnusedVariables(
                  sat::SatParameters(), /*max_objective_error=*/1e-5, &wrapper)
                  .offsets(),
              ElementsAre(0.0, 0.0, 0.101, 0.0));
  EXPECT_TRUE(wrapper.variables(2).is_integer());
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 0.0);
}

TEST(BoundPropagationPreprocessorTest,
     ExactPresolveClearsInitiallyTrivialEnforcedConstraintBeforeDualPass) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: b - x;"
              "0 <= b <= 1;"
              "0 <= x <= 2;"
              "int b;"
              "r1: x <= 5;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: b = 0, x = 1. Enforcing b == 0 => x <= 5 would block dual
  // restriction from decreasing b to 0 unless cleared at the start of
  // ExactPresolve().
  sat::AddEnforcement(0, 0, wrapper.mutable_constraints(0));

  MipPostsolveChain postsolve;
  ASSERT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                          /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_constraints(), 0);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 2.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 2.0);
}

TEST(PresolveTrivialConstraintsTest,
     RelaxesSingleTrivialSideOfRangedConstraint) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0 <= x <= 3;"
              "0 <= y <= 3;"
              "r1: -1 <= x + y <= 5;"
              "r2: 1 <= x + y <= 10;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  ASSERT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 2);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);

  EXPECT_EQ(wrapper.constraints(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.constraints(1).vars().size(), 2);
}

TEST(PresolveTrivialConstraintsTest,
     KeepsConstraintSideWithUnboundedDirection) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0 <= x <= 5;"
              "w >= 0;"
              "r1: -1 <= x - w <= 10;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  ASSERT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 1);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);
}

TEST(PresolveTrivialConstraintsTest, HandlesEnforcementOnFixedVariables) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: x + b1 + b2 + b3;"
              "0 <= x <= 3;"
              "1 <= b1 <= 1;"
              "0 <= b2 <= 0;"
              "0 <= b3 <= 1;"
              "int b1, b2, b3;"
              "r1: x <= 2;"
              "r2: x <= 2;"
              "r3: x <= 2;"
              "r4: x <= 2;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: x = 0, b1 = 1, b2 = 2, b3 = 3.
  ASSERT_EQ(wrapper.variables(1).name(), "b1");
  ASSERT_EQ(wrapper.variables(3).name(), "b3");
  sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));
  sat::AddEnforcement(3, 1, wrapper.mutable_constraints(0));
  sat::AddEnforcement(2, 0, wrapper.mutable_constraints(0));
  sat::AddEnforcement(1, 1, wrapper.mutable_constraints(1));
  sat::AddEnforcement(3, 1, wrapper.mutable_constraints(2));
  sat::AddEnforcement(2, 1, wrapper.mutable_constraints(2));
  sat::AddEnforcement(3, 2, wrapper.mutable_constraints(3));

  ASSERT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  // Constraints 2 and 3 have enforcements (b2 == 1, b3 == 2) that can never
  // hold and are deleted.
  ASSERT_EQ(wrapper.num_constraints(), 2);
  // The literals b1 == 1 and b2 == 0 always hold and are removed.
  EXPECT_THAT(wrapper.constraints(0).enforcement_vars(), ElementsAre(3));
  EXPECT_THAT(wrapper.constraints(0).enforcement_values(), ElementsAre(1));
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 2.0);
  EXPECT_TRUE(wrapper.constraints(1).enforcement_vars().empty());
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(1).vars().size(), 1);
}

TEST(PresolveTrivialConstraintsTest,
     ComparesInt64EnforcementValuesExactlyNearTwoPow53) {
  constexpr int64_t kTwo53 = int64_t{1} << 53;
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  const double two_53 = std::ldexp(1.0, 53);
  const double two_63 = std::ldexp(1.0, 63);
  ASSERT_EQ(static_cast<double>(kTwo53 + 1), two_53);
  ASSERT_EQ(static_cast<double>(-(kTwo53 + 1)), -two_53);

  sat::MipModelProto proto;
  auto add_var = [&](double lb, double ub) {
    auto* v = proto.add_variables();
    v->set_lower_bound(lb);
    v->set_upper_bound(ub);
    v->set_is_integer(true);
  };
  add_var(0.0, 10.0);               // 0: x (body variable).
  add_var(two_53, two_53);          // 1: fixed at +2^53.
  add_var(-kInfinity, two_53);      // 2: (-inf, +2^53].
  add_var(two_53, two_53 + 2.0);    // 3: [+2^53, +2^53 + 2].
  add_var(-two_53, -two_53);        // 4: fixed at -2^53.
  add_var(-two_53 - 2.0, -two_53);  // 5: [-2^53 - 2, -2^53].
  add_var(two_63, two_63);          // 6: fixed at +2^63.
  add_var(-two_63, -two_63);        // 7: fixed at -2^63.

  auto add_enforced = [&](int var, int64_t value) {
    auto* ct = proto.add_constraints();
    ct->add_vars(0);
    ct->add_coeffs(1.0);
    ct->set_upper_bound(5.0);
    ct->add_enforcement_vars(var);
    ct->add_enforcement_values(value);
  };
  add_enforced(1, kTwo53 + 1);     // 0: never enforced (rounded to 2^53).
  add_enforced(2, kTwo53 + 1);     // 1: never enforced (ub == 2^53 < 2^53 + 1).
  add_enforced(3, kTwo53 + 1);     // 2: still active (strictly inside domain).
  add_enforced(4, -(kTwo53 + 1));  // 3: never enforced (rounded to -2^53).
  add_enforced(5, -(kTwo53 + 1));  // 4: still active (strictly inside domain).
  add_enforced(1, kTwo53);         // 5: always enforced (exact double match).
  add_enforced(6, kMax);           // 6: never enforced (rounded to +2^63).
  add_enforced(7, kMin);           // 7: always enforced (exact double -2^63).
  add_enforced(7, kMin + 1);       // 8: never enforced (rounded to -2^63).

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  ASSERT_EQ(PresolveTrivialConstraints(&wrapper, /*logger=*/nullptr,
                                       /*allow_dual_reductions=*/false),
            MipPresolveStatus::kReduced);

  // Never-enforced rows (0, 1, 3, 6, 8) are deleted; rows (2, 4, 5, 7) remain.
  ASSERT_EQ(wrapper.num_constraints(), 4);
  EXPECT_THAT(wrapper.constraints(0).enforcement_vars(), ElementsAre(3));
  EXPECT_THAT(wrapper.constraints(0).enforcement_values(),
              ElementsAre(kTwo53 + 1));
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 5.0);
  EXPECT_THAT(wrapper.constraints(1).enforcement_vars(), ElementsAre(5));
  EXPECT_THAT(wrapper.constraints(1).enforcement_values(),
              ElementsAre(-(kTwo53 + 1)));
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 5.0);
  for (const int c : {2, 3}) {
    SCOPED_TRACE(c);
    EXPECT_TRUE(wrapper.constraints(c).enforcement_vars().empty());
    EXPECT_EQ(wrapper.constraints(c).upper_bound(), 5.0);
    EXPECT_EQ(wrapper.constraints(c).vars().size(), 1);
  }
}

TEST(BoundPropagationPreprocessorTest,
     ExactPresolvePropagatesConstraintWithFixedEnforcement) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: -x;"
              "0 <= x <= 10;"
              "1 <= b <= 1;"
              "int b, x;"
              "r1: x <= 3;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: x = 0, b = 1.
  ASSERT_EQ(wrapper.variables(1).name(), "b");
  sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));

  MipPostsolveChain postsolve;
  ASSERT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                          /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  // The enforcement b == 1 always holds, so the constraint is propagated and
  // then removed as trivial once `x <= 3` is tightened.
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.num_constraints(), 0);
}

TEST(BoundPropagationPreprocessorTest,
     ExactPresolveDetectsUnboundedEmptyColumnAndRespectsDualGuards) {
  const sat::MipModelProto model = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 objective_coefficient: -1.0 }
  )pb");
  {
    MipPostsolveChain postsolve;
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(model);
    EXPECT_EQ(ExactPresolve(sat::SatParameters(), &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  {
    sat::SatParameters params;
    params.set_keep_all_feasible_solutions_in_presolve(true);
    MipPostsolveChain postsolve;
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(model);
    EXPECT_EQ(ExactPresolve(params, &wrapper, &postsolve,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kUnchanged);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), kInfinity);
  }
}

TEST(ImpliedIntegerPreprocessorTest, PrimalDetectionReturnsTrue) {
  const std::string kLinearProgram =
      "int x; int y;"
      "5 <= x + y + 2z <= 5;"
      "5 <= 3x + 2y + z <= 5;"
      "4 <= 3x + y + 2z <= 6;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2.5;";
  // z is implied integer variable because of the second constraint. Note that
  // the inequality constraint is not considered for detection.
  const std::string kOutputProgram =
      "int x; int y; int z;"
      "5 <= x + y + 2z <= 5;"
      "5 <= 3x + 2y + z <= 5;"
      "4 <= 3x + y + 2z <= 6;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, PrimalDetectionReturnsFalse) {
  const std::string kLinearProgram =
      "int x; int y;"
      "5 <= 4x + 2y + 2z <= 5;"
      "4 <= 3x + y + z <= 6;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  // Constraint bound ratio is not integer. Note that the inequality constraint
  // is not considered for detection.
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, PrimalDetectionReturnsFalse2) {
  const std::string kLinearProgram =
      "int x; int y;"
      "6 <= 3x + 2y + 2z <= 6;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  // Coefficient ratio for x is not integer.
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, PrimalDetectionReturnsFalse3) {
  const std::string kLinearProgram =
      "int x;"
      "6 <= 3x + 2y + 2z <= 6;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  // More than one non integer variables in the constraint.
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, DualDetectionReturnsTrue) {
  const std::string kLinearProgram =
      "int x; int y;"
      "4 <= 3x + 2y + z <= 6;"
      "3 <= x + 4y + z <= 7;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  // No equality row present but all rows satisfies primal detection criteria.
  const std::string kOutputProgram =
      "int x; int y; int z;"
      "4 <= 3x + 2y + z <= 6;"
      "3 <= x + 4y + z <= 7;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, DualDetectionReturnsFalse) {
  const std::string kLinearProgram =
      "int x; int y;"
      "4 <= 3x + 2y + z <= 6;"
      "3 <= x + 4y + z <= 7.2;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2;";
  // One rows fails to satisfy primal detection criteria.
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, DualDetectionReturnsFalse2) {
  const std::string kLinearProgram =
      "min:z;"
      "int x; int y;"
      "4 <= 3x + 2y + z <= 6;"
      "3 <= x + 4y + z <= 7;"
      "0 <= x <= 2;"
      "0 <= y <= 2;"
      "0 <= z <= 2.1;";
  // Upper bound of z is not integer and z has a cost.
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest, DualDetectionWithOneSidedConstraints) {
  const std::string kLinearProgram =
      "int x; int y;"
      "2 <= x + y + z;"
      "3 <= 3x + 2y + z;"
      "6x + 2y + 2z <= 4;"
      "0 <= z <= 2;";
  const std::string kOutputProgram =
      "int x; int y; int z;"
      "2 <= x + y + z;"
      "3 <= 3x + 2y + z;"
      "6x + 2y + 2z <= 4;"
      "0 <= z <= 2;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ImpliedIntegerPreprocessorTest,
     DualDetectionWithNonIntegerVariableBounds) {
  const std::string kLinearProgram =
      "int x; int y;"
      "2 <= x + y + z;"
      "3 <= 3x + 2y + z;"
      "4 <= 6x + 2y + 2z;"
      "0 <= z <= 2.7;";
  // Because the constraints only impose integer bounds on z, and z has no
  // cost, we know that it can be set to an integer value even though there are
  // solution with z non-integer.
  const std::string kOutputProgram =
      "int x; int y; int z;"
      "2 <= x + y + z;"
      "3 <= 3x + 2y + z;"
      "4 <= 6x + 2y + 2z;"
      "0 <= z <= 2;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ImpliedIntegerPreprocessor preprocessor(&mip_parameters, 1e-6);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest, BasicBehavior) {
  const std::string kLinearProgram =
      "bin: x, y, z;"
      "max: x + 2y + z;"
      "x + y + z = 1;";
  const std::string kOutputProgram =
      "bin: x, y, z;"
      "max: 1 + y;"
      "x + y + z = 1;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest, MultipleConstraint) {
  const std::string kLinearProgram =
      "bin: x, y, z;"
      "max: x + 2y + z;"
      "x + y = 1;"
      "x + z >= 1;"
      "y + z = 1;";
  // The constraints will be processed in order, so the objective will become
  // first 1 + y + z and then 2!
  const std::string kOutputProgram =
      "bin: x, y, z;"
      "max: 2;"
      "x + y = 1;"
      "x + z >= 1;"
      "y + z = 1;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest, TheOrderMatterPart1) {
  const std::string kLinearProgram =
      "bin: x, y, z;"
      "max: x + 2y + 3z;"
      "x + y = 1;"
      "y + z = 1;";
  // After the first constraint, the objective is 1 + y + 3z, and then 2 + 2z.
  const std::string kOutputProgram =
      "bin: x, y, z;"
      "max: 2 + 2z;"
      "x + y = 1;"
      "y + z = 1;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest, TheOrderMatterPart2) {
  const std::string kLinearProgram =
      "bin: x, y, z;"
      "max: x + 2y + 3z;"
      "y + z = 1;"
      "x + y = 1;";
  // After the first constraint, the objective is 2 + x + z, and the second
  // constraint don't do anything because the cost of y is already zero.
  const std::string kOutputProgram =
      "bin: x, y, z;"
      "max: 2 + x + z;"
      "y + z = 1;"
      "x + y = 1;";
  const DenseRow kExpectedResult = {0, 0, 0};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kOutputProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest,
     OnlyWorkForExclusiveOr) {
  const std::string kLinearProgram =
      "bin: x, y, z;"
      "int: w;"
      "max: x + 2y + z;"
      "x + y + z <= 1;"  // Not =1
      "x + 2y + z = 1;"  // Coefficients are not all 1
      "z + y + w = 1;";  // w is not Binary.
  const DenseRow kExpectedResult = {0, 0, 0, 0};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ReduceCostOverExclusiveOrConstraintPreprocessorTest, NoVars) {
  const std::string kLinearProgram = "1 <=  <= 1;";
  const DenseRow kExpectedResult = {};
  GlopParameters mip_parameters;
  ReduceCostOverExclusiveOrConstraintPreprocessor preprocessor(&mip_parameters);
  CheckMipPreprocessorBehavior(kLinearProgram, kLinearProgram, kExpectedResult,
                               &preprocessor);
}

TEST(ShiftVariableBoundsTest, BoundShift) {
  const std::string kLinearProgram =
      "min: x1 + 2 x2 + 3 x3;"
      "0 <= x1 + x2 + x3 + x4 <= 10;"
      "2 <= x1 <= 3;"
      "-4.5 <= x2 <= -3.5;"
      "3 <= x3 <= 7;"
      "int x1, x3;";
  const std::string kOutputProgram =
      "min: 5 + x1 + 2 x2 + 3 x3;"
      "-2 <= x1 + x2 + x3 + x4 <= 8;"
      "0 <= x1 <= 1;"
      "-1.5 <= x2 <= -0.5;"
      "0 <= x3 <= 4;"
      "int x1, x3;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-9);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/1e-9)
                  .offsets(),
              ElementsAre(2.0, -3.0, 3.0, 0.0));
  EXPECT_LT(wrapper.constraints(0).tolerance(), 1e-9);
  EXPECT_GT(wrapper.objective_max_rounding_error(), 0.0);
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);
  ExpectLinearProgramMatches(linear_program, kOutputProgram);
}

TEST(ShiftVariableBoundsTest, UpdatesSolutionHint) {
  const std::string kLinearProgram =
      "0 <= x1 + x2 <= 10;"
      "2 <= x1 <= 5;"
      "-6 <= x2 <= -2;"
      "int x1, x2;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  PartialVariableAssignment* hint = model_proto.mutable_solution_hint();
  hint->add_var_index(0);
  hint->add_var_value(4.0);
  hint->add_var_index(1);
  hint->add_var_value(-3.0);

  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(2.0, -2.0));
  EXPECT_THAT(wrapper.solution_hint().vars(), ElementsAre(0, 1));
  EXPECT_THAT(wrapper.solution_hint().values(), ElementsAre(2.0, -1.0));
}

TEST(ShiftVariableBoundsTest, ShiftsEnforcementValues) {
  const std::string kLinearProgram =
      "0 <= x1 + x2 <= 10;"
      "2 <= x1 <= 5;"
      "-6 <= x2 <= -2;"
      "int x1, x2;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  sat::AddEnforcement(0, 2, wrapper.mutable_constraints(0));
  sat::AddEnforcement(1, -2, wrapper.mutable_constraints(0));

  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(2.0, -2.0));
  // x1 shifted by +2 (to [0, 3]), so enforcement value 2 becomes 0.
  // x2 shifted by -2 (to [-4, 0]), so enforcement value -2 becomes 0.
  EXPECT_THAT(wrapper.constraints(0).enforcement_vars(), ElementsAre(0, 1));
  EXPECT_THAT(wrapper.constraints(0).enforcement_values(), ElementsAre(0, 0));
}

TEST(ShiftVariableBoundsTest, ShiftsFixedVariablesToZero) {
  const std::string kLinearProgram =
      "min: x1 + x2 + x3;"
      "0 <= x1 + x2 + x3 <= 10;"
      "0.5 <= x1 <= 0.5;"
      "-2.25 <= x2 <= -2.25;"
      "3 <= x3 <= 3;"
      "int x3;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(0.5, -2.25, 3.0));
  for (int v = 0; v < 3; ++v) {
    SCOPED_TRACE(v);
    EXPECT_EQ(wrapper.variables(v).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(v).upper_bound(), 0.0);
  }
  EXPECT_EQ(wrapper.objective_offset(), 1.25);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -1.25);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 8.75);
}

TEST(ShiftVariableBoundsTest, NoShiftWhenAllDomainsContainZero) {
  const std::string kLinearProgram =
      "0 <= x1 + x2 <= 10;"
      "-2 <= x1 <= 3;"
      "0 <= x2 <= 5;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              IsEmpty());
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);
  ExpectLinearProgramMatches(linear_program, kLinearProgram);
}

sat::MipModelProtoWrapper WrapLinearProgram(absl::string_view lp_string) {
  LinearProgram linear_program;
  CHECK(ParseLp(lp_string, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  return sat::MipModelProtoWrapper(std::move(model_proto), nullptr);
}

// Shifting y by 1 requires the constraint bound 1 - 0.1, which is not
// representable as a double.
constexpr absl::string_view kInexactShiftProgram =
    "min: x;"
    "1 <= x + 0.1 y;"
    "0 <= x <= 10;"
    "1 <= y <= 2;"
    "int y;";

TEST(ShiftVariableBoundsTest, NoShiftWhenConstraintToleranceIsTooSmall) {
  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(kInexactShiftProgram);
  const MPModelProto original = ToMPModelProto(wrapper);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              IsEmpty());
  EXPECT_THAT(ToMPModelProto(wrapper), EqualsProto(original));
}

TEST(ShiftVariableBoundsTest, RoundsConstraintBoundOutwardWithinTolerance) {
  const auto [lb, ub] = SumBounds(1.0, -0.1);
  ASSERT_LT(lb, ub);
  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(kInexactShiftProgram);
  wrapper.mutable_constraints(0)->set_tolerance(1e-9);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(0.0, 1.0));
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), lb);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), ExactSumLb(1e-9, lb - ub));
}

TEST(ShiftVariableBoundsTest, ExactObjectiveOffsetRequiresNoErrorBudget) {
  constexpr absl::string_view kProgram =
      "min: 1 + 0.1 y + x;"
      "x + y <= 10;"
      "0 <= x <= 10;"
      "1 <= y <= 2;"
      "int y;";
  const auto [lb, ub] = SumBounds(1.0, 0.1);
  ASSERT_LT(lb, ub);

  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(kProgram);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(1.0, 0.0));
  EXPECT_EQ(wrapper.objective_offset(), lb);
  EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);
  TightSum expected_diff = wrapper.exact_objective_offset();
  expected_diff.Add(-1.0);
  EXPECT_EQ(expected_diff, 0.1);
}

TEST(ShiftVariableBoundsTest,
     ContinuousShiftChargesPostsolveGapAndStaysInFOut) {
  constexpr absl::string_view kProgram =
      "x - z = 1;"
      "1 <= x <= 2;"
      "0 <= z <= 1;";
  sat::MipModelProtoWrapper zero_tol = WrapLinearProgram(kProgram);
  const MPModelProto original = ToMPModelProto(zero_tol);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &zero_tol,
                                  /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              IsEmpty());
  EXPECT_THAT(ToMPModelProto(zero_tol), EqualsProto(original));

  const double gap =
      TightSum().AddProd(2.0, 0x1p-52).Add(0x1p-1022).TightUpperBound();
  sat::MipModelProtoWrapper with_tol = WrapLinearProgram(kProgram);
  with_tol.mutable_constraints(0)->set_tolerance(1e-9);
  const VariableShiftPostsolve postsolve =
      ShiftVariableBounds(IntegerShifts(), &with_tol, /*logger=*/nullptr,
                          /*max_objective_error=*/0.0);
  EXPECT_THAT(postsolve.offsets(), ElementsAre(1.0, 0.0));
  EXPECT_EQ(with_tol.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(with_tol.variables(0).upper_bound(), 1.0);
  EXPECT_EQ(with_tol.constraints(0).lower_bound(), 0.0);
  EXPECT_EQ(with_tol.constraints(0).upper_bound(), 0.0);
  EXPECT_EQ(with_tol.constraints(0).tolerance(), ExactSumLb(1e-9, -gap));

  // `y = z = 2^-53` satisfies the shifted equality exactly, yet `y + 1.0`
  // rounds down to `1.0`. The rounded point still fits inside `1e-9`.
  const double y = std::ldexp(1.0, -53);
  std::vector<double> values = {y, y};
  postsolve.Postsolve(absl::MakeSpan(values));
  const double x = values[0];
  EXPECT_EQ(x, 1.0);
  EXPECT_EQ(values[1], y);
  TightSum activity;
  activity.Add(x).Add(-y);
  EXPECT_NE(activity, 1.0);
  EXPECT_GE(activity, ExactSumLb(1.0, -1e-9));
  EXPECT_LE(activity, ExactSumUb(1.0, 1e-9));
}

TEST(ShiftVariableBoundsTest,
     LargeIntegerShiftBeyondTwoTo53ChargesPostsolveGap) {
  constexpr double kBase = 0x1p53;
  MPModelProto proto;
  MPVariableProto* x_var = proto.add_variable();
  x_var->set_lower_bound(kBase);
  x_var->set_upper_bound(kBase + 4.0);
  x_var->set_is_integer(true);
  MPVariableProto* z_var = proto.add_variable();
  z_var->set_lower_bound(0.0);
  z_var->set_upper_bound(4.0);
  z_var->set_is_integer(true);
  MPConstraintProto* ct = proto.add_constraint();
  ct->set_lower_bound(kBase);
  ct->set_upper_bound(kBase);
  ct->add_var_index(0);
  ct->add_coefficient(1.0);
  ct->add_var_index(1);
  ct->add_coefficient(-1.0);

  const double gap =
      TightSum().AddProd(kBase + 4.0, 0x1p-52).Add(0x1p-1022).TightUpperBound();
  ASSERT_GT(gap, 2.0);

  sat::MipModelProtoWrapper too_small(proto, nullptr);
  too_small.mutable_constraints(0)->set_tolerance(1.0);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &too_small,
                                  /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              IsEmpty());
  EXPECT_EQ(too_small.variables(0).lower_bound(), kBase);

  sat::MipModelProtoWrapper enough(proto, nullptr);
  enough.mutable_constraints(0)->set_tolerance(4.0);
  const VariableShiftPostsolve postsolve =
      ShiftVariableBounds(IntegerShifts(), &enough, /*logger=*/nullptr,
                          /*max_objective_error=*/0.0);
  EXPECT_THAT(postsolve.offsets(), ElementsAre(kBase, 0.0));
  EXPECT_EQ(enough.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(enough.variables(0).upper_bound(), 4.0);
  EXPECT_EQ(enough.constraints(0).tolerance(), ExactSumLb(4.0, -gap));

  // `y = z = 1` shifts to `2^53 + 1`, which rounds down to the integer `2^53`.
  std::vector<double> values = {1.0, 1.0};
  postsolve.Postsolve(absl::MakeSpan(values));
  const double x = values[0];
  EXPECT_EQ(x, kBase);
  EXPECT_EQ(values[1], 1.0);
  EXPECT_EQ(x, std::round(x));
  EXPECT_GE(x - 1.0, kBase - 4.0);
  EXPECT_LE(x - 1.0, kBase + 4.0);
}

TEST(ShiftVariableBoundsTest, UnboundedVariableIsFilteredOutBeforeShifting) {
  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(
      "x + y >= 3;"
      "1 <= x;"
      "2 <= y <= 5;"
      "int y;");
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              ElementsAre(0.0, 2.0));
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
}

TEST(ShiftVariableBoundsTest,
     RejectsShiftedEnforcementVariableWithNonZeroPostsolveError) {
  constexpr int64_t kBaseInt = int64_t{1} << 53;
  constexpr double kBase = static_cast<double>(kBaseInt);
  MPModelProto proto;
  MPVariableProto* x = proto.add_variable();
  x->set_lower_bound(kBase);
  x->set_upper_bound(kBase + 4.0);
  x->set_is_integer(true);
  MPVariableProto* z = proto.add_variable();
  z->set_lower_bound(0.0);
  z->set_upper_bound(100.0);
  MPConstraintProto* ct = proto.add_constraint();
  ct->add_var_index(1);
  ct->add_coefficient(1.0);
  ct->set_upper_bound(0.0);
  sat::MipModelProtoWrapper wrapper(proto, nullptr);
  sat::EnforcedLinearConstraintProto* wrapped_ct =
      wrapper.mutable_constraints(0);
  wrapped_ct->add_enforcement_vars(0);
  wrapped_ct->add_enforcement_values(kBaseInt);
  wrapped_ct->set_tolerance(4.0);

  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                  /*max_objective_error=*/0.0)
                  .offsets(),
              IsEmpty());
  EXPECT_EQ(wrapper.variables(0).lower_bound(), kBase);
  EXPECT_EQ(wrapper.constraints(0).enforcement_values(0), kBaseInt);
}

TEST(ShiftVariableBoundsTest,
     RejectsFractionalShiftOfFixedVariableAwayFromZeroWithTightMaxDist) {
  MPModelProto proto;
  MPVariableProto* x = proto.add_variable();
  x->set_lower_bound(2.0);
  x->set_upper_bound(2.0);
  sat::MipModelProtoWrapper wrapper(proto, nullptr);
  wrapper.mutable_variables(0)->set_maximum_distance_to_integer(0.1);

  EXPECT_THAT(
      ShiftVariableBounds([](const sat::MipVariableProto&) { return 0.5; },
                          &wrapper, /*logger=*/nullptr,
                          /*max_objective_error=*/0.0)
          .offsets(),
      IsEmpty());
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 2.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 2.0);
}

TEST(ShiftVariableBoundsTest,
     IntegerShiftsZeroesLowMantissaBitsForLargeUpperBound) {
  // For x in [1.5, 1e20], ulp(1e20) = 2^14 = 16384 > 1.5, so IntegerShifts()
  // leaves x unshifted instead of proposing 1.0 (which would make 1e20 - 1.0
  // inexact and abort shifting y as well).
  {
    sat::MipModelProtoWrapper wrapper = WrapLinearProgram(
        "x + y >= 4;"
        "1.5 <= x <= 1e20;"
        "2 <= y <= 5;"
        "int y;");
    const VariableShiftPostsolve postsolve =
        ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                            /*max_objective_error=*/0.0);
    EXPECT_THAT(postsolve.offsets(), ElementsAre(0.0, 2.0));
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.5);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 1e20);
    EXPECT_EQ(wrapper.variables(1).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
    EXPECT_EQ(wrapper.constraints(0).lower_bound(), 2.0);
  }

  // When lb >= ulp(1e20) = 16384, IntegerShifts() rounds down to a multiple of
  // 16384 so both bounds shift exactly.
  {
    sat::MipModelProtoWrapper wrapper = WrapLinearProgram(
        "20000.5 <= x <= 1e20;"
        "-1e20 <= y <= -20000.5;"
        "-1e20 <= z <= -1.5;");
    const VariableShiftPostsolve postsolve =
        ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                            /*max_objective_error=*/0.0);
    EXPECT_THAT(postsolve.offsets(), ElementsAre(16384.0, -16384.0, 0.0));
    EXPECT_FALSE(std::signbit(postsolve.offsets()[2]));
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 3616.5);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), ExactSumLb(1e20, -16384.0));
    EXPECT_EQ(wrapper.variables(1).lower_bound(), ExactSumLb(-1e20, 16384.0));
    EXPECT_EQ(wrapper.variables(1).upper_bound(), -3616.5);
    EXPECT_EQ(wrapper.variables(2).lower_bound(), -1e20);
    EXPECT_EQ(wrapper.variables(2).upper_bound(), -1.5);

    std::vector<double> values = {3616.5, -3616.5, -1.5};
    postsolve.Postsolve(absl::MakeSpan(values));
    EXPECT_THAT(values, ElementsAre(20000.5, -20000.5, -1.5));
  }
}

TEST(ShiftToZeroAndMarkAsIntegerUnusedVariablesTest,
     FixesContinuousVariableWithInexactlyShiftedUpperBound) {
  // 1 - 0.1 is not representable as a double, but x is fixed at 0.1 anyway.
  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(
      "min: x;"
      "0.1 <= x <= 1;");
  EXPECT_THAT(ShiftToZeroAndMarkAsIntegerUnusedVariables(
                  sat::SatParameters(), /*max_objective_error=*/1e-5, &wrapper)
                  .offsets(),
              ElementsAre(0.1));
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
  EXPECT_EQ(wrapper.objective_offset(), 0.1);
}

TEST(ShiftToZeroAndMarkAsIntegerUnusedVariablesTest,
     LeavesModelUnchangedWhenShiftFails) {
  // With initial objective offset DBL_MAX, shifting x1 by 1.0 adds DBL_MAX and
  // overflows finite objective offset bounds, so shifting fails. Both x1
  // (non-zero target) and x2 (zero target) must keep their bounds.
  const double huge = std::numeric_limits<double>::max();
  sat::MipModelProtoWrapper wrapper = WrapLinearProgram(
      "min: x1 + 0 x2;"
      "1 <= x1 <= 10;"
      "-2 <= x2 <= 5;");
  wrapper.mutable_variables(0)->set_objective_coefficient(huge);
  wrapper.set_objective_offset(huge);
  const sat::MipModelProto original_proto = wrapper.proto();

  EXPECT_THAT(ShiftToZeroAndMarkAsIntegerUnusedVariables(
                  sat::SatParameters(), /*max_objective_error=*/0.0, &wrapper)
                  .offsets(),
              IsEmpty());
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 10.0);
  EXPECT_FALSE(wrapper.variables(0).is_integer());
  EXPECT_EQ(wrapper.variables(0).objective_coefficient(), huge);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), -2.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 5.0);
  EXPECT_FALSE(wrapper.variables(1).is_integer());
  EXPECT_EQ(wrapper.objective_offset(), huge);
  EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);
  EXPECT_EQ(wrapper.proto().DebugString(), original_proto.DebugString());
}

TEST(ShiftToZeroAndMarkAsIntegerUnusedVariablesTest,
     FixesShiftsAndMarksUnusedVariables) {
  const std::string kLinearProgram =
      "min: 2 x1 - 3 x2 + 0 x3 + x4 + x5;"
      "1.5 <= x1 <= 10;"
      "0 <= x2 <= 4.25;"
      "2.5 <= x3 <= 5;"
      "0 <= x4 <= 10;"
      "0 <= x5 <= 10;"
      "x4 + x5 >= 1;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(kLinearProgram, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  const VariableShiftPostsolve postsolve =
      ShiftToZeroAndMarkAsIntegerUnusedVariables(
          sat::SatParameters(), /*max_objective_error=*/1e-5, &wrapper);
  EXPECT_THAT(postsolve.offsets(), ElementsAre(1.5, 4.25, 2.5, 0.0, 0.0));
  std::vector<double> values = {0.0, 0.0, 0.0, 0.5, 0.5};
  postsolve.Postsolve(absl::MakeSpan(values));
  EXPECT_THAT(values, ElementsAre(1.5, 4.25, 2.5, 0.5, 0.5));
  for (int v : {0, 1, 2}) {
    EXPECT_DOUBLE_EQ(wrapper.variables(v).lower_bound(), 0.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(v).upper_bound(), 0.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(v).objective_coefficient(), 0.0);
    EXPECT_TRUE(wrapper.variables(v).is_integer());
  }
  EXPECT_FALSE(wrapper.variables(3).is_integer());
  EXPECT_FALSE(wrapper.variables(4).is_integer());
  EXPECT_DOUBLE_EQ(wrapper.objective_offset(), 2.0 * 1.5 - 3.0 * 4.25);
}

TEST(MergeExactDuplicateColumnsTest,
     MergesContinuousDuplicatesAndRecoversSolution) {
  const std::string linear_program_str =
      "min: 1.5 u1 + 1.5 u2 + 1.5 u3 + 2 y;"
      "u1 + u2 + u3 + y <= 15;"
      "2 u1 + 2 u2 + 2 u3 - y >= 0;"
      "-1 <= u1 <= 3;"
      "0 <= u2 <= 4;"
      "-2 <= u3 <= 5;"
      "0 <= y <= 10;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_EQ(postsolve.num_classes(), 1);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), -3.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 12.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).objective_coefficient(), 1.5);
  EXPECT_FALSE(wrapper.variables(0).is_integer());
  for (int v : {1, 2}) {
    EXPECT_DOUBLE_EQ(wrapper.variables(v).lower_bound(), 0.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(v).upper_bound(), 0.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(v).objective_coefficient(), 0.0);
    EXPECT_TRUE(wrapper.variables(v).is_integer());
  }
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(0, 3));
  EXPECT_THAT(wrapper.constraints(0).coeffs(), ElementsAre(1.0, 1.0));
  EXPECT_THAT(wrapper.constraints(1).vars(), ElementsAre(0, 3));
  EXPECT_THAT(wrapper.constraints(1).coeffs(), ElementsAre(2.0, -1.0));

  std::vector<double> pos_solution = {8.0, 0.0, 0.0, 2.0};
  postsolve.Postsolve(absl::MakeSpan(pos_solution));
  // Upper capacities from 0.0 are u3: 5.0, u2: 4.0, u1: 3.0.
  EXPECT_THAT(pos_solution, ElementsAre(0.0, 3.0, 5.0, 2.0));

  std::vector<double> neg_solution = {-2.5, 0.0, 0.0, 2.0};
  postsolve.Postsolve(absl::MakeSpan(neg_solution));
  // Lower capacities from 0.0 are u3: 2.0, u1: 1.0, u2: 0.0.
  EXPECT_THAT(neg_solution, ElementsAre(-0.5, 0.0, -2.0, 2.0));
}

TEST(MergeExactDuplicateColumnsTest,
     MergesShiftedAndOppositeSignContinuousDuplicates) {
  const std::string linear_program_str =
      "min: 3 u1 + 3 u2 + v1 + v2 + w1 + w2 + w3;"
      "u1 + u2 + 2 v1 + 2 v2 + 4 w1 + 4 w2 + 4 w3 >= 9;"
      "2 <= u1 <= 5;"
      "3 <= u2 <= 8;"
      "-10 <= v1 <= -1;"
      "1 <= v2 <= 10;"
      "0 <= w1 <= 1;"
      "0 <= w2 <= 1;"
      "0 <= w3 <= 1;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  // Set w1, w2 upper bounds to 1 + 2^-52 so greedy TightSum subtraction across
  // 3 members is exercised at the boundary 3 + 2^-51 without rounding loss.
  const double one_plus_ulp = std::nextafter(1.0, kInfinity);
  model_proto.mutable_variable(4)->set_upper_bound(one_plus_ulp);
  model_proto.mutable_variable(5)->set_upper_bound(one_plus_ulp);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_EQ(postsolve.num_classes(), 3);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 5.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 13.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(2).lower_bound(), -9.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(2).upper_bound(), 9.0);
  const double expected_w_ub = 2.0 * one_plus_ulp + 1.0;
  EXPECT_DOUBLE_EQ(wrapper.variables(4).upper_bound(), expected_w_ub);
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(0, 2, 4));

  // Base values for {u1, u2} are {2, 3} with capacities {3, 5}, so 12.0 splits
  // into {4.0, 8.0}; opposite-sign {v1, v2} with base values {-1, 1} splits 0.5
  // into {-1.0, 1.5}; {w1, w2, w3} at 3 + 2^-51 splits into
  // {1 + 2^-52, 1 + 2^-52, 1.0} without multi-step subtraction rounding.
  std::vector<double> solution = {12.0, 0.0, 0.5, 0.0, expected_w_ub, 0.0, 0.0};
  postsolve.Postsolve(absl::MakeSpan(solution));
  EXPECT_THAT(solution, ElementsAre(4.0, 8.0, -1.0, 1.5, one_plus_ulp,
                                    one_plus_ulp, 1.0));
}

TEST(MergeExactDuplicateColumnsTest,
     SkipsIneligibleMismatchedAndEnforcedColumns) {
  // Variables appear in order: p1, p2 (proportional, not equal),
  // c1, c2 (different costs), m1, m2 (int vs continuous),
  // f1, f2 (fixed continuous bounds), e1, e2 (e1 is an enforcement variable),
  // i1, i2 (integer duplicate columns, left to CP-SAT presolve).
  // Give each pair a distinct constraint coefficient so pairs do not
  // cross-match each other.
  const std::string linear_program_str =
      "min: p1 + p2 + c1 + 2 c2 + m1 + m2 + f1 + f2 + e1 + e2 + i1 + i2;"
      "p1 + 2 p2 + 3 c1 + 3 c2 + 4 m1 + 4 m2 + 5 f1 + 5 f2 + 6 e1 + 6 e2 + "
      "7 i1 + 7 i2 <= 100;"
      "0 <= p1 <= 5;"
      "0 <= p2 <= 5;"
      "0 <= c1 <= 5;"
      "0 <= c2 <= 5;"
      "0 <= m1 <= 5;"
      "0 <= m2 <= 5;"
      "2 <= f1 <= 2;"
      "2 <= f2 <= 2;"
      "0 <= e1 <= 1;"
      "0 <= e2 <= 1;"
      "0 <= i1 <= 5;"
      "0 <= i2 <= 5;"
      "int m1, e1, i1, i2;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  sat::AddEnforcement(8, 1, wrapper.mutable_constraints(0));

  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_TRUE(postsolve.empty());
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 12);
}

TEST(MergeExactDuplicateColumnsTest, RespectsKeepAllFeasibleSolutionsParams) {
  const std::string linear_program_str =
      "min: u1 + u2;"
      "u1 + u2 <= 5;"
      "0 <= u1 <= 3;"
      "0 <= u2 <= 4;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);

  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  sat::SatParameters keep_all_params;
  keep_all_params.set_keep_all_feasible_solutions_in_presolve(true);
  EXPECT_TRUE(MergeExactDuplicateColumns(keep_all_params, &wrapper).empty());
}

TEST(MergeExactDuplicateColumnsTest, UpdatesSolutionHint) {
  const std::string linear_program_str =
      "min: u1 + u2;"
      "u1 + u2 <= 10;"
      "0 <= u1 <= 4;"
      "0 <= u2 <= 5;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  // Only hint u2 = 3.5; u1 should receive the merged hint 3.5 and u2 -> 0.0.
  PartialVariableAssignment* hint = model_proto.mutable_solution_hint();
  hint->add_var_index(1);
  hint->add_var_value(3.5);

  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_EQ(postsolve.num_classes(), 1);
  EXPECT_THAT(wrapper.solution_hint().vars(), ElementsAre(1, 0));
  EXPECT_THAT(wrapper.solution_hint().values(), ElementsAre(0.0, 3.5));
}

TEST(MergeExactDuplicateColumnsTest,
     MergesFractionalBoundsWithOutwardTightSumRelaxation) {
  // 5 * double(0.1) is slightly larger than 0.5 in R, so TightSum relaxes the
  // merged upper bound outward by 1 ULP to nextafter(0.5, +inf) instead of
  // refusing to merge or cutting feasible solutions.
  const std::string linear_program_str =
      "min: u1 + u2 + u3 + u4 + u5;"
      "u1 + u2 + u3 + u4 + u5 <= 0.4;"
      "0 <= u1 <= 0.1;"
      "0 <= u2 <= 0.1;"
      "0 <= u3 <= 0.1;"
      "0 <= u4 <= 0.1;"
      "0 <= u5 <= 0.1;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_EQ(postsolve.num_classes(), 1);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(),
                   std::nextafter(0.5, kInfinity));
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(0));

  std::vector<double> solution = {0.35, 0.0, 0.0, 0.0, 0.0};
  postsolve.Postsolve(absl::MakeSpan(solution));
  double sum = 0.0;
  for (int v = 0; v < 5; ++v) {
    EXPECT_GE(solution[v], 0.0);
    EXPECT_LE(solution[v], 0.1);
    sum += solution[v];
  }
  EXPECT_NEAR(sum, 0.35, 1e-15);
}

TEST(MergeExactDuplicateColumnsTest,
     SplitsIntoMultipleClassesWhenFiniteBoundSumWouldOverflow) {
  const std::string linear_program_str =
      "min: u1 + u2 + u3 + u4 + u5;"
      "u1 + u2 + u3 + u4 + u5 <= 10;"
      "0 <= u1 <= 8e307;"
      "0 <= u2 <= 8e307;"
      "0 <= u3 <= 8e307;"
      "0 <= u4 <= 8e307;"
      "0 <= u5 <= 8e307;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  const DuplicateColumnsPostsolve postsolve =
      MergeExactDuplicateColumns(sat::SatParameters(), &wrapper);
  EXPECT_EQ(postsolve.num_classes(), 2);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 1.6e308);
  EXPECT_DOUBLE_EQ(wrapper.variables(1).upper_bound(), 0.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(2).upper_bound(), 1.6e308);
  EXPECT_DOUBLE_EQ(wrapper.variables(3).upper_bound(), 0.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(4).upper_bound(), 8e307);
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(0, 2, 4));
}

TEST(PresolveTrivialConstraintsTest, DeletesEmptyFreeAndRedundantConstraints) {
  // Empty model stays unchanged.
  {
    sat::MipModelProtoWrapper empty =
        sat::MipModelProtoWrapper::FromMipModelProto(sat::MipModelProto());
    EXPECT_EQ(PresolveTrivialConstraints(&empty),
              MipPresolveStatus::kUnchanged);
    EXPECT_THAT(empty.proto(), EqualsProto(sat::MipModelProto()));
  }

  // Free, satisfied-empty, all-zero-coeff, and fully/partially redundant rows.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 1.0 }
        variables { lower_bound: -1.0 upper_bound: 1.0 }
        variables { upper_bound: 0.0 }
        variables { lower_bound: 0.0 }
        # Free, empty-satisfied, all-zero-satisfied, and both-sides-redundant.
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
        }
        constraints { lower_bound: -1.0 upper_bound: 0.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 0.0 ]
          lower_bound: 0.0
          upper_bound: 0.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: -1.0
          upper_bound: 2.0
        }
        # Activity in [-1, 2]: lower side implied.
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: -1.0
          upper_bound: 1.0
        }
        # Activity in [-1, 2]: upper side implied within ct.tolerance().
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 0.0
          upper_bound: 1.875
          tolerance: 0.125
        }
        # Exceeds ct.tolerance(): kept intact.
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 0.0
          upper_bound: 1.75
          tolerance: 0.125
        }
        # Infinite activity [-inf, 0]: upper side implied.
        constraints {
          vars: [ 2, 3 ]
          coeffs: [ 1.0, -1.0 ]
          lower_bound: -1e300
          upper_bound: 0.0
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 4);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(1).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.constraints(2).upper_bound(), 1.75);
  EXPECT_EQ(wrapper.constraints(3).lower_bound(), -1e300);
  EXPECT_EQ(wrapper.constraints(3).upper_bound(), kInfinity);
}

TEST(PresolveTrivialConstraintsTest,
     EnforcedConstraintsHonorRedundancyNotInfeasibility) {
  // Enforced rows: redundant (even within tolerance) are deleted; violated or
  // crossing enforced rows are kept (relaxing any implied side) and their
  // enforcement literals are not treated as empty columns.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: -1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          is_integer: true
          objective_coefficient: 1.0
        }
        variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
        # Deleted: empty within tolerance; makes x2 empty -> fixed to 0.
        constraints {
          lower_bound: 1e-9
          upper_bound: 1.0
          tolerance: 1e-9
          enforcement_vars: [ 2 ]
          enforcement_values: [ 1 ]
        }
        # Deleted: redundant over x0 in [0, 1]; makes x0 empty -> fixed to 1.
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: 0.0
          upper_bound: 1.0
          enforcement_vars: [ 1 ]
          enforcement_values: [ 1 ]
        }
        # Kept: violated empty enforced row, upper side relaxed, keeps x1 used.
        constraints {
          lower_bound: 1.0
          upper_bound: 2.0
          enforcement_vars: [ 1 ]
          enforcement_values: [ 1 ]
        }
        # Kept: crossing bounds on an enforced row are not model-infeasible.
        constraints {
          lower_bound: 2.0
          upper_bound: 1.0
          enforcement_vars: [ 1 ]
          enforcement_values: [ 1 ]
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 2);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 0.0);
}

TEST(PresolveTrivialConstraintsTest, DetectsInfeasibleRowsAndCrossingBounds) {
  auto expect_infeasible = [](absl::string_view proto_text) {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(
            ParseTextProtoOrDie(proto_text));
    EXPECT_EQ(PresolveTrivialConstraints(&wrapper),
              MipPresolveStatus::kInfeasible)
        << proto_text;
  };
  // Empty row, zero-coeff row, empty row violating beyond ct.tolerance(),
  // crossing constraint bounds, crossing variable bounds, activity > ub.
  expect_infeasible(
      R"pb(constraints { lower_bound: 1e-300 upper_bound: 1.0 })pb");
  expect_infeasible(R"pb(
    variables {}
    constraints {
      vars: [ 0 ]
      coeffs: [ 0.0 ]
      upper_bound: -1.0
    }
  )pb");
  expect_infeasible(R"pb(
    constraints { lower_bound: 2e-9 upper_bound: 1.0 tolerance: 1e-9 }
  )pb");
  expect_infeasible(R"pb(
    variables { objective_coefficient: 1.0 }
    constraints {
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: 2.0
      upper_bound: 1.0
    }
  )pb");
  expect_infeasible(R"pb(variables { lower_bound: 1.0 upper_bound: 0.5 })pb");
  expect_infeasible(R"pb(
    variables { lower_bound: 1.0 upper_bound: 2.0 }
    constraints {
      vars: [ 0 ]
      coeffs: [ -1.0 ]
      upper_bound: -2.5
    }
  )pb");

  // Exact `0.1 + 0.2` is strictly below its rounded double sum.
  sat::MipModelProto sum_proto = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 1.0 }
    variables { lower_bound: 0.0 upper_bound: 1.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 0.1, 0.2 ]
    }
  )pb");
  sum_proto.mutable_constraints(0)->set_lower_bound(0.1 + 0.2);
  sat::MipModelProtoWrapper sum_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(sum_proto);
  EXPECT_EQ(PresolveTrivialConstraints(&sum_wrapper),
            MipPresolveStatus::kInfeasible);
}

TEST(PresolveTrivialConstraintsTest, EmptyColumnsDualFixingAndUnboundedness) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        objective_scaling: -1.0
        variables {
          lower_bound: -2.0
          upper_bound: 3.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: -2.0
          upper_bound: 3.0
          objective_coefficient: -1.0
        }
        variables { lower_bound: -2.0 upper_bound: 3.0 }
        variables { lower_bound: 2.0 upper_bound: 5.0 }
        variables { lower_bound: -5.0 upper_bound: -2.0 }
        variables {
          lower_bound: -2.5
          upper_bound: 3.5
          objective_coefficient: 1.0
          is_integer: true
        }
        variables {
          lower_bound: -2.5
          upper_bound: 3.5
          objective_coefficient: -1.0
          is_integer: true
        }
        variables { lower_bound: -0.5 upper_bound: 0.5 is_integer: true }
        variables {
          lower_bound: 0.25
          upper_bound: 0.75
          objective_coefficient: -1.0
          maximum_distance_to_integer: 0.1
        }
        # Used only with a zero coefficient: still treated as empty.
        variables {
          lower_bound: 0.0
          upper_bound: 4.0
          objective_coefficient: 1.0
        }
        # Used integer variable with fractional bounds: left untouched.
        variables { lower_bound: 0.5 upper_bound: 2.5 is_integer: true }
        constraints {
          vars: [ 9, 10 ]
          coeffs: [ 0.0, 1.0 ]
          lower_bound: 1.0
          upper_bound: 2.0
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  const std::vector<double> expected = {-2.0, 3.0, 0.0, 2.0,  -2.0,
                                        -2.0, 3.0, 0.0, 0.75, 0.0};
  for (int j = 0; j < expected.size(); ++j) {
    EXPECT_EQ(wrapper.variables(j).lower_bound(), expected[j]) << j;
    EXPECT_EQ(wrapper.variables(j).upper_bound(), expected[j]) << j;
  }
  EXPECT_FALSE(std::signbit(wrapper.variables(7).lower_bound()));
  EXPECT_FALSE(wrapper.variables(8).has_maximum_distance_to_integer());
  EXPECT_EQ(wrapper.variables(10).lower_bound(), 0.5);
  EXPECT_EQ(wrapper.variables(10).upper_bound(), 2.5);

  // Unbounded empty columns return kInfeasibleOrUnbounded; empty integer domain
  // returns kInfeasible.
  sat::MipModelProtoWrapper unbounded =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 objective_coefficient: -1.0 }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&unbounded),
            MipPresolveStatus::kInfeasibleOrUnbounded);

  sat::MipModelProtoWrapper empty_int =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.25 upper_bound: 0.75 is_integer: true }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&empty_int),
            MipPresolveStatus::kInfeasible);
}

TEST(PresolveTrivialConstraintsTest,
     AllowDualReductionsFalseSkipsEmptyColumns) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 objective_coefficient: -1.0 }
        constraints { lower_bound: -1.0 upper_bound: 1.0 }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&wrapper, /*logger=*/nullptr,
                                       /*allow_dual_reductions=*/false),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_constraints(), 0);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), kInfinity);
}

TEST(PresolveTrivialConstraintsTest,
     ExactActivityPrecisionForExtremeMagnitudes) {
  // Exact activity bounds are `[-1e300 + 1e-300, 1e300 + 1e-300]`: lower side
  // `-1e300` is implied, upper side `1e300` is strictly below max activity.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -1.0 upper_bound: 1.0 }
        variables { lower_bound: 1.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1e300, 1e-300 ]
          lower_bound: -1e300
          upper_bound: 1e300
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 1e300);

  sat::MipModelProtoWrapper infeasible =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -1.0 upper_bound: 1.0 }
        variables { lower_bound: 1.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1e300, 1e-300 ]
          lower_bound: 1.0000000000000002e300
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&infeasible),
            MipPresolveStatus::kInfeasible);
}

TEST(PresolveTrivialConstraintsTest,
     PerConstraintToleranceAvoidsFalseInfeasibilityWithoutVariableTolerance) {
  // Row `x >= 1 + 0.5e-6` with `x in [0, 1]` is infeasible at 0 tolerance,
  // but survives when `ct.tolerance() = 1e-6` covers the violation.
  const sat::MipModelProto row_model = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 1.0 }
    constraints {
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: 1.0000005
    }
  )pb");
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(row_model);
    EXPECT_EQ(PresolveTrivialConstraints(&wrapper),
              MipPresolveStatus::kInfeasible);
  }
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(row_model);
    wrapper.mutable_constraints(0)->set_tolerance(1e-6);
    EXPECT_EQ(PresolveTrivialConstraints(&wrapper),
              MipPresolveStatus::kUnchanged);
    EXPECT_EQ(wrapper.num_constraints(), 1);
  }

  // Empty row within `ct.tolerance()` is treated as redundant and removed.
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          constraints { lower_bound: 1e-9 upper_bound: 1.0 tolerance: 1e-9 }
        )pb"));
    EXPECT_EQ(PresolveTrivialConstraints(&wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
  }

  // Large-coefficient row `1e6 * x >= 1e6 + 0.5` with `x in [0, 1]` is
  // infeasible even with `ct.tolerance() = 1e-6` (no variable tolerance).
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
          variables { lower_bound: 0.0 upper_bound: 1.0 }
          constraints {
            vars: [ 0 ]
            coeffs: [ 1e6 ]
            lower_bound: 1000000.5
            tolerance: 1e-6
          }
        )pb"));
    EXPECT_EQ(PresolveTrivialConstraints(&wrapper),
              MipPresolveStatus::kInfeasible);
  }

  // Crossing variable bounds are always infeasible (no variable tolerance).
  sat::MipModelProtoWrapper soft_cross =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 1.000000000001 upper_bound: 1.0 }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&soft_cross),
            MipPresolveStatus::kInfeasible);

  // Empty integer columns tighten strictly inward with no variable tolerance.
  sat::MipModelProtoWrapper col_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 2.000000000001
          upper_bound: 2.000000000002
          is_integer: true
        }
      )pb"));
  EXPECT_EQ(PresolveTrivialConstraints(&col_wrapper),
            MipPresolveStatus::kInfeasible);
}

TEST(MergeExactDuplicateRowsTest,
     MergesIdenticalNegatedAndPowerOfTwoScaledRows) {
  // Variables: 0 = x, 1 = y, 2 = z (fixed at 0).
  sat::MipModelProto proto;
  for (int i = 0; i < 2; ++i) {
    auto* v = proto.add_variables();
    v->set_lower_bound(-10.0);
    v->set_upper_bound(10.0);
  }
  {
    auto* z = proto.add_variables();
    z->set_lower_bound(0.0);
    z->set_upper_bound(0.0);
  }
  auto add_row = [&](std::initializer_list<int> vars,
                     std::initializer_list<double> coeffs, double lb,
                     double ub) {
    auto* ct = proto.add_constraints();
    for (int v : vars) ct->add_vars(v);
    for (double c : coeffs) ct->add_coeffs(c);
    ct->set_lower_bound(lb);
    ct->set_upper_bound(ub);
  };
  // c0: 1 <= x + 2y <= 10 (already two-sided so both lower and upper duplicates
  // merge into it).
  add_row({0, 1}, {1.0, 2.0}, 1.0, 10.0);
  // c1: identical order, upper bound x + 2y <= 5.
  add_row({0, 1}, {1.0, 2.0}, -kInfinity, 5.0);
  // c2: negated -x - 2y >= -4  <=>  x + 2y <= 4.
  add_row({0, 1}, {-1.0, -2.0}, -4.0, kInfinity);
  // c3: power-of-2 scaled 4x + 8y >= 8  <=>  x + 2y >= 2.
  add_row({0, 1}, {4.0, 8.0}, 8.0, kInfinity);
  // c4: reversed var order and negated power-of-2: -y - 0.5x <= -1.5 <=>
  // x + 2y >= 3.
  add_row({1, 0}, {-1.0, -0.5}, -kInfinity, -1.5);
  // c5: includes fixed-at-0 variable z: 2y + x + 7z <= 3.25.
  add_row({1, 0, 2}, {2.0, 1.0, 7.0}, -kInfinity, 3.25);
  // c6: non-power-of-2 multiple 3x + 6y <= 9 (must NOT merge).
  add_row({0, 1}, {3.0, 6.0}, -kInfinity, 9.0);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
  ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);

  EXPECT_DOUBLE_EQ(wrapper.constraints(0).lower_bound(), 3.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(0).upper_bound(), 3.25);
  for (int c : {1, 2, 3, 4, 5}) {
    EXPECT_TRUE(wrapper.constraints(c).vars().empty()) << c;
    EXPECT_EQ(wrapper.constraints(c).lower_bound(), -kInfinity) << c;
    EXPECT_EQ(wrapper.constraints(c).upper_bound(), kInfinity) << c;
  }
  EXPECT_THAT(wrapper.constraints(6).vars(), ElementsAre(0, 1));
  EXPECT_DOUBLE_EQ(wrapper.constraints(6).upper_bound(), 9.0);
}

TEST(MergeExactDuplicateRowsTest, PreservesExactOuterTolerancesWhenMerging) {
  sat::MipModelProto proto;
  for (int i = 0; i < 6; ++i) {
    auto* v = proto.add_variables();
    v->set_lower_bound(-100.0);
    v->set_upper_bound(100.0);
  }
  auto add_row = [&](int v0, double c0, double lb, double ub, double tol) {
    auto* ct = proto.add_constraints();
    ct->add_vars(v0);
    ct->add_coeffs(c0);
    ct->set_lower_bound(lb);
    ct->set_upper_bound(ub);
    ct->set_tolerance(tol);
  };
  // Pair 0 (v0): dominated exact row E <= 10 (tol 0) does not shrink active
  // E <= 5 (tol 1e-6).
  add_row(0, 1.0, -kInfinity, 5.0, 1e-6);
  add_row(0, 1.0, -kInfinity, 10.0, 0.0);

  // Pair 1 (v1): partially overlapping outer bounds tighten tolerance to
  // ExactSumLb(5.0 + 3e-7, -5.0).
  const double close_ub = 5.0 + 3e-7;
  add_row(1, 1.0, -kInfinity, 5.0, 1e-6);
  add_row(1, 1.0, -kInfinity, close_ub, 0.0);

  // Pair 2 (v2): opposite one-sided bounds forming an equality keep the smaller
  // tolerance.
  add_row(2, 1.0, 1.0, kInfinity, 1e-6);
  add_row(2, 1.0, -kInfinity, 1.0, 1e-8);

  // Pair 3 (v3): power-of-2 scaling scales duplicate tolerance down by 0.5.
  add_row(3, 1.0, -kInfinity, 6.0, 1e-6);
  add_row(3, 2.0, -kInfinity, 10.0, 1e-6);

  // Pair 4 (v4): subnormal tolerance underflow rounds down (never up).
  const double min_subnormal = std::numeric_limits<double>::denorm_min();
  add_row(4, 1.0, -kInfinity, 2.0, 1e-6);
  add_row(4, 2.0, -kInfinity, 2.0, min_subnormal);

  // Pair 5 (v5): overflowing power-of-2 bound scaling is skipped safely.
  add_row(5, 2.0, -kInfinity, 1e308, 1e-6);
  add_row(5, 1.0, -kInfinity, 1e308, 1e-6);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
  ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);

  // Pair 0.
  EXPECT_DOUBLE_EQ(wrapper.constraints(0).upper_bound(), 5.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(0).tolerance(), 1e-6);
  EXPECT_TRUE(wrapper.constraints(1).vars().empty());

  // Pair 1.
  EXPECT_DOUBLE_EQ(wrapper.constraints(2).upper_bound(), 5.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(2).tolerance(),
                   ExactSumLb(close_ub, -5.0));
  EXPECT_TRUE(wrapper.constraints(3).vars().empty());

  // Pair 2.
  EXPECT_DOUBLE_EQ(wrapper.constraints(4).lower_bound(), 1.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(4).upper_bound(), 1.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(4).tolerance(), 1e-8);
  EXPECT_TRUE(wrapper.constraints(5).vars().empty());

  // Pair 3.
  EXPECT_DOUBLE_EQ(wrapper.constraints(6).upper_bound(), 5.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(6).tolerance(), 0.5e-6);
  EXPECT_TRUE(wrapper.constraints(7).vars().empty());

  // Pair 4: 0.5 * min_subnormal rounds down to 0.0.
  EXPECT_DOUBLE_EQ(wrapper.constraints(8).upper_bound(), 1.0);
  EXPECT_DOUBLE_EQ(wrapper.constraints(8).tolerance(), 0.0);
  EXPECT_TRUE(wrapper.constraints(9).vars().empty());

  // Pair 5: skipped due to bound overflow.
  EXPECT_EQ(wrapper.constraints(10).vars().size(), 1);
  EXPECT_EQ(wrapper.constraints(11).vars().size(), 1);
}

TEST(MergeExactDuplicateRowsTest, HandlesEnforcementsAndInfeasibility) {
  auto make_base_model = [] {
    sat::MipModelProto proto;
    for (int i = 0; i < 4; ++i) {
      auto* v = proto.add_variables();
      v->set_lower_bound(0.0);
      v->set_upper_bound(10.0);
      if (i >= 2) v->set_is_integer(true);
    }
    return proto;
  };

  // Matching enforcements (with reordered and duplicate literals) merge;
  // distinct enforcements and conflicting enforced duplicates stay separate.
  {
    sat::MipModelProto proto = make_base_model();
    auto add_enforced =
        [&](double lb, double ub,
            std::initializer_list<std::pair<int, int64_t>> enfs) {
          auto* ct = proto.add_constraints();
          ct->add_vars(0);
          ct->add_coeffs(1.0);
          ct->add_vars(1);
          ct->add_coeffs(1.0);
          ct->set_lower_bound(lb);
          ct->set_upper_bound(ub);
          for (const auto& [v, val] : enfs) {
            ct->add_enforcement_vars(v);
            ct->add_enforcement_values(val);
          }
        };
    // c0 & c1: same enforcement set {(2,1), (3,0)}, different order +
    // duplicate (same-side one-sided constraints merge).
    add_enforced(1.0, kInfinity, {{2, 1}, {3, 0}});
    add_enforced(2.0, kInfinity, {{3, 0}, {2, 1}, {3, 0}});
    // c2: different enforcement value (3, 1) -> does not merge with c0.
    add_enforced(-kInfinity, 4.0, {{2, 1}, {3, 1}});
    // c3 & c4: conflicting enforced duplicates on {(2, 0)} -> stay unmerged.
    add_enforced(5.0, kInfinity, {{2, 0}});
    add_enforced(-kInfinity, 3.0, {{2, 0}});

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);
    EXPECT_DOUBLE_EQ(wrapper.constraints(0).lower_bound(), 2.0);
    EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
    EXPECT_TRUE(wrapper.constraints(1).vars().empty());
    EXPECT_EQ(wrapper.constraints(2).vars().size(), 2);
    EXPECT_EQ(wrapper.constraints(3).vars().size(), 2);
    EXPECT_EQ(wrapper.constraints(4).vars().size(), 2);
  }

  // Unenforced nearly-conflicting duplicates: infeasible when local tolerance
  // consumption is disabled or when per-constraint tolerances are zero;
  // repaired into an equality consuming minimum tolerance when enabled with
  // sufficient per-constraint tolerance.
  {
    sat::MipModelProto proto = make_base_model();
    auto* c0 = proto.add_constraints();
    c0->add_vars(0);
    c0->add_coeffs(1.0);
    c0->set_lower_bound(1.0 + 1e-13);
    c0->set_upper_bound(kInfinity);
    auto* c1 = proto.add_constraints();
    c1->add_vars(0);
    c1->add_coeffs(1.0);
    c1->set_lower_bound(-kInfinity);
    c1->set_upper_bound(1.0);

    // Zero per-constraint tolerance: infeasible.
    {
      sat::MipModelProtoWrapper zero_tol_wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(proto);
      EXPECT_EQ(MergeExactDuplicateRows(&zero_tol_wrapper),
                MipPresolveStatus::kInfeasible);
    }

    c0->set_tolerance(1e-6);
    c1->set_tolerance(1e-6);

    // Positive per-constraint tolerance: merges into the midpoint equality and
    // spends `0.5e-13`.
    {
      sat::MipModelProtoWrapper tol_wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
      ASSERT_EQ(MergeExactDuplicateRows(&tol_wrapper),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(tol_wrapper.constraints(0).vars().size(), 1);
      EXPECT_TRUE(tol_wrapper.constraints(1).vars().empty());
      const double expected_mid = std::midpoint(1.0, 1.0 + 1e-13);
      EXPECT_DOUBLE_EQ(tol_wrapper.constraints(0).lower_bound(), expected_mid);
      EXPECT_DOUBLE_EQ(tol_wrapper.constraints(0).upper_bound(), expected_mid);
      EXPECT_LE(tol_wrapper.constraints(0).tolerance(), 1e-6 - 4.9e-14);
      EXPECT_GE(tol_wrapper.constraints(0).tolerance(), 1e-6 - 5.1e-14);
    }
  }

  // Asymmetric per-constraint tolerances: `x0 >= 1 + 1e-7` (tol `1e-6`) and
  // exact `x0 <= 1.0` (tol `0.0`) repairs to `x0 == 1.0` with `tol == 0.0`
  // (never violating the zero-tolerance row).
  {
    sat::MipModelProto proto = make_base_model();
    auto* c0 = proto.add_constraints();
    c0->add_vars(0);
    c0->add_coeffs(1.0);
    c0->set_lower_bound(1.0 + 1e-7);
    c0->set_upper_bound(kInfinity);
    c0->set_tolerance(1e-6);
    auto* c1 = proto.add_constraints();
    c1->add_vars(0);
    c1->add_coeffs(1.0);
    c1->set_lower_bound(-kInfinity);
    c1->set_upper_bound(1.0);
    c1->set_tolerance(0.0);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(proto);
    ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);
    EXPECT_DOUBLE_EQ(wrapper.constraints(0).lower_bound(), 1.0);
    EXPECT_DOUBLE_EQ(wrapper.constraints(0).upper_bound(), 1.0);
    EXPECT_DOUBLE_EQ(wrapper.constraints(0).tolerance(), 0.0);
    EXPECT_TRUE(wrapper.constraints(1).vars().empty());

    // Violation exceeding c0's tolerance is proven infeasible.
    proto.mutable_constraints(0)->set_lower_bound(1.0 + 2e-6);
    sat::MipModelProtoWrapper infeasible_wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    EXPECT_EQ(MergeExactDuplicateRows(&infeasible_wrapper),
              MipPresolveStatus::kInfeasible);
  }

  // Outer intersection on large-magnitude consecutive doubles:
  // `new_lb - new_ub = 2^-29 (~1.86e-9) < 2 * 1e-9` has a non-empty outer
  // intersection in R containing no representable `double`, so the rows stay
  // unmerged without declaring infeasibility; with `tol = 0.5e-9`, the outer
  // intersection is empty and infeasibility is proven.
  {
    sat::MipModelProto proto = make_base_model();
    const double base = std::ldexp(1.0, 23);
    const double next = std::nextafter(base, kInfinity);
    auto* c0 = proto.add_constraints();
    c0->add_vars(0);
    c0->add_coeffs(1.0);
    c0->set_lower_bound(next);
    c0->set_upper_bound(kInfinity);
    c0->set_tolerance(1e-9);
    auto* c1 = proto.add_constraints();
    c1->add_vars(0);
    c1->add_coeffs(1.0);
    c1->set_lower_bound(-kInfinity);
    c1->set_upper_bound(base);
    c1->set_tolerance(1e-9);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(proto);
    EXPECT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kUnchanged);
    EXPECT_EQ(wrapper.constraints(0).vars().size(), 1);
    EXPECT_EQ(wrapper.constraints(1).vars().size(), 1);

    proto.mutable_constraints(0)->set_tolerance(0.5e-9);
    proto.mutable_constraints(1)->set_tolerance(0.5e-9);
    sat::MipModelProtoWrapper infeasible_wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    EXPECT_EQ(MergeExactDuplicateRows(&infeasible_wrapper),
              MipPresolveStatus::kInfeasible);
  }

  // Conflicting duplicates where scaling `dup_ct.tolerance()` overflows to
  // `+inf` must be left unmerged rather than treating `dup_tol` as unbounded
  // and merging an outer-infeasible pair into a feasible equality.
  {
    sat::MipModelProto proto = make_base_model();
    auto* rep = proto.add_constraints();
    rep->add_vars(0);
    rep->add_coeffs(std::ldexp(1.0, 1000));
    rep->set_lower_bound(-kInfinity);
    rep->set_upper_bound(-1e308);
    rep->set_tolerance(0.0);
    auto* dup = proto.add_constraints();
    dup->add_vars(0);
    dup->add_coeffs(1.0);
    dup->set_lower_bound(1.6e7);
    dup->set_upper_bound(kInfinity);
    dup->set_tolerance(1.7e7);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    EXPECT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kUnchanged);
    EXPECT_EQ(wrapper.constraints(0).vars().size(), 1);
    EXPECT_EQ(wrapper.constraints(1).vars().size(), 1);
    EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
    EXPECT_EQ(wrapper.constraints(0).upper_bound(), -1e308);
  }

  // Repeated variable indices within a single constraint (e.g., from enforced
  // and/or constraints) do not crash.
  {
    sat::MipModelProto proto = make_base_model();
    for (double ub : {5.0, 3.0}) {
      auto* ct = proto.add_constraints();
      ct->add_vars(0);
      ct->add_coeffs(1.0);
      ct->add_vars(0);
      ct->add_coeffs(1.0);
      ct->set_lower_bound(-kInfinity);
      ct->set_upper_bound(ub);
    }
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);
    EXPECT_DOUBLE_EQ(wrapper.constraints(0).upper_bound(), 3.0);
    EXPECT_TRUE(wrapper.constraints(1).vars().empty());
  }

  // Opposite one-sided constraints forming a strictly ranged constraint
  // (`lb < ub`) are left unmerged so ExtractEnforcementLiterals() can still
  // process them, whereas opposite one-sided constraints forming an equality
  // (`lb == ub`) are merged.
  {
    sat::MipModelProto proto = make_base_model();
    auto add_row = [&](int var, double lb, double ub) {
      auto* ct = proto.add_constraints();
      ct->add_vars(var);
      ct->add_coeffs(1.0);
      ct->set_lower_bound(lb);
      ct->set_upper_bound(ub);
    };
    // Strictly ranged: x0 >= 1 and x0 <= 5 -> stay unmerged.
    add_row(0, 1.0, kInfinity);
    add_row(0, -kInfinity, 5.0);
    // Equality: x1 >= 3 and x1 <= 3 -> merged into x1 == 3.
    add_row(1, 3.0, kInfinity);
    add_row(1, -kInfinity, 3.0);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    ASSERT_EQ(MergeExactDuplicateRows(&wrapper), MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.constraints(0).vars().size(), 1);
    EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
    EXPECT_EQ(wrapper.constraints(1).vars().size(), 1);
    EXPECT_EQ(wrapper.constraints(1).lower_bound(), -kInfinity);
    EXPECT_DOUBLE_EQ(wrapper.constraints(2).lower_bound(), 3.0);
    EXPECT_DOUBLE_EQ(wrapper.constraints(2).upper_bound(), 3.0);
    EXPECT_TRUE(wrapper.constraints(3).vars().empty());
  }
}

TEST(MipPostsolveChainTest, SkipsEmptyStepsAndReplaysInReverseOrder) {
  MipPostsolveChain chain;
  EXPECT_TRUE(chain.empty());
  EXPECT_EQ(chain.num_steps(), 0);

  // Empty steps are ignored.
  chain.Add(SingletonColumnsPostsolve(3));
  chain.Add(DuplicateColumnsPostsolve());
  chain.Add(VariableShiftPostsolve());
  chain.Add(VariableSubstitutionPostsolve());
  EXPECT_TRUE(chain.empty());

  // Build a model with duplicate columns `x`, `y` (`1 <= x, y <= 4`) and a
  // singleton column `s` (`s + x + y == 5`), plus a second constraint on
  // `x + y` so `x` and `y` stay non-singleton after `s` is substituted, then
  // shift `x`.
  // `ParseLp()` indexes variables in order of first appearance: `x = 0`,
  // `y = 1`, `s = 2`.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: x + y;"
              "s + x + y = 5;"
              "x + y >= 3;"
              "0 <= s <= 10;"
              "1 <= x <= 4;"
              "1 <= y <= 4;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  ASSERT_EQ(wrapper.variables(0).name(), "x");
  ASSERT_EQ(wrapper.variables(1).name(), "y");
  ASSERT_EQ(wrapper.variables(2).name(), "s");
  wrapper.SetAllConstraintToleranceBudget(1e-6);

  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  chain.Add(ShiftVariableBounds(IntegerShifts(), &wrapper, /*logger=*/nullptr,
                                /*max_objective_error=*/1e-6));
  // Singletons substituted `s`, duplicate columns merged `x` and `y` into `x`,
  // and shift moved `x` from `[2, 8]` to `[0, 6]`.
  EXPECT_EQ(chain.num_steps(), 3);

  // Pick a valid presolved solution: shifted `x = 1` (representing `x + y = 3`
  // in pre-shift space), `y = 0` (absorbed), `s = 0` (placeholder).
  std::vector<double> solution = {1.0, 0.0, 0.0};
  chain.Postsolve(absl::MakeSpan(solution));
  EXPECT_DOUBLE_EQ(solution[0] + solution[1], 3.0);
  EXPECT_GE(solution[0], 1.0);
  EXPECT_LE(solution[0], 4.0);
  EXPECT_GE(solution[1], 1.0);
  EXPECT_LE(solution[1], 4.0);
  EXPECT_DOUBLE_EQ(solution[2], 2.0);
}

TEST(ExactPresolveTest, DetectsInfeasibleOrUnboundedRay) {
  // With `mip_presolve_restrict_bounds = false`, `ExactBoundPropagate()` skips
  // dual reasoning, so `PresolveSingletons()` inside `ExactPresolve()` detects
  // the unbounded ray `x -> +inf`. Two extra constraints keep `y` and `z`
  // non-singleton so neither is eliminated before `x`.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: -x;"
              "x + y >= 1;"
              "y + z >= 1;"
              "y + 2 z <= 2;"
              "x >= 0;"
              "0 <= y <= 1;"
              "0 <= z <= 1;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.SetAllConstraintToleranceBudget(1e-6);

  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_mip_presolve_restrict_bounds(false);
  sat::MipModelProtoWrapper prop_only = wrapper;
  ASSERT_EQ(ExactBoundPropagate(params, &prop_only),
            MipPresolveStatus::kUnchanged);

  MipPostsolveChain chain;
  EXPECT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kInfeasibleOrUnbounded);
}

TEST(ExactPresolveTest, PresolveTrivialConstraintsExposesSingletonColumn) {
  // `ParseLp()` indexes variables in order of first appearance: `x = 0`,
  // `y = 1`, `s = 2`.
  // `ExactBoundPropagate()` tightens `s` to `[0, 3]`, then
  // `PresolveTrivialConstraints()` removes `s + 2 x <= 11 - 1e-7` within
  // `ct.tolerance() = 1e-6`, exposing `s` as a singleton column in
  // `s + x + y == 5` for `PresolveSingletons()` to substitute, after which `x`
  // and `y` merge.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: x + y;"
              "s + x + y = 5;"
              "s + 2 x <= 10.9999999;"
              "0 <= s <= 10;"
              "1 <= x <= 4;"
              "1 <= y <= 4;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  ASSERT_EQ(wrapper.variables(0).name(), "x");
  ASSERT_EQ(wrapper.variables(1).name(), "y");
  ASSERT_EQ(wrapper.variables(2).name(), "s");
  wrapper.SetAllConstraintToleranceBudget(1e-6);

  MipPostsolveChain chain;
  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(chain.num_steps(), 2);

  std::vector<double> solution = {3.0, 0.0, 0.0};
  chain.Postsolve(absl::MakeSpan(solution));
  EXPECT_DOUBLE_EQ(solution[0] + solution[1], 3.0);
  EXPECT_DOUBLE_EQ(solution[2], 2.0);
}

TEST(ExactPresolveTest,
     SkipsSingletonsAndDuplicateMergeWhenKeepingAllFeasibleSolutions) {
  // `ParseLp()` indexes variables in order of first appearance: `x = 0`,
  // `y = 1`, `s = 2`.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: x + y;"
              "s + x + y = 5;"
              "x + y <= 4;"
              "0 <= s <= 10;"
              "0 <= x <= 10;"
              "0 <= y <= 10;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  ASSERT_EQ(wrapper.variables(0).name(), "x");
  ASSERT_EQ(wrapper.variables(1).name(), "y");
  ASSERT_EQ(wrapper.variables(2).name(), "s");
  wrapper.SetAllConstraintToleranceBudget(1e-6);

  MipPostsolveChain chain;
  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  // Primal bound propagation still tightened `x <= 4`, `y <= 4`, and `s <= 5`,
  // while singletons and duplicate merging were skipped.
  EXPECT_TRUE(chain.empty());
  EXPECT_EQ(wrapper.num_constraints(), 2);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 4.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(1).upper_bound(), 4.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(2).upper_bound(), 5.0);
}

TEST(ExactPresolveTest, RespectsMipAllowRationalPostsolveParameter) {
  // Unbounded continuous singleton `v0 >= 0` in `v0 - x - y = 0` with
  // unbounded neighbors `x, y >= 0`: substituted only when
  // `mip_allow_rational_postsolve` is true (the default).
  const sat::MipModelProto mip = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 objective_coefficient: 1.0 name: "v0" }
    variables { lower_bound: 0.0 name: "x" }
    variables { lower_bound: 0.0 name: "y" }
    constraints {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1.0, -1.0, -1.0 ]
      lower_bound: 0.0
      upper_bound: 0.0
      tolerance: 1e-6
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 2.0
      tolerance: 1e-6
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 2.0, 1.0 ]
      lower_bound: 3.0
      tolerance: 1e-6
    }
  )pb");

  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(mip);
    MipPostsolveChain chain;
    sat::SatParameters params;
    params.set_mip_tight_precision(0.0);
    params.set_mip_allow_rational_postsolve(false);
    ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kUnchanged);
    EXPECT_TRUE(chain.empty());
    EXPECT_EQ(wrapper.num_constraints(), 3);
  }
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(mip);
    MipPostsolveChain chain;
    sat::SatParameters params;
    params.set_mip_tight_precision(0.0);
    ASSERT_TRUE(params.mip_allow_rational_postsolve());
    ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                            /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(chain.num_steps(), 1);
    EXPECT_EQ(wrapper.num_constraints(), 2);
    std::vector<double> solution = {0.0, 1.0, 1.0};
    chain.Postsolve(absl::MakeSpan(solution));
    EXPECT_DOUBLE_EQ(solution[0], 2.0);
  }
}

TEST(ExactPresolveTest, RemovesFixedVariables) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 2.0
          upper_bound: 2.0
          objective_coefficient: 3.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 10.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 10.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 4.0
          objective_coefficient: 2.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 6.0
          objective_coefficient: 5.0
        }
        constraints {
          vars: [ 0, 1, 2 ]
          coeffs: [ 1.0, 1.0, 1.0 ]
          lower_bound: 5.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 2.0 ]
          upper_bound: 10.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 1, 2, 3 ]
          coeffs: [ 1.0, 1.0, 1.0 ]
          upper_bound: 12.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 3, 4 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 10.0
          tolerance: 1e-6
        }
      )pb"));

  MipPostsolveChain chain;
  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  EXPECT_DOUBLE_EQ(wrapper.objective_offset(), 44.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).objective_coefficient(), 0.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(3).objective_coefficient(), 0.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(4).objective_coefficient(), 0.0);
  ASSERT_EQ(wrapper.num_constraints(), 3);
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(1, 2));
  EXPECT_DOUBLE_EQ(wrapper.constraints(0).lower_bound(), 3.0);
  EXPECT_THAT(wrapper.constraints(2).vars(), ElementsAre(1, 2));
  EXPECT_DOUBLE_EQ(wrapper.constraints(2).upper_bound(), 8.0);
}

TEST(PresolveFixedVariablesTest,
     FoldsFixedVariableBoundsAndOffsetExactlyInPlace) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 2.0
          upper_bound: 2.0
          objective_coefficient: 3.0
          name: "x"
        }
        variables {
          lower_bound: 0.0
          upper_bound: 10.0
          objective_coefficient: 1.0
          name: "y"
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.5, 1.0 ]
          lower_bound: 3.0
          upper_bound: 10.0
          tolerance: 1e-6
          name: "c"
        }
        objective_offset: 1.0
        objective_scaling: -2.0
        solution_hint {
          vars: [ 0, 1 ]
          values: [ 2.0, 4.0 ]
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 2.0 upper_bound: 2.0 name: "x" }
                variables {
                  lower_bound: 0.0
                  upper_bound: 10.0
                  objective_coefficient: 1.0
                  name: "y"
                }
                constraints {
                  vars: [ 1 ]
                  coeffs: [ 1.0 ]
                  lower_bound: 0.0
                  upper_bound: 7.0
                  tolerance: 1e-6
                  name: "c"
                }
                objective_offset: 7.0
                objective_scaling: -2.0
                solution_hint {
                  vars: [ 0, 1 ]
                  values: [ 2.0, 4.0 ]
                }
              )pb"));
}

TEST(PresolveFixedVariablesTest, OneSidedExactFoldKeepsZeroTolerance) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.5 upper_bound: 0.5 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 1.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ -3.0, 1.0 ]
          upper_bound: 1.0
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 0.5 upper_bound: 0.5 }
                variables { lower_bound: 0.0 upper_bound: 5.0 }
                constraints {
                  vars: [ 1 ]
                  coeffs: [ 1.0 ]
                  lower_bound: 0.5
                }
                constraints {
                  vars: [ 1 ]
                  coeffs: [ 1.0 ]
                  upper_bound: 2.5
                }
              )pb"));
}

TEST(PresolveFixedVariablesTest, ModelWithoutFixedVariablesIsUnchanged) {
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
    variables { upper_bound: 4.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, -1.0 ]
      upper_bound: 0.5
    }
    objective_offset: 0.25
  )pb");
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(original);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveFixedVariablesTest, InexactFoldRoundsOutwardAndPaysFromTolerance) {
  // `1.0 - 1e-30` and `2.0 - 1e-30` are not representable.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 1e-30 upper_bound: 1e-30 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        constraints {
          vars: [ 1, 0 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 1.0
          upper_bound: 2.0
          tolerance: 1e-9
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_variables(), 2);
  ASSERT_EQ(wrapper.num_constraints(), 1);
  const sat::EnforcedLinearConstraintProto& ct = wrapper.constraints(0);
  EXPECT_THAT(ct.vars(), ElementsAre(1));
  // Outward rounding: one ULP below `1.0` and exact `2.0` (`2 - 1e-30` rounds
  // up to `2.0`).
  EXPECT_EQ(ct.lower_bound(), 1.0 - std::numeric_limits<double>::epsilon() / 2);
  EXPECT_EQ(ct.upper_bound(), 2.0);
  // The larger rounding error (about `1.1e-16` on the lower bound) is paid from
  // the tolerance.
  EXPECT_LT(ct.tolerance(), 1e-9);
  EXPECT_GT(ct.tolerance(), 1e-9 - 1e-15);
}

TEST(PresolveFixedVariablesTest,
     InexactFoldWithoutToleranceKeepsConstraintAndFoldsObjective) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 1e-30
          upper_bound: 1e-30
          objective_coefficient: 1.0
        }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 1.0
        }
        # This one folds exactly (`-inf` and `+inf` sides only).
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 2.0, 1.0 ]
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 1e-30 upper_bound: 1e-30 }
                variables { lower_bound: 0.0 upper_bound: 5.0 }
                constraints {
                  vars: [ 0, 1 ]
                  coeffs: [ 1.0, 1.0 ]
                  lower_bound: 1.0
                }
                constraints {
                  vars: [ 1 ]
                  coeffs: [ 1.0 ]
                }
                objective_offset: 1e-30
              )pb"));
}

TEST(PresolveFixedVariablesTest, OverflowingFoldKeepsConstraint) {
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 1.5e308 upper_bound: 1.5e308 }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: -1.5e308
      tolerance: 1.0
    }
  )pb");
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(original);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveFixedVariablesTest, EqualityConstraintFoldsToEqualityWhenExact) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 3.0 }
        variables { lower_bound: -4.0 upper_bound: -4.0 is_integer: true }
        variables {
          lower_bound: 0.5
          upper_bound: 0.5
          objective_coefficient: -2.0
        }
        constraints {
          vars: [ 1, 0, 2 ]
          coeffs: [ 0.25, 1.0, 4.0 ]
          lower_bound: 1.0
          upper_bound: 1.0
        }
        objective_offset: 0.5
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(
      wrapper.proto(), EqualsProto(R"pb(
        variables { lower_bound: 0.0 upper_bound: 3.0 }
        variables { lower_bound: -4.0 upper_bound: -4.0 is_integer: true }
        variables { lower_bound: 0.5 upper_bound: 0.5 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: 0.0
          upper_bound: 0.0
        }
        objective_offset: -0.5
      )pb"));
}

TEST(PresolveFixedVariablesTest, DecidesEnforcementLiteralsOnFixedVariables) {
  sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 1.0 upper_bound: 1.0 is_integer: true }
    variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
    variables { lower_bound: 0.0 upper_bound: 9.0 }
    variables { lower_bound: 1e-30 upper_bound: 1e-30 }
    # Literal `x0 == 1` always holds: dropped.
    constraints {
      vars: [ 2 ]
      coeffs: [ 1.0 ]
      upper_bound: 4.0
      enforcement_vars: [ 0, 1 ]
      enforcement_values: [ 1, 1 ]
      name: "kept"
    }
    # Literal `x0 == 0` never holds: constraint removed.
    constraints {
      vars: [ 2 ]
      coeffs: [ 1.0 ]
      lower_bound: 8.0
      enforcement_vars: [ 1, 0 ]
      enforcement_values: [ 1, 0 ]
      name: "removed"
    }
    # Literal `x0 == int64_min` never holds.
    constraints {
      vars: [ 2 ]
      coeffs: [ 1.0 ]
      lower_bound: 8.0
      enforcement_vars: [ 0 ]
    }
    # Satisfied literal `x0 == 1` is still dropped even when fixed linear term
    # `x3 = 1e-30` cannot fold at zero tolerance.
    constraints {
      vars: [ 2, 3 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 1.0
      enforcement_vars: [ 0 ]
      enforcement_values: [ 1 ]
      name: "kept_unfolded_terms"
    }
  )pb");
  proto.mutable_constraints(2)->add_enforcement_values(
      std::numeric_limits<int64_t>::min());

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 1.0 upper_bound: 1.0 is_integer: true }
                variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
                variables { lower_bound: 0.0 upper_bound: 9.0 }
                variables { lower_bound: 1e-30 upper_bound: 1e-30 }
                constraints {
                  vars: [ 2 ]
                  coeffs: [ 1.0 ]
                  upper_bound: 4.0
                  enforcement_vars: [ 1 ]
                  enforcement_values: [ 1 ]
                  name: "kept"
                }
                constraints {
                  vars: [ 2, 3 ]
                  coeffs: [ 1.0, 1.0 ]
                  lower_bound: 1.0
                  name: "kept_unfolded_terms"
                }
              )pb"));
}

TEST(PresolveFixedVariablesTest,
     IntegerVariableFixedAtFractionalValueIsSkipped) {
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables {
      lower_bound: 0.5
      upper_bound: 0.5
      is_integer: true
      objective_coefficient: 3.0
    }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      upper_bound: 2.0
    }
  )pb");
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(original);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveFixedVariablesTest,
     AccumulatesInexactObjectiveOffsetExactlyWithoutRoundingError) {
  sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 1.0 upper_bound: 1.0 objective_coefficient: 1e-30 }
    variables { lower_bound: 3.0 upper_bound: 3.0 objective_coefficient: 2.0 }
    variables { lower_bound: 0.0 upper_bound: 0.0 objective_coefficient: 7.0 }
    objective_offset: 1.0
    objective_max_rounding_error: 1e-20
  )pb");
  proto.mutable_variables(2)->set_lower_bound(-0.0);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_variables(), 3);
  EXPECT_EQ(wrapper.variables(0).objective_coefficient(), 0.0);
  EXPECT_EQ(wrapper.variables(1).objective_coefficient(), 0.0);
  EXPECT_EQ(wrapper.variables(2).objective_coefficient(), 0.0);
  // `1.0 + 1e-30 + 6.0` rounds down to `7.0` in the proto mirror, while
  // `exact_objective_offset()` retains `1e-30` with zero added rounding error.
  EXPECT_EQ(wrapper.objective_offset(), 7.0);
  EXPECT_EQ(wrapper.objective_max_rounding_error(), 1e-20);
  TightSum diff = wrapper.exact_objective_offset();
  diff.Add(-7.0);
  EXPECT_EQ(diff, 1e-30);
}

TEST(PresolveFixedVariablesTest, SkipsOverflowingObjectiveOffsetTerm) {
  const double huge = std::numeric_limits<double>::max();
  sat::MipModelProto proto;
  auto* v0 = proto.add_variables();
  v0->set_lower_bound(2.0);
  v0->set_upper_bound(2.0);
  v0->set_objective_coefficient(huge);
  auto* v1 = proto.add_variables();
  v1->set_lower_bound(3.0);
  v1->set_upper_bound(3.0);
  v1->set_objective_coefficient(2.0);
  proto.set_objective_offset(1.0);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).objective_coefficient(), huge);
  EXPECT_EQ(wrapper.variables(1).objective_coefficient(), 0.0);
  EXPECT_EQ(wrapper.objective_offset(), 7.0);
  EXPECT_EQ(wrapper.exact_objective_offset(), 7.0);
}

TEST(PresolveFixedVariablesTest, ComposesAcrossMultipleRounds) {
  // Round 1 folds fixed `x0 = 2.0` out of `x0 + x1 == 5`, turning it into
  // singleton row `x1 == 3`; `PresolveSingletons()` fixes `x1 = 3.0` and
  // removes the singleton row; round 2 folds `x1 = 3.0` out of
  // `x1 + x2 + x3 <= 10`, leaving `x2 + x3 <= 7`.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 2.0 upper_bound: 2.0 }
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 5.0
          upper_bound: 5.0
        }
        constraints {
          vars: [ 1, 2, 3 ]
          coeffs: [ 1.0, 1.0, 1.0 ]
          upper_bound: 10.0
        }
        constraints {
          vars: [ 2, 3 ]
          coeffs: [ 1.0, -1.0 ]
          lower_bound: -5.0
          upper_bound: 5.0
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 3);
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(1));

  SingletonColumnsPostsolve singleton_postsolve;
  ASSERT_EQ(
      PresolveSingletons(&wrapper, /*logger=*/nullptr, &singleton_postsolve,
                         /*max_objective_error=*/0.0),
      MipPresolveStatus::kReduced);
  EXPECT_TRUE(singleton_postsolve.empty());
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 3.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  // `PresolveSingletons()` already eliminated `x1` from `x1 + x2 + x3 <= 10`,
  // leaving `x2 + x3 <= 7`. Fixing `x2 = 4.0` externally and running a second
  // round folds `x2` out of both `x2 + x3 <= 7` (`x3 <= 3`) and
  // `-5 <= x2 - x3 <= 5` (`-9 <= -x3 <= 1`).
  wrapper.mutable_variables(2)->set_lower_bound(4.0);
  wrapper.mutable_variables(2)->set_upper_bound(4.0);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_variables(), 4);
  EXPECT_THAT(wrapper.constraints(0).vars(), ElementsAre(3));
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 3.0);
  EXPECT_THAT(wrapper.constraints(1).vars(), ElementsAre(3));
  EXPECT_EQ(wrapper.constraints(1).lower_bound(), -9.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 1.0);
}

TEST(PresolveFixedVariablesTest,
     DroppingSatisfiedEnforcementLiteralAloneReturnsReduced) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 1.0 upper_bound: 1.0 is_integer: true }
        variables { lower_bound: 0.0 upper_bound: 9.0 }
        constraints {
          vars: [ 1 ]
          coeffs: [ 1.0 ]
          upper_bound: 4.0
          enforcement_vars: [ 0 ]
          enforcement_values: [ 1 ]
        }
      )pb"));
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(PresolveFixedVariables(&wrapper), MipPresolveStatus::kUnchanged);
  EXPECT_TRUE(wrapper.constraints(0).enforcement_vars().empty());
}

TEST(ExactPresolveTest, PrePropagationSingletonDeletesFreeRow) {
  // `s` is an originally-free singleton column in `s + x + y == 0`.
  // `ExactBoundPropagate()` tightens `x, y` to `<= 2.5` (written outward as
  // `<= 3`) and `s` to `[-5, 0]`, which would leave `0 <= x + y <= 5`
  // non-trivial (`act_max = 6 > 5`) if singletons ran only after propagation.
  // Running `PresolveSingletons()` before `ExactBoundPropagate()` substitutes
  // `s` while its bounds are still `[-inf, +inf]` and deletes the row.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: s + 2 x + 2 y + z;"
              "s + x + y = 0;"
              "2 x + z <= 5;"
              "2 y + z <= 5;"
              "x + y >= 1;"
              "-inf <= s <= inf;"
              "0 <= x <= 10;"
              "0 <= y <= 10;"
              "0 <= z <= 1;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  ASSERT_EQ(wrapper.variables(0).name(), "s");
  ASSERT_EQ(wrapper.variables(1).name(), "x");
  ASSERT_EQ(wrapper.variables(2).name(), "y");
  wrapper.SetAllConstraintToleranceBudget(1e-6);

  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_mip_presolve_restrict_bounds(false);
  MipPostsolveChain chain;
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  // `s + x + y = 0` was deleted, leaving only the 3 constraints on `x, y, z`.
  EXPECT_EQ(wrapper.num_constraints(), 3);
  EXPECT_DOUBLE_EQ(wrapper.variables(1).objective_coefficient(), 1.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(2).objective_coefficient(), 1.0);

  std::vector<double> solution = {0.0, 2.0, 1.5, 1.0};
  chain.Postsolve(absl::MakeSpan(solution));
  EXPECT_DOUBLE_EQ(solution[0], -3.5);
}

TEST(ExactPresolveTest, SubstitutesEquivalentVariablesThroughPostsolveChain) {
  // Duplicate blocking rows `y - x >= 0` must be merged before
  // `SubstituteExactEquivalentVariables()` detects the single-lock continuous
  // substitution `y = x` and records it in `MipPostsolveChain`.
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("min: x + y - z;"
              "y - x >= 0;"
              "y - x >= 0;"
              "y + z <= 1.5;"
              "x + z >= 0.5;"
              "0 <= x <= 1;"
              "0 <= y <= 1;"
              "0 <= z <= 1;"
              "int x, z;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  ASSERT_EQ(wrapper.variables(0).name(), "x");
  ASSERT_EQ(wrapper.variables(1).name(), "y");
  ASSERT_EQ(wrapper.variables(2).name(), "z");

  MipPostsolveChain chain;
  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/1e-6),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(chain.num_steps(), 1);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).objective_coefficient(), 2.0);

  std::vector<double> solution = {1.0, 0.0, 0.0};
  chain.Postsolve(absl::MakeSpan(solution));
  EXPECT_THAT(solution, ElementsAre(1.0, 1.0, 0.0));
}

TEST(SubstituteExactEquivalentVariablesTest,
     SubstitutesEqualAndNegatedVariables) {
  // Variables:
  //   0: x_int in [0, 10], int, obj 2.0
  //   1: y_cont in [1.5, 8.5], cont, obj 3.0  (y_cont == x_int -> eliminates
  //   y_cont,
  //      tightens x_int to [2, 8], obj 5.0)
  //   2: z_cont in [-10, -3], cont, obj -1.0  (2*x_int + 2*z_cont == 0 ->
  //      z_cont = -x_int, eliminates z_cont, tightens x_int to [3, 8], obj 6.0)
  //   3: w_cont in [0, 20], cont, obj 1.0
  sat::MipModelProto proto;
  auto add_var = [&](double lb, double ub, double obj, bool is_int) {
    auto* v = proto.add_variables();
    v->set_lower_bound(lb);
    v->set_upper_bound(ub);
    v->set_objective_coefficient(obj);
    v->set_is_integer(is_int);
  };
  add_var(0.0, 10.0, 2.0, true);
  add_var(1.5, 8.5, 3.0, false);
  add_var(-10.0, -3.0, -1.0, false);
  add_var(0.0, 20.0, 1.0, false);

  auto add_row = [&](std::initializer_list<int> vars,
                     std::initializer_list<double> coeffs, double lb,
                     double ub) {
    auto* ct = proto.add_constraints();
    for (int v : vars) ct->add_vars(v);
    for (double c : coeffs) ct->add_coeffs(c);
    ct->set_lower_bound(lb);
    ct->set_upper_bound(ub);
  };
  // c0: x_int - y_cont == 0.
  add_row({0, 1}, {1.0, -1.0}, 0.0, 0.0);
  // c1: 2*x_int + 2*z_cont == 0 (z_cont == -x_int).
  add_row({0, 2}, {2.0, 2.0}, 0.0, 0.0);
  // c2: x_int + y_cont + w_cont <= 25 -> 2*x_int + w_cont <= 25.
  add_row({0, 1, 3}, {1.0, 1.0, 1.0}, -kInfinity, 25.0);
  // c3: y_cont + z_cont <= 0 -> 0 <= 0 (exact cancellation clears row).
  add_row({1, 2}, {1.0, 1.0}, -kInfinity, 0.0);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
  VariableSubstitutionPostsolve postsolve;
  ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve,
                                               /*logger=*/nullptr,
                                               /*allow_dual_reductions=*/false),
            MipPresolveStatus::kReduced);

  EXPECT_EQ(postsolve.num_substitutions(), 2);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 3.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 8.0);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).objective_coefficient(), 6.0);
  EXPECT_TRUE(wrapper.variables(0).is_integer());
  for (int v : {1, 2}) {
    EXPECT_DOUBLE_EQ(wrapper.variables(v).lower_bound(), 0.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(v).upper_bound(), 0.0);
    EXPECT_TRUE(wrapper.variables(v).is_integer());
    EXPECT_DOUBLE_EQ(wrapper.variables(v).objective_coefficient(), 0.0);
  }
  EXPECT_TRUE(wrapper.constraints(0).vars().empty());
  EXPECT_TRUE(wrapper.constraints(1).vars().empty());
  EXPECT_THAT(wrapper.constraints(2).vars(),
              ::testing::UnorderedElementsAre(0, 3));
  EXPECT_TRUE(wrapper.constraints(3).vars().empty());

  std::vector<double> sol = {4.0, 0.0, 0.0, 5.0};
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_THAT(sol, ElementsAre(4.0, 4.0, -4.0, 5.0));
}

TEST(SubstituteExactEquivalentVariablesTest,
     DetectsInfeasibilityAndConsumesRowToleranceToRepair) {
  sat::MipModelProto proto;
  auto* v0 = proto.add_variables();
  v0->set_lower_bound(0.0);
  v0->set_upper_bound(1.0);
  auto* v1 = proto.add_variables();
  v1->set_lower_bound(1.0 + 1e-13);
  v1->set_upper_bound(2.0);
  auto* ct = proto.add_constraints();
  ct->add_vars(0);
  ct->add_coeffs(1.0);
  ct->add_vars(1);
  ct->add_coeffs(-1.0);
  ct->set_lower_bound(0.0);
  ct->set_upper_bound(0.0);
  ct->set_tolerance(1e-6);

  VariableSubstitutionPostsolve postsolve;
  // Zero row tolerance proves infeasibility.
  sat::MipModelProto zero_tol_proto = proto;
  zero_tol_proto.mutable_constraints(0)->set_tolerance(0.0);
  sat::MipModelProtoWrapper exact_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(zero_tol_proto));
  EXPECT_EQ(SubstituteExactEquivalentVariables(&exact_wrapper, &postsolve),
            MipPresolveStatus::kInfeasible);

  // Positive row tolerance expands the equality row within its tolerance and
  // deducts the consumed amount so the outer feasible region never grows.
  sat::MipModelProtoWrapper repair_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  SolverLogger logger;
  logger.EnableLogging(true);
  std::string logs;
  logger.AddInfoLoggingCallback(
      [&](const std::string& msg) { absl::StrAppend(&logs, msg, "\n"); });
  EXPECT_EQ(
      SubstituteExactEquivalentVariables(&repair_wrapper, &postsolve, &logger),
      MipPresolveStatus::kReduced);
  EXPECT_TRUE(postsolve.empty());
  const sat::EnforcedLinearConstraintProto& repaired =
      repair_wrapper.constraints(0);
  const double exact_gap = (1.0 + 1e-13) - 1.0;
  EXPECT_LT(repaired.lower_bound(), 0.0);
  EXPECT_LE(repaired.lower_bound(), -exact_gap);
  EXPECT_DOUBLE_EQ(repaired.upper_bound(), 0.0);
  EXPECT_LT(repaired.tolerance(), 1e-6);
  EXPECT_GE(repaired.lower_bound() - repaired.tolerance(), -1e-6);
  EXPECT_THAT(logs, ::testing::HasSubstr("1 feasibility repairs"));
  // `(v0 = 1.0, v1 = 1.0 + 1e-13)` is now inner-feasible on the repaired row.
  EXPECT_GE(1.0 - (1.0 + 1e-13), repaired.lower_bound());

  // Large row coefficient scales the required tolerance above `ct.tolerance()`,
  // proving outer infeasibility.
  sat::MipModelProto scaled_proto = proto;
  scaled_proto.mutable_constraints(0)->set_coeffs(0, 1e8);
  scaled_proto.mutable_constraints(0)->set_coeffs(1, -1e8);
  sat::MipModelProtoWrapper scaled_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(scaled_proto));
  EXPECT_EQ(SubstituteExactEquivalentVariables(&scaled_wrapper, &postsolve),
            MipPresolveStatus::kInfeasible);
}

TEST(SubstituteExactEquivalentVariablesTest,
     RepairsMultiEdgeChainAndSubstitutesRemainingSubcomponents) {
  // Chain: 2*v0 - 2*v1 == 0 (tol 0), 2*v1 + 2*v2 == 0 (tol 1e-6),
  // v2 - v3 == 0 (tol 0).
  // v0, v1 in [0, 1]; v2, v3 in [-2, -(1 + 1e-13)].
  // Round 0 repairs the middle bridge `2*v1 + 2*v2 == 0` into `[-delta, 0]`,
  // and round 1 still substitutes `v1 = v0` and `v3 = v2`.
  sat::MipModelProto proto;
  auto add_var = [&](double lb, double ub) {
    auto* v = proto.add_variables();
    v->set_lower_bound(lb);
    v->set_upper_bound(ub);
  };
  add_var(0.0, 1.0);
  add_var(0.0, 1.0);
  add_var(-2.0, -(1.0 + 1e-13));
  add_var(-2.0, -(1.0 + 1e-13));

  auto add_eq = [&](int a, double ca, int b, double cb, double tol) {
    auto* ct = proto.add_constraints();
    ct->add_vars(a);
    ct->add_coeffs(ca);
    ct->add_vars(b);
    ct->add_coeffs(cb);
    ct->set_lower_bound(0.0);
    ct->set_upper_bound(0.0);
    if (tol > 0.0) ct->set_tolerance(tol);
  };
  add_eq(0, 2.0, 1, -2.0, 0.0);
  add_eq(1, 2.0, 2, 2.0, 1e-6);
  add_eq(2, 1.0, 3, -1.0, 0.0);

  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
  VariableSubstitutionPostsolve postsolve;
  ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substitutions(), 2);

  // Bridge row was rewritten in terms of representatives `v0` and `v2` and
  // expanded on the lower side to cover `2 * 1.0 + 2 * (-(1.0 + 1e-13))`.
  const sat::EnforcedLinearConstraintProto& bridge = wrapper.constraints(1);
  EXPECT_LT(bridge.lower_bound(), 0.0);
  EXPECT_DOUBLE_EQ(bridge.upper_bound(), 0.0);
  EXPECT_GE(bridge.lower_bound() - bridge.tolerance(), -1e-6);
  EXPECT_THAT(bridge.vars(), ::testing::UnorderedElementsAre(0, 2));

  std::vector<double> sol = {1.0, 0.0, -(1.0 + 1e-13), 0.0};
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_DOUBLE_EQ(sol[0], 1.0);
  EXPECT_DOUBLE_EQ(sol[1], 1.0);
  EXPECT_DOUBLE_EQ(sol[2], -(1.0 + 1e-13));
  EXPECT_DOUBLE_EQ(sol[3], -(1.0 + 1e-13));
}

TEST(SubstituteExactEquivalentVariablesTest,
     SplitsRepairAcrossMultipleChainEdgesAndDetectsInsufficientSum) {
  // v0 - v1 == 0 (tol 6e-7), v1 - v2 == 0 (tol 6e-7).
  // v0 in [0, 1], v1 in [0, 2], v2 in [1 + 1e-6, 2] -> total tol 1.2e-6 covers
  // gap 1e-6 across both rows.
  auto make_proto = [](double v2_lb) {
    sat::MipModelProto proto;
    auto add_var = [&](double lb, double ub) {
      auto* v = proto.add_variables();
      v->set_lower_bound(lb);
      v->set_upper_bound(ub);
    };
    add_var(0.0, 1.0);
    add_var(0.0, 2.0);
    add_var(v2_lb, 2.0);
    auto add_eq = [&](int a, int b) {
      auto* ct = proto.add_constraints();
      ct->add_vars(a);
      ct->add_coeffs(1.0);
      ct->add_vars(b);
      ct->add_coeffs(-1.0);
      ct->set_lower_bound(0.0);
      ct->set_upper_bound(0.0);
      ct->set_tolerance(6e-7);
    };
    add_eq(0, 1);
    add_eq(1, 2);
    return proto;
  };

  VariableSubstitutionPostsolve postsolve;
  sat::MipModelProtoWrapper feasible_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(make_proto(1.0 + 1e-6));
  ASSERT_EQ(SubstituteExactEquivalentVariables(&feasible_wrapper, &postsolve),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(postsolve.empty());
  const auto& r0 = feasible_wrapper.constraints(0);
  const auto& r1 = feasible_wrapper.constraints(1);
  const double exact_gap = (1.0 + 1e-6) - 1.0;
  EXPECT_LT(r0.lower_bound(), 0.0);
  EXPECT_LT(r1.lower_bound(), 0.0);
  EXPECT_LE(r0.lower_bound() + r1.lower_bound(), -exact_gap);
  EXPECT_GE(r0.lower_bound() - r0.tolerance(), -6e-7);
  EXPECT_GE(r1.lower_bound() - r1.tolerance(), -6e-7);

  // Gap 1.3e-6 exceeds combined tolerance 1.2e-6 -> proven infeasible.
  sat::MipModelProtoWrapper infeasible_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(make_proto(1.0 + 1.3e-6));
  EXPECT_EQ(SubstituteExactEquivalentVariables(&infeasible_wrapper, &postsolve),
            MipPresolveStatus::kInfeasible);
}

TEST(SubstituteExactEquivalentVariablesTest,
     RepairsIntegerRepresentativeWithFractionalContinuousBounds) {
  auto make_proto = [](double int_lb, double int_ub, double cont_lb,
                       double cont_ub, double tol) {
    sat::MipModelProto proto;
    auto* x = proto.add_variables();
    x->set_lower_bound(int_lb);
    x->set_upper_bound(int_ub);
    x->set_is_integer(true);
    auto* y = proto.add_variables();
    y->set_lower_bound(cont_lb);
    y->set_upper_bound(cont_ub);
    auto* ct = proto.add_constraints();
    ct->add_vars(0);
    ct->add_coeffs(1.0);
    ct->add_vars(1);
    ct->add_coeffs(-1.0);
    ct->set_lower_bound(0.0);
    ct->set_upper_bound(0.0);
    ct->set_tolerance(tol);
    return proto;
  };

  VariableSubstitutionPostsolve postsolve;
  // 1) Nearest integer is k_lo = 1 (`y in [1 + 1e-13, 1.5]`).
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(
            make_proto(0.0, 10.0, 1.0 + 1e-13, 1.5, 1e-6));
    ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    const auto& ct = wrapper.constraints(0);
    EXPECT_LE(ct.lower_bound(), 1.0 - (1.0 + 1e-13));
    EXPECT_DOUBLE_EQ(ct.upper_bound(), 0.0);
    EXPECT_GE(ct.lower_bound() - ct.tolerance(), -1e-6);
  }
  // 2) Nearest integer is k_hi = 1 (`y in [0.5, 1 - 1e-13]`).
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(
            make_proto(0.0, 10.0, 0.5, 1.0 - 1e-13, 1e-6));
    ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    const auto& ct = wrapper.constraints(0);
    EXPECT_DOUBLE_EQ(ct.lower_bound(), 0.0);
    EXPECT_GE(ct.upper_bound(), 1.0 - (1.0 - 1e-13));
    EXPECT_LE(ct.upper_bound() + ct.tolerance(), 1e-6);
  }
  // 3) Neither bracketing integer (`k_lo = 0`, `k_hi = 1`) is reachable within
  // `tol = 1e-6` (`y in [0.4, 0.6]`) -> proven infeasible.
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(
            make_proto(0.0, 10.0, 0.4, 0.6, 1e-6));
    EXPECT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kInfeasible);
  }
  // 4) `x` integer in `[1, 10]` and `y` in `[1e-13, 0.5]` -> `raw_lb = 1 >
  // raw_ub = 0.5`, gap 0.5 exceeds `tol = 1e-6` -> proven infeasible.
  {
    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(
            make_proto(1.0, 10.0, 1e-13, 0.5, 1e-6));
    EXPECT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kInfeasible);
  }
}

TEST(SubstituteExactEquivalentVariablesTest,
     SubstitutesSingleLockContinuousChainAndUpdatesHint) {
  // Chain: b >= a, c >= b, d >= c (with positive objectives and only upper
  // locks elsewhere), all collapse onto a.
  const std::string linear_program_str =
      "min: a + b + c + d;"
      "b - a >= 0;"
      "c - b >= 0;"
      "d - c >= 0;"
      "d + e <= 2;"
      "a + e >= 0.5;"
      "0 <= a <= 1;"
      "0 <= b <= 1;"
      "0 <= c <= 1;"
      "0 <= d <= 1;"
      "0 <= e <= 1;"
      "int a, e;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  // Hint only d = 1.0; should propagate back to a = 1.0 and zero out d.
  model_proto.mutable_solution_hint()->add_var_index(3);
  model_proto.mutable_solution_hint()->add_var_value(1.0);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  VariableSubstitutionPostsolve postsolve;
  ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substitutions(), 3);
  EXPECT_DOUBLE_EQ(wrapper.variables(0).objective_coefficient(), 4.0);

  ASSERT_TRUE(wrapper.has_solution_hint());
  std::vector<double> hinted(wrapper.num_variables(), -1.0);
  for (int i = 0; i < wrapper.solution_hint().vars_size(); ++i) {
    hinted[wrapper.solution_hint().vars(i)] = wrapper.solution_hint().values(i);
  }
  EXPECT_DOUBLE_EQ(hinted[0], 1.0);
  EXPECT_DOUBLE_EQ(hinted[2], 0.0);
  EXPECT_DOUBLE_EQ(hinted[3], 0.0);

  std::vector<double> solution = {1.0, 0.0, 0.0, 0.0, 0.0};
  postsolve.Postsolve(absl::MakeSpan(solution));
  EXPECT_THAT(solution, ElementsAre(1.0, 1.0, 1.0, 1.0, 0.0));
}

TEST(SubstituteExactEquivalentVariablesTest,
     SkipsIneligibleSingleLockAndRespectsDualGuard) {
  // v_tight has [0.2, 0.8] which does NOT cover u in [0, 1].
  // v_int is integer so not single-lock substituted.
  // v_enf has its blocking constraint enforced.
  const std::string linear_program_str =
      "min: u + v_tight + v_int + v_enf - w;"
      "v_tight - u >= 0;"
      "v_int - u >= 0;"
      "v_enf - u >= 0;"
      "v_tight + v_int + v_enf + w <= 3;"
      "u + w >= 0.5;"
      "0 <= u <= 1;"
      "0.2 <= v_tight <= 0.8;"
      "0 <= v_int <= 1;"
      "0 <= v_enf <= 1;"
      "0 <= w <= 1;"
      "0 <= e <= 1;"
      "int u, v_int, e;";
  LinearProgram linear_program;
  ASSERT_TRUE(ParseLp(linear_program_str, &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MipModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  sat::AddEnforcement(5, 1, wrapper.mutable_constraints(2));

  VariableSubstitutionPostsolve postsolve;
  ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
            MipPresolveStatus::kUnchanged);
  EXPECT_TRUE(postsolve.empty());

  // With allow_dual_reductions = false, single-lock inequality is skipped.
  LinearProgram simple_lp;
  ASSERT_TRUE(ParseLp(
      "min: x + y; y - x >= 0; y <= 1; 0 <= x <= 1; 0 <= y <= 1;", &simple_lp));
  MPModelProto simple_mp;
  glop::LinearProgramToMPModelProto(simple_lp, &simple_mp);
  sat::MipModelProtoWrapper simple_wrapper(std::move(simple_mp), nullptr);
  ASSERT_EQ(SubstituteExactEquivalentVariables(&simple_wrapper, &postsolve,
                                               /*logger=*/nullptr,
                                               /*allow_dual_reductions=*/false),
            MipPresolveStatus::kUnchanged);
  EXPECT_TRUE(postsolve.empty());
}

TEST(SubstituteExactEquivalentVariablesTest,
     PreservesContradictoryCycleAndExcludesInexactMembers) {
  // 1) Contradictory sign cycle: v0 == v1, v1 == v2, v2 == -v0 forces all to 0.
  // The closing row must become `+/-2 * root == 0` (not cleared).
  {
    sat::MipModelProto proto;
    for (int i = 0; i < 3; ++i) {
      auto* v = proto.add_variables();
      v->set_lower_bound(-5.0);
      v->set_upper_bound(5.0);
    }
    auto add_eq = [&](int a, double ca, int b, double cb) {
      auto* ct = proto.add_constraints();
      ct->add_vars(a);
      ct->add_coeffs(ca);
      ct->add_vars(b);
      ct->add_coeffs(cb);
      ct->set_lower_bound(0.0);
      ct->set_upper_bound(0.0);
    };
    add_eq(0, 1.0, 1, -1.0);
    add_eq(1, 1.0, 2, -1.0);
    add_eq(2, 1.0, 0, 1.0);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    VariableSubstitutionPostsolve postsolve;
    ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substitutions(), 2);
    // Two equality rows are cleared and the closing cycle row retains a single
    // non-zero term `+/-2 * root == 0`.
    int nonempty_rows = 0;
    for (int r = 0; r < wrapper.num_constraints(); ++r) {
      const auto& ct = wrapper.constraints(r);
      if (ct.vars().empty()) continue;
      ++nonempty_rows;
      ASSERT_EQ(ct.vars().size(), 1);
      EXPECT_DOUBLE_EQ(std::abs(ct.coeffs(0)), 2.0);
      EXPECT_DOUBLE_EQ(ct.lower_bound(), 0.0);
      EXPECT_DOUBLE_EQ(ct.upper_bound(), 0.0);
    }
    EXPECT_EQ(nonempty_rows, 1);
  }

  // 2) Inexact coefficient sum skips only the conflicting component while
  // unrelated exact classes still substitute cleanly.
  {
    sat::MipModelProto proto;
    for (int i = 0; i < 4; ++i) {
      auto* v = proto.add_variables();
      v->set_lower_bound(0.0);
      v->set_upper_bound(10.0);
      if (i == 0 || i == 2) v->set_is_integer(true);
    }
    auto add_row = [&](std::initializer_list<int> vars,
                       std::initializer_list<double> coeffs, double lb,
                       double ub) {
      auto* ct = proto.add_constraints();
      for (int v : vars) ct->add_vars(v);
      for (double c : coeffs) ct->add_coeffs(c);
      ct->set_lower_bound(lb);
      ct->set_upper_bound(ub);
    };
    // Class {v0, v1} has inexact sum `1e16 + 1.0` -> skipped.
    add_row({0, 1}, {1.0, -1.0}, 0.0, 0.0);
    add_row({0, 1}, {1e16, 1.0}, -kInfinity, 1e16);
    // Unrelated class {v2, v3} -> substituted.
    add_row({2, 3}, {1.0, -1.0}, 0.0, 0.0);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    VariableSubstitutionPostsolve postsolve;
    ASSERT_EQ(SubstituteExactEquivalentVariables(&wrapper, &postsolve),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substitutions(), 1);
    EXPECT_THAT(wrapper.constraints(0).vars(),
                ::testing::UnorderedElementsAre(0, 1));
    EXPECT_THAT(wrapper.constraints(1).vars(),
                ::testing::UnorderedElementsAre(0, 1));
    EXPECT_TRUE(wrapper.constraints(2).vars().empty());
  }

  // 3) Single-lock substitution skips targets with inverted bounds within
  // tolerance so hint clamping never sees `lower_bound > upper_bound`.
  {
    sat::MipModelProto proto;
    auto* x = proto.add_variables();
    x->set_lower_bound(0.0);
    x->set_upper_bound(2.0);
    x->set_objective_coefficient(1.0);
    auto* y = proto.add_variables();
    y->set_lower_bound(1.0 + 1e-13);
    y->set_upper_bound(1.0);
    auto* ct = proto.add_constraints();
    ct->add_vars(0);
    ct->add_coeffs(1.0);
    ct->add_vars(1);
    ct->add_coeffs(-1.0);
    ct->set_lower_bound(0.0);
    ct->set_upper_bound(kInfinity);
    auto* hint = proto.mutable_solution_hint();
    hint->add_vars(0);
    hint->add_values(1.0);

    sat::MipModelProtoWrapper wrapper =
        sat::MipModelProtoWrapper::FromMipModelProto(std::move(proto));
    VariableSubstitutionPostsolve postsolve;
    ASSERT_EQ(SubstituteExactEquivalentVariables(
                  &wrapper, &postsolve, /*logger=*/nullptr,
                  /*allow_dual_reductions=*/true),
              MipPresolveStatus::kUnchanged);
    EXPECT_TRUE(postsolve.empty());
  }
}

TEST(ExactPresolveTest, ReportsReducedWhenOnlyDuplicateColumnsMerge) {
  // Two continuous duplicate columns `x` and `y` in two non-redundant rows so
  // no earlier pass in `ExactPresolve()` makes progress; only
  // `MergeExactDuplicateColumns()` reduces the model.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: 1.0
          is_integer: true
        }
        constraints {
          vars: [ 0, 1, 2 ]
          coeffs: [ 1.0, 1.0, 2.0 ]
          lower_bound: 2.0
        }
        constraints {
          vars: [ 0, 1, 2 ]
          coeffs: [ 1.0, 1.0, -2.0 ]
          upper_bound: 0.0
        }
      )pb"));
  MipPostsolveChain chain;
  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  EXPECT_EQ(
      ExactPresolve(params, &wrapper, &chain, /*max_objective_error=*/0.0),
      MipPresolveStatus::kReduced);
  EXPECT_EQ(chain.num_steps(), 1);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 2.0);
  // Running again makes no further progress.
  EXPECT_EQ(
      ExactPresolve(params, &wrapper, &chain, /*max_objective_error=*/0.0),
      MipPresolveStatus::kUnchanged);
}

TEST(ExactPresolveTest, RemovesNearZeroTermsWithinToleranceBeforeSingletons) {
  // Row 0 (`x + 1e-7 * y >= 2`, `tolerance = 1e-6`) drops `1e-7 * y` first,
  // turning into a singleton row on `x` that `PresolveSingletons()` folds into
  // `x`'s lower bound. Row 1 (`3 <= x + z + 1e-7 * y <= 8`, `tolerance = 1e-6`)
  // drops `1e-7 * y`, relaxes both bounds outward, and spends exact tolerance.
  // Row 2 (`tolerance = 0`) keeps `1e-7 * y` intact, and Row 3 (`tolerance =
  // 0`) keeps its tiny `-1e-17` bound intact. Tiny variable bound `1e-17` and
  // tiny objective coefficient `1e-7` are also preserved.
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 10.0
          objective_coefficient: 1.0
          name: "x"
        }
        variables {
          lower_bound: -1.0
          upper_bound: 1.0
          objective_coefficient: 1e-7
          name: "y"
        }
        variables {
          lower_bound: 1e-17
          upper_bound: 10.0
          objective_coefficient: 1.0
          name: "z"
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1e-7 ]
          lower_bound: 2.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 0, 2, 1 ]
          coeffs: [ 1.0, 1.0, 1e-7 ]
          lower_bound: 3.0
          upper_bound: 8.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 0, 2, 1 ]
          coeffs: [ 1.0, -1.0, 1e-7 ]
          upper_bound: 4.0
          tolerance: 0.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: -1e-17
          upper_bound: 5.0
          tolerance: 0.0
        }
      )pb"));

  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_mip_presolve_restrict_bounds(false);
  MipPostsolveChain chain;
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(chain.empty());

  // Row 0 became a singleton row and tightened `x >= 2 - 1e-7` (rounded down).
  const double expected_x_lb =
      TightSum().Add(2.0).AddProd(-1e-7, 1.0).TightLowerBound();
  EXPECT_EQ(wrapper.variables(0).lower_bound(), expected_x_lb);
  EXPECT_EQ(wrapper.variables(1).objective_coefficient(), 1e-7);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 1e-17);

  ASSERT_EQ(wrapper.num_constraints(), 3);
  const sat::EnforcedLinearConstraintProto& ct0 = wrapper.constraints(0);
  EXPECT_THAT(ct0.vars(), ElementsAre(0, 2));
  EXPECT_THAT(ct0.coeffs(), ElementsAre(1.0, 1.0));
  EXPECT_EQ(ct0.lower_bound(),
            TightSum().Add(3.0).AddProd(-1e-7, 1.0).TightLowerBound());
  EXPECT_EQ(ct0.upper_bound(),
            TightSum().Add(8.0).AddProd(-1e-7, -1.0).TightUpperBound());
  EXPECT_GE(ct0.tolerance(), 0.0);
  EXPECT_LE(ct0.tolerance(), 8e-7);
  EXPECT_TRUE(TightSum()
                  .Add(ct0.lower_bound())
                  .Add(-ct0.tolerance())
                  .AddProd(1e-7, -1.0)
                  .Add(-3.0)
                  .Add(1e-6) >= 0.0);
  EXPECT_TRUE(TightSum()
                  .Add(ct0.upper_bound())
                  .Add(ct0.tolerance())
                  .AddProd(1e-7, 1.0)
                  .Add(-8.0)
                  .Add(-1e-6) <= 0.0);

  // Zero-tolerance rows keep their near-zero term and tiny bound intact.
  EXPECT_THAT(wrapper.constraints(1).vars(), ElementsAre(0, 2, 1));
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 0.0);
  EXPECT_EQ(wrapper.constraints(2).lower_bound(), -1e-17);
  EXPECT_EQ(wrapper.constraints(2).tolerance(), 0.0);
}

TEST(ExactPresolveTest, RemovesNearZeroTermsWhenKeepingAllFeasibleSolutions) {
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        variables { lower_bound: -1.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1e-7 ]
          lower_bound: 1.0
          upper_bound: 3.0
          tolerance: 1e-6
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1e-7 ]
          upper_bound: 4.0
          tolerance: 0.0
        }
      )pb"));

  sat::SatParameters params;
  params.set_mip_tight_precision(0.0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  MipPostsolveChain chain;
  ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(chain.empty());
  ASSERT_EQ(wrapper.num_constraints(), 2);

  const sat::EnforcedLinearConstraintProto& ct0 = wrapper.constraints(0);
  EXPECT_THAT(ct0.vars(), ElementsAre(0));
  EXPECT_GE(ct0.tolerance(), 0.0);
  EXPECT_LE(ct0.tolerance(), 8e-7);
  EXPECT_TRUE(TightSum()
                  .Add(ct0.lower_bound())
                  .Add(-ct0.tolerance())
                  .AddProd(1e-7, -1.0)
                  .Add(-1.0)
                  .Add(1e-6) >= 0.0);
  EXPECT_TRUE(TightSum()
                  .Add(ct0.upper_bound())
                  .Add(ct0.tolerance())
                  .AddProd(1e-7, 1.0)
                  .Add(-3.0)
                  .Add(-1e-6) <= 0.0);

  EXPECT_THAT(wrapper.constraints(1).vars(), ElementsAre(0, 1));
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 0.0);
}

TEST(ExactPresolveTest, HandlesCrossingVariableBoundsWithNearZeroTerms) {
  // `RemoveNearZeroConstraintTerms()` runs before
  // `PresolveTrivialConstraints()` and must skip crossing variable bounds
  // without crashing so `PresolveTrivialConstraints()` reports infeasibility
  // cleanly.
  const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 10.0 }
    variables { lower_bound: 1.000000001 upper_bound: 1.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1e-7 ]
      lower_bound: 1.0
      upper_bound: 5.0
      tolerance: 1e-6
    }
  )pb");
  sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  sat::SatParameters params;
  MipPostsolveChain chain;
  EXPECT_EQ(ExactPresolve(params, &wrapper, &chain,
                          /*max_objective_error=*/0.0),
            MipPresolveStatus::kInfeasible);
}

TEST(ExactPresolveTest,
     RepairsLocalInfeasibilityWithinConstraintToleranceWhenTightPrecisionZero) {
  // Singleton-row conflict `x >= 1 + 5e-7` with `x in [0, 1]` and
  // `mip_tight_precision = 0.0`: repaired when `ct.tolerance() = 1e-6`, still
  // proven infeasible when `ct.tolerance() = 0.0`.
  {
    const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
      variables { lower_bound: 0.0 upper_bound: 1.0 }
      constraints {
        vars: [ 0 ]
        coeffs: [ 1.0 ]
        lower_bound: 1.0000005
        tolerance: 1e-6
      }
    )pb");
    sat::SatParameters params;
    params.set_mip_tight_precision(0.0);
    {
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(proto);
      MipPostsolveChain chain;
      ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                              /*max_objective_error=*/0.0),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(wrapper.num_constraints(), 0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 1.0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 1.0);
    }
    {
      sat::MipModelProto exact_proto = proto;
      exact_proto.mutable_constraints(0)->set_tolerance(0.0);
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(exact_proto);
      MipPostsolveChain chain;
      EXPECT_EQ(ExactPresolve(params, &wrapper, &chain,
                              /*max_objective_error=*/0.0),
                MipPresolveStatus::kInfeasible);
    }
  }

  // Conflicting duplicate rows `x + y >= 5 + 5e-7` and `x + y <= 5` with
  // `mip_tight_precision = 0.0`: repaired when `ct.tolerance() = 1e-6`, still
  // proven infeasible when `ct.tolerance() = 0.0`.
  {
    const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
      variables { lower_bound: 0.0 upper_bound: 10.0 }
      variables { lower_bound: 0.0 upper_bound: 10.0 }
      constraints {
        vars: [ 0, 1 ]
        coeffs: [ 1.0, 1.0 ]
        lower_bound: 5.0000005
        tolerance: 1e-6
      }
      constraints {
        vars: [ 0, 1 ]
        coeffs: [ 1.0, 1.0 ]
        upper_bound: 5.0
        tolerance: 1e-6
      }
    )pb");
    sat::SatParameters params;
    params.set_mip_tight_precision(0.0);
    params.set_keep_all_feasible_solutions_in_presolve(true);
    {
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(proto);
      MipPostsolveChain chain;
      ASSERT_EQ(ExactPresolve(params, &wrapper, &chain,
                              /*max_objective_error=*/0.0),
                MipPresolveStatus::kReduced);
      ASSERT_EQ(wrapper.num_constraints(), 2);
      EXPECT_DOUBLE_EQ(wrapper.constraints(0).lower_bound(),
                       wrapper.constraints(0).upper_bound());
      EXPECT_TRUE(wrapper.constraints(1).vars().empty());
    }
    {
      sat::MipModelProto exact_proto = proto;
      exact_proto.mutable_constraints(0)->set_tolerance(0.0);
      exact_proto.mutable_constraints(1)->set_tolerance(0.0);
      sat::MipModelProtoWrapper wrapper =
          sat::MipModelProtoWrapper::FromMipModelProto(exact_proto);
      MipPostsolveChain chain;
      EXPECT_EQ(ExactPresolve(params, &wrapper, &chain,
                              /*max_objective_error=*/0.0),
                MipPresolveStatus::kInfeasible);
    }
  }
}

}  // namespace
}  // namespace operations_research
