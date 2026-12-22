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

#ifndef ORTOOLS_SAT_INFERRED_CONSTRAINTS_H_
#define ORTOOLS_SAT_INFERRED_CONSTRAINTS_H_

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Exact, redundant constraints inferred once from the presolved `CpModelProto`
// and shared immutably across worker subsolvers via `SharedClasses`.
//
// =============================================================================
// 1. Scope, Soundness, Non-Mutation Invariant & Lifecycle
// =============================================================================
// - Exactness: Every inferred constraint is a logical consequence of
//   `CpModelProto` -- any feasible solution of `CpModelProto` must satisfy it.
// - Scope: Only individual implied CP-SAT constraints (e.g., `cumulative`, and
//   potentially `no_overlap`, `circuit`, etc.) that are materialized
//   selectively into propagators, LP relaxations, or cut generators belong
//   here. Whole subproblem relaxations / structural models built for
//   specialized LNS or local-search heuristics (such as `SchedulingRelaxation`
//   for JSSP in `scheduling_model.{h,cc}` /
//   `SharedClasses::scheduling_relaxation`, or a full 2D bin-packing
//   subproblem) do NOT belong here.
// - Non-mutation: `CpModelProto` is strictly read-only here. Inferred
//   constraints are NEVER inserted into or removed from
//   `CpModelProto::constraints`, and the original constraints they were
//   inferred from are NEVER removed. Keeping the proto untouched avoids
//   perturbing presolve, solution postsolve, violation local search, and
//   `DetectSchedulingProblems()` (which otherwise would have to detect and
//   discard redundant cumulatives).
//
// Lifecycle:
//   1. After presolve completes, `SharedClasses::SharedClasses()` runs
//      `DetectInferredConstraints(*presolved_proto)` once and stores the
//      resulting immutable `InferredConstraints` (skipped if the time limit is
//      reached or if LRAT proof checking/output is enabled, matching
//      `SharedRootLpBasis` since `LoadInferredConstraintsForWorker()` runs
//      after `LratProofHandler::EndProblemClauses()` and does not emit LRAT
//      proofs for synthesized constraints/cuts).
//   2. `SharedClasses::RegisterSharedClassesInLocalModel()` registers the
//      shared instance on each full-model worker's local `Model` (LNS
//      fragments and postsolve models do NOT register it, because their proto
//      variable/constraint indices differ).
//   3. Inside `LoadCpModel()`, `LoadInferredConstraintsForWorker()` reads the
//      shared instance and selectively attaches propagators and/or LP
//      relaxation cache entries (`InferredConstraintsCache`) to the worker
//      according to each entry's policy flags.
//
// All variable, literal, and constraint indices stored here refer directly to
// the presolved proto P passed to `DetectInferredConstraints(P)`.
//
// =============================================================================
// 2. Cumulative Constraints
// =============================================================================
//
// 2.1 Unified Mathematical Schema
// -------------------------------
// Semantically, an `InferredCumulative` is identical to a standard
// unconditional `CumulativeConstraintProto` whose `capacity` is a linear
// expression in binary literals over mandatory intervals with constant
// demands (there is no subtle semantic difference). It is stored as a
// lightweight C++ struct rather than a `CumulativeConstraintProto` plus
// side-table `IntervalConstraintProto`s so that it can carry:
//   - per-worker attachment policy flags (`add_basic_propagator`, etc.),
//   - recovered `end_upper_bounds` (`end <= target + rhs`) to register in
//     `RootLevelLinear2Bounds` for `DetectMakespanFromPrecedences()`, and
//   - direct `AffineExpr` / `existing_interval` references without maintaining
//     a dual index space for synthesized intervals outside `CpModelProto`.
//
// Let P be the presolved `CpModelProto` with integer/Boolean variables x.
// Each `InferredCumulative` entry specifies a logically implied cumulative
// constraint over mandatory intervals I = {1, ..., m}:
//
//   forall t in Z:
//     sum_{i in I : t in [start_i, end_i)} demand_i
//       <= capacity_offset + sum_{(lit, c) in capacity_literals} c * val(lit),
//
// where:
//   - `demand_i >= 0` is a constant integer demand;
//   - `[start_i, end_i)` is either an existing unconditional proto interval
//     (`existing_interval >= 0`) or a synthesized mandatory interval with
//     `end_i = start_i + duration_i`;
//   - `capacity_offset` is a constant integer (the full capacity when
//     `capacity_literals` is empty);
//   - each `(lit, c)` in `capacity_literals` contributes `c * 1` if signed
//     proto literal `lit` is true and `0` otherwise.
//
// 2.2 Recognized Structures & Soundness
// -------------------------------------
// (a) `Source::kDisjunctiveUnion` (partial FJSSP machine components):
//     Let M be the set of unconditional `no_overlap` constraints ("machines").
//     Consider optional intervals that appear in exactly one machine and have
//     a single enforcement literal, grouped by complete unconditional
//     `exactly_one` constraints (or complementary pairs `{b, ~b}`). Join two
//     machines by an edge whenever an alternative group spans both, and let C
//     be a connected component with `1 < |C| < |M|` (strictly partial: single-
//     machine components are trivial and global components `|C| == |M|` add
//     overhead without LB gain in ablations).
//     - Soundness: Every unconditional interval on a machine in C uses 1 unit
//       of capacity in C, and every complete alternative group in C executes
//       exactly one alternative (all sharing the same `start` expression) on a
//       machine in C. At any time t, at most one active interval can occupy
//       each machine in C, so at most `|C|` intervals overlap t.
//     - Duration & makespan recovery: When an alternative group has varying
//       fixed durations and presolve deleted its unconditional main interval,
//       we match an existing affine proto expression `scale * v + offset`
//       (from enforced 1-variable equalities, `bool_and` + contrapositives, or
//       a deterministic 2-duration single-alternative fallback), falling back
//       to `d_min + sum (d_j - d_min) * lit_j`. Any 3-term linear constraint
//       `start + dur <= target + rhs` (or equality) is recorded in
//       `end_upper_bounds` (or `exact_end`) so `RootLevelLinear2Bounds` and
//       `DetectMakespanFromPrecedences()` recover makespan-based cuts.
//     - Skipped when P already contains an unconditional `kCumulative`.
//     - Policy (from 16-worker ablations): `add_cuts = true` (attached
//       only when `linearization_level > 1 && cut_level > 0`), all other flags
//       `false`.
//
// (b) `Source::kNoOverlap2dProjection` (2D bin-packing axis projections):
//     Let B be the set of unconditional `no_overlap_2d` constraints ("bins").
//     For each bin b in B and axis dim in {0, 1}, let
//       L_{b, 1-dim} = max_{r in b} end_max(r_{1-dim})
//                    - min_{r in b} start_min(r_{1-dim})
//     be the bounding span of bin b along the perpendicular axis. If bin b has
//     no unconditional rectangle, we find the tightest common proto literal
//     `u_b` implied by every optional rectangle's presence literal in b (via
//     single-enforced `bool_and`, `at_most_one`, and `exactly_one`); otherwise
//     b is treated as always active and contributes `L_{b, 1-dim}` to
//     `capacity_offset`. Mandatory items -- unconditional rectangles in each
//     bin (including identical fixed rectangles deduplicated by presolve across
//     distinct bins), or complete `exactly_one` / `{b, ~b}` groups whose
//     optional rectangles lie in distinct bins of B and share the exact same
//     `(start_dim, fixed_size_dim, fixed_size_{1-dim})` -- project to one
//     mandatory interval per item along axis dim with demand `size_{1-dim}`.
//     - Soundness: At any coordinate t along axis dim, active rectangles in
//       bin b overlapping t are pairwise disjoint along axis 1-dim inside a
//       span of length `L_{b, 1-dim}`, and no rectangle in b is active when
//       `u_b = 0`. Summing over all bins b in B gives the cumulative bound.
//     - Emitted only when at least one bin has a variable activity literal
//       `u_b` (otherwise the capacity is constant `sum L_b`) and P contains no
//       unconditional `kCumulative`.
//     - Policy (from 3-seed 16-worker 2dpack ablations):
//       `add_basic_propagator = true` (`TimeTablingPerTask` on all workers),
//       `run_shaving_dff = true` (checked via
//       `CheckInferredConstraintsForShaving` in `ObjectiveShavingSolver`),
//       `add_lp_relaxation = false`, `add_cuts = false`.
//
// =============================================================================
// 3. Per-Pass Runtime Complexity
// =============================================================================
// Let |C_P| be the number of constraints in P, N_I the total number of
// intervals in unconditional `no_overlap` constraints, N_R the total number of
// rectangles in unconditional `no_overlap_2d` constraints, and E_3 the number
// of 3-term linear constraints. Detection runs once per solve in O(|C_P| + N_I
// * alpha(|M|) + E_3) for `kDisjunctiveUnion`, plus O(|C_P| + N_R + sum_b |O_b|
// * d_min(b)) for `kNoOverlap2dProjection` (where O_b is the set of distinct
// optional literals in bin b and d_min(b) is the minimum implication + clique
// degree among them, using timestamped membership without quadratic clique
// expansion). Worker loading is linear in the emitted `intervals` and
// `end_upper_bounds`, and is skipped completely by workers whose parameters
// match none of the entry's enabled policy flags.
struct InferredCumulative {
  enum class Source {
    // Partial connected component of unconditional `no_overlap` constraints.
    kDisjunctiveUnion,
    // Axis projection of unconditional `no_overlap_2d` constraints.
    kNoOverlap2dProjection,
  };

