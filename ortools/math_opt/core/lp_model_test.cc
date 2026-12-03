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

#include "ortools/math_opt/core/lp_model.h"

#include <limits>

#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"

namespace operations_research::math_opt {
namespace {

using ::testing::ElementsAre;

constexpr double kInf = std::numeric_limits<double>::infinity();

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

TEST(LpModelTest, View) {
  const LpModel lp = SmallLp();
  const LpModelView view = lp.View();
  EXPECT_EQ(view.name, "small");
  EXPECT_TRUE(view.maximize);
  EXPECT_EQ(view.objective_offset, 1.0);
  EXPECT_THAT(view.variables.ids, ElementsAre(0, 2));
  EXPECT_THAT(view.variables.lower_bounds, ElementsAre(0.0, -kInf));
  EXPECT_THAT(view.variables.upper_bounds, ElementsAre(1.0, 2.0));
  EXPECT_THAT(view.variables.names, ElementsAre("x", "y"));
  EXPECT_THAT(view.objective_linear_coefficients.ids, ElementsAre(0, 2));
  EXPECT_THAT(view.objective_linear_coefficients.values, ElementsAre(2.0, 3.0));
  EXPECT_THAT(view.linear_constraints.ids, ElementsAre(1));
  EXPECT_THAT(view.linear_constraints.lower_bounds, ElementsAre(0.0));
  EXPECT_THAT(view.linear_constraints.upper_bounds, ElementsAre(1.5));
  EXPECT_THAT(view.linear_constraints.names, ElementsAre("c"));
  EXPECT_THAT(view.linear_constraint_matrix.row_ids, ElementsAre(1, 1));
  EXPECT_THAT(view.linear_constraint_matrix.column_ids, ElementsAre(0, 2));
  EXPECT_THAT(view.linear_constraint_matrix.coefficients,
              ElementsAre(1.0, 1.0));

  // The view points to the model's data.
  EXPECT_EQ(view.variables.ids.data(), lp.variables.ids.data());
  EXPECT_EQ(view.name.data(), lp.name.data());
}

TEST(LpVariablesTest, View) {
  const LpVariables variables = {.ids = {3},
                                 .lower_bounds = {-1.0},
                                 .upper_bounds = {2.0},
                                 .names = {"x"}};
  const LpVariablesView view = variables.View();
  EXPECT_THAT(view.ids, ElementsAre(3));
  EXPECT_THAT(view.lower_bounds, ElementsAre(-1.0));
  EXPECT_THAT(view.upper_bounds, ElementsAre(2.0));
  EXPECT_THAT(view.names, ElementsAre("x"));
  EXPECT_EQ(view.ids.data(), variables.ids.data());
}

TEST(LpLinearConstraintsTest, View) {
  const LpLinearConstraints linear_constraints = {
      .ids = {4}, .lower_bounds = {0.5}, .upper_bounds = {1.5}, .names = {"c"}};
  const LpLinearConstraintsView view = linear_constraints.View();
  EXPECT_THAT(view.ids, ElementsAre(4));
  EXPECT_THAT(view.lower_bounds, ElementsAre(0.5));
  EXPECT_THAT(view.upper_bounds, ElementsAre(1.5));
  EXPECT_THAT(view.names, ElementsAre("c"));
  EXPECT_EQ(view.ids.data(), linear_constraints.ids.data());
}

TEST(LpSparseDoubleVectorTest, View) {
  const LpSparseDoubleVector vector = {.ids = {2}, .values = {3.0}};
  const LpSparseDoubleVectorView view = vector.View();
  EXPECT_THAT(view.ids, ElementsAre(2));
  EXPECT_THAT(view.values, ElementsAre(3.0));
  EXPECT_EQ(view.values.data(), vector.values.data());
}

TEST(LpSparseDoubleMatrixTest, View) {
  const LpSparseDoubleMatrix matrix = {
      .row_ids = {1}, .column_ids = {0}, .coefficients = {4.0}};
  const LpSparseDoubleMatrixView view = matrix.View();
  EXPECT_THAT(view.row_ids, ElementsAre(1));
  EXPECT_THAT(view.column_ids, ElementsAre(0));
  EXPECT_THAT(view.coefficients, ElementsAre(4.0));
  EXPECT_EQ(view.coefficients.data(), matrix.coefficients.data());
}

}  // namespace
}  // namespace operations_research::math_opt
