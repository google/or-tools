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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_DETECT_ROUTES_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_DETECT_ROUTES_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects vehicle routing problems encoded with degree constraints
// (exactly_one or linear sum == 1) and Miller-Tucker-Zemlin (MTZ) / strict
// precedence linear constraints, and adds the corresponding redundant native
// kRoutes constraint.
//
// In addition to adding the kRoutes constraint, when a customer has multiple
// parallel depot arcs (for example, arcs to several depot copies in a
// giant-tour formulation), this pass collapses them into a new auxiliary
// Boolean variable `agg <=> OR(literals)` (adding a `bool_or` constraint, the
// implications `lit => agg`, and the corresponding `solution_crush` rule) so
// the routes constraint has a single arc per `(0, node)` / `(node, 0)` pair.
// Because this can create new variables, callers that preserve cached
// symmetries (`keep_symmetry_in_presolve`) should not invoke this after
// symmetry detection.
//
// Assumes constraints have been canonicalized (`CanonicalizeConstraintsLazily`
// is called at entry).
//
// AI-generated code with no in-depth review.
FeasibilityStatus DetectRoutesConstraints(PresolveContext* context,
                                          SolverLogger* logger,
                                          TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_DETECT_ROUTES_H_
