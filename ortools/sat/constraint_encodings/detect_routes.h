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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_ROUTES_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_ROUTES_H_

#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Detects routing (VRP) and Hamiltonian-circuit (TSP) formulations encoded
// with Boolean arc literals and adds the equivalent native `kRoutes` or
// `kCircuit` constraint. Two encodings are recognized:
//   - "MTZ routes": degree constraints plus Miller-Tucker-Zemlin rank
//     precedences (Lemmas 1 and 2). The redundant big-M rows are also replaced
//     by enforced binary linear constraints when this is exact.
//   - "Positional circuit": a Picard-Queyranne / Gavish-Graves permutation
//     matrix of position literals linked to the arc literals (Lemma 3). The
//     matrix is also removed (and reconstructed in postsolve) when its literals
//     are used nowhere else.
//
// Precondition: no `kRoutes` or `kCircuit` constraint is in the model (the
// function returns immediately otherwise, so it never runs twice on the same
// structure). Constraints are canonicalized at entry
// (`CanonicalizeConstraintsLazily()`).
//
// === Notation ===
//
// - A degree group is an `exactly_one` ("exo") or `at_most_one` ("amo")
//   constraint over literals, either explicit or written as an unenforced
//   unit-coefficient linear constraint (`sum == 1` / `sum <= 1`, possibly over
//   negated literals). exo(L) and amo(L) denote such a group over the literal
//   set L.
// - x_{i,j} is the arc literal of the arc from node i to node j; x_{i,i} is a
//   self-loop (node i is skipped).
//
// MTZ routes (Lemmas 1 and 2):
// - n >= 2 is the number of customers. The nodes are V = {0, 1, ..., n}, with
//   the depot 0 and the customers C = {1, ..., n}.
// - u_i is the integer (non-Boolean) rank variable of customer i ∈ C.
// - δ⁺(i) (resp. δ⁻(i)) is the set of internal arc literals x_{i,j} (resp.
//   x_{j,i}) with i, j ∈ C, i != j, leaving (resp. entering) customer i.
// - An MTZ row ρ is an unenforced linear constraint
//     lhs <= c * (v - u) + β * x_{i,j} [+ α * x_{j,i}] <= rhs,   c > 0,
//   where {u, v} = {u_i, u_j} (either order, so that c > 0), β is the big-M
//   coefficient and α the optional Desrochers-Laporte lifting coefficient.
//   Δ = [c * (min v - max u), c * (max v - min u)] is the range of
//   c * (v - u) over the current domains.
//
// Positional circuit (Lemma 3):
// - m >= 3 is the grid size, i.e. the number of grid nodes {0, ..., m - 1}
//   (distinct from n above: the two encodings are detected independently).
// - z_{i,t} ∈ {0, 1}, for a grid node i and a step t ∈ {0, ..., m - 1}, is
//   true iff node i is visited at step t of the tour.
// - In fixed-depot mode, D denotes the depot, a node outside the grid.
// - t + 1 denotes the step following t: t + 1 < m in fixed-depot mode, and
//   (t + 1) mod m in cyclic mode.
//
// === Deductions ===
//
// Lemma 1 (MTZ precedences => routes; big-M row replacement).
//   Assume:
//   (1) every internal arc literal implies a strict precedence:
//       x_{i,j} => u_i < u_j for all x_{i,j} ∈ δ⁺(i);
//   (2) for each customer i, δ⁺(i) (resp. δ⁻(i)) is contained in a unique
//       degree group G⁺_i (resp. G⁻_i) containing no other internal arc
//       literal, and the 2n groups G⁺_i, G⁻_i are pairwise distinct;
//   (3) each G⁺_i and G⁻_i is an exo, or an amo promoted to an exo by Lemma 2.
//   The extra literals E⁺_i = G⁺_i \ δ⁺(i) are the arcs i -> 0 and
//   E⁻_i = G⁻_i \ δ⁻(i) the arcs 0 -> i, except the self-loop rule: a literal
//   ℓ ∈ E⁺_i ∩ E⁻_i (at most one per customer) is the self-loop x_{i,i}. This
//   covers an explicit "skip" literal as well as a single-customer route whose
//   arcs x_{0,i} = x_{i,0} were merged into one literal by presolve.
//   Claim (a): every feasible assignment satisfies `routes` over V with these
//   arcs. Proof: by (1), a cycle of true literals inside C visiting the
//   customers i_1, i_2, ... and back to i_1 would give
//   u_{i_1} < u_{i_2} < ... < u_{i_1}, so every cycle of
//   true arcs goes through the depot. By (2) and (3), each customer has exactly
//   one true outgoing and one true incoming literal. If the self-loop ℓ is
//   true, it is the unique true literal of both G⁺_i and G⁻_i, so customer i
//   has no other true arc and is skipped, which `routes` accepts (it does not
//   constrain the number of routes leaving the depot). Several literals of E⁺_i
//   (e.g. arcs to several end-depot copies) are parallel arcs i -> 0: at most
//   one is true, so they are replaced by a new literal equal to their
//   disjunction (and to their sum); same for E⁻_i.
//   Claim (b): for each arc literal b of an MTZ row ρ, the constraint
//   `b => lb <= c * (v - u) <= ub` obtained from ρ with b = 1 and the other
//   Boolean term at its loosest value is implied by ρ, and a bound implied by
//   Δ is dropped. Let f be the value of the Boolean terms of ρ when all its
//   arc literals are false. If lhs <= min Δ + f and max Δ + f <= rhs, then ρ
//   holds whenever all its arc literals are false, and ρ is removed:
//   - 3-term row: with b = 1 the enforced constraint is exactly ρ.
//   - 4-term row whose literals are opposite arcs x_{i,j}, x_{j,i}: the
//     enforced constraint of x_{i,j} assumes x_{j,i} = 0 (and conversely). This
//     relies on x_{i,j} ∧ x_{j,i} being infeasible, which holds because the
//     2-cycle i -> j -> i lies inside C and is forbidden by the `routes`
//     constraint of Claim (a), added before ρ is removed.
//   - other 4-term rows are kept (enforced constraints are only added).
//   Example 1 (3-term): u_1, u_2 ∈ [1, 2] and ρ: u_1 - u_2 + 3 * x_{1,2} <= 2,
//     so v = u_1, u = u_2 and c = 1. With x_{1,2} = 1: u_1 - u_2 <= -1, i.e.
//     u_1 < u_2. Δ = [1 - 2, 2 - 1] = [-1, 1] and f = 0. Since
//     max Δ + f = 1 <= 2, ρ is replaced by `x_{1,2} => u_1 - u_2 <= -1`,
//     which removes the big-M LP slack.
//   Example 2 (lifted 4-term): u_1, u_2 ∈ [1, 3] and
//     ρ: u_1 - u_2 + 3 * x_{1,2} + x_{2,1} <= 2. With x_{1,2} = 1 and
//     x_{2,1} = 0: u_1 - u_2 <= -1. With x_{2,1} = 1 and x_{1,2} = 0:
//     u_1 - u_2 <= 1. Δ = [-2, 2], f = 0 and max Δ + f = 2 <= 2, so ρ is
//     replaced by both enforced constraints. With x_{1,2} = x_{2,1} = 1, ρ
//     would require u_1 - u_2 <= -2 but the replacements only give <= -1:
//     this assignment is excluded by `routes` (2-cycle 1 -> 2 -> 1).
//
// Lemma 2 (closed counting promotes amo to exo).
//   Let A_1, ..., A_p be exos and B_1, ..., B_p be exos or amos (same count p)
//   such that (1) the concatenation of the A_r and the concatenation of the B_r
//   are equal as multisets, and (2) no literal occurs twice in it (so the A_r
//   are pairwise disjoint, and so are the B_r). Then every B_r is an exo.
//   Proof: the literals of all the A_r sum to p. By (1), this is also the sum
//   over r of the literal sum of B_r: p terms each <= 1, so each term is 1.
//   In the routes setting, {A_r} is {G⁺_i : i ∈ C} plus a depot exo over the
//   arcs leaving the depot, and {B_r} is {G⁻_i : i ∈ C} plus a depot group
//   over the arcs entering the depot (or the converse).
//   Example 3: n = 3 (4 nodes, 12 arc literals). The 4 out-groups
//     exo(x_{i,*}) and the 4 in-groups amo(x_{*,j}) cover the same 12
//     literals: the exos sum to 4, so each of the 4 amos sums to 1.
//
// Lemma 3 (positional permutation matrix => circuit; matrix removal).
//   Assume:
//   (1) the m^2 literals z_{i,t} form an m x m grid with m exo rows and m
//       orthogonal exo-or-amo columns (rows may be nodes or steps). By the
//       counting argument of Lemma 2, every column is an exo, so z is a
//       permutation matrix: each node is at exactly one step and each step has
//       exactly one node. Let π(t) be the node at step t;
//   (2) for all grid nodes i != j and steps t with a successor t + 1:
//       z_{i,t} ∧ z_{j,t+1} => x_{i,j}, with the same x_{i,j} for all t;
//   (3) the m - 1 internal out-literals (resp. in-literals) of each node lie
//       in one degree group. In fixed-depot mode, this group contains exactly
//       one more literal, the depot arc x_{i,D} (resp. x_{D,i}), which must be
//       z_{i,m-1} or implied by it (resp. z_{i,0} or implied by it).
//   Claim (a): cyclic mode: every feasible assignment satisfies `circuit` over
//   the nodes {0, ..., m - 1} with the arcs x_{i,j}, i != j. Fixed-depot mode:
//   the same holds over {0, ..., m}, where grid node i is circuit node i + 1
//   and the depot D is circuit node 0. Proof: by (2), x_{π(t),π(t+1)} = 1 for
//   every step t with a successor, and in fixed-depot mode, by (3),
//   x_{D,π(0)} = x_{π(m-1),D} = 1. This is a Hamiltonian cycle of true
//   literals, and by (3) each node has at most one true outgoing and one true
//   incoming literal, so there is no other true arc (every depot arc belongs
//   to the group of its customer).
//   Claim (b): if the z_{i,t} occur only in the constraints of (1), (2), (3),
//   pairwise conflicts inside a row or column, and objective-free, strategy-
//   free positions, they can be removed and reconstructed in postsolve:
//   z_{π(0),0} = 1 from z_{0,0} = 1 in cyclic mode (any rotation of a tour is
//   valid) or from x_{D,i} in fixed-depot mode, then z_{j,t} = 1 iff
//   z_{i,t-1} ∧ x_{i,j} for some i. Since this picks one solution among the
//   rotations, it requires `keep_all_feasible_solutions_in_presolve`,
//   `keep_symmetry_in_presolve` and FIXED_SEARCH to be off.
//   Example 4 (cyclic, m = 4): 16 literals z_{i,t}, 4 row exos, 4 column amos
//     and 4 * 3 * 4 = 48 clauses ¬z_{i,t} ∨ ¬z_{j,(t+1) mod 4} ∨ x_{i,j}
//     become one `circuit` over 4 nodes and 12 arcs; the 16 z literals and the
//     56 grid constraints are removed.
//   Example 5 (fixed depot, m = 3, i.e. a 4-node TSP): 9 literals z_{i,t},
//     (m - 1) * m * (m - 1) = 2 * 3 * 2 = 12 transition clauses and 2m = 6
//     depot clauses ¬z_{i,0} ∨ x_{D,i}, ¬z_{i,2} ∨ x_{i,D} become one
//     `circuit` over 4 nodes (depot 0 and grid nodes 1..3) and 12 arcs.
//
// === Recognition in CP-SAT ===
//
// MTZ routes stage:
//   R1. Scans the linear constraints for strict precedences: a single-enforced
//       2-term constraint `b => lhs <= c * v - c * u <= rhs`, or an MTZ row
//       with one or two Boolean terms. For each Boolean term b of a row and
//       each polarity, the bound obtained with the other Boolean term at its
//       loosest value gives u < v if it is > 0 (or v < u if < 0).
//   R2. Iteratively peels rank variables with no incoming or no outgoing
//       precedence (e.g. depot copies of giant-tour models) and keeps the
//       connected components with >= 2 rank variables. Exits to the positional
//       stage if none survive.
//   R3. Collects all degree groups (unfiltered, since depot groups contain no
//       precedence literal).
//   R4. Keeps the precedences whose literal is in some degree group and peels
//       again. Each surviving component defines C (sorted by variable index).
//   R5. Per component: rejects parallel internal arcs, matches G⁺_i and G⁻_i
//       (Lemma 1 (2)), classifies the extra literals (depot arcs or self-loop),
//       rejects components whose depot arcs link two distinct customers (an
//       internal arc whose precedence was simplified away), checks Lemma 2 if
//       an amo was used, rejects literals already used by a previous `routes`,
//       collapses parallel depot arcs, adds `routes` and applies Lemma 1 (b).
// Positional stage (only if no `routes` was added):
//   P1. Collects implications z_a ∧ z_b => w with positive premises from
//       size-3 `bool_or` and size-3 unit-coefficient linear constraints.
//   P2. Indexes their consequents by unordered premise pair. Exits if there are
//       fewer than (3 - 1) * 3 * (3 - 1) = 12 distinct pairs, the minimum for
//       the smallest grid (m = 3, fixed-depot mode, see Example 5).
//   P3. Collects the degree groups over premises or consequents, and keeps the
//       groups of size >= 3 over positive premise variables as grid lines.
//   P4. For each unused exo line (the seed, of size m): finds the m orthogonal
//       lines through its literals and the m lines parallel to the seed, and
//       checks that their m^2 intersections are distinct single literals. All
//       exo lines of such a grid are never used as seeds again.
//   P5. For both orientations (rows = nodes or rows = steps): orders the steps
//       by the premise pairs linking all node pairs; a Hamiltonian cycle gives
//       cyclic mode, a Hamiltonian path fixed-depot mode (both directions).
//   P6. Each x_{i,j} is the unique consequent common to all steps
//       (Lemma 3 (2)); the m * (m - 1) arc variables must be distinct.
//   P7. Checks Lemma 3 (3) and finds the depot arcs in fixed-depot mode.
//   P8. Adds `circuit`, then removes the grid when Lemma 3 (b) applies.
//
// === Complexity & time limits ===
//
// Let #lin, #exo, #amo and #or be the numbers of linear, exactly_one,
// at_most_one and bool_or constraints, #lits the total size of the degree
// groups, and #prec the number of precedences found in R1.
//   R1: O(#lin), only rows of size <= 4 are inspected.
//   R2, R4: O(#prec) expected (hash maps and connected components).
//   R3: O(#exo + #amo + #lin + #lits).
//   R5: O(sum over customers of |δ⁺(i)| + |δ⁻(i)| times the size of the groups
//       containing their first literal), plus the size of the emitted
//       constraints.
//   P1, P3: O(#or + #lin + #exo + #amo + #lits).
//   P4: per seed of size m, O(m) group lookups and O(m^3 log m) for the
//       intersections.
//   P5: O(m^4) premise-pair lookups per orientation (dominant term).
//   P6, P7: O(m^3 q) where q is the maximum number of consequents of a premise
//       pair, plus the group scans of each node.
//   P8: O(size of the constraints containing the grid literals), plus one
//       O(num variables) scan of the search strategy.
// The function returns immediately if `time_limit->LimitReached()` at entry.
// The positional search checks the time limit before each seed and each
// orientation and accounts m per seed and m^4 per orientation as deterministic
// time. Each exo is used as a seed at most once.
FeasibilityStatus DetectRoutesConstraints(PresolveContext* context,
                                          SolverLogger* logger,
                                          TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_DETECT_ROUTES_H_
