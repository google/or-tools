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
#include <limits>
#include <memory>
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
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_parser.h"
#include "ortools/lp_data/lp_test_utils.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/proto_utils.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/full_precision_inequalities.h"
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
MPModelProto ToMPModelProto(const sat::MPModelProtoWrapper& wrapper) {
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  for (int c = 0; c < wrapper.num_constraints(); ++c) {
    wrapper.mutable_constraints(c)->set_tolerance(integer_solution_tolerance);
  }
  EXPECT_TRUE(MakeBoundsInteger(integer_solution_tolerance,
                                integer_solution_tolerance, &wrapper));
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
      "0 <= x3 <= 1;"
      "x4 = 1;"
      "-1 <= x5 <= 0;"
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_FALSE(MakeBoundsInteger(/*variable_tolerance=*/1e-6,
                                 /*constraint_tolerance=*/1e-6, &wrapper));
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-6);
  EXPECT_FALSE(MakeBoundsInteger(/*variable_tolerance=*/1e-6,
                                 /*constraint_tolerance=*/1e-6, &wrapper));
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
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

  ASSERT_TRUE(MakeBoundsInteger(/*variable_tolerance=*/1e-3,
                                /*constraint_tolerance=*/1e-3, &wrapper));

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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-6);

  // Unconditional crossing integer bounds prove infeasibility.
  sat::MPModelProtoWrapper unconditional = wrapper;
  EXPECT_FALSE(MakeBoundsInteger(/*variable_tolerance=*/1e-6,
                                 /*constraint_tolerance=*/1e-6,
                                 &unconditional));

  // Enforced crossing integer bounds leave the row and its tolerance untouched.
  sat::AddEnforcement(0, 1, wrapper.mutable_constraints(0));
  EXPECT_TRUE(MakeBoundsInteger(/*variable_tolerance=*/1e-6,
                                /*constraint_tolerance=*/1e-6, &wrapper));
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 0.5);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 0.8);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-6);
}

TEST(IntegerBoundsPreprocessorTest,
     MakeBoundsIntegerZeroTolerancesNeverRelaxOrSpend) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 <= 1.999;"
              "1e-3 <= x2 <= 1.999;"
              "1e-3 <= x1 + x2 <= 3.999;"
              "int x1, x2",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-3);

  ASSERT_TRUE(MakeBoundsInteger(/*variable_tolerance=*/0.0,
                                /*constraint_tolerance=*/0.0, &wrapper));
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-3);

  // Even with positive row tolerance, zero constraint tolerance tightens
  // strictly inward and detects infeasibility.
  LinearProgram infeasible_lp;
  ASSERT_TRUE(
      ParseLp("1e-3 <= x1 + x2 <= 0.999;"
              "int x1, x2",
              &infeasible_lp));
  MPModelProto infeasible_proto;
  glop::LinearProgramToMPModelProto(infeasible_lp, &infeasible_proto);
  sat::MPModelProtoWrapper infeasible_wrapper(std::move(infeasible_proto),
                                              nullptr);
  infeasible_wrapper.mutable_constraints(0)->set_tolerance(1e-3);
  EXPECT_FALSE(MakeBoundsInteger(/*variable_tolerance=*/0.0,
                                 /*constraint_tolerance=*/0.0,
                                 &infeasible_wrapper));
}

TEST(IntegerBoundsPreprocessorTest,
     MakeBoundsIntegerUsesSeparateConstraintToleranceAndBudget) {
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  wrapper.mutable_constraints(0)->set_tolerance(1e-3);
  wrapper.mutable_constraints(1)->set_tolerance(1e-3);
  wrapper.mutable_constraints(2)->set_tolerance(1e-6);

  ASSERT_TRUE(MakeBoundsInteger(/*variable_tolerance=*/1e-3,
                                /*constraint_tolerance=*/1e-6, &wrapper));

  // Variable x1 uses `variable_tolerance` (1e-3) and relaxes outward to 0.
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 2.0);

  // Row 0 is capped by `constraint_tolerance` (1e-6) < `ct.tolerance()` (1e-3),
  // so it tightens inward to 1 without spending its budget.
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-3);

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
  ASSERT_TRUE(MakeBoundsInteger(/*variable_tolerance=*/1e-3,
                                /*constraint_tolerance=*/1e-6, &wrapper));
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);
  ExpectLinearProgramMatches(linear_program, kOutputProgram);
}

TEST(BoundPropagationPreprocessorTest, ExactPresolveDualRestrictionOnIntegers) {
  // With a non-zero objective (min x), only the upper bound of x can tighten:
  // 2*x >= 5 is satisfied for x >= 2.5, so dual reasoning restricts the upper
  // bound of integer x to ceil(2.5) = 3 (not floor(2.5) = 2), leaving [0, 3].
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
    sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
    // Variables: x = 0, b = 1.
    sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));

    EXPECT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 3.0);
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
    sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
    sat::AddEnforcement(0, 1, wrapper.mutable_constraints(0));

    EXPECT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
    EXPECT_EQ(wrapper.variables(1).lower_bound(), 3.0);
    EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  }
}

TEST(BoundPropagationPreprocessorTest, ExactPresolveClearsTrivialConstraints) {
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: x = 0, y = 1, z = 2, b = 3.
  sat::AddEnforcement(3, 1, wrapper.mutable_constraints(2));
  wrapper.mutable_constraints(1)->set_tolerance(1e-5);

  ASSERT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
  // Primal propagation tightens ub(y) to 3 and dual reasoning raises lb(y) to
  // 3 - ub(x) = 1, giving y in [1, 3]. r_tighten remains active (max activity
  // 2 + 3 = 5 > 3), whereas using the exact z upper bound 0.101 (rather than
  // ceil(0.101) = 1), y + z <= 3.5 has max activity 3.101 <= 3.5 and becomes
  // trivial, as does the enforced constraint y + z >= 0.
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);
  for (const int c : {1, 2}) {
    SCOPED_TRACE(c);
    EXPECT_EQ(wrapper.constraints(c).lower_bound(), -kInfinity);
    EXPECT_EQ(wrapper.constraints(c).upper_bound(), kInfinity);
    EXPECT_THAT(wrapper.constraints(c).vars(), IsEmpty());
    EXPECT_THAT(wrapper.constraints(c).coeffs(), IsEmpty());
    EXPECT_THAT(wrapper.constraints(c).enforcement_vars(), IsEmpty());
  }
  EXPECT_EQ(wrapper.constraints(1).name(), "r_trivial");
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 1e-5);
  EXPECT_EQ(wrapper.constraints(2).name(), "r_enforced_trivial");

  // Both z and b are now unused and fixed by
  // ShiftToZeroAndMarkAsIntegerUnusedVariables().
  EXPECT_THAT(ShiftToZeroAndMarkAsIntegerUnusedVariables(sat::SatParameters(),
                                                         &wrapper),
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: b = 0, x = 1. Enforcing b == 0 => x <= 5 would block dual
  // restriction from decreasing b to 0 unless cleared at the start of
  // ExactPresolve().
  sat::AddEnforcement(0, 0, wrapper.mutable_constraints(0));

  ASSERT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
  EXPECT_THAT(wrapper.constraints(0).vars(), IsEmpty());
  EXPECT_THAT(wrapper.constraints(0).enforcement_vars(), IsEmpty());
  EXPECT_EQ(wrapper.constraints(0).name(), "r1");
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
}

