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

#include <cstdint>

#include "absl/container/flat_hash_set.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/core/sparse_vector_view.h"
#include "ortools/math_opt/validators/ids_validator.h"
#include "ortools/math_opt/validators/scalar_validator.h"
#include "ortools/math_opt/validators/sparse_matrix_validator.h"
#include "ortools/math_opt/validators/sparse_vector_validator.h"

namespace operations_research::math_opt {
namespace {

// Validates LpVariablesView and LpLinearConstraintsView, with the same checks
// as VariablesValid() and LinearConstraintsValid() in model_validator.cc.
absl::Status BoundedElementsValid(
    const absl::Span<const int64_t> ids,
    const absl::Span<const double> lower_bounds,
    const absl::Span<const double> upper_bounds,
    const absl::Span<const absl::string_view> names) {
  ABSL_RETURN_IF_ERROR(CheckIdsRangeAndStrictlyIncreasing(ids)) << "bad ids";
  ABSL_RETURN_IF_ERROR(CheckValues(MakeView(ids, lower_bounds),
                                   {.allow_positive_infinity = false},
                                   "lower_bounds"));
  ABSL_RETURN_IF_ERROR(CheckValues(MakeView(ids, upper_bounds),
                                   {.allow_negative_infinity = false},
                                   "upper_bounds"));
  if (!names.empty()) {
    ABSL_RETURN_IF_ERROR(CheckValues(MakeView(ids, names), "names"));
  }
  return absl::OkStatus();
}

}  // namespace

absl::Status ValidateLpModelView(const LpModelView& model) {
  const LpVariablesView& variables = model.variables;
  ABSL_RETURN_IF_ERROR(
      BoundedElementsValid(variables.ids, variables.lower_bounds,
                           variables.upper_bounds, variables.names))
      << "invalid variables";

  const LpLinearConstraintsView& linear_constraints = model.linear_constraints;
  ABSL_RETURN_IF_ERROR(BoundedElementsValid(
      linear_constraints.ids, linear_constraints.lower_bounds,
      linear_constraints.upper_bounds, linear_constraints.names))
      << "invalid linear constraints";

  // Same checks as ObjectiveValid() in model_validator.cc.
  ABSL_RETURN_IF_ERROR(CheckScalarNoNanNoInf(model.objective_offset))
      << "invalid objective offset";
  const LpSparseDoubleVectorView& objective =
      model.objective_linear_coefficients;
  ABSL_RETURN_IF_ERROR(CheckIdsAndValues(
      MakeView(objective.ids, objective.values),
      {.allow_positive_infinity = false, .allow_negative_infinity = false}))
      << "invalid objective linear coefficients";
  ABSL_RETURN_IF_ERROR(CheckSortedIdsSubset(objective.ids, variables.ids,
                                            "objective linear coefficients",
                                            "variables"));

  // Same checks as in ValidateModel() for the linear constraint matrix.
  const LpSparseDoubleMatrixView& matrix = model.linear_constraint_matrix;
  ABSL_RETURN_IF_ERROR(
      SparseMatrixValid(matrix.row_ids, matrix.column_ids, matrix.coefficients))
      << "invalid linear constraint matrix";
  // SparseMatrixValid() checked that row_ids are sorted.
  ABSL_RETURN_IF_ERROR(CheckSortedIdsSubset(
      matrix.row_ids, linear_constraints.ids, "linear constraint matrix rows",
      "linear constraints"));
  // Unlike row_ids, column_ids are only sorted within each row, so we can't use
  // CheckSortedIdsSubset().
  ABSL_RETURN_IF_ERROR(CheckIdsSubset(
      matrix.column_ids,
      absl::flat_hash_set<int64_t>(variables.ids.begin(), variables.ids.end()),
      "linear constraint matrix columns", "variables"));
  return absl::OkStatus();
}

}  // namespace operations_research::math_opt
