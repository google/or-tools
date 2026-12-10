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

// A minimal, proto-free representation of a linear program (LP), with the same
// layout as the LP parts of ModelProto (see model.proto).
//
// LpModelView is a non-owning view (a struct of absl::Span), and LpModel owns
// the numeric data behind such a view. They exist so that LP solvers (e.g.
// GLOP, see solvers/glop_bridge.h) can be fed from either a ModelProto or a
// non-proto source (e.g. a math_opt::Model) without depending on ModelProto,
// which matters for binary size sensitive clients (e.g. Android apps).
//
// This library intentionally does not depend on any proto. See lp_model_proto.h
// for building an LpModelView from a ModelProto, and
// validators/lp_model_validator.h for validating an LpModelView.
//
// Unlike ModelProto, there is no support for integer variables, quadratic
// terms, or any other kind of constraint than linear constraints.

#ifndef ORTOOLS_MATH_OPT_CORE_LP_MODEL_H_
#define ORTOOLS_MATH_OPT_CORE_LP_MODEL_H_

#include <cstdint>
#include <string>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"

namespace operations_research::math_opt {

////////////////////////////////////////////////////////////////////////////////
// Views
//
// The views below have the same layout and invariants as the corresponding
// protos (VariablesProto, LinearConstraintsProto, SparseDoubleVectorProto and
// SparseDoubleMatrixProto), see ValidateLpModelView() in
// validators/lp_model_validator.h for details. They don't own the data.
////////////////////////////////////////////////////////////////////////////////

// View of the variables of an LP, see VariablesProto.
//
// The `names` are either empty (no names) or have one element per variable.
struct LpVariablesView {
  absl::Span<const int64_t> ids;
  absl::Span<const double> lower_bounds;
  absl::Span<const double> upper_bounds;
  absl::Span<const absl::string_view> names;
};

// View of the linear constraints of an LP, see LinearConstraintsProto.
//
// The `names` are either empty (no names) or have one element per constraint.
struct LpLinearConstraintsView {
  absl::Span<const int64_t> ids;
  absl::Span<const double> lower_bounds;
  absl::Span<const double> upper_bounds;
  absl::Span<const absl::string_view> names;
};

// View of a sparse vector, see SparseDoubleVectorProto.
struct LpSparseDoubleVectorView {
  absl::Span<const int64_t> ids;
  absl::Span<const double> values;
};

// View of a sparse matrix in coordinate format, see SparseDoubleMatrixProto.
struct LpSparseDoubleMatrixView {
  absl::Span<const int64_t> row_ids;
  absl::Span<const int64_t> column_ids;
  absl::Span<const double> coefficients;
};

// View of an LP, i.e. of the data read by LP solvers in a ModelProto:
//
//   min/max  objective_offset + sum_j c_j x_j
//   s.t.     lb_i <= sum_j A_ij x_j <= ub_i    for each linear constraint i
//            l_j  <= x_j            <= u_j     for each variable j
struct LpModelView {
  absl::string_view name;
  bool maximize = false;
  double objective_offset = 0.0;
  LpVariablesView variables;
  LpSparseDoubleVectorView objective_linear_coefficients;
  LpLinearConstraintsView linear_constraints;
  // Row ids are linear constraint ids, column ids are variable ids.
  LpSparseDoubleMatrixView linear_constraint_matrix;
};

////////////////////////////////////////////////////////////////////////////////
// Owning versions
//
// The structs below own the numeric data of the corresponding views, and can
// be modified freely.
//
// Names are NOT owned: they are absl::string_view that typically point to the
// names stored in the model this LpModel was built from (e.g. a
// math_opt::Model). This avoids copying all names. The pointed strings must
// outlive this LpModel and the views built from it.
////////////////////////////////////////////////////////////////////////////////

struct LpVariables {
  std::vector<int64_t> ids;
  std::vector<double> lower_bounds;
  std::vector<double> upper_bounds;
  // Not owned, see above. Either empty, or one element per variable.
  std::vector<absl::string_view> names;

  LpVariablesView View() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
};

struct LpLinearConstraints {
  std::vector<int64_t> ids;
  std::vector<double> lower_bounds;
  std::vector<double> upper_bounds;
  // Not owned, see above. Either empty, or one element per constraint.
  std::vector<absl::string_view> names;

  LpLinearConstraintsView View() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
};

struct LpSparseDoubleVector {
  std::vector<int64_t> ids;
  std::vector<double> values;

  LpSparseDoubleVectorView View() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
};

struct LpSparseDoubleMatrix {
  std::vector<int64_t> row_ids;
  std::vector<int64_t> column_ids;
  std::vector<double> coefficients;

  LpSparseDoubleMatrixView View() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
};

// An LP, see LpModelView.
struct LpModel {
  std::string name;
  bool maximize = false;
  double objective_offset = 0.0;
  LpVariables variables;
  LpSparseDoubleVector objective_linear_coefficients;
  LpLinearConstraints linear_constraints;
  LpSparseDoubleMatrix linear_constraint_matrix;

  // Returns a view of this model. The view is invalidated by any modification
  // of the vectors of this model.
  LpModelView View() const ABSL_ATTRIBUTE_LIFETIME_BOUND;
};

}  // namespace operations_research::math_opt

#endif  // ORTOOLS_MATH_OPT_CORE_LP_MODEL_H_