TEST(ClearTrivialConstraintsTest, RelaxesSingleTrivialSideOfRangedConstraint) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0 <= x <= 3;"
              "0 <= y <= 3;"
              "r1: -1 <= x + y <= 5;"
              "r2: 1 <= x + y <= 10;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  ClearTrivialConstraints(&wrapper);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -kInfinity);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);

  EXPECT_EQ(wrapper.constraints(1).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.constraints(1).vars().size(), 2);
}

TEST(ClearTrivialConstraintsTest, KeepsConstraintSideWithUnboundedDirection) {
  LinearProgram linear_program;
  ASSERT_TRUE(
      ParseLp("0 <= x <= 5;"
              "w >= 0;"
              "r1: -1 <= x - w <= 10;",
              &linear_program));
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(linear_program, &model_proto);
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

  ClearTrivialConstraints(&wrapper);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), -1.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.constraints(0).vars().size(), 2);
}

TEST(ClearTrivialConstraintsTest, HandlesEnforcementOnFixedVariables) {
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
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

  ClearTrivialConstraints(&wrapper);
  // The literals b1 == 1 and b2 == 0 always hold and are removed.
  EXPECT_THAT(wrapper.constraints(0).enforcement_vars(), ElementsAre(3));
  EXPECT_THAT(wrapper.constraints(0).enforcement_values(), ElementsAre(1));
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 2.0);
  EXPECT_TRUE(wrapper.constraints(1).enforcement_vars().empty());
  EXPECT_EQ(wrapper.constraints(1).upper_bound(), 2.0);
  EXPECT_EQ(wrapper.constraints(1).vars().size(), 1);

  // The literals b2 == 1 and b3 == 2 can never hold.
  for (const int c : {2, 3}) {
    SCOPED_TRACE(c);
    EXPECT_EQ(wrapper.constraints(c).lower_bound(), -kInfinity);
    EXPECT_EQ(wrapper.constraints(c).upper_bound(), kInfinity);
    EXPECT_EQ(wrapper.constraints(c).vars().size(), 0);
    EXPECT_TRUE(wrapper.constraints(c).enforcement_vars().empty());
  }
}

TEST(ClearTrivialConstraintsTest,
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

  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(proto);
  ClearTrivialConstraints(&wrapper);

  for (const int c : {0, 1, 3, 6, 8}) {
    SCOPED_TRACE(c);
    EXPECT_EQ(wrapper.constraints(c).lower_bound(), -kInfinity);
    EXPECT_EQ(wrapper.constraints(c).upper_bound(), kInfinity);
    EXPECT_TRUE(wrapper.constraints(c).vars().empty());
    EXPECT_TRUE(wrapper.constraints(c).enforcement_vars().empty());
  }
  EXPECT_THAT(wrapper.constraints(2).enforcement_vars(), ElementsAre(3));
  EXPECT_THAT(wrapper.constraints(2).enforcement_values(),
              ElementsAre(kTwo53 + 1));
  EXPECT_EQ(wrapper.constraints(2).upper_bound(), 5.0);
  EXPECT_THAT(wrapper.constraints(4).enforcement_vars(), ElementsAre(5));
  EXPECT_THAT(wrapper.constraints(4).enforcement_values(),
              ElementsAre(-(kTwo53 + 1)));
  EXPECT_EQ(wrapper.constraints(4).upper_bound(), 5.0);
  for (const int c : {5, 7}) {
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  // Variables: x = 0, b = 1.
  ASSERT_EQ(wrapper.variables(1).name(), "b");
  sat::AddEnforcement(1, 1, wrapper.mutable_constraints(0));

  ASSERT_TRUE(ExactPresolve(sat::SatParameters(), &wrapper));
  // The enforcement b == 1 always holds, so the constraint is propagated.
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 3.0);
  EXPECT_TRUE(wrapper.constraints(0).enforcement_vars().empty());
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper),
              ElementsAre(2.0, -3.0, 3.0, 0.0));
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

  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper),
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  sat::AddEnforcement(0, 2, wrapper.mutable_constraints(0));
  sat::AddEnforcement(1, -2, wrapper.mutable_constraints(0));

  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper),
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper),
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  EXPECT_THAT(ShiftVariableBounds(IntegerShifts(), &wrapper), IsEmpty());
  glop::MPModelProtoToLinearProgram(ToMPModelProto(wrapper), &linear_program);
  ExpectLinearProgramMatches(linear_program, kLinearProgram);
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
  const std::vector<double> shifts = ShiftToZeroAndMarkAsIntegerUnusedVariables(
      sat::SatParameters(), &wrapper);
  EXPECT_THAT(shifts, ElementsAre(1.5, 4.25, 2.5, 0.0, 0.0));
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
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

  sat::MPModelProtoWrapper wrapper1(model_proto, nullptr);
  sat::SatParameters keep_all_params;
  keep_all_params.set_keep_all_feasible_solutions_in_presolve(true);
  EXPECT_TRUE(MergeExactDuplicateColumns(keep_all_params, &wrapper1).empty());

  sat::MPModelProtoWrapper wrapper2(std::move(model_proto), nullptr);
  sat::SatParameters enum_params;
  enum_params.set_enumerate_all_solutions(true);
  EXPECT_TRUE(MergeExactDuplicateColumns(enum_params, &wrapper2).empty());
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

  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);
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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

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
  sat::MPModelProtoWrapper wrapper(std::move(model_proto), nullptr);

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

TEST(PresolveSingletonsTest, FoldsExactSingletonRowsAndDeletesThem) {
  // Make the kept 2-term row two-sided so zero-cost singleton-column
  // elimination leaves it intact.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -10.0 upper_bound: 10.0 }
        variables { lower_bound: -10.0 upper_bound: 10.0 }
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 2.0 ]
          lower_bound: -4.0
          upper_bound: 6.0
        }
        constraints {
          vars: [ 1 ]
          coeffs: [ -4.0 ]
          lower_bound: 2.0
        }
        constraints {
          vars: [ 0, 2 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 0.0
          upper_bound: 5.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: -2.0 upper_bound: 3.0 }
                variables { lower_bound: -10.0 upper_bound: -0.5 }
                variables { lower_bound: 0.0 upper_bound: 10.0 }
                constraints {
                  vars: [ 0, 2 ]
                  coeffs: [ 1.0, 1.0 ]
                  lower_bound: 0.0
                  upper_bound: 5.0
                }
              )pb"));
}

