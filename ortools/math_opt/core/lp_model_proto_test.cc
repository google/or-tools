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

#include "ortools/math_opt/core/lp_model_proto.h"

#include <vector>

#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/model.pb.h"
#include "ortools/math_opt/sparse_containers.pb.h"

namespace operations_research::math_opt {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;

ModelProto SmallModelProto() {
  ModelProto model;
  model.set_name("small");
  VariablesProto& variables = *model.mutable_variables();
  variables.add_ids(0);
  variables.add_ids(2);
  variables.add_lower_bounds(0.0);
  variables.add_lower_bounds(-1.0);
  variables.add_upper_bounds(1.0);
  variables.add_upper_bounds(2.0);
  variables.add_integers(false);
  variables.add_integers(false);
  variables.add_names("x");
  variables.add_names("y");
  ObjectiveProto& objective = *model.mutable_objective();
  objective.set_maximize(true);
  objective.set_offset(1.0);
  objective.mutable_linear_coefficients()->add_ids(2);
  objective.mutable_linear_coefficients()->add_values(3.0);
  LinearConstraintsProto& constraints = *model.mutable_linear_constraints();
  constraints.add_ids(1);
  constraints.add_lower_bounds(0.0);
  constraints.add_upper_bounds(1.5);
  SparseDoubleMatrixProto& matrix = *model.mutable_linear_constraint_matrix();
  matrix.add_row_ids(1);
  matrix.add_column_ids(0);
  matrix.add_coefficients(4.0);
  return model;
}

TEST(LpModelProtoViewTest, SmallModel) {
  const ModelProto model = SmallModelProto();
  const LpModelProtoView proto_view(model);
  const LpModelView& view = proto_view.view();
  EXPECT_EQ(view.name, "small");
  EXPECT_TRUE(view.maximize);
  EXPECT_EQ(view.objective_offset, 1.0);
  EXPECT_THAT(view.variables.ids, ElementsAre(0, 2));
  EXPECT_THAT(view.variables.lower_bounds, ElementsAre(0.0, -1.0));
  EXPECT_THAT(view.variables.upper_bounds, ElementsAre(1.0, 2.0));
  EXPECT_THAT(view.variables.names, ElementsAre("x", "y"));
  EXPECT_THAT(view.objective_linear_coefficients.ids, ElementsAre(2));
  EXPECT_THAT(view.objective_linear_coefficients.values, ElementsAre(3.0));
  EXPECT_THAT(view.linear_constraints.ids, ElementsAre(1));
  EXPECT_THAT(view.linear_constraints.lower_bounds, ElementsAre(0.0));
  EXPECT_THAT(view.linear_constraints.upper_bounds, ElementsAre(1.5));
  EXPECT_THAT(view.linear_constraints.names, IsEmpty());
  EXPECT_THAT(view.linear_constraint_matrix.row_ids, ElementsAre(1));
  EXPECT_THAT(view.linear_constraint_matrix.column_ids, ElementsAre(0));
  EXPECT_THAT(view.linear_constraint_matrix.coefficients, ElementsAre(4.0));

  // Numeric data and names are not copied.
  EXPECT_EQ(view.variables.ids.data(), model.variables().ids().data());
  EXPECT_EQ(view.variables.names[0].data(), model.variables().names(0).data());
  EXPECT_EQ(view.name.data(), model.name().data());
}

TEST(LpModelProtoViewTest, EmptyModel) {
  const ModelProto model;
  const LpModelProtoView proto_view(model);
  const LpModelView& view = proto_view.view();
  EXPECT_EQ(view.name, "");
  EXPECT_FALSE(view.maximize);
  EXPECT_EQ(view.objective_offset, 0.0);
  EXPECT_THAT(view.variables.ids, IsEmpty());
  EXPECT_THAT(view.variables.names, IsEmpty());
  EXPECT_THAT(view.objective_linear_coefficients.ids, IsEmpty());
  EXPECT_THAT(view.linear_constraints.ids, IsEmpty());
  EXPECT_THAT(view.linear_constraint_matrix.row_ids, IsEmpty());
}

TEST(MakeNameViewsTest, Names) {
  VariablesProto variables;
  variables.add_names("x");
  variables.add_names("");
  const std::vector<absl::string_view> names =
      internal::MakeNameViews(variables.names());
  EXPECT_THAT(names, ElementsAre("x", ""));
  // The names are not copied.
  EXPECT_EQ(names[0].data(), variables.names(0).data());
}

TEST(MakeNameViewsTest, Empty) {
  EXPECT_THAT(internal::MakeNameViews(VariablesProto().names()), IsEmpty());
}

TEST(MakeLpViewTest, Variables) {
  VariablesProto variables;
  variables.add_ids(3);
  variables.add_lower_bounds(-1.0);
  variables.add_upper_bounds(2.0);
  variables.add_integers(false);
  const std::vector<absl::string_view> names = {"x"};
  const LpVariablesView view = internal::MakeLpView(variables, names);
  EXPECT_THAT(view.ids, ElementsAre(3));
  EXPECT_THAT(view.lower_bounds, ElementsAre(-1.0));
  EXPECT_THAT(view.upper_bounds, ElementsAre(2.0));
  EXPECT_THAT(view.names, ElementsAre("x"));
  EXPECT_EQ(view.ids.data(), variables.ids().data());
}

TEST(MakeLpViewTest, LinearConstraints) {
  LinearConstraintsProto linear_constraints;
  linear_constraints.add_ids(4);
  linear_constraints.add_lower_bounds(0.5);
  linear_constraints.add_upper_bounds(1.5);
  const std::vector<absl::string_view> names = {"c"};
  const LpLinearConstraintsView view =
      internal::MakeLpView(linear_constraints, names);
  EXPECT_THAT(view.ids, ElementsAre(4));
  EXPECT_THAT(view.lower_bounds, ElementsAre(0.5));
  EXPECT_THAT(view.upper_bounds, ElementsAre(1.5));
  EXPECT_THAT(view.names, ElementsAre("c"));
  EXPECT_EQ(view.ids.data(), linear_constraints.ids().data());
}

TEST(MakeLpViewTest, SparseDoubleVector) {
  SparseDoubleVectorProto vector;
  vector.add_ids(2);
  vector.add_values(3.0);
  const LpSparseDoubleVectorView view = internal::MakeLpView(vector);
  EXPECT_THAT(view.ids, ElementsAre(2));
  EXPECT_THAT(view.values, ElementsAre(3.0));
  EXPECT_EQ(view.values.data(), vector.values().data());
}

TEST(MakeLpViewTest, SparseDoubleMatrix) {
  SparseDoubleMatrixProto matrix;
  matrix.add_row_ids(1);
  matrix.add_column_ids(0);
  matrix.add_coefficients(4.0);
  const LpSparseDoubleMatrixView view = internal::MakeLpView(matrix);
  EXPECT_THAT(view.row_ids, ElementsAre(1));
  EXPECT_THAT(view.column_ids, ElementsAre(0));
  EXPECT_THAT(view.coefficients, ElementsAre(4.0));
  EXPECT_EQ(view.coefficients.data(), matrix.coefficients().data());
}

}  // namespace
}  // namespace operations_research::math_opt
