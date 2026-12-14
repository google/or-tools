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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_EXPAND_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_EXPAND_H_

#include <stdint.h>

#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"

namespace operations_research {
namespace sat {

// Expands a given CpModelProto by rewriting complex constraints into
// simpler constraints.
// This is different from PresolveCpModel() as there is no reduction or
// simplification of the model. Furthermore, this expansion is mandatory.
FeasibilityStatus ExpandCpModel(PresolveContext* context);

// Linear constraints with a complex rhs need to be expanded at the end of the
// presolve. We do that at the end, because the presolve is allowed to simplify
// such constraints by updating the rhs. Also the extra variables we create are
// only linked by a few constraints to the rest of the model and should not be
// pre-solvable.
void FinalExpansionForLinearConstraint(PresolveContext* context);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_EXPAND_H_