TEST(PresolveSingletonsTest, KeepsWeakerRowBoundsButDeletesTheRow) {
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: -5.0
          upper_bound: 5.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 0.0 upper_bound: 1.0 }
              )pb"));
}

TEST(PresolveSingletonsTest,
     InexactContinuousBoundTightensButKeepsRowWithoutTolerance) {
  // `3 * x <= 1` has the non-representable implied bound `1 / 3`; the nearest
  // double is below `1 / 3`, so `ExactQuotientUb(1, 3)` equals its upward
  // neighbor `FastStepUp(1.0 / 3.0)`, which does not make the row redundant
  // without tolerance. Symmetrically, `5 * y >= 1` has `1 / 5` rounding up, so
  // `ExactQuotientLb(1, 5)` equals `FastStepDown(1.0 / 5.0)`. Non-zero costs
  // blocked by each row's finite bound prevent singleton-column elimination.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: -1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          upper_bound: 1.0
        }
        constraints {
          vars: [ 1 ]
          coeffs: [ 5.0 ]
          lower_bound: 1.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), FastStepUp(1.0 / 3.0));
  EXPECT_EQ(wrapper.variables(0).upper_bound(), ExactQuotientUb(1.0, 3.0));
  EXPECT_EQ(wrapper.variables(1).lower_bound(), FastStepDown(1.0 / 5.0));
  EXPECT_EQ(wrapper.variables(1).lower_bound(), ExactQuotientLb(1.0, 5.0));
  ASSERT_EQ(wrapper.num_constraints(), 2);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 0.0);
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 0.0);
}

TEST(PresolveSingletonsTest,
     InexactContinuousBoundIsDeletedOnlyWhenToleranceCoversExcess) {
  const double certified_ub = FastStepUp(1.0 / 3.0);
  const double exact_violation =
      TightSum().AddProd(3.0, certified_ub).Add(-1.0).TightUpperBound();
  const double insufficient_tol = FastStepDown(exact_violation);

  // Give `x0` a negative cost blocked by `3 * x0 <= 1` so singleton-column
  // elimination does not drop the kept row.
  sat::MPModelProtoWrapper kept =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: -1.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          upper_bound: 1.0
        }
      )pb"));
  kept.mutable_constraints(0)->set_tolerance(insufficient_tol);
  EXPECT_EQ(PresolveSingletons(&kept), MipPresolveStatus::kReduced);
  EXPECT_EQ(kept.variables(0).upper_bound(), certified_ub);
  ASSERT_EQ(kept.num_constraints(), 1);
  EXPECT_EQ(kept.constraints(0).tolerance(), insufficient_tol);

  sat::MPModelProtoWrapper deleted =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1.0
          objective_coefficient: -1.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          upper_bound: 1.0
          tolerance: 1e-9
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&deleted), MipPresolveStatus::kReduced);
  EXPECT_EQ(deleted.variables(0).upper_bound(), certified_ub);
  EXPECT_EQ(deleted.num_constraints(), 0);
}

TEST(PresolveSingletonsTest, RoundsIntegerImpliedBoundsExactly) {
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -10.0 upper_bound: 10.0 is_integer: true }
        variables { lower_bound: -10.0 upper_bound: 10.0 is_integer: true }
        # `3 * x in [1, 8]` <=> `x in {1, 2}` for integer `x`.
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          lower_bound: 1.0
          upper_bound: 8.0
        }
        # `-2 * y >= 3` <=> `y <= -2` for integer `y`.
        constraints {
          vars: [ 1 ]
          coeffs: [ -2.0 ]
          lower_bound: 3.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(
      wrapper.proto(), EqualsProto(R"pb(
        variables { lower_bound: 1.0 upper_bound: 2.0 is_integer: true }
        variables { lower_bound: -10.0 upper_bound: -2.0 is_integer: true }
      )pb"));
}

TEST(PresolveSingletonsTest, IntegerBoundMakesFractionalSideRedundant) {
  // `3 * x <= 1` for integer `x` gives `x <= 0`, and `3 * 0 <= 1` holds, so the
  // row is deleted even with zero tolerance.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -5.0 upper_bound: 5.0 is_integer: true }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          upper_bound: 1.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(
      wrapper.proto(), EqualsProto(R"pb(
        variables { lower_bound: -5.0 upper_bound: 0.0 is_integer: true }
      )pb"));
}

TEST(PresolveSingletonsTest, DetectsCrossingBounds) {
  sat::MPModelProtoWrapper continuous =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: 2.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&continuous), MipPresolveStatus::kInfeasible);

  sat::MPModelProtoWrapper integer_gap =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: -5.0 upper_bound: 5.0 is_integer: true }
        constraints {
          vars: [ 0 ]
          coeffs: [ 4.0 ]
          lower_bound: 1.0
          upper_bound: 3.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&integer_gap), MipPresolveStatus::kInfeasible);

  sat::MPModelProtoWrapper crossing_row =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {}
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: 1.0
          upper_bound: 0.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&crossing_row), MipPresolveStatus::kInfeasible);
}

TEST(PresolveSingletonsTest, ExactIntegerRoundingTighterThanFloatDivision) {
  // For `coeff = 1 + 2^-52` and `rhs = 3 + 2^-50`, exact `3 * coeff = 3 + 3 *
  // 2^-52 < rhs`, so `rhs / coeff` lies strictly above `3` and exact `ceil` is
  // `4` (and `-rhs / coeff` lies strictly below `-3`, so exact `floor` is
  // `-4`). IEEE-754 division `rhs / coeff` rounds down to `3.0` (`-3.0`), so
  // `std::ceil(ExactQuotientUb)` / `std::floor(ExactQuotientLb)` is 1 tighter
  // than `std::ceil(rhs / coeff)` / `std::floor(-rhs / coeff)` and makes both
  // rows redundant even with zero tolerance.
  const double coeff = 1.0 + std::ldexp(1.0, -52);
  const double rhs = 3.0 + std::ldexp(1.0, -50);
  ASSERT_EQ(rhs / coeff, 3.0);
  ASSERT_EQ(-rhs / coeff, -3.0);

  sat::MipModelProto proto;
  auto* x = proto.add_variables();
  x->set_lower_bound(-10.0);
  x->set_upper_bound(10.0);
  x->set_is_integer(true);
  auto* y = proto.add_variables();
  y->set_lower_bound(-10.0);
  y->set_upper_bound(10.0);
  y->set_is_integer(true);

  auto* ct0 = proto.add_constraints();
  ct0->add_vars(0);
  ct0->add_coeffs(coeff);
  ct0->set_lower_bound(rhs);

  auto* ct1 = proto.add_constraints();
  ct1->add_vars(1);
  ct1->add_coeffs(coeff);
  ct1->set_upper_bound(-rhs);

  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(proto);
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 4.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), -4.0);
  EXPECT_EQ(wrapper.num_constraints(), 0);
}

