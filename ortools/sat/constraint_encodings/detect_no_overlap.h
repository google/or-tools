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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects un-modeled `no_overlap` (and mandatory unit-duration `all_diff`)
// constraints from disjunctive pairs of enforced linear difference constraints
// (up to 3 enforcement literals), big-M 3- to 5-variable linear constraints
// (including mixed enforced + big-M rows and FJSSP multi-Boolean big-Ms),
// 1-hop unconditional completion-time projections, un-enforced holed or
// one-sided linear difference constraints, Wagner/Wilson/Fattahi positional
// slot scheduling encodings, bipartite assignment/permutation `all_diff`
// matrices, and `bool_or`/`bool_and`/`at_most_one`/`exactly_one` clauses.
// Then removes the big-M Booleans made redundant by the detected cliques.
//
// Companion passes handle Dyer–Wolsey / Potts linear-ordering cliques
// (`detect_linear_ordering.h`) and time-indexed Pulse / Step / On-Off
// disjunctive and cumulative encodings (`detect_cumulative.h`).
//
// Assumes constraints are canonical (`CanonicalizeConstraintsLazily()` is
// called at entry) and respects `context->params().infer_all_diffs()`.
//
// === Notation ===
//   - `u, v`: canonical non-fixed integer variables, not both usable as
//     literals, with `u < v` (variable indices).
//   - `⊤`: unconditional presence, represented internally by `kNoLiteral`
//     (`INT_MIN`).
//   - `e_1, e_2, e_3 ∈ Lits ∪ {⊤}`: enforcement literals of a precedence: the
//     real literals in increasing order, padded with `⊤` at the end.
//   - `(u, v, e_1, e_2, e_3, a)` or `(u, v, e_1, e_2, e_3, -b)`: directed
//     precedence `(e_1 ∧ e_2 ∧ e_3) => (u + a ≤ v)` (forward) or
//     `(e_1 ∧ e_2 ∧ e_3) => (v + b ≤ u)` (backward).
//   - `g_1, g_2 ∈ Lits ∪ {⊤}`: guard literals of a disjunction, ordered
//     numerically (`g_1 ≤ g_2`, so `⊤ = INT_MIN` comes first).
//   - Clause partner link `(g_1 ∧ g_2) => (l ∨ l')`: a clause of size 2..4
//     (or a `bool_and` / size-2 `at_most_one` read as a clause) containing two
//     enforcement literals `l, l'`, the other literals being `~g_1, ~g_2`.
//   - Disjunctive gap `(a, b)` for pair `(u, v)`: encodes
//     `(g_1 ∧ g_2) => (u + a ≤ v ∨ v + b ≤ u)`, where `+inf` denotes an
//     unconditional one-sided precedence. Equivalently, when `(g_1 ∧ g_2)`
//     holds, `u - v` is excluded from the closed interval `[L, R]` with
//     `L = 1 - a` (`-inf` if `a = +inf`) and `R = b - 1` (`+inf` if
//     `b = +inf`). Non-emptiness requires `L ≤ R` (`a + b ≥ 2` when finite);
//     pairs with `a + b == 2` are unit exclusions (`L == R`, `u - v ≠ L`),
//     whereas `a + b ≥ 3` are non-unit scheduling exclusions.
//   - `p = (u, g)`: a task node pairing start variable `u` with presence
//     literal `g ∈ Lits ∪ {⊤}`.
//   - `K`: a clique of task nodes of size `m = |K| ≥ 3`, and `o(i, j)`: the
//     finite lower bound on `start(j) - start(i)` when task node `i` precedes
//     task node `j` inside `K`.
//   - `s[i] ≥ 0`, `d[i] ≥ 1`: recovered start offset and duration of task
//     node `i ∈ K`, giving the interval `[u_i + s[i], u_i + s[i] + d[i])`
//     (`RecoveredInterval::offset` and `RecoveredInterval::size`).
//   - `G`: a set of guard literals shared by all rows of a candidate Boolean
//     `β` (Lemma 4), and `var_diff_dom = [min(u) - max(v), max(u) - min(v)]`.
//
// === Deductions (Lemmas) ===
//   - Lemma 1 (Excluded-Interval Union, Complementary Folding, Pairing &
//     Projection):
//     (1) If `[l] => u + a_1 ≤ v` and `[~l] => u + a_2 ≤ v` hold for the same
//         direction, `u + min(a_1, a_2) ≤ v` holds unconditionally (`g = (⊤,
//         ⊤)`).
//     (2) If `(g_1 ∧ g_2) => (u - v ∉ [L_1, R_1])` and
//         `(g_1 ∧ g_2) => (u - v ∉ [L_2, R_2])` with `L_1 ≤ L_2` and
//         `L_2 ≤ R_1 + 1`, their union `[L_1, max(R_1, R_2)]` is also forbidden
//         under `(g_1 ∧ g_2)`. Selecting the widest merged finite interval
//         `[L*, R*]` recovers strengthened lags `a* = 1 - L*` and `b* = R* + 1`
//         (or a half-infinite one-sided precedence if `L* = -inf` or `R* =
//         +inf`, strictly dominating finite gaps).
//     (3) Resolution: if `(E ∧ l) => u + a ≤ v`, `(E' ∧ l') => v + b ≤ u` and
//         `(g_1 ∧ g_2) => (l ∨ l')` with `E ∪ E' ⊆ {g_1, g_2}`, then
//         `(g_1 ∧ g_2) => (u + a ≤ v ∨ v + b ≤ u)`: the guards imply `l ∨ l'`,
//         and each side's enforcement. The pass uses: `l' = ~l` (1 literal,
//         guards `(⊤, ⊤)`); a shared pivot `σ` (`[σ ∧ l]` / `[σ ∧ ~l]`, guards
//         `(⊤, σ)`), weakened to guards `(g_1, g_2)` by a 3-clause
//         `(σ ∨ ~g_1 ∨ ~g_2)` (since `g_1 ∧ g_2 => σ`); and 3-literal
//         precedences `[l ∧ σ_1 ∧ σ_2]` against `[~l]`, `[σ ∧ ~l]`
//         (`σ ∈ {σ_1, σ_2}`), `[σ_1 ∧ σ_2 ∧ ~l]` or `[σ_1 ∧ σ_2 ∧ l']` for a
//         partner `l'` whose guards are within `{⊤, σ_1, σ_2}` (guards
//         `(σ_1, σ_2)`, `s1` / `s2` in the code), in both directions.
//     (4) Projection: `y_0 + dur ≤ y_c` (unconditional, `dur ≥ 1`) and
//         `(E) => y_c + lag ≤ y_1` give `(E) => y_0 + dur + lag ≤ y_1`
//         (transitivity). It is only applied when the completion variable
//         `y_c` has a unique unconditional predecessor
//         and is never the larger side of a directed precedence; these
//         filters avoid makespan hubs and are not needed for soundness.
//     * Example 1: On optional pair `(u, v)` with guards `(g_1, g_2)`, mode 1
//       forbids `[0, 99]` (`a = 1, b = 100`) and mode 2 forbids `[-99, 0]`
//       (`a = 100, b = 1`). Sorting gives `L_1 = -99, R_1 = 0, L_2 = 0 ≤
//       R_1 + 1 = 1`, so Lemma 1(2) merges them into `[-99, 99]`, yielding
//       `a* = 1 - (-99) = 100` and `b* = 99 + 1 = 100` (duration `100` instead
//       of `1`). Lemma 1(3) on `[l] => u + 10 ≤ v`, `[l'] => v + 10 ≤ u` and
//       the clause `(l ∨ l')` gives the gap `(10, 10)`, i.e. `u - v ∉
//       [1 - 10, 10 - 1] = [-9, 9]`. Lemma 1(4) on `y_0 + 3 ≤ y_c` and
//       `[e] => y_c + 2 ≤ y_1` gives `[e] => y_0 + 5 ≤ y_1`.
//
//   - Lemma 2 (Orientation, Two-Sided 2-Core & Sub-Clique Splitting):
//     Let `Γ` be the graph over task nodes `p = (u, g)` with degree
//     `deg(p)` and two-sided incident edge count `two_sided_deg(p)`.
//     (1) Orientation: a disjunction guarded by `(g_1, g_2)` may be attached
//         to any task nodes `(u, g_u)`, `(v, g_v)` with `g_u ∧ g_v ≡ g_1 ∧ g_2`
//         (e.g. `(⊤, l)` as `(l, l)`, `(l, ⊤)` or `(⊤, l)`, and `(l, l')` as
//         `(l, l')` or `(l', l)`). The choice, made from incident pair counts,
//         is a heuristic; every choice is sound.
//     (2) Any node with `deg(p) < 2` cannot belong to any clique `K` of size
//         `m ≥ 3`.
//     (3) Any node `p` with `two_sided_deg(p) == 0` in `K` is ordered
//         unconditionally (`a = +inf` or `b = +inf`) against every other node
//         in `K`, so `SplitNoOverlapAndCumulativeConstraints()` would
//         immediately isolate `p` as a singleton. Recursively peeling vertices
//         with `deg(p) < 2` or `two_sided_deg(p) == 0` preserves all
//         irreducible cliques of size `m ≥ 3`, and splitting any clique (or
//         time-window connected component) into connected components of its
//         two-sided edges with size `≥ 3` avoids emitting splittable fragments.
//     * Example 2: Mandatory `K_3` on `u_0, u_1, u_2` with `(a, b) = (10, 10)`,
//       pure source `u_3` (`u_3 + 5 ≤ u_i`), and makespan sink `u_4`
//       (`u_i + 10 ≤ u_4`). Both `u_3` and `u_4` have `two_sided_deg == 0`,
//       so both are peeled cleanly while `{u_0, u_1, u_2}` stays intact.
//
//   - Lemma 3 (Shift & Size Recovery and `all_diff` Specialization):
//     Given a clique `K` with finite pairwise offsets `o(i, j)` (`i ≠ j`),
//     valid `s[i] ≥ 0` and `d[i] ≥ 1` satisfy `s[i] + d[i] - s[j] ≤ o(i, j)`
//     for all `i ≠ j`. Then whenever task nodes `i` and `j` are both present,
//     `[u_i + s[i], u_i + s[i] + d[i])` and `[u_j + s[j], u_j + s[j] + d[j])`
//     cannot overlap: if `i` precedes `j`, `u_j - u_i ≥ o(i, j) ≥ s[i] + d[i]
//     - s[j]`. In particular, when every node in `K` is mandatory
//     (`g_i = ⊤`) and every `d[i] == 1`, non-overlap is equivalent to
//     `all_diff({u_i + s[i] : i ∈ K})`, emitted directly without
//     intermediate `kInterval` constraints. Shrinking any `d[i]` to `1`, or
//     dropping nodes, keeps the property.
//     * Example 3a: In Example 2, `o(i, j) = 10` for all `i ≠ j ∈ {0, 1, 2}`,
//       so `s = (0, 0, 0)`, `d = (10, 10, 10)` satisfy `0 + 10 - 0 ≤ 10`. With
//       unit gaps `(1, 1)` instead, `d = (1, 1, 1)` and the pass emits
//       `all_diff(u_0, u_1, u_2)`.
//
//   - Lemma 4 (Covered 1-Boolean & 2-Boolean Big-M Elimination, Step 7):
//     (a) 1-Boolean big-M: Let Boolean variable `β` with domain `[0, 1]` appear
//         only in linear constraints defining single-interval difference
//         domains `(β = 0) => u - v ∈ dom_0` and `(β = 1) => u - v ∈ dom_1` on
//         a pair `(u, v)`, excluding exact 2-value equalities
//         (`dom_0.IsFixed() && dom_1.IsFixed()`), and absent from clauses,
//         objectives, affine relations, assumptions, and `search_strategy`.
//         Let `D_noov` be the set of values in `var_diff_dom` allowed by all
//         shared mandatory intervals (`g_u = g_v = ⊤`) across emitted and
//         existing un-enforced `kNoOverlap`/`kAllDiff` cliques. If `D_noov ∩
//         [min(dom_0 ∪ dom_1), max(dom_0 ∪ dom_1)] ⊆ dom_0 ∪ dom_1`, then
//         removing `β` and its big-M constraints, posting only the
//         unconditional outer box `[min(dom_0 ∪ dom_1), max(dom_0 ∪ dom_1)]`
//         (if tighter than `var_diff_dom`), and recording `[β] => u - v ∈
//         dom_1` then `[~β] => u - v ∈ dom_0` in `mapping_model_` is sound
//         whenever solution multiplicity and symmetry need not be preserved.
//     (b) 2-Boolean clause disjunction: Similarly, suppose active literals
//         `l_1` (`var β_1`) and `l_2` (`var β_2`, `β_1 ≠ β_2`) each appear only
//         in unguarded linear constraints giving single-interval `(l_i = 1) =>
//         u - v ∈ dom_i` (with `(l_i = 0)` imposing no bounds beyond
//         `var_diff_dom`, and `dom_1 ∩ dom_2 == ∅`), and share the exact same
//         non-empty clause set consisting of disjunctions `(g_1 ∧ g_2) =>
//         (l_1 ∨ l_2)` (`bool_or` of size 2..4, `exactly_one(2)`, or 1-literal
//         `bool_and`) plus optional mutexes (`at_most_one(2)` or `bool_and`).
//         If every clause `(g_1, g_2)` is covered by intervals present when
//         `g_1 ∧ g_2` holds (i.e. `D_noov(g_1, g_2) ∩ outer_box ⊆ dom_1 ∪
//         dom_2`, requiring no unconditional outer-box tightening when any
//         clause is guarded), both `β_1, β_2` and all their linear/clause rows
//         are removed with mapping rows `[l_1] => dom_1` and `[l_2] => dom_2`.
//     (c) Multi-literal guarded ordering disjunctions: Similarly, suppose an
//         active Boolean `β` appears only in enforced 2-variable linear
//         constraints sharing a non-empty guard set `G`, giving
//         single-interval `(G ∧ β) => u - v ∈ dom_1` and `(G ∧ ~β) => u - v ∈
//         dom_0` (not both fixed equalities, neither equal to
//         `var_diff_dom`) that are covered by a shared `no_overlap` clique
//         whose presence literals belong to `{⊤} ∪ G`. Then `β` and all its
//         linear rows are eliminated (preserving `[G] => outer_box` if
//         tighter than `var_diff_dom`), with mapping rows `[G, β] => dom_1`
//         and `[G, ~β] => dom_0`.
//     Soundness (all parts): the cliques used are implied by the original
//     model (emitted from it in Steps 5–6, or already in it) and are never
//     removed. The new model is the original one minus the removed rows,
//     plus the cliques and the optional outer box, all implied, so it is a
//     relaxation. Conversely, any of its solutions extends to the removed
//     Booleans: when the guards hold, `u - v ∈ D_noov ∩ outer_box ⊆ dom_0 ∪
//     dom_1` (resp. `dom_1 ∪ dom_2`) selects a polarity satisfying every
//     removed row (and clause); when they do not, the removed rows are
//     inactive. The circularity (a clique derived from the very rows being
//     removed) is harmless because the clique stays in the model.
//     Postsolve contract: `mapping_model_` rows are replayed in reverse
//     order; a row with a false enforcement literal is skipped, a satisfied
//     row fixes its unassigned enforcement literals to true, and a violated row
//     falsifies its *first* unassigned enforcement literal
//     (`SetEnforcementLiteralToFalse()`). The guards `G` are kept variables,
//     hence assigned before replay, so they must come before `β` in the
//     enforcement lists; `[G, ~β] => dom_0` (pushed last) then sets `β = 0` if
//     `u - v ∈ dom_0` and `β = 1` otherwise, in which case `u - v ∈ dom_1`
//     holds by coverage. In (b), `dom_1 ∩ dom_2 == ∅` and coverage make exactly
//     one of `l_1, l_2` true whenever `g_1 ∧ g_2`.
//     * Example 3: Mandatory tasks `u, v` of size `10` share a detected
//       `no_overlap`, so `D_noov` excludes `[-9, 9]`. Big-M constraint
//       `u - v + 210*β ∈ [10, 200]` gives `dom_0 = [10, 200]` and
//       `dom_1 = [-200, -10]`. Their outer box is `[-200, 200]`, and
//       `D_noov ∩ [-200, 200] ⊆ [-200, -10] ∪ [10, 200] = dom_0 ∪ dom_1`, so
//       `β` and its big-M row are eliminated (keeping the outer box if needed).
//       Likewise, `(g) => (l_1 ∨ l_2)` with `[l_1] => u + 10 ≤ v` and
//       `[l_2] => v + 10 ≤ u` when covered by `no_overlap` guarded by `g` (or
//       mandatory) removes both `l_1, l_2` and their clause.
//
//   - Lemma 5 (Positional Slot Chains, Step 6 Part A):
//     Let `h_0, ..., h_{q-1}` (`q ≥ 3`) be slot date variables linked by
//     chain steps `h_{t+1} ≥ h_t + off_t + sum_k δ_{t,k} * l_{t,k}` with
//     `off_t ≥ 0` and every `δ_{t,k} > 0`, so `h_0 ≤ h_1 ≤ ... ≤ h_{q-1}`.
//     Let each job `j` have a start `S_j`, an `exactly_one` over literals
//     `x_{j,t}` (each on a distinct slot `t`), and duration
//     `len_j = min_{t < q-1} (off_t + δ(x_{j,t}))`, where `δ(x_{j,t})` is the
//     largest `δ_{t,k}` with `l_{t,k} = x_{j,t}` (required for every
//     non-last slot `t` of the job, at least two of them, and `len_j ≥ 1`).
//     (1) `[x] => u + lag_1 ≤ v` and `[x] => v + lag_2 ≤ u` with `lag_1,
//         lag_2 ≥ 0` give `[x] => u == v`; this links `x_{j,t}` to
//         `S_j == h_t`.
//     (2) If `x_{j,t}` is true with `t < q - 1`, then for every `t' > t`,
//         `h_{t'} ≥ h_{t+1} ≥ h_t + off_t + δ(x_{j,t}) ≥ S_j + len_j` (the
//         other chain terms are non-negative).
//     (3) If, on every slot shared by jobs `j ≠ j'`, their literals are two
//         distinct literals of a common `at_most_one` / `exactly_one`, then
//         `j` and `j'` occupy slots `t ≠ t'`; if `t < t'`, (2) gives
//         `S_{j'} = h_{t'} ≥ S_j + len_j`, so `[S_j, S_j + len_j)` and
//         `[S_{j'}, S_{j'} + len_{j'})` cannot overlap. A job in the last slot
//         needs no duration. Hence every clique of such jobs is a `no_overlap`
//         (an `all_diff` if all `len_j == 1`).
//     * Example 4: Slots `h_0, h_1, h_2`, jobs `1..3` with `exactly_one`
//       rows over `x_{j,0}, x_{j,1}, x_{j,2}`, `exactly_one` columns per slot,
//       and steps `h_{t+1} ≥ h_t + 2 x_{1,t} + 3 x_{2,t} + 2 x_{3,t}`
//       (`t = 0, 1`, `off_t = 0`) give `len = (2, 3, 2)`. If job 1 takes slot 0
//       and job 2 slot 1, then `S_2 = h_1 ≥ h_0 + 2 = S_1 + 2`. The pass
//       emits `no_overlap([S_1, S_1 + 2), [S_2, S_2 + 3), [S_3, S_3 + 2))`.
//
//   - Lemma 6 (Assignment Matrix `all_diff`, Step 6 Part B):
//     (1) A row is an integer variable `P` and an `exactly_one` over literals
//         `z_1, ..., z_n` with pairwise distinct values `w_1, ..., w_n` such
//         that `z_i => P == w_i`, obtained either
//         (a) from `alpha * P + sum_k c_k * β_k == rhs` whose Booleans `β_k`
//             are exactly the variables of the `exactly_one` literals (plus at
//             most one extra literal of coefficient 0): with `B = sum` of
//             `c_k` over the negated literals `z_i = ~β_k` (the value of
//             `sum_k c_k * β_k` when every `z_i` is false), `z_i` true gives
//             `sum_k c_k * β_k = B + Δ_i` (`Δ_i = c_k` if `z_i = β_k`, `-c_k`
//             if `z_i = ~β_k`, `0` otherwise), hence
//             `w_i = (rhs - B - Δ_i) / alpha` (required to be an integer); or
//         (b) from enforced equalities `[z_i] => P == w_i`.
//     (2) If rows `r ≠ r'` use distinct `exactly_one`s, share at least one
//         value, and for every shared value `w`, their literals `z_{r,w}`,
//         `z_{r',w}` are two *distinct* literals of a common `at_most_one` /
//         `exactly_one`, then `P_r ≠ P_{r'}` (`P_r = P_{r'} = w` needs both
//         literals true). Rows backed by the same `exactly_one` (e.g., mode-
//         dependent duration and demands of one multi-mode task) are excluded
//         so they are not turned into spurious `all_diff` constraints. A
//         literal is never mutually exclusive with itself: if `z_{r,w} =
//         z_{r',w}`, both rows can take `w` together. Hence every clique of
//         such rows gives `all_diff({P_r})`.
//     * Example 5: A 3×3 permutation matrix `z_{r,w}` with row and column
//       `exactly_one`s and `P_r - z_{r,1} - 2 z_{r,2} - 3 z_{r,3} == 0`
//       (`alpha = 1`, `rhs = 0`, `B = 0`): `z_{r,2}` true gives `Δ = -2` and
//       `w = (0 - 0 + 2) / 1 = 2`. The pass emits `all_diff(P_1, P_2, P_3)`.
//
// === Recognition & Encoding in CP-SAT ===
//   The implementation in `detect_no_overlap.cc` executes 7 stages in strict
//   chronological order:
//   - Step 1 (Precedence, completion projection & clause link collection):
//     Scans `kLinear` constraints via `ConstraintsOfType()` for 1- to
//     3-literal enforced `kLinear2`, big-M 3- to 5-variable `kLinear` rows with
//     `num_bools + num_enfs ≤ 3`, and un-enforced holed/one-sided `kLinear2`;
//     records the raw slot chains, value equalities and linear cardinalities
//     used in Step 6; and performs the 1-hop projection of Lemma 1(4).
//   - Step 2 (Disjunctive interval pairing & merging): Indexes `kBoolAnd`,
//     size-2 `kAtMostOne`, and size-2..4 `kBoolOr`/`kExactlyOne` clause
//     partner links for active enforcement literals, deduplicates directed
//     precedences, folds same-direction complementary pairs (Lemma 1(1)),
//     pairs opposite directions (Lemma 1(3)), and merges overlapping excluded
//     intervals per `(u, v, g_1, g_2)` (Lemma 1(2)).
//   - Step 3 (Edge orientation, 2-core peeling & coverage indexing): Filters
//     one-sided precedences to variables participating in two-sided edges,
//     indexes existing un-enforced `kAllDiff`, `kNoOverlap`, and unit-capacity
//     `kCumulative` constraints via `NoOverlapCoverageIndex`, and runs
//     non-unit edges (`a + b ≥ 3`) in Layer 1 before all edges (`a + b == 2`)
//     in Layer 2. Each layer orients edges into task nodes (Lemma 2(1)) and
//     peels the 2-core (Lemma 2(2)–(3)).
//   - Step 4 (Maximal clique extraction): Fast-paths complete connected
//     components and otherwise finds maximal cliques of size `m ≥ 3` via
//     vertex-seeded `BinaryImplicationGraph::TransformIntoMaxCliques()`.
//   - Step 5 (Time-window splitting, shift recovery & emission): Recovers
//     shifts and durations via `ComputeCliqueShiftsAndSizes()` (Lemma 3),
//     splits by `GetOverlappingIntervalComponents()`, re-splits by two-sided
//     edges (Lemma 2(3)), skips cliques covered by `NoOverlapCoverageIndex`,
//     and emits `kAllDiff` or `kInterval` + `kNoOverlap`. The coverage check
//     only matches `(var, presence)` and ignores offsets and sizes: it is only
//     used to skip emission, so a weaker existing constraint can suppress a
//     stronger clique (missed strengthening, never unsound).
//   - Step 6 (Positional & bipartite assignment): Matches Wagner / Wilson /
//     Fattahi slot chains (Lemma 5) and `exactly_one` assignment matrices
//     (Lemma 6) into `kNoOverlap` and `kAllDiff`.
//   - Step 7 (Covered big-M, guarded disjunction & clause elimination): When
//     neither `keep_all_feasible_solutions_in_presolve()`,
//     `keep_symmetry_in_presolve()`, nor `FIXED_SEARCH` is active, removes
//     1-Boolean big-M variables, multi-literal guarded ordering Booleans, and
//     2-Boolean disjunction clauses already covered by the cliques of Steps
//     5–6 and the existing `kNoOverlap` / `kAllDiff` constraints (Lemma 4),
//     adding mapping constraints for postsolve.
//
// === Complexity & Termination ===
//   Notation: `N_lin` (`kLinear`) and `N_cls` (`kBoolAnd`, `kAtMostOne`,
//   `kBoolOr`, `kExactlyOne`) constraint counts, `N_p` directed precedences,
//   and `N_e` disjunctive edges.
//   - Step 1 scans `N_lin` constraints via cached `ConstraintsOfType()` in
//     `O(N_lin)` row-size work, charged to a `DeterministicTimer`.
//   - Step 2 scans `N_cls` clauses (`O(N_cls)`, charged), sorts `N_p` directed
//     precedences (`O(N_p log N_p)`), charges every clause-partner / guard list
//     and merged interval batch, checks `time_limit->LimitReached()` per
//     precedence, and stops at `kMaxPairingWork = 10'000'000` total units or
//     `kMaxRawIntervalsPerPair = 1'000'000` intervals per pair.
//   - Step 3 is `O(N_e)` hashing plus `O(N_e log N_e)` sorting.
//   - Steps 4–5 bound `TransformIntoMaxCliques()` work by
//     `merge_no_overlap_work_limit()`, cap clique matrix size at `m^2 ≤
//     min(kMaxMatrixEntries, merge_no_overlap_work_limit())` with
//     `kMaxMatrixEntries = 16'000'000`, run `ComputeCliqueShiftsAndSizes()`
//     in `O(256 * m^2)` (at most 256 Bellman–Ford passes; not charged to the
//     deterministic time yet), and check `time_limit->LimitReached()` across
//     every connected component and clique loop.
//   - Step 6 builds the literal groups in `O(sum of group sizes)`. Part A
//     matches the jobs of each chain in `O(sum of candidate exo sizes)` (only
//     the exos touching a linked literal are scanned) and links `J` jobs on
//     `q` slots in `O(J^2 * q)`; Part B reads rows in `O(sum of candidate exo
//     sizes)` and checks columns in `O(sum_w |col_w|^2)`. Both charge a
//     `DeterministicTimer` and check `time_limit->LimitReached()` per chain,
//     job and column.
//   - Step 7 processes deduplicated candidate Booleans covered by shared
//     cliques with `DeterministicTimer` and `time_limit->LimitReached()`.
FeasibilityStatus DetectNoOverlapConstraints(PresolveContext* context,
                                             SolverLogger* logger,
                                             TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_NO_OVERLAP_H_
