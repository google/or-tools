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

#include <string>
#include <vector>

#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/model.pb.h"
#include "ortools/math_opt/sparse_containers.pb.h"

namespace operations_research::math_opt {
namespace internal {

std::vector<absl::string_view> MakeNameViews(
    const google::protobuf::RepeatedPtrField<std::string>& names) {
  return std::vector<absl::string_view>(names.begin(), names.end());
}

LpVariablesView MakeLpView(const VariablesProto& variables,
                           const absl::Span<const absl::string_view> names) {
  return {.ids = variables.ids(),
          .lower_bounds = variables.lower_bounds(),
          .upper_bounds = variables.upper_bounds(),
          .names = names};
}

LpLinearConstraintsView MakeLpView(
    const LinearConstraintsProto& linear_constraints,
    const absl::Span<const absl::string_view> names) {
  return {.ids = linear_constraints.ids(),
          .lower_bounds = linear_constraints.lower_bounds(),
          .upper_bounds = linear_constraints.upper_bounds(),
          .names = names};
}

LpSparseDoubleVectorView MakeLpView(const SparseDoubleVectorProto& vector) {
  return {.ids = vector.ids(), .values = vector.values()};
}

LpSparseDoubleMatrixView MakeLpView(const SparseDoubleMatrixProto& matrix) {
  return {.row_ids = matrix.row_ids(),
          .column_ids = matrix.column_ids(),
          .coefficients = matrix.coefficients()};
}

}  // namespace internal

using internal::MakeLpView;
using internal::MakeNameViews;

LpModelProtoView::LpModelProtoView(const ModelProto& model)
    : variable_names_(MakeNameViews(model.variables().names())),
      linear_constraint_names_(
          MakeNameViews(model.linear_constraints().names())),
      view_({
          .name = model.name(),
          .maximize = model.objective().maximize(),
          .objective_offset = model.objective().offset(),
          .variables = MakeLpView(model.variables(), variable_names_),
          .objective_linear_coefficients =
              MakeLpView(model.objective().linear_coefficients()),
          .linear_constraints =
              MakeLpView(model.linear_constraints(), linear_constraint_names_),
          .linear_constraint_matrix =
              MakeLpView(model.linear_constraint_matrix()),
      }) {}

}  // namespace operations_research::math_opt
