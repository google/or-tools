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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_CUMULATIVE_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_CUMULATIVE_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects time-indexed (Pulse, Step and On/Off) scheduling encodings and adds
// the redundant native `kCumulative` constraints they imply (or `kNoOverlap`
// when the demands force pairwise exclusion), together with their `kInterval`
// constraints. The pass only adds constraints and never removes any.
//
// Does nothing when `context->params().infer_all_diffs()` is false, like the
// other scheduling detectors of `ConvertEncodedConstraints()` (this parameter
// gates all inference of scheduling constraints from encodings). Canonicalizes
// the constraints (`CanonicalizeConstraintsLazily()`) at entry.
//
// === Notation ===
//   - Task `i` has an integer start variable `S_i` and a set `T_i` of
//     candidate start values (sorted, distinct, `2 ≤ |T_i| ≤ 10'000`) such
//     that `S_i ∈ T_i` in every feasible solution. `T_i = dom(S_i)` for Step
//     and On/Off tasks; for Pulse tasks `T_i` comes from the encoding and may
//     contain values outside `dom(S_i)`.
//   - Indicator literals of task `i`:
//       Pulse: `x_{i, t}` for `t ∈ T_i`, with `x_{i, t} ⇔ S_i = t`;
//       Step: `y_{i, k}` with thresholds `θ_k`, with `y_{i, k} ⇔ S_i ≤ θ_k`;
//       On/Off: `u_{i, t}` for instants `t`, with
//         `u_{i, t} ⇔ S_i ∈ [t - p_i + 1, t]`.
//     Every indicator variable and every start variable belongs to at most one
//     task.
//   - `p_i ≥ 1`: duration of task `i`; task `i` occupies `[S_i, S_i + p_i)`.
//   - A resource row `r` is a linear constraint `Σ_j a_j z_j ≤ Cap_r` (or
//     `≥`, negated) or an `at_most_one`, whose variables `z_j` are all
//     indicator variables of at least two tasks. `g_{r, i}(s)` denotes the
//     value of the terms of task `i` when `S_i = s ∈ T_i`.
//   - `c_{r, i} = min_{s ∈ T_i} g_{r, i}(s)`, `d_{r, i} = max g_{r, i} -
//     c_{r, i} ≥ 0`, `f_{r, i} = g_{r, i} - c_{r, i}` and
//     `Cap'_r = Cap_r - Σ_i c_{r, i}`.
//   - Window `W_{r, i} ⊆ T_i`: a set of consecutive elements of `T_i`.
//   - A cluster is a set of rows with the same `Cap'_r = Cap` that agree on
//     `d_i = d_{r, i}` for every task they share; `I` is a subset of its tasks.
//   - `U = ∪_{i ∈ I} T_i`; for `t ∈ U`, `A_i(t) = {s ∈ T_i : t - p_i + 1 ≤ s ≤
//     t}` (the starts of `i` that cover `t`) and `N(t) = {i ∈ I : A_i(t) ≠ ∅}`.
//     Instant `t` is contested if `Σ_{i ∈ N(t)} d_i > Cap`.
//
// === Deductions (Lemmas) ===
//   - Lemma 1 (Pulse). Let `{l_1, ..., l_n}` be the literals of an
//     `exactly_one` and `v_1, ..., v_n` distinct integers. If either
//     (a) `l_k ⇒ S_i = v_k` for every `k`, or
//     (b) `alpha * S_i + Σ_j β_j b_j = rhs` where every Boolean `b_j` is the
//         variable of some `l_k`, and `v_k` is the value of `S_i` that this
//         equation forces when `l_k` is the true literal,
//     then with `T_i = {v_k}` and `x_{i, v_k} = l_k`: `S_i ∈ T_i` and
//     `x_{i, t} ⇔ S_i = t`. Proof: exactly one `l_k` is true and forces
//     `S_i = v_k`; since the `v_k` are distinct, `S_i = v_k` implies that
//     `l_k` is the true literal.
//     * Example 1: `exactly_one(x_0, x_1, x_2, x_3)` and
//       `-S_i + x_1 + 2 x_2 + 3 x_3 = 0` (`alpha = -1`, `rhs = 0`). With `x_2`
//       true the equation gives `-S_i + 2 = 0`, so `v = 2`. Likewise `v =
//       (0, 1, 2, 3)` and `T_i = {0, 1, 2, 3}`.
//
//   - Lemma 2 (Step). (a) If `y ⇒ S_i ≤ θ` and `¬y ⇒ S_i ≥ θ + 1`, then
//     `y ⇔ S_i ≤ θ`. (b) Let `dom(S_i) = [θ_0, θ_0 + K]` with `K ≥ 2`, and
//     (1) `S_i + Σ_{k < K} y_k = θ_0 + K` (after dividing by `alpha` the
//         equation `alpha * S_i + Σ_k β_k b_k = rhs` with `β_k = ±alpha` and
//         `y_k = b_k` or `¬b_k`), and
//     (2) the chain `y_0 ⇒ y_1 ⇒ ... ⇒ y_{K-1}`.
//     By (2) the true `y_k` form a suffix `{y_h, ..., y_{K-1}}` (`h = K` if
//     none), so `Σ_k y_k = K - h`, and (1) gives `S_i = θ_0 + h`. Hence
//     `y_k ⇔ h ≤ k ⇔ S_i ≤ θ_0 + k`, i.e. `θ_k = θ_0 + k`.
//     * Example 2: `S_i ∈ [0, 3]`, `y_0 ⇒ y_1 ⇒ y_2` and
//       `S_i + y_0 + y_1 + y_2 = 3`. With `S_i = 1`: `h = 1`, so `y = (0, 1,
//       1)`, `1 + 2 = 3`, and indeed `y_k ⇔ 1 ≤ k`.
//
//   - Lemma 3 (On/Off). Let `p ≥ 2`, distinct instants `t_1, ..., t_n` and
//     literals `u_{t_k}` such that
//     (1) `u_t ⇒ S_i ∈ [t - p + 1, t]` (the window may be stated clipped to
//         `[min dom(S_i), max dom(S_i)]`),
//     (2) `Σ_k u_{t_k} ≥ p`, and
//     (3) `{s, ..., s + p - 1} ⊆ {t_k}` for every `s ∈ dom(S_i)`.
//     Then `u_t ⇔ S_i ∈ [t - p + 1, t]`, i.e. `p_i = p`. Proof: fix `S_i = s`.
//     By (1), only the `u_t` with `t ∈ [s, s + p - 1]` can be true; there are
//     at most `p` of them since the instants are distinct, exactly `p` by
//     (3), and (2) forces all `p` of them to be true.
//     * Example 3: `p = 2`, `S_i ∈ [0, 2]`, `u_0, ..., u_3` with windows
//       `[0, 0]` (clipped `[-1, 0]`), `[0, 1]`, `[1, 2]`, `[2, 2]` (clipped
//       `[2, 3]`), and `Σ u ≥ 2`. Condition (3) holds: `{0, 1}`, `{1, 2}`,
//       `{2, 3}` are instants. With `S_i = 1` only `u_1` and `u_2` can be
//       true, so both are, as `[S_i, S_i + 1] = {1, 2}`.
//
//   - Lemma 4 (Row normalization). By Lemmas 1-3, `g_{r, i}` is a function of
//     `S_i` alone, so row `r` reads `Σ_i f_{r, i}(S_i) ≤ Cap'_r` with
//     `f_{r, i} ≥ 0`. A task with `d_{r, i} = 0` is dropped from the row. The
//     row is kept only if, for every remaining task, `f_{r, i}(s) = d_{r, i}`
//     for `s ∈ W_{r, i}` and `f_{r, i}(s) = 0` otherwise.
//     * Example 4: with the task of Example 1 and `p_i = 2`, the row at
//       instant 2 contains `3 x_1 + 3 x_2`: `c_{r, i} = 0`, `d_{r, i} = 3`,
//       `W_{r, i} = {1, 2}`. With a negated literal: let task A be Pulse with
//       `x_{A, 2}` and task B be Step with `y_B ⇔ S_B ≤ 1`, `T_B = {0, 1, 2,
//       3}`. `amo(x_{A, 2}, ¬y_B)` is `x_{A, 2} - y_B ≤ 0`; `g_B = -1` on
//       `{0, 1}` and 0 on `{2, 3}`, so `c_{r, B} = -1`, `d_{r, B} = 1`,
//       `W_{r, B} = {2, 3}` and `Cap'_r = 0 - (-1) = 1`, i.e.
//       `[S_A = 2] + [S_B ≥ 2] ≤ 1`.
//
//   - Lemma 5 (Contested-instant cover). Let `I` be a subset of the tasks of
//     a cluster with any `p_i ≥ 1`. If for every contested `t ∈ U` some row
//     `r` of the cluster has `A_i(t) ⊆ W_{r, i}` and `d_{r, i} ≥ d_i` for all
//     `i ∈ N(t)`, then `cumulative({[S_i, S_i + p_i)}, d, Cap)` holds in every
//     feasible solution. Proof: let `L(t)` be the sum of `d_i` over the tasks
//     active at `t`.
//     (1) If `L(t) > 0`, let `t* = max{S_i : i active at t}`. Every task
//         active at `t` is active at `t*` (`S_i ≤ t* ≤ t < S_i + p_i`), so
//         `L(t) ≤ L(t*)` with `t* ∈ U`; it suffices to check `t ∈ U`.
//     (2) The tasks active at `t ∈ U` are in `N(t)`. If `t` is not contested,
//         `L(t) ≤ Σ_{N(t)} d_i ≤ Cap`.
//     (3) Otherwise take the row `r`: every active `i` has `S_i ∈ A_i(t) ⊆
//         W_{r, i}`, so `f_{r, i}(S_i) = d_{r, i} ≥ d_i`. Since all `f ≥ 0`,
//         `L(t) ≤ Σ_i f_{r, i}(S_i) ≤ Cap'_r = Cap`.
//     The proof does not depend on how `p_i` was chosen, so inferring `p_i`
//     is a heuristic that does not affect soundness.
//     * Example 5: three Pulse tasks, `T_i = {0, 1, 2}`, `p_i = 2`, `d_i = 2`,
//       and for `t = 0, 1, 2, 3` the row `r_t`: `2 Σ_i Σ_{s ∈ T_i, t - 1 ≤ s ≤
//       t} x_{i, s} ≤ 4`. Then `Cap = 4`, `W_{r_t, i} = A_i(t)`, and every
//       `t ∈ U = {0, 1, 2}` is contested (`N(t) = I`, `6 > 4`) and covered by
//       `r_t`, so `cumulative(d = (2, 2, 2), Cap = 4)` holds. Without row
//       `r_1`, instant 1 is not covered and nothing is emitted.
//
//   - Lemma 6 (Disjunctive upgrade). Let `d_(1) ≤ d_(2)` be the two smallest
//     demands of `I`. If `d_(1) + d_(2) > Cap`, any two overlapping tasks
//     exceed `Cap`, so Lemma 5 implies `no_overlap({[S_i, S_i + p_i)})`.
//     * Example 6: `d = (3, 3, 4)` and `Cap = 5`: `3 + 3 = 6 > 5`.
//
//   - Lemma 7 (Dominance by an existing constraint). The new constraint is
//     implied, hence not emitted, if
//     (a) an existing `no_overlap` contains, for every `i ∈ I`, an interval
//         `[S_i, S_i + q_i)` with constant `q_i ≥ p_i` (shrinking intervals
//         with the same start keeps them disjoint), or
//     (b) an existing `cumulative` with constant capacity `Cap_ex > 0`
//         contains, for every `i ∈ I`, an interval `[S_i, S_i + q_i)` with
//         `q_i ≥ p_i` and constant demand `e_i`, and every `X ⊆ I` with
//         `Σ_X e_i ≤ Cap_ex` satisfies `Σ_X d_i ≤ Cap`. At any time, the set
//         `X` of active new tasks is active in the existing constraint, whose
//         load is at least `Σ_X e_i`. The knapsack condition holds in
//         particular when `e_i * Cap ≥ d_i * Cap_ex` for all `i`.
//     * Example 7: an existing `cumulative` with `e = (1, 1, 1)` and
//       `Cap_ex = 1` implies a new one with `d = (2, 2, 2)` and `Cap = 2`
//       (`1 * 2 ≥ 2 * 1`).
//
// === Recognition in CP-SAT ===
//   - Step 1 (Raw collection): one pass over the `kLinear` constraints
//     records the linear value equations, the enforced bounds and equalities
//     `lit ⇒ S ∈ [lb, ub]` (from 1-variable enforced and 2-variable
//     Boolean-integer constraints), the binary implications, and the
//     cardinality constraints written as linear (`exactly_one`, `at_most_one`,
//     `Σ u ≥ p`).
//   - Step 2 (Task discovery): Pulse tasks from linear value equations or
//     enforced equalities matched with an `exactly_one` (Lemma 1), and from
//     the full value encodings known by the context; Step tasks from reified
//     bounds or from a linear value equation plus an implication chain built
//     from binary implications, size-2 `bool_or` and enforced `bool_and`
//     (Lemma 2); On/Off tasks from `Σ u ≥ p` cardinalities (Lemma 3). Exits
//     if fewer than 3 tasks are found.
//   - Step 3 (Row normalization): every unenforced `at_most_one` and linear
//     constraint over indicator variables of at least two tasks is normalized
//     (Lemma 4); rows with `Cap'_r < 1` or fewer than two windows are dropped.
//   - Step 4 (Clustering): rows with the same `Cap'_r` are greedily grouped
//     into clusters, seeds by decreasing number of windows.
//   - Step 5 (Durations): `p_i` is inferred heuristically from the window
//     spans (On/Off tasks know `p_i`); `I` is the set of tasks with an
//     inferred `p_i` whose interval can be created without overflow, and must
//     have at least 3 tasks.
//   - Step 6 (Verification): Lemma 5 on `U`; at least one instant must be
//     contested (otherwise the constraint is trivially satisfied).
//   - Step 7 (Emission): unless Lemma 7 applies, adds the intervals and
//     `no_overlap` (Lemma 6) or `cumulative`.
//
// === Complexity & time limits ===
//   Let `Z` be the total number of terms of the scanned constraints, `m_{r,
//   i}` the number of terms of task `i` in row `r`, and, per cluster, `R_c`
//   its candidate rows, `Z_c` their total number of windows and `n_c = |I|`.
//   - Step 1: `O(Z)`.
//   - Step 2: `O(Z log Z + Σ_i |T_i|)`, plus `O(K + Σ outdeg(y_k) log)` per
//     chain candidate and `O(|lits| + |dom(S_i)| log |lits|)` per On/Off
//     (cardinality, start variable) candidate.
//   - Step 3: `O(m_{r, i} (log m_{r, i} + log |T_i|))` per row `r` and task
//     `i`, so `O(Z log Z)` in total, independently of `|T_i|`.
//   - Step 4: `O(R_c · Z_c)` per capacity group in the worst case.
//   - Step 5: `O(Z_c)` per cluster.
//   - Step 6: `O(|U| · (n_c log |T_i| + R_c · n_c))` per cluster.
//   - Step 7: `O(Σ intervals of existing no_overlap / cumulative)` per
//     cluster, plus a bounded exact knapsack search (Lemma 7(b)).
//   Every step advances the deterministic time proportionally to its work and
//   checks `time_limit->LimitReached()` inside its loops; the pass stops
//   without emitting anything more once the limit is reached.
FeasibilityStatus DetectCumulativeConstraints(PresolveContext* context,
                                              SolverLogger* logger,
                                              TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_CUMULATIVE_H_