TEST(PresolveSingletonsTest, LargeIntegerImpliedBoundDoesNotCutNonDoubleInt) {
  // When `|rhs / coeff| > 2^53`, consecutive doubles differ by `>= 2` and
  // non-double integers lie strictly between `q_lb` and `q_ub`:
  // - `3 * x0 >= 3 * 2^54 + 8` (`q = 2^54 + 8/3`, valid integer `2^54 + 3`):
  //   must not tighten to `q_ub = 2^54 + 4`.
  // - `3 * x1 <= 3 * 2^53 + 4` (`q = 2^53 + 4/3`, valid integer `2^53 + 1`):
  //   must not tighten to `q_lb = 2^53`.
  // - `3 * x2 >= -(3 * 2^53 + 4)` (`q = -2^53 - 4/3`, valid integer
  //   `-2^53 - 1`): must not tighten to `q_ub = -2^53`.
  const double two_53 = std::ldexp(1.0, 53);
  const double two_54 = std::ldexp(1.0, 54);
  const double rhs0 = 3.0 * two_54 + 8.0;
  const double rhs1 = 3.0 * two_53 + 4.0;
  const double rhs2 = -(3.0 * two_53 + 4.0);

  sat::MipModelProto proto;
  for (int i = 0; i < 3; ++i) {
    proto.add_variables()->set_is_integer(true);
  }
  auto* ct0 = proto.add_constraints();
  ct0->add_vars(0);
  ct0->add_coeffs(3.0);
  ct0->set_lower_bound(rhs0);

  auto* ct1 = proto.add_constraints();
  ct1->add_vars(1);
  ct1->add_coeffs(3.0);
  ct1->set_upper_bound(rhs1);

  auto* ct2 = proto.add_constraints();
  ct2->add_vars(2);
  ct2->add_coeffs(3.0);
  ct2->set_lower_bound(rhs2);

  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(proto);
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), two_54);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), two_53 + 2.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), -two_53 - 2.0);
  EXPECT_EQ(wrapper.num_constraints(), 3);
}

TEST(PresolveSingletonsTest, OverflowingImpliedBoundIsNotInfeasible) {
  // `1e-300 * x0 >= 1e300` has `QuotientBounds = {DBL_MAX, +inf}`, so `x0`'s
  // lower bound tightens to `DBL_MAX` while keeping the row (it is satisfiable
  // by a huge rational `x0`). `1e-300 * x1 <= 1e300` and `1e-300 * x2 >=
  // -1e300` yield infinite outward bounds and are skipped (keeping their rows).
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {}
        variables {}
        variables {}
        constraints {
          vars: [ 0 ]
          coeffs: [ 1e-300 ]
          lower_bound: 1e300
          tolerance: 1e-6
        }
        constraints {
          vars: [ 1 ]
          coeffs: [ 1e-300 ]
          upper_bound: 1e300
          tolerance: 1e-6
        }
        constraints {
          vars: [ 2 ]
          coeffs: [ 1e-300 ]
          lower_bound: -1e300
          tolerance: 1e-6
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 3);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-6);
  EXPECT_EQ(wrapper.variables(0).lower_bound(),
            std::numeric_limits<double>::max());
  EXPECT_EQ(wrapper.variables(1).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), -kInfinity);
}

TEST(PresolveSingletonsTest, SkipsEnforcedZeroCoefficientAndLongerRows) {
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 10.0 }
    variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
    constraints {
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      upper_bound: 5.0
      enforcement_vars: [ 1 ]
      enforcement_values: [ 1 ]
    }
    constraints {
      vars: [ 0 ]
      coeffs: [ 0.0 ]
      upper_bound: 5.0
    }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      upper_bound: 5.0
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveSingletonsTest, FreeSingletonRowIsDeleted) {
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 7.0 ]
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_constraints(), 0);
}

TEST(PresolveSingletonsTest, MultipleRowsOnSameVariableAccumulate) {
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {}
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          lower_bound: 1.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          upper_bound: 4.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 0.5 ]
          lower_bound: 1.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 2.0 upper_bound: 4.0 }
              )pb"));
}

// Evaluates `(offset + sum_j c_j * x_j) * scaling` in exact `TightSum`
// arithmetic for test assertions.
double ExactUserObjective(const sat::MipModelProto& model,
                          absl::Span<const double> x) {
  CHECK_EQ(x.size(), model.variables_size());
  TightSum inner;
  inner.Add(model.objective_offset());
  for (int j = 0; j < model.variables_size(); ++j) {
    inner.AddProd(model.variables(j).objective_coefficient(), x[j]);
  }
  const auto [lo, hi] = inner.TightBounds();
  CHECK_EQ(lo, hi);
  return lo * model.objective_scaling();
}

// Returns whether `x` satisfies every variable bound, integrality requirement,
// and (unenforced) constraint of `model` exactly, ignoring tolerances.
bool IsExactlyFeasible(const sat::MipModelProto& model,
                       absl::Span<const double> x) {
  CHECK_EQ(x.size(), model.variables_size());
  for (int j = 0; j < model.variables_size(); ++j) {
    const sat::MipVariableProto& var = model.variables(j);
    if (x[j] < var.lower_bound() || x[j] > var.upper_bound()) return false;
    if (var.is_integer() && x[j] != std::round(x[j])) return false;
  }
  for (const sat::EnforcedLinearConstraintProto& ct : model.constraints()) {
    CHECK(ct.enforcement_vars().empty());
    TightSum activity;
    for (int k = 0; k < ct.vars_size(); ++k) {
      activity.AddProd(ct.coeffs(k), x[ct.vars(k)]);
    }
    const auto [lo, hi] = activity.TightBounds();
    if (lo < ct.lower_bound() || hi > ct.upper_bound()) return false;
  }
  return true;
}

// Returns an optimal point of `model`, which must have no constraints: each
// variable is set to the bound minimizing its inner objective term (the finite
// lower bound, else the finite upper bound, else `0.0` for zero costs).
std::vector<double> BoxOptimalPoint(const sat::MipModelProto& model) {
  CHECK_EQ(model.constraints_size(), 0);
  std::vector<double> x;
  for (const sat::MipVariableProto& var : model.variables()) {
    const double cost = var.objective_coefficient();
    double value;
    if (cost > 0.0) {
      value = var.lower_bound();
    } else if (cost < 0.0) {
      value = var.upper_bound();
    } else if (std::isfinite(var.lower_bound())) {
      value = var.lower_bound();
    } else if (std::isfinite(var.upper_bound())) {
      value = var.upper_bound();
    } else {
      value = 0.0;
    }
    CHECK(std::isfinite(value));
    x.push_back(value);
  }
  return x;
}

