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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_CONSTRAINT_ENCODINGS_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_CONSTRAINT_ENCODINGS_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Single entry point of the constraint-encoding conversions: recognizes MIP
// and SAT encodings of high-level constraints in `*context`, adds the
// equivalent (or implied) native CP-SAT constraints (`kRoutes`, `kCircuit`,
// `kNoOverlap`, `kAllDiff`, `kNoOverlap2D`, `kCumulative`), and removes the
// encoding constraints made redundant by them when presolve settings permit.
//
// Does not perform general domain/SAT presolve. Returns `kOk` immediately if
// `context->params().convert_encoded_constraints()` is false or the time
// limit is reached, and `kUnsat` if a pass proves infeasibility.
// Canonicalizes the constraints (`CanonicalizeConstraintsLazily()`) first.
//
// === Order of the passes ===
//   1. `DetectRoutesConstraints()` (`detect_routes.h`): `kRoutes` / `kCircuit`
//      from MTZ and positional formulations.
//   2. `DetectLinearOrderingNoOverlapConstraints()`
//      (`detect_linear_ordering.h`): `kNoOverlap` / `kAllDiff` from
//      linear-ordering (tournament) formulations.
//   3. `DetectNoOverlapConstraints()` (`detect_no_overlap.h`): `kNoOverlap` /
//      `kAllDiff` from pairwise big-M, clause and positional disjunctions.
//   4. `DetectNoOverlap2DConstraints()` (`detect_no_overlap_2d.h`):
//      `kNoOverlap2D` from 2D packing disjunctions.
//   5. `DetectCumulativeConstraints()` (`detect_cumulative.h`): `kCumulative`
//      / `kNoOverlap` from time-indexed encodings.
//   The more specific structures are recognized first, so that they claim
//   their encoding constraints before the more generic pairwise detectors
//   (3, 4) see them. The time-indexed detector runs last because it only adds
//   constraints, and it skips a resource already implied by an existing
//   `kNoOverlap` / `kCumulative`, including those just added by passes 2-3.
//   Passes 2-5 do nothing when `infer_all_diffs()` is false.
//
// === Call sites (`cp_model_presolve.cc`) ===
//   The function runs at most twice per presolve:
//   - At the start of presolve, after the initial domain canonicalization and
//     before `PresolveToFixPoint()`, expansion, symmetry detection and
//     probing. This call always runs (regardless of
//     `keep_symmetry_in_presolve()`) and sees constraints close to the user
//     model: not yet expanded, no `at_most_one` extracted from linear
//     constraints, no `exactly_one` recovered from clauses, and no full value
//     encodings extracted by `ExtractEncodingFromLinear()`.
//   - During presolve iteration 0, after expansion, SAT presolve,
//     `at_most_one` extraction, probing / clique merging, `ProcessSetPPC()`
//     and `TransformClausesToExactlyOne()`, and only when
//     `keep_symmetry_in_presolve()` is false. This call can see the full value
//     encodings, the recovered `at_most_one` / `exactly_one` constraints, and
//     variables already replaced by their affine representatives. Constraints
//     added by this call are not expanded (the model is already expanded),
//     which is fine since every emitted constraint is native.
//   TODO(user): The first call ignores `keep_symmetry_in_presolve()`, and an
//   existing constraint whose start variable was replaced by an affine
//   representative between the two calls is not recognized as already
//   covering a time-indexed resource, which may emit a duplicate.
FeasibilityStatus ConvertEncodedConstraints(PresolveContext* context,
                                            SolverLogger* logger,
                                            TimeLimit* time_limit);

// Logs a concise summary of converted constraints and removed redundant
// encoding scaffolding recorded in `context`, or emits nothing when no
// constraint-encoding conversion rules were applied.
void LogConstraintEncodingSummary(const PresolveContext& context,
                                  SolverLogger* logger);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_CONSTRAINT_ENCODINGS_H_
