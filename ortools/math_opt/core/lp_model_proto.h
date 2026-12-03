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

// Utilities to build the views of lp_model.h from MathOpt protos.
//
// Numeric data is not copied, the views point directly to the repeated fields
// of the protos. Only names are converted, to arrays of absl::string_view (as
// google::protobuf::RepeatedPtrField<std::string> is not contiguous).

#ifndef ORTOOLS_MATH_OPT_CORE_LP_MODEL_PROTO_H_
#define ORTOOLS_MATH_OPT_CORE_LP_MODEL_PROTO_H_

#include <string>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/model.pb.h"
#include "ortools/math_opt/sparse_containers.pb.h"

namespace operations_research::math_opt {

// A view of the LP part of a ModelProto, i.e. of the data read by LP solvers.
// The non-LP parts of the model (integrality, quadratic terms, non-linear
// constraints, auxiliary objectives, ...) are ignored, callers must check
// separately that there are none if needed.
//
// The ModelProto must outlive this object, which is not copyable or movable
// (as the view points to the names arrays it owns).
class LpModelProtoView {
 public:
  explicit LpModelProtoView(
      const ModelProto& model ABSL_ATTRIBUTE_LIFETIME_BOUND);

  LpModelProtoView(const LpModelProtoView&) = delete;
  LpModelProtoView& operator=(const LpModelProtoView&) = delete;

  const LpModelView& view() const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return view_;
  }

 private:
  const std::vector<absl::string_view> variable_names_;
  const std::vector<absl::string_view> linear_constraint_names_;
  const LpModelView view_;
};

namespace internal {

// Helpers to build views of the LP parts of MathOpt protos. They are used by
// LpModelProtoView and to read the LP parts of a ModelUpdateProto (see
// solvers/glop_bridge.cc). Prefer LpModelProtoView for ModelProto.

// Returns views of the input names (that must outlive the result).
std::vector<absl::string_view> MakeNameViews(
    const google::protobuf::RepeatedPtrField<std::string>& names
        ABSL_ATTRIBUTE_LIFETIME_BOUND);

// Returns a view of the input proto, using `names` for the names (typically
// the result of MakeNameViews(variables.names())). Both inputs must outlive the
// result.
LpVariablesView MakeLpView(const VariablesProto& variables
                               ABSL_ATTRIBUTE_LIFETIME_BOUND,
                           absl::Span<const absl::string_view> names);

// Returns a view of the input proto, using `names` for the names (typically
// the result of MakeNameViews(linear_constraints.names())). Both inputs must
// outlive the result.
LpLinearConstraintsView MakeLpView(
    const LinearConstraintsProto& linear_constraints
        ABSL_ATTRIBUTE_LIFETIME_BOUND,
    absl::Span<const absl::string_view> names);

// Returns a view of the input proto (that must outlive the result).
LpSparseDoubleVectorView MakeLpView(
    const SparseDoubleVectorProto& vector ABSL_ATTRIBUTE_LIFETIME_BOUND);

// Returns a view of the input proto (that must outlive the result).
LpSparseDoubleMatrixView MakeLpView(
    const SparseDoubleMatrixProto& matrix ABSL_ATTRIBUTE_LIFETIME_BOUND);

}  // namespace internal

}  // namespace operations_research::math_opt

#endif  // ORTOOLS_MATH_OPT_CORE_LP_MODEL_PROTO_H_