// A row `lb <= sum_k coeff_k * x_{var_k} <= ub` of `MakeLinearProgram()`.
struct TestRow {
  std::vector<std::pair<int, double>> terms;
  double lb;
  double ub;
};

// Builds a minimization LP with variables bounded by `var_bounds`, objective
// coefficients `costs`, and constraints `rows`.
LinearProgram MakeLinearProgram(
    absl::Span<const std::pair<double, double>> var_bounds,
    absl::Span<const double> costs, absl::Span<const TestRow> rows) {
  CHECK_EQ(var_bounds.size(), costs.size());
  LinearProgram lp;
  for (int j = 0; j < var_bounds.size(); ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, var_bounds[j].first, var_bounds[j].second);
    lp.SetObjectiveCoefficient(col, costs[j]);
  }
  for (const TestRow& test_row : rows) {
    const RowIndex row = lp.CreateNewConstraint();
    lp.SetConstraintBounds(row, test_row.lb, test_row.ub);
    for (const auto& [var, coeff] : test_row.terms) {
      lp.SetCoefficient(row, ColIndex(var), coeff);
    }
  }
  return lp;
}

// Returns the chain `x_i + x_{i+1} == 1` for `i` in `[0, k)`, with `x_0` fixed
// to `1` and `x_1, ..., x_k` in `[0, 1]`, which singleton presolve can only
// reduce one link at a time: each fixed `x_i` turns the next row into a
// singleton row fixing `x_{i+1}`.
LinearProgram MakeSingletonChain(const int k) {
  std::vector<std::pair<double, double>> var_bounds(k + 1, {0.0, 1.0});
  var_bounds[0] = {1.0, 1.0};
  std::vector<TestRow> rows;
  for (int i = 0; i < k; ++i) {
    rows.push_back({.terms = {{i, 1.0}, {i + 1, 1.0}}, .lb = 1.0, .ub = 1.0});
  }
  return MakeLinearProgram(var_bounds, std::vector<double>(k + 1, 0.0), rows);
}

// Converts `lp` to an `MPModelProtoWrapper`.
sat::MPModelProtoWrapper ToWrapper(const LinearProgram& lp) {
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(lp, &model_proto);
  return sat::MPModelProtoWrapper(std::move(model_proto), nullptr);
}

TEST(PresolveSingletonsTest,
     EliminatesFixedSingletonColumnAndCascadesToSingletonRow) {
  // Row 0 fixes `x0 == 3` (`2 * x0 == 6`), making `x0` a fixed singleton
  // column in row 1 (`x0 + 2 * x1 <= 11`), which becomes `2 * x1 <= 8`,
  // folding `x1 <= 4` and deleting row 1 as well.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 10.0 objective_coefficient: 5.0 }
    variables { lower_bound: 0.0 upper_bound: 10.0 objective_coefficient: -1.0 }
    constraints {
      vars: [ 0 ]
      coeffs: [ 2.0 ]
      lower_bound: 6.0
      upper_bound: 6.0
    }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 2.0 ]
      upper_bound: 11.0
    }
    objective_offset: 2.0
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 3.0 upper_bound: 3.0 }
                variables {
                  lower_bound: 0.0
                  upper_bound: 4.0
                  objective_coefficient: -1.0
                }
                objective_offset: 17.0
              )pb"));
  EXPECT_EQ(ExactUserObjective(original, {3.0, 4.0}),
            ExactUserObjective(wrapper.proto(), {3.0, 4.0}));
}

TEST(PresolveSingletonsTest,
     DetectsInfeasibleOrUnboundedSingletonColumnsLpAndMip) {
  // Continuous `x0` unbounded above with `cost = -2` in `x0 + x1 >= 0`
  // (`row_ub = +inf`): increasing `x0 -> +inf` stays feasible and drives the
  // inner objective to `-inf`.
  sat::MPModelProtoWrapper lp_ray =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 objective_coefficient: -2.0 }
        variables {
          lower_bound: 0.0
          upper_bound: 5.0
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 0.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&lp_ray),
            MipPresolveStatus::kInfeasibleOrUnbounded);

  // Integer maximization (`objective_scaling = -1.0`, `cost = 3.0 > 0` means
  // decreasing `x0 -> -inf` improves the inner objective) with `a = 2.0 > 0`
  // and `row_lb = -inf` (`2 * x0 + x1 <= 10`). `x1` and `x2` appear in two
  // more rows so `x0` is the only singleton column, and the result does not
  // depend on the processing order.
  sat::MPModelProtoWrapper mip_max_ray =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          upper_bound: 0.0
          objective_coefficient: 3.0
          is_integer: true
        }
        variables { lower_bound: 0.0 upper_bound: 5.0 is_integer: true }
        variables { lower_bound: 0.0 upper_bound: 5.0 is_integer: true }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 2.0, 1.0 ]
          upper_bound: 10.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 8.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, -1.0 ]
          upper_bound: 2.0
        }
        objective_scaling: -1.0
      )pb"));
  EXPECT_EQ(PresolveSingletons(&mip_max_ray),
            MipPresolveStatus::kInfeasibleOrUnbounded);
}

TEST(PresolveSingletonsTest,
     MakesInequalityRowEqualityWhenContinuousSingletonUnboundedInImprovingDir) {
  // Minimize `-x0 + x1 + x2` subject to `-2 <= x0 + x1 <= 5`, `x0 >= 0`
  // (`upper_bound = +inf`), `x1 in [0, 3]`: increasing `x0` improves the
  // objective and is unblocked by `x0`'s upper bound, so row 0 tightens to
  // `x0 + x1 == 5`.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 objective_coefficient: -1.0 }
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: -2.0
          upper_bound: 5.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 4.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, -1.0 ]
          upper_bound: 2.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 5.0);

  // When `x0 in [0, 3]` has a finite upper bound, the two-sided row is not
  // tightened to an equality.
  sat::MPModelProtoWrapper finite_ub =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          objective_coefficient: -1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: -2.0
          upper_bound: 5.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 4.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, -1.0 ]
          upper_bound: 2.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&finite_ub), MipPresolveStatus::kReduced);
  EXPECT_EQ(finite_ub.constraints(0).lower_bound(), -2.0);
}

