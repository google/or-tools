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

namespace operations_research::math_opt {

LpVariablesView LpVariables::View() const {
  return {.ids = ids,
          .lower_bounds = lower_bounds,
          .upper_bounds = upper_bounds,
          .names = names};
}

LpLinearConstraintsView LpLinearConstraints::View() const {
  return {.ids = ids,
          .lower_bounds = lower_bounds,
          .upper_bounds = upper_bounds,
          .names = names};
}

LpSparseDoubleVectorView LpSparseDoubleVector::View() const {
  return {.ids = ids, .values = values};
}

LpSparseDoubleMatrixView LpSparseDoubleMatrix::View() const {
  return {.row_ids = row_ids,
          .column_ids = column_ids,
          .coefficients = coefficients};
}

LpModelView LpModel::View() const {
  return {.name = name,
          .maximize = maximize,
          .objective_offset = objective_offset,
          .variables = variables.View(),
          .objective_linear_coefficients = objective_linear_coefficients.View(),
          .linear_constraints = linear_constraints.View(),
          .linear_constraint_matrix = linear_constraint_matrix.View()};
}

}  // namespace operations_research::math_opt
