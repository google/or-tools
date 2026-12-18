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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_SET_PRESOLVE_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_SET_PRESOLVE_H_

#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"

namespace operations_research {
namespace sat {

// Presolve pass for models representing families of sets X_1, ..., X_m ⊆ U
// with cardinality bounds and pairwise intersection bounds (such as Steiner
// systems and set-packing or matching models).
//
// Precondition: Run after `ExpandCpModelAndCanonicalizeConstraints` and
// `ConvertToBoolAnd`, once set operations have been expanded into Boolean
// cardinality constraints and binary/ternary implications.
//
// === Notation ===
// Let U be a finite universe with card(U) = V.
// Each set X_i ⊆ U is encoded by V Boolean literals over distinct variables
// (the literal for u ∈ U is true iff u ∈ X_i), with known cardinality bounds
//   lb_i <= card(X_i) <= ub_i.
// For an element u ∈ U, let deg(u) = card({i : u ∈ X_i}) be the number of sets
// containing u. Summing over all sets gives the lower bound on total
// memberships (pairs (i, u) with u ∈ X_i):
//   S = sum_{i=1}^m lb_i <= sum_{i=1}^m card(X_i) = sum_{u ∈ U} deg(u).
//
// === Deductions (Lemmas) ===
//
// Lemma 1 (Implied-subset falsification):
//   If a Boolean literal `enf` implies `A ⊆ X_i` for some subset A ⊆ U with
//   card(A) > ub_i, then setting `enf` to true would force card(X_i) > ub_i,
//   so `enf` must be false.
//   Example 1: Suppose X_1 has at most 2 elements (ub_1 = 2) and the model has
//     a constraint `enf => (0 ∈ X_1 ∧ 1 ∈ X_1 ∧ 2 ∈ X_1)`. Setting `enf` to
//     true would force 3 distinct elements into X_1, contradicting card(X_1) <=
//     2, so we fix `enf = false`.
//
// For Lemmas 2-6 below, consider a family of m sets X_1, ..., X_m ⊆ U where
// every pair of distinct sets satisfies card(X_i ∩ X_j) <= k (with 0 <= k < V).
//
// Lemma 2 (Convexity / pairwise-overlap lower bound):
//   Count the triples `(i, j, u)` with `i < j` and `u ∈ X_i ∩ X_j` in two ways:
//   - Grouped by pair `(i, j)`: there are `card(X_i ∩ X_j)` elements `u` per
//     pair, giving `sum_{i < j} card(X_i ∩ X_j)`.
//   - Grouped by element `u ∈ U`: an element in `deg(u)` sets belongs to
//     `C(deg(u), 2) = deg(u) * (deg(u) - 1) / 2` pairs `(i, j)`, giving
//     `sum_{u ∈ U} C(deg(u), 2)`.
//   Therefore:
//     sum_{i < j} card(X_i ∩ X_j) = sum_{u ∈ U} C(deg(u), 2).
//   Because x -> C(x, 2) is increasing and convex (moving 1 unit from a larger
//   degree a to a smaller degree b <= a - 2 decreases C(a, 2) + C(b, 2) by
//   a - b - 1 >= 1), and sum_{u ∈ U} deg(u) >= S, the RHS is minimized when
//   sum_{u ∈ U} deg(u) = S and the degrees are as balanced as possible: all in
//   {d, d + 1} for some integer d, with at least one element of degree d.
//   Noting r (resp. V - r) the number of elements of degree d + 1 (resp. d),
//   the latter condition yields 0 <= r < V. Summing those degrees gives
//     S = r * (d + 1) + (V - r) * d = V * d + r,
//   which by Euclidean division uniquely forces d = floor(S / V) and
//   r = S mod V. Thus, the minimum of the RHS is
//     J(S, V) = r * C(d + 1, 2) + (V - r) * C(d, 2),
//   which is non-decreasing in S (since x -> C(x, 2) is non-decreasing).
//   Meanwhile, there are C(m, 2) pairs of sets, each intersecting in at most k
//   elements, so the LHS is at most C(m, 2) * k.
//   Hence if J(S, V) > C(m, 2) * k, the model is UNSAT.
//   Example 2: Consider m = 4 sets of size >= 3 (S = 12) over a universe of
//     V = 4 elements, where every two sets share at most k = 1 element.
//     To distribute at least 12 incidences across 4 elements with minimum
//     overlap, each element must appear in d = 12/4 = 3 sets, creating
//     4 * C(3, 2) = 12 shared-element pairs. However, 4 sets only have
//     C(4, 2) = 6 pairs, so with k = 1 the total overlap can be at most 6.
//     Since 12 > 6, no feasible family exists (UNSAT).
//
// Lemma 3 (Element-multiplicity upper bound D, i.e. deg(u) <= D for all u):
//   a) Induction on shared subsets: let f(r) upper-bound how many sets can
//      simultaneously contain any fixed subset R ⊆ U of size card(R) = r.
//      If n sets all contain R, then removing R from each of them leaves n
//      sets over the remaining universe U \ R of size V - r such that:
//        1. each remaining set has size >= max(0, lb_i - r), so their total
//           number of incidences in U \ R is at least S_r(n), the sum of the n
//           smallest max(0, lb_i - r) values;
//        2. every remaining element u ∈ U \ R appears in at most f(r + 1) of
//           these n sets (otherwise > f(r + 1) sets would share R ∪ {u}, of
//           size r + 1);
//        3. every pair of remaining sets intersects in at most k - r elements.
//      Combining (1) and (2): summing element degrees over the V - r elements
//      of U \ R gives S_r(n) <= total remaining incidences <=
//      (V - r) * f(r + 1). Combining (1) and (3): applying Lemma 2 to these n
//      remaining sets over U \ R (using that J(S, V - r) is non-decreasing in
//      S) gives J(S_r(n), V - r) <= C(n, 2) * (k - r).
//      This yields the recurrence (starting from f(k + 1) = 1, since no two
//      sets share k + 1 elements, or directly D = 1 when k = 0):
//        f(r) = max { n ∈ {0..m} : S_r(n) <= (V - r) * f(r + 1)
//                                  and J(S_r(n), V - r) <= C(n, 2) * (k - r) }
//      for r = k, k - 1, ..., 1, yielding D = f(1) >= deg(u) for all u ∈ U.
//      Example 3a: Consider m = 10 sets of size >= 3 over V = 5 elements with
//        pairwise intersection <= k = 2. No two sets can share 3 elements, so
//        f(3) = 1.
//        - Step r = 2: any n sets sharing a fixed pair R of 2 elements each
//          need >= 1 additional element from the V - 2 = 3 remaining elements,
//          and these remainders must be pairwise disjoint (k - r = 0). Thus at
//          most 3 sets can share any pair of elements: f(2) = 3.
//        - Step r = 1: any n sets sharing a fixed element u each need >= 2
//          additional elements from the V - 1 = 4 remaining elements (total
//          >= 2*n incidences). Each remaining element can be used at most
//          f(2) = 3 times, giving total capacity 4 * 3 = 12. Hence 2*n <= 12,
//          so n <= 6 (and Lemma 2 allows J(12, 4) = 12 <= C(6, 2) * 1 = 15).
//          Therefore every element appears in at most D = f(1) = 6 sets.
//   b) Exact-1 refinement: suppose every pair of distinct sets intersects in
//      exact size 1 (card(X_i ∩ X_j) = 1) and D < m. Fix any element u ∈ U.
//      Because at most D sets contain u, at least m - D >= 1 sets do NOT
//      contain u. Among the D + 1 sets with the smallest upper bounds ub_i, at
//      least one set X_l must therefore avoid u. Every set containing u must
//      intersect X_l in a distinct element of X_l (if two sets containing u
//      shared an element of X_l, they would share 2 elements, contradicting
//      card(X_i ∩ X_j) = 1). Hence deg(u) <= card(X_l) <= ub_l <= sorted_ub[D].
//      If sorted_ub[D] < D, we lower D to sorted_ub[D] and repeat until
//      fixpoint.
//      Example 3b: Consider m = 7 sets of exact size 3 (lb_i = ub_i = 3) over
//        V = 11 elements, with every two sets intersecting in exact size 1.
//        Lemma 3a (r = 1) gives 2*d <= 11 - 1 = 10, so D = 5. Because D = 5 <
//        m = 7, any element u is avoided by at least 2 sets; pick one such
//        3-element set X_l. Each set containing u hits X_l in a distinct
//        element, so deg(u) <= 3. Thus D tightens from 5 down to 3.
//
// Lemma 4 (Capacity & exact-intersection UNSAT):
//   - Element capacity: since deg(u) <= D for every u ∈ U, the total number of
//     incidences is at most V * D. If S > V * D, the model is UNSAT.
//     Example 4a: m = 5 sets of size >= 3 (S = 15) over V = 4 elements with
//       D = 3 can hold at most 4 * 3 = 12 incidences, so 15 > 12 proves UNSAT.
//   - Exact intersection degree: if card(X_i ∩ X_j) = k > 0 for every pair
//     i != j, fix any set X_i. Summing card(X_i ∩ X_j) over the m - 1 other
//     sets equals (m - 1) * k. On the other hand, each element u ∈ X_i is
//     shared with deg(u) - 1 <= D - 1 other sets, so the same sum is at most
//     card(X_i) * (D - 1) <= ub_i * (D - 1).
//     Hence if (m - 1) * k > ub_i * (D - 1) for any set X_i, the model is
//     UNSAT.
//     Example 4b: Take m = 8 sets of exact size 3 over V = 11 elements with
//       every pair intersecting in exact size k = 1. As in Lemma 3b, D = 3, so
//       each of the 3 elements in X_1 can be shared with at most D - 1 = 2
//       other sets. Thus X_1 can intersect at most 3 * 2 = 6 other sets, which
//       is fewer than m - 1 = 7, proving UNSAT (no 8th line can be added to a
//       7-line Fano plane of triples).
//
// Lemma 5 (Implied element-multiplicity bounds):
//   Fix any element u ∈ U. The other V - 1 elements can account for at most
//   (V - 1) * D incidences in total, so u must account for at least the
//   remainder:
//     L <= deg(u) <= D,   where L = max(0, S - (V - 1) * D).
//   Whenever these bounds are non-trivial (D < m or L > 0) and not already
//   implied by an existing constraint, we add the linear constraint
//   `L <= sum_{i=1}^m (u ∈ X_i) <= D`.
//   Example 5: Consider m = 7 sets of size >= 3 (S = 21) over V = 7 elements
//     with D = 3 (e.g. a Fano plane). Any 6 elements can carry at most
//     6 * 3 = 18 incidences, leaving at least L = 21 - 18 = 3 incidences for
//     the 7th element. Thus every element satisfies 3 <= deg(u) <= 3.
//
// Lemma 6 (Element implication chains):
//   Fix an element u ∈ U and consider the directed graph of binary
//   implications `(u ∈ X_i) => (u ∈ X_j)` among the m membership literals for
//   u:
//   - Forward chain: if `(u ∈ X_i)` transitively implies strictly more than D
//     distinct literals `(u ∈ X_j)` (including itself), then setting u ∈ X_i
//     would force deg(u) > D, so we fix u ∉ X_i.
//   - Reverse chain: since deg(u) >= L, at most m - L sets can omit u. If
//     `(u ∉ X_i)` transitively implies strictly more than m - L distinct
//     literals `(u ∉ X_j)` (via contrapositive edges `(u ∉ X_b) => (u ∉ X_a)`
//     from `(u ∈ X_a) => (u ∈ X_b)`), then omitting u from X_i would force
//     deg(u) < L, so we fix u ∈ X_i.
//   Example 6: Suppose m = 5 sets and Lemma 5 gives 3 <= deg(u) <= 3 (so D = 3
//     and at most m - L = 2 sets may omit u).
//     - If `(u ∈ X_1) => (u ∈ X_2) => (u ∈ X_3) => (u ∈ X_4)`, then placing u
//       in X_1 forces 4 sets to contain u (> D = 3), so we fix `u ∉ X_1`.
//     - If `(u ∈ X_1) => (u ∈ X_2) => (u ∈ X_3)`, the contrapositive chain
//       `(u ∉ X_3) => (u ∉ X_2) => (u ∉ X_1)` means omitting u from X_3 forces
//       3 sets to omit u (> m - L = 2), so we fix `u ∈ X_3`.
//
// === How sets and intersections are recognized in CP-SAT ===
// 1. Sets X_i: scanned from unenforced linear constraints
//    `sum_{p=0}^{V_i - 1} x_{i, p} in rhs` or
//    `sum_{p=0}^{V_i - 1} x_{i, p} ± c_i in rhs` (different linear constraints
//    can have different numbers of Boolean terms V_i; for example, FlatZinc's
//    `set_card(X_i, c)` expands to `sum_p x_{i, p} - c = 0`, where
//    substituting the domain of the integer variable c yields `[lb_i, ub_i]`).
//    We also record each complement set over `~x_{i, p}` with bounds
//    `[V_i - ub_i, V_i - lb_i]`. Lemma 1 is applied immediately to
//    single-enforcement `bool_and` constraints.
// 2. Pairwise intersections (graph edges): we build an undirected graph whose
//    vertices are the candidate sets (each a length-V_i vector of literals
//    `x_{i, 0..V_i - 1}`). Two sets X_i, X_j of the same size V_i = V_j = V
//    receive an edge storing a bijection `pi: {0..V-1} -> {0..V-1}` pairing
//    `x_{i, p}` with `x_{j, pi(p)}` and bounds
//    `lb_{i,j} <= sum_p (x_{i, p} * x_{j, pi(p)}) <= ub_{i,j}` when either:
//    - Conjunctions: there are literals `r_0..r_{V-1}` with
//      `(x_{i, p} ∧ x_{j, pi(p)}) => r_v` for all p (which directly determines
//      `pi`) and a cardinality constraint `lb <= sum_v r_v <= ub` (from
//      `at_most_one`, `exactly_one`, or linear), giving `ub_{i,j} = ub` (and
//      also `lb_{i,j} = lb` when the reverse implications `r_v => x_{i, p}` and
//      `r_v => x_{j, pi(p)}` hold for all p); or
//    - Element-wise mutexes: `x_{i, p} => ~x_{j, pi(p)}` holds for all p,
//      giving an edge with `lb_{i,j} = ub_{i,j} = 0`.
// 3. Column-aligned cliques: we extract cliques of sets in this graph whose
//    pairwise bijections compose consistently across all triples
//    (`pi_{j,k}(pi_{i,j}(p)) = pi_{i,k}(p)`). Each extracted clique consists
//    of m sets of a common size V, and its consistent alignment defines a
//    shared universe U = {0..V-1} for that clique on which Lemmas 2-6 are
//    applied (a model may contain multiple cliques with separate universes).
//
// Complexity: Let T be total constraint terms, C be candidate intersection
// constraints, V_max be the maximum candidate-row size, and deg_lit be the max
// number of candidate rows containing a literal. Each pass is O(T log V_max)
// for row scanning and implication indexing, worst-case
// O(C * deg_lit^2 * V_max log V_max) for graph construction, and
// O(V * m^2 + V * m * |col_implications|) per extracted clique of m sets over
// its universe of size V (at most 8 cliques per connected component). All heavy
// loops
// check `TimeLimit` and advance deterministic time. Repeats up to 32 passes
// (propagating modified domains between passes) until fixpoint or time limit.
// Returns `kUnsat` iff infeasibility is detected.
FeasibilityStatus ProcessSetIntersections(
    PresolveContext* context, CpConstraintPresolver* constraint_presolver);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_SET_PRESOLVE_H_