TEST(PresolveSingletonsTest, EliminatesDualDominatedSingletonColumnsLpAndMip) {
  // Integer `x0 in [1.2, 4.8]` (rounded to `[2, 4]`) with `cost = -3.0`
  // (improving up to `b = 4.0`) in one-sided `2 * x0 + x1 >= 5` (`row_ub =
  // +inf`, `a = 2.0 > 0`): fixing `x0 = 4` both minimizes `-3 * x0` and
  // maximizes `2 * x0`, shifting the row to `x1 >= -3` and `objective_offset`
  // by `-12.0`. Then singleton row `x1 >= -3` is folded.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables {
      lower_bound: 1.2
      upper_bound: 4.8
      objective_coefficient: -3.0
      is_integer: true
    }
    variables {
      lower_bound: -10.0
      upper_bound: 10.0
      objective_coefficient: 2.0
    }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 2.0, 1.0 ]
      lower_bound: 5.0
    }
    objective_offset: 1.0
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 4.0 upper_bound: 4.0 is_integer: true }
                variables {
                  lower_bound: -3.0
                  upper_bound: 10.0
                  objective_coefficient: 2.0
                }
                objective_offset: -11.0
              )pb"));
  EXPECT_EQ(ExactUserObjective(original, {4.0, -3.0}),
            ExactUserObjective(wrapper.proto(), {4.0, -3.0}));
}

TEST(PresolveSingletonsTest,
     KeepsNonFixedEqualitySingletonColumnsForExactPostsolve) {
  // `3 * x0 + x1 == 1` (`tolerance = 0`): `x1 = 0` would require `x0 = 1/3`,
  // which is not representable in IEEE-754 double precision.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 1.0 objective_coefficient: 1.0 }
    variables { lower_bound: 0.0 upper_bound: 1.0 objective_coefficient: 1.0 }
    variables { lower_bound: 0.0 upper_bound: 1.0 objective_coefficient: 1.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 3.0, 1.0 ]
      lower_bound: 1.0
      upper_bound: 1.0
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, 1.0 ]
      upper_bound: 1.0
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, -1.0 ]
      upper_bound: 0.5
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveSingletonsTest,
     EliminatesZeroCostSingletonColumnsFreeAndOneSided) {
  // `x0` in free row (`x0 + x2` free), `x1` in 1-sided `<=` row
  // (`2 * x1 + x2 <= 10`, `x1 in [1, 5]`). Eliminating `x0` drops the free row,
  // after which `x2` is also a singleton column of row 1. Depending on the
  // processing order, either `x1` is fixed to `1` and row 1 folds into
  // `x2 <= 8`, or the dual-dominated `x2` is fixed to `-5` and row 1 folds into
  // `x1 <= 7.5`. Either way every row is removed and the optimum `-5` is kept.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables {}
    variables { lower_bound: 1.0 upper_bound: 5.0 }
    variables {
      lower_bound: -5.0
      upper_bound: 20.0
      objective_coefficient: 1.0
      is_integer: true
    }
    constraints {
      vars: [ 0, 2 ]
      coeffs: [ 1.0, 1.0 ]
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 2.0, 1.0 ]
      upper_bound: 10.0
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 0);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
  const std::vector<double> x = BoxOptimalPoint(wrapper.proto());
  EXPECT_TRUE(IsExactlyFeasible(original, x));
  EXPECT_EQ(ExactUserObjective(original, x), -5.0);
  EXPECT_EQ(ExactUserObjective(wrapper.proto(), x), -5.0);
}

TEST(PresolveSingletonsTest,
     ZeroCostOneSidedSingletonSignCasesAndInfiniteSlack) {
  // Cover the remaining zero-cost one-sided branches:
  // - `x0 in [1, 5]` in `-2 * x0 + y <= 10` (`lb_free`, `a < 0`): fixes to `5`,
  //   shifting `y <= 20`.
  // - `x1 in [1, 5]` in `2 * x1 + y >= 4` (`ub_free`, `a > 0`): fixes to `5`,
  //   shifting `y >= -6`.
  // - `x2 in [1, 5]` in `-2 * x2 + y >= 0` (`ub_free`, `a < 0`): fixes to `1`,
  //   shifting `y >= 2`.
  // - `x3 in [-inf, 3.7]` (integer) in `x3 + y <= 10` (`lb_free`, `a > 0`):
  //   rounds `upper_bound` to `3.0`, preserves `lower_bound = -inf`, and skips
  //   elimination because the slack-maximizing lower bound is infinite.
  // `y` (var 4) and `z` (var 5) appear in multiple constraints so neither is a
  // singleton column.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 1.0 upper_bound: 5.0 }
        variables { lower_bound: 1.0 upper_bound: 5.0 }
        variables { lower_bound: 1.0 upper_bound: 5.0 }
        variables { upper_bound: 3.7 is_integer: true }
        variables {
          lower_bound: -100.0
          upper_bound: 100.0
          objective_coefficient: 1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 10.0
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0, 4 ]
          coeffs: [ -2.0, 1.0 ]
          upper_bound: 10.0
        }
        constraints {
          vars: [ 1, 4 ]
          coeffs: [ 2.0, 1.0 ]
          lower_bound: 4.0
        }
        constraints {
          vars: [ 2, 4 ]
          coeffs: [ -2.0, 1.0 ]
          lower_bound: 0.0
        }
        constraints {
          vars: [ 3, 4 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 10.0
        }
        constraints {
          vars: [ 4, 5 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 50.0
        }
        constraints {
          vars: [ 4, 5 ]
          coeffs: [ 1.0, -1.0 ]
          upper_bound: 50.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(3).lower_bound(),
            -std::numeric_limits<double>::infinity());
  EXPECT_EQ(wrapper.variables(3).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.variables(4).lower_bound(), 2.0);
  EXPECT_EQ(wrapper.variables(4).upper_bound(), 20.0);
  EXPECT_EQ(wrapper.num_constraints(), 3);
}

TEST(PresolveSingletonsTest, CascadesTwoSingletonColumnsInThreeTermRow) {
  // Both `x0 in [1, 5]` and `x1 in [2, 5]` are zero-cost singleton columns in
  // `x0 + x1 + x2 <= 6`. Both are fixed at their lower bounds (`1` and `2`), in
  // either order, and removed from the row. The row is then the singleton row
  // `x2 <= 3`, which is folded into `x2`'s bounds and deleted.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 1.0 upper_bound: 5.0 is_integer: true }
    variables { lower_bound: 2.0 upper_bound: 5.0 is_integer: true }
    variables {
      lower_bound: 0.0
      upper_bound: 5.0
      objective_coefficient: 5.0
      is_integer: true
    }
    variables {
      lower_bound: 0.0
      upper_bound: 5.0
      objective_coefficient: 1.0
      is_integer: true
    }
    constraints {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1.0, 1.0, 1.0 ]
      upper_bound: 6.0
    }
    constraints {
      vars: [ 2, 3 ]
      coeffs: [ 1.0, 1.0 ]
      upper_bound: 5.0
    }
    constraints {
      vars: [ 2, 3 ]
      coeffs: [ 1.0, -1.0 ]
      upper_bound: 2.0
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 1.0 upper_bound: 1.0 is_integer: true }
                variables { lower_bound: 2.0 upper_bound: 2.0 is_integer: true }
                variables {
                  lower_bound: 0.0
                  upper_bound: 3.0
                  objective_coefficient: 5.0
                  is_integer: true
                }
                variables {
                  lower_bound: 0.0
                  upper_bound: 5.0
                  objective_coefficient: 1.0
                  is_integer: true
                }
                constraints {
                  vars: [ 2, 3 ]
                  coeffs: [ 1.0, 1.0 ]
                  upper_bound: 5.0
                }
                constraints {
                  vars: [ 2, 3 ]
                  coeffs: [ 1.0, -1.0 ]
                  upper_bound: 2.0
                }
              )pb"));
  EXPECT_EQ(ExactUserObjective(original, {1.0, 2.0, 1.0, 1.0}),
            ExactUserObjective(wrapper.proto(), {1.0, 2.0, 1.0, 1.0}));
}

