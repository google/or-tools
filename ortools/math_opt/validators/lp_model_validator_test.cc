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

#include "ortools/math_opt/validators/lp_model_validator.h"

#include <limits>
#include <string>

#include "absl/status/status.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/math_opt/core/lp_model.h"

namespace operations_research::math_opt {
namespace {

using ::testing::ContainsRegex;
using ::testing::status::StatusIs;

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// Returns the LP:
//   max  1 + 2 * x + 3 * y
//   s.t. 0 <= x + y <= 1.5
//        x in [0, 1], y in [-inf, 2]
// with ids x = 0, y = 2, c = 1.
LpModel SmallLp() {
  LpModel lp;
  lp.name = "small";
  lp.maximize = true;
  lp.objective_offset = 1.0;
  lp.variables.ids = {0, 2};
  lp.variables.lower_bounds = {0.0, -kInf};
  lp.variables.upper_bounds = {1.0, 2.0};
  lp.variables.names = {"x", "y"};
  lp.objective_linear_coefficients.ids = {0, 2};
  lp.objective_linear_coefficients.values = {2.0, 3.0};
  lp.linear_constraints.ids = {1};
  lp.linear_constraints.lower_bounds = {0.0};
  lp.linear_constraints.upper_bounds = {1.5};
  lp.linear_constraints.names = {"c"};
  lp.linear_constraint_matrix.row_ids = {1, 1};
  lp.linear_constraint_matrix.column_ids = {0, 2};
  lp.linear_constraint_matrix.coefficients = {1.0, 1.0};
  return lp;
}

// Matches an InvalidArgument error whose message contains `regex`.
auto InvalidArgument(const absl::string_view regex) {
  return StatusIs(absl::StatusCode::kInvalidArgument,
                  ContainsRegex(std::string(regex)));
}

TEST(ValidateLpModelViewTest, EmptyModelIsValid) {
  EXPECT_OK(ValidateLpModelView(LpModel().View()));
  EXPECT_OK(ValidateLpModelView(LpModelView()));
}

TEST(ValidateLpModelViewTest, SmallLpIsValid) {
  EXPECT_OK(ValidateLpModelView(SmallLp().View()));
}

TEST(ValidateLpModelViewTest, NoNamesIsValid) {
  LpModel lp = SmallLp();
  lp.variables.names.clear();
  lp.linear_constraints.names.clear();
  EXPECT_OK(ValidateLpModelView(lp.View()));
}

TEST(ValidateLpModelViewTest, InvertedBoundsAreValid) {
  LpModel lp = SmallLp();
  lp.variables.lower_bounds[0] = 3.0;
  lp.linear_constraints.lower_bounds[0] = 2.0;
  EXPECT_OK(ValidateLpModelView(lp.View()));
}

TEST(ValidateLpModelViewTest, InfiniteBoundsAreValid) {
  LpModel lp = SmallLp();
  lp.variables.lower_bounds = {-kInf, -kInf};
  lp.variables.upper_bounds = {kInf, kInf};
  lp.linear_constraints.lower_bounds = {-kInf};
  lp.linear_constraints.upper_bounds = {kInf};
  EXPECT_OK(ValidateLpModelView(lp.View()));
}

TEST(ValidateLpModelViewTest, NegativeVariableId) {
  LpModel lp = SmallLp();
  lp.variables.ids[0] = -1;
  lp.objective_linear_coefficients.ids[0] = -1;
  lp.linear_constraint_matrix.column_ids[0] = -1;
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("nonnegative.*variables"));
}

TEST(ValidateLpModelViewTest, VariableIdsNotIncreasing) {
  LpModel lp = SmallLp();
  lp.variables.ids = {2, 0};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("increasing.*variables"));
}

TEST(ValidateLpModelViewTest, LinearConstraintIdsNotIncreasing) {
  LpModel lp = SmallLp();
  lp.linear_constraints.ids = {1, 1};
  lp.linear_constraints.lower_bounds = {0.0, 0.0};
  lp.linear_constraints.upper_bounds = {1.0, 1.0};
  lp.linear_constraints.names.clear();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("increasing.*linear constraints"));
}

TEST(ValidateLpModelViewTest, WrongVariableBoundsSize) {
  LpModel lp = SmallLp();
  lp.variables.lower_bounds.pop_back();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("lower_bounds.*variables"));
  lp = SmallLp();
  lp.variables.upper_bounds.push_back(3.0);
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("upper_bounds.*variables"));
}

TEST(ValidateLpModelViewTest, WrongNamesSize) {
  LpModel lp = SmallLp();
  lp.variables.names.pop_back();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("names.*variables"));
  lp = SmallLp();
  lp.linear_constraints.names.push_back("d");
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("names.*linear constraints"));
}

