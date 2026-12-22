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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_LINEAR_ORDERING_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_LINEAR_ORDERING_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects Dyer–Wolsey / Potts linear-ordering MIP scheduling formulations
// (start-time or completion-time equalities over pairwise ordering Booleans
// backed by a tournament and transitivity clauses), adds the implied
// `kNoOverlap` (or `kAllDiff` for unit durations), and removes the pure
// transitivity clauses once they are implied by the added constraint.
//
// Assumes constraints are canonical (`CanonicalizeConstraintsLazily()` is
// called at entry). Does nothing unless `context->params().infer_all_diffs()`.
//
// === Notation ===
//   - A job is an integer variable `V_i` (a start or completion time). Jobs
//     are indexed by `i, j, k`.
//   - `K`: a set of `m = |K| >= 3` jobs (a clique of the link graph, Step 5).
//   - `δ_{j,i}`: a Boolean literal meaning "job `j` precedes job `i`".
//   - `d_i >= 1`: the duration of job `i`.
//   - Normalized equality of job `i`: `V_i = b_i + Σ_{l ∈ T_i} w_l · l`, where
//     `b_i` is an integer constant, `T_i` is a set of distinct literals and
//     every weight `w_l >= 1` (negative weights are moved onto the negated
//     literal, `w · l = w + (-w) · ¬l` for `w < 0`).
//   - `B`: the common baseline of `K`; `s_i ∈ {0, -d_i}`: the shift of job `i`
//     (`0` in start form, `-d_i` in completion form). Job `i` executes in the
//     interval `I_i = [V_i + s_i, V_i + s_i + d_i)`.
//   - `D = Σ_{k ∈ K} d_k`: the total duration of `K`.
//
// === Deductions (Lemmas) ===
// The hypotheses below are numbered (H1)-(H5) and referenced by the code.
//   (H1) Exactness: for every `i ∈ K`, `T_i = {δ_{j,i} : j ∈ K \ {i}}` (the
//        `m - 1` peer literals are pairwise distinct and are the only
//        literals of the equality), and `w_{δ_{j,i}} = d_j`.
//   (H2) Uniform form: either `b_i = B` for all `i` (start form, `s_i = 0`)
//        or `b_i - d_i = B` for all `i` (completion form, `s_i = -d_i`).
//        Combined with (H1): `V_i + s_i = B + Σ_{j ≠ i} d_j · δ_{j,i}`.
//   (H3) Tournament: `δ_{i,j} + δ_{j,i} = 1` for all `i ≠ j` (either
//        `δ_{j,i} = ¬δ_{i,j}`, or an un-enforced size-2 `exactly_one` /
//        `sum == 1`).
//   (H4) Transitivity: `δ_{i,j} ∧ δ_{j,k} ⇒ δ_{i,k}` for all distinct
//        `i, j, k ∈ K`.
//   (H5) The model contains `no_overlap({I_i : i ∈ K})` with EXACTLY the sizes
//        `d_i` and shifts `s_i` (or, when all `d_i = 1`, an equivalent
//        `all_diff`).
//
//   - Lemma 1 (Ordering ⇒ no-overlap). Under (H1)-(H4), the intervals
//     `{I_i : i ∈ K}` are pairwise disjoint.
//     Proof: (H3) and (H4) make `δ` an acyclic tournament, i.e. a total order
//     `π` on `K` with `δ_{j,i} = 1` iff `j <_π i`. By (H2),
//     `V_i + s_i = B + Σ_{j <_π i} d_j`. Hence for `i <_π j`:
//       `(V_j + s_j) - (V_i + s_i) = d_i + Σ_{i <_π k <_π j} d_k >= d_i`,
//     so `I_i` ends before `I_j` starts. If all `d_i = 1`, this is
//     `all_diff({V_i + s_i})`.
//     Without (H1) the lemma is false: an extra literal in `T_i` can shift
//     `V_i` arbitrarily (Example 3).
//     * Example 1: `d = (4, 7, 2)`, `B = 3`, completion form (`b_i = 3 + d_i`):
//         `C_0 = 7 + 7 δ_{1,0} + 2 δ_{2,0}`,
//         `C_1 = 10 + 4 δ_{0,1} + 2 δ_{2,1}`,
//         `C_2 = 5 + 4 δ_{0,2} + 7 δ_{1,2}`.
//       For the order `2, 0, 1`: `C_0 = 7 + 2 = 9`, `C_1 = 10 + 4 + 2 = 16`,
//       `C_2 = 5`, i.e. `I_2 = [3, 5)`, `I_0 = [5, 9)`, `I_1 = [9, 16)`.
//
//   - Lemma 2 (No-overlap ⇒ transitivity). Under (H1), (H2), (H3) and (H5),
//     every assignment satisfying the equalities, the tournament and the
//     `no_overlap` also satisfies (H4); the transitivity clauses are then
//     redundant and can be removed.
//     Proof: let `X_i = V_i + s_i - B = Σ_{j ≠ i} d_j · δ_{j,i}` (H2). Since
//     every `δ` is 0 or 1, `0 <= X_i <= D - d_i`, so every `I_i - B` lies in
//     `[0, D)`. By (H5) the `m` intervals are disjoint and their lengths sum
//     to `D`, so they tile `[0, D)`: sorting `K` by `X` gives an order `σ`
//     with `X_i = Σ_{j <_σ i} d_j`. By induction on `σ`, `δ_{j,i} = 1` iff
//     `j <_σ i`: the first job `i_1` has `X_{i_1} = 0`, and since all
//     weights are `>= 1` every `δ_{j,i_1} = 0`, so `δ_{i_1,j} = 1` (H3);
//     removing `i_1` subtracts `d_{i_1}` from every other `X_j` and the same
//     argument applies to the next job. Hence `δ` is the total order `σ`,
//     which is transitive.
//     Without (H5) the lemma is false: a weaker existing `no_overlap` (e.g.
//     shorter intervals) does not force the tiling (Example 4). Hence the
//     clauses are only removed when this pass emitted the exact constraint,
//     or when an equivalent `all_diff` (same variables, offsets differing by
//     a common constant) already exists.
//     * Example 2: in Example 1 (`D = 13`, tiled range `[3, 16)`), the values
//       `C = (9, 16, 5)` give `X = (2, 9, 0)`. `X_2 = 0` forces
//       `δ_{0,2} = δ_{1,2} = 0`; then `X_0 = 7 δ_{1,0} + 2 = 2` forces
//       `δ_{1,0} = 0`: the tournament is the order `2, 0, 1`.
//     * Example 3 (H1 violated): unit durations, start form, `x = δ_{0,1}`,
//       `y = δ_{0,2}`, `u = δ_{1,2}` and an extra Boolean `z`:
//       `V_0 = ¬x + ¬y + z`, `V_1 = x + ¬u`, `V_2 = y + u`. Then
//       `x = y = u = z = 1` satisfies (H3), (H4) and gives `V = (1, 1, 2)`:
//       `all_diff` is not implied.
//     * Example 4 (H5 violated): `d = (1, 2, 3)`, start form, `B = 0`:
//       `V_0 = 2 ¬x + 3 ¬y`, `V_1 = x + 3 ¬u`, `V_2 = y + 2 u`, with
//       `V_0 ∈ [3, 4]`, `V_1 ∈ [0, 2]` and an existing `no_overlap` of SIZE-1
//       intervals `[V_i, V_i + 1)`. `V_0 = 3` forces `x = 1, y = 0` and
//       `V_1 <= 2` forces `u = 1`: the cycle `0 → 1 → 2 → 0`, forbidden by
//       (H4), so the model is infeasible. Without the clauses,
//       `V = (3, 1, 2)` satisfies the size-1 `no_overlap`.
//
// === Recognition in CP-SAT ===
//   - Step 1 (Equalities): scans un-enforced `kLinear` equalities
//     `α · V + Σ_t c_t · β_t == rhs` with one non-Boolean `V` and `>= 2`
//     Boolean variables `β_t` (`TryCollectLinearValueEq()`), and normalizes
//     them into `V = b_i + Σ_{l ∈ T_i} w_l · l` (requires `α` to divide
//     `rhs` and every `c_t`; the weight of `β_t` is `-c_t / α`). Size-2
//     equalities are parsed as tournament pairs
//     (`TryCollectLinearBooleanCardinality()`).
//   - Step 2 (Transitivity index): every un-enforced 3-literal `kBoolOr` and
//     3-literal `kLinear` row with `±1` coefficients that encodes a clause is
//     indexed by its 3 implications `l_1 ∧ l_2 ⇒ l_3`. A one-sided row is
//     removable; a two-sided row (another bound is active) is not.
//   - Step 3 (Tournament partners): literal pairs `l + l' == 1` from
//     un-enforced size-2 `kExactlyOne` and Step 1 (negation `l' = ¬l` is
//     implicit).
//   - Step 4 (Pair links): for two equalities `i < j` (different `V`), a link
//     is a pair `(δ_{j,i} ∈ T_i, δ_{i,j} ∈ T_j)` of tournament partners.
//     Pairs with two different links are ambiguous and dropped.
//   - Step 5 (Cliques): `FindCliquesInComponent()` on the link graph
//     restricted to equalities with `>= 2` links.
//   - Step 6 (Verification): for each clique `K`, checks uniform durations
//     (the weight of `δ_{i,j}` in `T_j` is the same `d_i` for all `j`), (H2),
//     (H1) by key-set equality, (H4) on all `m (m - 1) (m - 2)` ordered
//     triples, and interval overflow (`CanSafelyCreateInterval()`).
//   - Step 7 (Emission and cleanup): adds `kAllDiff` (all `d_i = 1`) or
//     `kNoOverlap`, unless `NoOverlapCoverageIndex` reports an existing
//     constraint; removes the removable transitivity rows only if (H5) holds
//     (Lemma 2).
//
// === Complexity & time limits ===
// Let `N` be the number of normalized equalities, `L = Σ_i |T_i|`, and
// `W = merge_no_overlap_work_limit()`.
//   - Steps 1-3: linear in the number and size of `kLinear`, `kBoolOr` and
//     `kExactlyOne` constraints; deterministic time is advanced and the time
//     limit is checked per constraint.
//   - Step 4: `Σ_{i, l ∈ T_i, l' partner of l} occ(l')` hash operations, where
//     `occ(l')` is the number of equalities containing `l'`. This is `O(L)`
//     on genuine linear orderings but can be quadratic when one literal is
//     shared by many equalities (e.g. a big-M Boolean); the work is charged
//     to deterministic time, the time limit is checked per equality and the
//     step aborts once it exceeds `W`. Memory is `O(min(work, N^2))`.
//   - Step 5: bounded by `W` inside `FindCliquesInComponent()`.
//   - Steps 6-7: `O(m^3)` hash lookups per clique; cliques with `m^3 > W` are
//     skipped, `m (m - 1) (m - 2)` units of deterministic time are charged and
//     the time limit is checked per clique.
FeasibilityStatus DetectLinearOrderingNoOverlapConstraints(
    PresolveContext* context, SolverLogger* logger, TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_LINEAR_ORDERING_H_