TEST(PresolveSingletonsTest, StripsEliminatedTermsFromKeptRows) {
  // `x0` and `x1` are zero-cost singleton columns of the 4-term row, fixed at
  // their slack-maximizing bounds (in either order). Their terms are removed
  // from the kept row `x2 + x3 <= 3`, preserving the order of the other terms.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 1.0 upper_bound: 5.0 }
        variables { lower_bound: -5.0 upper_bound: 2.0 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        constraints {
          vars: [ 2, 0, 3, 1 ]
          coeffs: [ 1.0, 1.0, 1.0, -1.0 ]
          upper_bound: 2.0
        }
        constraints {
          vars: [ 2, 3 ]
          coeffs: [ 1.0, -1.0 ]
          lower_bound: -1.0
          upper_bound: 4.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 1.0 upper_bound: 1.0 }
                variables { lower_bound: 2.0 upper_bound: 2.0 }
                variables { lower_bound: 0.0 upper_bound: 5.0 }
                variables { lower_bound: 0.0 upper_bound: 5.0 }
                constraints {
                  vars: [ 2, 3 ]
                  coeffs: [ 1.0, 1.0 ]
                  upper_bound: 3.0
                }
                constraints {
                  vars: [ 2, 3 ]
                  coeffs: [ 1.0, -1.0 ]
                  lower_bound: -1.0
                  upper_bound: 4.0
                }
              )pb"));
}

TEST(PresolveSingletonsTest,
     IgnoresZeroCoefficientTermsWhenCountingSingletons) {
  // Row 0 has a single non-zero term, so it is the singleton row `x0 <= 4`
  // despite its zero-coefficient `x1` term, and it is folded and deleted.
  // `x2`'s only non-zero term is in row 1 (its row 2 term is zero), so it is a
  // fixed singleton column of row 1 and is eliminated, shifting row 1 to
  // `x0 + x1 <= 8`. Rows 1 and 2 keep two non-zero terms each, and the
  // zero-coefficient input term of row 2 is kept.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        variables { lower_bound: 0.0 upper_bound: 10.0 }
        variables { lower_bound: 2.0 upper_bound: 2.0 }
        constraints {
          vars: [ 1, 0 ]
          coeffs: [ 0.0, 1.0 ]
          upper_bound: 4.0
        }
        constraints {
          vars: [ 0, 1, 2 ]
          coeffs: [ 1.0, 1.0, 1.0 ]
          lower_bound: 1.0
          upper_bound: 10.0
        }
        constraints {
          vars: [ 0, 1, 2 ]
          coeffs: [ 1.0, -1.0, 0.0 ]
          lower_bound: -3.0
          upper_bound: 3.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(R"pb(
                variables { lower_bound: 0.0 upper_bound: 4.0 }
                variables { lower_bound: 0.0 upper_bound: 10.0 }
                variables { lower_bound: 2.0 upper_bound: 2.0 }
                constraints {
                  vars: [ 0, 1 ]
                  coeffs: [ 1.0, 1.0 ]
                  lower_bound: -1.0
                  upper_bound: 8.0
                }
                constraints {
                  vars: [ 0, 1, 2 ]
                  coeffs: [ 1.0, -1.0, 0.0 ]
                  lower_bound: -3.0
                  upper_bound: 3.0
                }
              )pb"));
}

TEST(PresolveSingletonsTest, LongChainOfSingletonsIsFullyReduced) {
  // Only one reduction is possible at a time along the chain, so the result
  // does not depend on the processing order: `x_i` is fixed to `1` for even `i`
  // and to `0` for odd `i`, and every row is removed.
  constexpr int kChainLength = 100;
  sat::MPModelProtoWrapper wrapper =
      ToWrapper(MakeSingletonChain(kChainLength));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_constraints(), 0);
  ASSERT_EQ(wrapper.num_variables(), kChainLength + 1);
  for (int i = 0; i <= kChainLength; ++i) {
    const double expected = i % 2 == 0 ? 1.0 : 0.0;
    EXPECT_EQ(wrapper.variables(i).lower_bound(), expected) << "x" << i;
    EXPECT_EQ(wrapper.variables(i).upper_bound(), expected) << "x" << i;
  }
}

TEST(PresolveSingletonsTest,
     RemovesAtLeastAsManyRowsAsGlopSingletonPreprocessor) {
  std::vector<LinearProgram> lps;
  // Chain of 2-term equalities, reduced one link at a time.
  lps.push_back(MakeSingletonChain(100));
  // Staircase `x_i + x_{i+1} <= 10` of zero-cost `x_i in [0, 5]`: eliminating
  // the end columns at their lower bounds cascades from both ends. Any fixed
  // point has no rows left: the first remaining row would contain a singleton
  // column.
  {
    constexpr int kLength = 50;
    std::vector<TestRow> rows;
    for (int i = 0; i < kLength; ++i) {
      rows.push_back(
          {.terms = {{i, 1.0}, {i + 1, 1.0}}, .lb = -kInfinity, .ub = 10.0});
    }
    lps.push_back(MakeLinearProgram(
        std::vector<std::pair<double, double>>(kLength + 1, {0.0, 5.0}),
        std::vector<double>(kLength + 1, 0.0), rows));
  }
  // Two zero-cost singleton columns `x1, x2` in the 3-term row
  // `x0 + x1 + x2 <= 6` leave the singleton row `x0 <= 3`. `x0` and `x3` share
  // two other rows so they are not singleton columns.
  lps.push_back(MakeLinearProgram(
      {{0.0, 5.0}, {1.0, 5.0}, {2.0, 5.0}, {0.0, 5.0}}, {1.0, 0.0, 0.0, 1.0},
      {{.terms = {{0, 1.0}, {1, 1.0}, {2, 1.0}}, .lb = -kInfinity, .ub = 6.0},
       {.terms = {{0, 1.0}, {3, 1.0}}, .lb = -kInfinity, .ub = 5.0},
       {.terms = {{0, 1.0}, {3, -1.0}}, .lb = -kInfinity, .ub = 2.0}}));

  for (int i = 0; i < lps.size(); ++i) {
    SCOPED_TRACE(absl::StrCat("LP #", i));
    LinearProgram glop_lp;
    glop_lp.PopulateFromLinearProgram(lps[i]);
    GlopParameters params;
    glop::SingletonPreprocessor glop_singletons(&params);
    std::unique_ptr<TimeLimit> time_limit = TimeLimit::Infinite();
    glop_singletons.SetTimeLimit(time_limit.get());
    ASSERT_FALSE(glop_singletons.Run(&glop_lp).solve_status.has_value());

    sat::MPModelProtoWrapper wrapper = ToWrapper(lps[i]);
    ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
    EXPECT_LE(wrapper.num_constraints(), glop_lp.num_constraints().value());
    EXPECT_LT(wrapper.num_constraints(), lps[i].num_constraints().value());
  }
}

