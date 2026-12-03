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

#ifndef ORTOOLS_MATH_OPT_VALIDATORS_LP_MODEL_VALIDATOR_H_
#define ORTOOLS_MATH_OPT_VALIDATORS_LP_MODEL_VALIDATOR_H_

#include "absl/status/status.h"
#include "ortools/math_opt/core/lp_model.h"

namespace operations_research::math_opt {

// Returns an error if `model` breaks one of the invariants of the
// corresponding parts of a ModelProto (the same as checked by ValidateModel()):
//  * For variables and linear constraints:
//    - ids are non-negative, not max(int64_t), and strictly increasing,
//    - lower_bounds and upper_bounds have the same size as ids,
//    - names is either empty or has the same size as ids,
//    - lower bounds are not NaN or +inf, upper bounds are not NaN or -inf.
//  * The objective offset is finite.
//  * For the objective linear coefficients:
//    - ids and values have the same size,
//    - ids are strictly increasing and are variable ids,
//    - values are finite.
//  * For the linear constraint matrix:
//    - row_ids, column_ids and coefficients have the same size,
//    - (row_id, column_id) pairs are strictly increasing in lexicographic
//      order,
//    - row_ids are linear constraint ids and column_ids are variable ids,
//    - coefficients are finite.
//
// Like for ModelProto, inverted bounds (lower bound > upper bound) are valid.
// Note that zero coefficients are also allowed.
//
// Unlike ValidateModel(), this does not depend on ModelProto or on the code
// validating the non-LP parts of models, which matters for binary size
// sensitive clients.
absl::Status ValidateLpModelView(const LpModelView& model);

}  // namespace operations_research::math_opt

#endif  // ORTOOLS_MATH_OPT_VALIDATORS_LP_MODEL_VALIDATOR_H_