TEST(ValidateLpModelViewTest, InvalidVariableBounds) {
  for (const double lb : {kNaN, kInf}) {
    SCOPED_TRACE(lb);
    LpModel lp = SmallLp();
    lp.variables.lower_bounds[1] = lb;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("lower_bounds.*variables"));
  }
  for (const double ub : {kNaN, -kInf}) {
    SCOPED_TRACE(ub);
    LpModel lp = SmallLp();
    lp.variables.upper_bounds[1] = ub;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("upper_bounds.*variables"));
  }
}

TEST(ValidateLpModelViewTest, InvalidLinearConstraintBounds) {
  for (const double lb : {kNaN, kInf}) {
    SCOPED_TRACE(lb);
    LpModel lp = SmallLp();
    lp.linear_constraints.lower_bounds[0] = lb;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("lower_bounds.*linear constraints"));
  }
  for (const double ub : {kNaN, -kInf}) {
    SCOPED_TRACE(ub);
    LpModel lp = SmallLp();
    lp.linear_constraints.upper_bounds[0] = ub;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("upper_bounds.*linear constraints"));
  }
}

TEST(ValidateLpModelViewTest, InvalidObjectiveOffset) {
  for (const double offset : {kNaN, kInf, -kInf}) {
    SCOPED_TRACE(offset);
    LpModel lp = SmallLp();
    lp.objective_offset = offset;
    EXPECT_THAT(ValidateLpModelView(lp.View()), InvalidArgument("offset"));
  }
}

TEST(ValidateLpModelViewTest, InvalidObjectiveCoefficient) {
  for (const double value : {kNaN, kInf, -kInf}) {
    SCOPED_TRACE(value);
    LpModel lp = SmallLp();
    lp.objective_linear_coefficients.values[1] = value;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("Invalid.*objective"));
  }
}

TEST(ValidateLpModelViewTest, ObjectiveWrongSize) {
  LpModel lp = SmallLp();
  lp.objective_linear_coefficients.values.pop_back();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("values.*objective"));
}

TEST(ValidateLpModelViewTest, ObjectiveIdsNotIncreasing) {
  LpModel lp = SmallLp();
  lp.objective_linear_coefficients.ids = {2, 0};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("increasing.*objective"));
}

TEST(ValidateLpModelViewTest, ObjectiveUnknownVariable) {
  LpModel lp = SmallLp();
  lp.objective_linear_coefficients.ids = {0, 1};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("objective.*missing"));
}

TEST(ValidateLpModelViewTest, MatrixWrongSize) {
  LpModel lp = SmallLp();
  lp.linear_constraint_matrix.column_ids.pop_back();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("column_ids.*matrix"));
  lp = SmallLp();
  lp.linear_constraint_matrix.coefficients.pop_back();
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("coefficients.*matrix"));
}

TEST(ValidateLpModelViewTest, MatrixNotSorted) {
  LpModel lp = SmallLp();
  lp.linear_constraint_matrix.column_ids = {2, 0};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("increasing.*matrix"));
  // Duplicates are not allowed.
  lp = SmallLp();
  lp.linear_constraint_matrix.column_ids = {0, 0};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("increasing.*matrix"));
}

TEST(ValidateLpModelViewTest, MatrixSortedByRowThenColumn) {
  LpModel lp = SmallLp();
  lp.linear_constraints.ids = {1, 3};
  lp.linear_constraints.lower_bounds = {0.0, 0.0};
  lp.linear_constraints.upper_bounds = {1.0, 1.0};
  lp.linear_constraints.names.clear();
  lp.linear_constraint_matrix.row_ids = {1, 3, 3};
  lp.linear_constraint_matrix.column_ids = {2, 0, 2};
  lp.linear_constraint_matrix.coefficients = {1.0, 2.0, 3.0};
  EXPECT_OK(ValidateLpModelView(lp.View()));

  lp.linear_constraint_matrix.row_ids = {3, 1, 1};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("nondecreasing.*matrix"));
}

TEST(ValidateLpModelViewTest, MatrixUnknownIds) {
  LpModel lp = SmallLp();
  lp.linear_constraint_matrix.row_ids = {0, 0};
  EXPECT_THAT(ValidateLpModelView(lp.View()), InvalidArgument("rows.*missing"));
  lp = SmallLp();
  lp.linear_constraint_matrix.column_ids = {0, 1};
  EXPECT_THAT(ValidateLpModelView(lp.View()),
              InvalidArgument("columns.*missing"));
}

TEST(ValidateLpModelViewTest, InvalidMatrixCoefficient) {
  for (const double value : {kNaN, kInf, -kInf}) {
    SCOPED_TRACE(value);
    LpModel lp = SmallLp();
    lp.linear_constraint_matrix.coefficients[0] = value;
    EXPECT_THAT(ValidateLpModelView(lp.View()),
                InvalidArgument("finite.*matrix"));
  }
}

}  // namespace
}  // namespace operations_research::math_opt