TEST(PresolveSingletonsTest, NeverEliminatesVariableUsedInEnforcementVars) {
  // `x0` appears in only one linear expression (free row 0), so without
  // checking `enforcement_vars` it would look like a removable zero-cost
  // singleton column, but row 1 uses `x0` as an enforcement literal.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 0.0 upper_bound: 1.0 is_integer: true }
    variables { lower_bound: 0.0 upper_bound: 10.0 objective_coefficient: -1.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
    }
    constraints {
      vars: [ 1 ]
      coeffs: [ 1.0 ]
      upper_bound: 2.0
      enforcement_vars: [ 0 ]
      enforcement_values: [ 1 ]
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveSingletonsTest,
     SkipsContinuousVariableWithNearIntegerRestriction) {
  // `x0` is a singleton column in constraint 0 with a fractional
  // `maximum_distance_to_integer` restriction, so it must be skipped. `x1` and
  // `x2` each appear in at least two constraints so neither is a singleton
  // column.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables {
      lower_bound: 0.0
      upper_bound: 10.0
      objective_coefficient: -1.0
      maximum_distance_to_integer: 0.25
    }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    constraints {
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 1.0
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, 1.0 ]
      upper_bound: 5.0
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, -1.0 ]
      upper_bound: 2.0
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveSingletonsTest,
     SkipsWitnessEliminationWhenShiftIsInexactAndPreservesTolerance) {
  // Shifting `upper_bound = 1.0` by `-1e-100 * 1.0` is not representable in
  // IEEE-754 double precision, so eliminating `x0` is skipped and
  // `ct.tolerance()` remains intact. `x1` and `x2` appear in a second
  // constraint so only `x0` is a singleton column.
  const sat::MipModelProto original = ParseTextProtoOrDie(R"pb(
    variables { lower_bound: 1.0 upper_bound: 1.0 }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    variables { lower_bound: 0.0 upper_bound: 5.0 }
    constraints {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1e-100, 1.0, 1.0 ]
      upper_bound: 1.0
      tolerance: 1e-6
    }
    constraints {
      vars: [ 1, 2 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 0.5
    }
  )pb");
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(original);
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_THAT(wrapper.proto(), EqualsProto(original));
}

TEST(PresolveSingletonsTest,
     FixesDominatedSingletonColumnBoundsEvenWhenShiftIsInexact) {
  // `x0 in [0, 1e40]` (cost -1) is a dominated singleton column in
  // `x0 + x1 >= 1`. `1.0 - 1e40` is not representable in IEEE-754 double, so
  // `x0` cannot be folded out of the row, but its bounds are still fixed to
  // `[1e40, 1e40]` while keeping the row and objective coefficient unchanged.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables {
          lower_bound: 0.0
          upper_bound: 1e40
          objective_coefficient: -1.0
        }
        variables {
          lower_bound: 0.0
          upper_bound: 3.0
          is_integer: true
          objective_coefficient: 1.0
        }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 1.0
        }
      )pb"));
  ASSERT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1e40);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 1e40);
  EXPECT_EQ(wrapper.variables(0).objective_coefficient(), -1.0);
  ASSERT_EQ(wrapper.num_constraints(), 1);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
}

TEST(PresolveSingletonsTest, KeptSingletonRowThenFixedColumnIsInfeasible) {
  // `0.3333333333333333` (`0x1.5555555555555p-2`) is strictly below `1/3`, with
  // `1 - 3 * 0.3333333333333333 == 2^-54`. With tolerance `0`, `ProcessRow()`
  // rounds `1 / 3` downward to `[0.3333333333333333, 0.3333333333333333]`,
  // sees the row is not redundant, checks its exact max activity against
  // `row_lb`, and returns `kInfeasible` before `EliminateColAtWitness()`.
  sat::MPModelProtoWrapper wrapper =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 0.3333333333333333 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          lower_bound: 1.0
          tolerance: 0.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&wrapper), MipPresolveStatus::kInfeasible);

  // Also cover the 2-row case where row 0 (`3 * x >= 1`, tolerance `0`) is
  // satisfiable when `ProcessRow()` keeps it (`x in [0, 1]`), and row 1
  // (`x <= 0.3333333333333333`) then tightens `x` to `0.3333333333333333` and
  // removes itself without re-queuing row 0. `ProcessCol()` detects the
  // infeasible kept singleton row before `EliminateColAtWitness()`.
  sat::MPModelProtoWrapper two_row =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 0.0 upper_bound: 1.0 }
        constraints {
          vars: [ 0 ]
          coeffs: [ 3.0 ]
          lower_bound: 1.0
          tolerance: 0.0
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1.0 ]
          upper_bound: 0.3333333333333333
          tolerance: 0.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&two_row), MipPresolveStatus::kInfeasible);
}

TEST(PresolveSingletonsTest, DetectsInfeasibleShiftedSingletonColumnRow) {
  // `x0` is fixed at `2.0` in a 2-term row with crossing bounds `[5.0, 4.0]`;
  // shifting by `2.0` leaves crossing bounds `[3.0, 2.0]`, which is detected as
  // infeasible. `x1` and `x2` appear in two additional rows so only `x0` is a
  // singleton column.
  sat::MPModelProtoWrapper crossing =
      sat::MPModelProtoWrapper::FromMipModelProto(ParseTextProtoOrDie(R"pb(
        variables { lower_bound: 2.0 upper_bound: 2.0 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        variables { lower_bound: 0.0 upper_bound: 5.0 }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 1.0, 1.0 ]
          lower_bound: 5.0
          upper_bound: 4.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, 1.0 ]
          upper_bound: 5.0
        }
        constraints {
          vars: [ 1, 2 ]
          coeffs: [ 1.0, -1.0 ]
          upper_bound: 2.0
        }
      )pb"));
  EXPECT_EQ(PresolveSingletons(&crossing), MipPresolveStatus::kInfeasible);
}

}  // namespace
}  // namespace operations_research