  struct Interval {
    // If `>= 0`, index of an existing unconditional interval constraint in P
    // to reuse directly; all synthesis fields below are ignored.
    int existing_interval = -1;

    // Constant demand `>= 0`.
    int64_t demand = 1;

    // Synthesis fields (used only when `existing_interval == -1`):
    // Proto affine start expression `coeff * var + offset` (`var == -1` if
    // constant).
    AffineExpr start;
    // Lower/upper bounds on duration (`0 <= min_duration <= max_duration`).
    int64_t min_duration = 0;
    int64_t max_duration = 0;
    // If present, existing proto affine duration expression
    // `scale * var + offset` (or constant when `var == -1`).
    std::optional<AffineExpr> duration_expr;
    // When `duration_expr` is `std::nullopt`, `(proto_lit, dur)` pairs defining
    // the exact duration `min_duration + sum (dur - min_duration) * val(lit)`
    // over a mutually exclusive alternative group (at least one true).
    std::vector<std::pair<int, int64_t>> alt_lit_durs;
    // Optional exact proto affine end expression `var + offset` recovered from
    // a 3-term linear equality `start + dur == var + offset`.
    std::optional<AffineExpr> exact_end;
    // Optional recovered upper bounds `end <= target_var + rhs` (when
    // `exact_end` is `std::nullopt`), registered in `RootLevelLinear2Bounds`.
    std::vector<std::pair<int, int64_t>> end_upper_bounds;
  };

