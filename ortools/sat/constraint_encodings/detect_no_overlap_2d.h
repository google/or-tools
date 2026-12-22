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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_2D_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_2D_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects un-modeled `no_overlap_2d` constraints from MIP 2D orthogonal
// packing formulations using either:
//   - 2-Boolean quadrant big-M / enforced linear encodings `(p_{ij}, q_{ij}) ∈
//     {0, 1}^2` (Chen–Lee–Shen / Onodera–Taniguchi–Tamaru), or
//   - 4-Boolean relative-position disjunction clauses `L_{ij} ∨ R_{ij} ∨
//     B_{ij} ∨ T_{ij}` (Beasley),
// including optional single-Boolean 90° rotation sizes (`offset + delta * r`),
// then removes the indicator Booleans made redundant by the detected
// constraints.
//
// Assumes constraints are canonical (`CanonicalizeConstraintsLazily()` is
// called at entry) and respects `context->params().infer_all_diffs()`.
//
// === Notation ===
//   - `u, v`: canonical non-fixed non-Boolean integer coordinate variables with
//     `u < v`.
//   - `S(r) = offset + delta * r` (`r ∈ BoolVars ∪ {none}` with domain
//     `[0, 1]`): positive affine size expression along a coordinate axis with
//     `min(S(0), S(1)) ≥ 1` (`AffineSize`).
//   - `(u, v, g_1, g_2, S, dir)`: guarded coordinate separation enforcing
//     `(g_1 ∧ g_2) => (u + S(r) ≤ v)` (`dir = forward`) or `(v + S(r) ≤ u)`
//     (`dir = backward`), with `g_1, g_2 ∈ Lits ∪ {⊤}` (`PairSeparation`).
//     It is *inactive-side redundant* when, with its guards off, its row
//     implies nothing beyond the domains of its variables.
//   - Corner `c = bit(l_1) + 2 * bit(l_2) ∈ {0, 1, 2, 3}` of a separation
//     guarded by literals `l_1, l_2` of two Boolean variables `b_1 < b_2`,
//     where `bit(l) = 1` iff `l` is a positive literal.
//   - `e = (P, Q)`: a 2D box-pair disjunction linking disjoint coordinate pairs
//     `P = {u_1, v_1}` and `Q = {u_2, v_2}` (`P ∩ Q = ∅`), enforcing 4-way
//     non-overlap `(P_fwd ∨ P_bwd ∨ Q_fwd ∨ Q_bwd)` (`BoxPairDisjunction`).
//   - `B_i = (x_i, y_i)`: a recovered 2D rectangle pairing an X-coordinate
//     start `x_i` and Y-coordinate start `y_i`, and `K`: a clique of `m ≥ 3`
//     such boxes.
//
// === Deductions (Lemmas) ===
//   - Lemma 1 (Quadrant & Clause Completeness):
//     (1) Quadrant completeness: If two distinct Boolean variables `{b_1, b_2}`
//         guard opposite separations `(u_1 + S_1 ≤ v_1)` and `(v_1 + S_2 ≤
//         u_1)` on pair `P` at corners `c_0 ≠ c_1`, and opposite separations
//         `(u_2 + T_1 ≤ v_2)` and `(v_2 + T_2 ≤ u_2)` on disjoint pair `Q` at
//         the remaining two corners `c_2, c_3` (`{c_0, c_1, c_2, c_3} =
//         {0, 1, 2, 3}`), then `P` and `Q` cannot overlap in 2D: every
//         assignment of `(b_1, b_2)` is one corner and activates one
//         separation.
//     (2) Clause completeness: If an un-enforced `bool_or` or `exactly_one`
//         clause `(l_1 ∨ l_2 ∨ l_3 ∨ l_4)` satisfies `l_1 => P_fwd`, `l_2 =>
//         P_bwd`, `l_3 => Q_fwd`, `l_4 => Q_bwd` on disjoint `P, Q`, then `P`
//         and `Q` cannot overlap in 2D.
//     * Example 1: On coordinates `P = {x_0, x_1}` and `Q = {y_0, y_1}` with
//       quadrant Booleans `(p, q) ∈ {0, 1}^2`:
//         `(0, 0) => x_0 + w_0 ≤ x_1`, `(1, 0) => x_1 + w_1 ≤ x_0`,
//         `(0, 1) => y_0 + h_0 ≤ y_1`, `(1, 1) => y_1 + h_1 ≤ y_0`,
//       i.e. corners `0, 1` on `P` and `2, 3` on `Q`. Because the 4 corners
//       are covered, boxes `0` and `1` are guaranteed disjoint in 2D.
//
//   - Lemma 2 (Coordinate Pairing & Consistent Axis 2-Coloring, heuristic):
//     In any clique `K` of `m ≥ 3` boxes, every link `e = (P, Q)` incident to
//     coordinate `x_i ∈ P` has `x_i`'s dual coordinate `y_i ∈ Q`. Hence
//     across the `deg ≥ 2` links incident to `x_i`, `y_i` is identified as
//     their most frequent dual partner (`count(y_i) = deg > 1 ≥ count(y')` for
//     `y' ≠ y_i`), and boxes are the mutual pairs `{x_i, y_i}`. Running a BFS
//     2-coloring across links (`axis(u_1) = axis(v_1) ≠ axis(u_2)`) assigns
//     consistent X and Y axes per connected component. This is a pairing
//     heuristic: soundness does not depend on it, since every link kept is
//     itself a valid 2D disjunction (Lemma 1) between the two boxes, and links
//     inconsistent with the coloring are dropped.
//     * Example 2: If `x_0` is linked with `{x_1, x_2}` alongside `Q_01 =
//       {y_0, y_1}` and `Q_02 = {y_0, y_2}`, coordinate `y_0` appears in both
//       dual pairs (`count = 2`) while `y_1, y_2` each appear once, identifying
//       `(x_0, y_0)` as a rectangle coordinate pair.
//
//   - Lemma 3 (Affine Box Sizes):
//     Let every pair `i ≠ j` of a clique `K` be linked, with X separation
//     sizes `S_{i,j}` (`x_i + S_{i,j} ≤ x_j` in one disjunct) and Y sizes
//     `T_{i,j}`. Taking `W_i = min_{j ∈ K \ {i}} S_{i,j}` and `H_i =
//     min_{j ∈ K \ {i}} T_{i,j}` pointwise in the rotation `r ∈ {0, 1}` (or
//     the constant minimum over both rotations if different rotation
//     Booleans appear) gives sizes `1 ≤ W_i ≤ S_{i,j}` and `1 ≤ H_i ≤ T_{i,j}`
//     under every rotation, so each disjunct `x_i + S_{i,j} ≤ x_j` implies
//     `x_i + W_i ≤ x_j` (and likewise on Y): the rectangles
//     `[x_i, x_i + W_i) × [y_i, y_i + H_i)` are pairwise disjoint, i.e.
//     `no_overlap_2d` holds over `K`.
//     * Example 3a: Box 0 with X sizes `S_{0,1} = 3` and `S_{0,2} = 2 + r`
//       gets `W_0(r) = min(3, 2 + r) = 2 + r` (`2` for `r = 0`, `3` for
//       `r = 1`).
//
//   - Lemma 4 (Covered Disjunction Elimination):
//     Assume (i) the 4 disjuncts are covered by one mandatory `no_overlap_2d`
//     box pair whose sizes dominate the separation sizes under every
//     rotation (`AffineSize::Dominates()`); (ii) every removed Boolean is a
//     free `[0, 1]` variable used exactly by the removed rows (and clause), so
//     not in the objective, the assumptions or `search_strategy`; (iii) every
//     removed row is inactive-side redundant; (iv) the 4 rows are distinct;
//     and (v) neither `keep_all_feasible_solutions_in_presolve()`,
//     `keep_symmetry_in_presolve()` nor `FIXED_SEARCH` is set. Then removing
//     the Booleans and rows is sound: by (i) the kept `no_overlap_2d` implies
//     the disjunction, and by (iii) a removed row constrains nothing once its
//     guards are off, so any solution of the reduced model extends by
//     choosing the Booleans of one satisfied disjunct.
//     (1) 4-Boolean `bool_or(l_1, l_2, l_3, l_4)` (not `exactly_one`): the
//         mapping model gets `bool_or(l_k)` then `[l_k] => sep_k`. Replayed in
//         reverse, each `[l_k] => sep_k` sets `l_k = 1` iff `sep_k` holds, and
//         the clause holds by (i).
//     (2) 2-Boolean quadrant `(b_1, b_2)`: the mapping model gets
//         `exactly_one(a_0, ..., a_3)`, `b_1 == a_1 + a_3`, `b_2 == a_2 +
//         a_3`, and the priority cascade `[a_c, ~a_{c+1}, ..., ~a_3] =>
//         sep_c` for `c = 0..3`, over 4 new removed corner literals. Replayed
//         in reverse (rows with a false enforcement literal are skipped, a
//         satisfied row fixes its free enforcement literals to true, a
//         violated one falsifies its first free one), the cascade sets
//         `a_c = 1` for the highest corner `c` whose separation holds and
//         falsifies the higher ones; the `exactly_one` then fixes the lower
//         ones to 0, and the bit equalities rebuild `(b_1, b_2)` as corner
//         `c`.
//     * Example 3: Under Example 1 with fixed sizes `(w_0, h_0)` and
//       `(w_1, h_1)` covered by an emitted `no_overlap_2d`, the pass removes
//       `(p, q)` and the 4 big-M separation rows. If postsolve sees only
//       `x_0 + w_0 ≤ x_1` hold (corner 0), the cascade gives `a_0 = 1`,
//       `a_1 = a_2 = a_3 = 0`, hence `p = a_1 + a_3 = 0` and
//       `q = a_2 + a_3 = 0`, the corner whose row is satisfied.
//
// === Recognition & Encoding in CP-SAT ===
//   - Step 1: Scans `kLinear` constraints via `ConstraintsOfType()` (`2 ≤
//     num_vars ≤ 5`, `num_enfs ≤ 2`, at most 3 Booleans and 4 literals in
//     total) extracting 1- and 2-guarded coordinate separations with optional
//     single-Boolean affine sizes `S(r)`.
//   - Step 2: Pairs 2-Boolean quadrants (`Lemma 1(1)`, at most 8 coordinate
//     pairs per Boolean pair) and 4-literal clauses (`Lemma 1(2)`, at most 16
//     separation combinations per clause) into `BoxPairDisjunction` links.
//   - Step 3: Recovers mutual box pairs `(x_i, y_i)` and assigns consistent
//     X/Y axes via BFS 2-coloring (`Lemma 2`).
//   - Step 4: Peels the 2-core of the box graph, extracts maximal cliques of
//     size `m ≥ 3` via `BinaryImplicationGraph::TransformIntoMaxCliques()`,
//     and skips cliques whose boxes all belong to one existing un-enforced
//     `kNoOverlap2D` (matching starts only: sizes are ignored, so a weaker
//     existing constraint can suppress a stronger emission — a missed
//     strengthening, never unsound).
//   - Step 5: Recovers affine box sizes (`Lemma 3`), checks every interval for
//     overflow before emitting anything, then emits the intervals (with an
//     auxiliary `end_var` and `start + size == end_var` only when a rotation
//     Boolean is active) and `kNoOverlap2D`.
//   - Step 6: Eliminates covered non-mutex 4-Boolean `bool_or` and 2-Boolean
//     quadrant disjunctions along with their linear separation rows when
//     presolve mode permits (`Lemma 4`).
//
// === Complexity & Termination ===
//   Notation: `N_lin` `kLinear` constraints, `N_s` separations, `N_l` links,
//   `N_b` boxes.
//   - Fast bailout `O(1)` when `infer_all_diffs()` is false or `< 4` linear
//     constraints exist, and immediate return when fewer than 4 separations
//     or 3 links exist.
//   - Step 1: `O(N_lin)` (at most 5 terms per row), charged to a
//     `DeterministicTimer`, with a `time_limit->LimitReached()` check per row.
//   - Step 2: `O(N_s log N_s)` bucketing; per Boolean pair bucket,
//     `O(|bucket| * 9)` pair search (stopped once more than 8 pairs exist)
//     plus `O(8^2 * 4^3)` corner matching; per clause, at most 16 separation
//     combinations. Charged, with a `LimitReached()` check per bucket.
//   - Step 3: `O(N_l)` hashing for the mates plus `O(N_b + N_l)` BFS, with a
//     `LimitReached()` check per component root.
//   - Steps 4–5: `O(N_b + N_l)` peeling; clique search bounded by
//     `merge_no_overlap_work_limit()`; `O(m * deg)` size recovery per clique.
//     `LimitReached()` is checked per component and per clique.
//   - Step 6: `O(1)` per removal candidate (4 rows), charged, with a
//     `LimitReached()` check per candidate.
FeasibilityStatus DetectNoOverlap2DConstraints(PresolveContext* context,
                                               SolverLogger* logger,
                                               TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_2D_H_