  Source source = Source::kDisjunctiveUnion;

  // Constant part of the RHS capacity bound.
  int64_t capacity_offset = 0;
  // Optional variable capacity terms `(signed_proto_lit, coeff)` with
  // `coeff > 0`.
  std::vector<std::pair<int, int64_t>> capacity_literals;

  // Mandatory intervals participating in this cumulative relaxation.
  std::vector<Interval> intervals;

  // Per-worker attachment policy (evaluated against each worker's parameters).
  bool add_basic_propagator = false;  // `TimeTablingPerTask` in LoadCpModel().
  bool run_shaving_dff = false;       // DFF overload check in shaving solver.
  bool add_lp_relaxation = false;     // `AddCumulativeRelaxation()` (lin > 0).
  bool add_cuts = false;  // `AddCumulativeCutGenerator()` (lin > 1).
};

struct InferredConstraints {
  int num_proto_variables = 0;
  int num_proto_constraints = 0;

  // Cumulative constraints (see section 2 above).
  std::vector<InferredCumulative> cumulatives;

  bool empty() const { return cumulatives.empty(); }
};

// Detects redundant implied constraints from a presolved `CpModelProto` without
// modifying it. Safe to call once in `SharedClasses`.
InferredConstraints DetectInferredConstraints(const CpModelProto& model_proto);

// Materializes any entries of the `InferredConstraints` registered on `model`
// whose policy flags match `model`'s `SatParameters`. No-op if none is
// registered or if LRAT proof checking/output is enabled.
void LoadInferredConstraintsForWorker(const CpModelProto& model_proto,
                                      Model* model);

// Runs root-level propagation (`TimeTablingPerTask`,
// `AddCumulativeOverloadCheckerDff`, and a direct full-horizon DFF check via
// `OrthogonalPackingInfeasibilityDetector` without the coarse `floor(C / d)`
// pre-filter) on `inferred.cumulatives` entries with `run_shaving_dff == true`
// against `shaved_proto` (whose objective has been restricted to
// `[lb, target_ub]`, before presolving `shaved_proto`). Full-horizon mandatory
// intervals are subtracted from capacity and identical fixed intervals are
// merged, matching `PresolveCumulative`. Returns `false` if proven infeasible
// (allowing the caller to raise the objective lower bound to `target_ub + 1`),
// and `true` otherwise.
bool CheckInferredConstraintsForShaving(const CpModelProto& shaved_proto,
                                        const InferredConstraints& inferred,
                                        TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_INFERRED_CONSTRAINTS_H_
