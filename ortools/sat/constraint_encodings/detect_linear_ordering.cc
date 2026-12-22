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

#include "ortools/sat/constraint_encodings/detect_linear_ordering.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/sat/constraint_encodings/encoding_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// Normalized equality `V_i = b_i + Σ_{l ∈ T_i} w_l · l` of the header.
struct OrderingExpr {
  int p_var = -1;    // V_i.
  int64_t base = 0;  // b_i.
  // T_i: literal l -> weight w_l >= 1. Keys are distinct literals.
  absl::flat_hash_map<int, int64_t> lit_to_weight;
};

// -----------------------------------------------------------------------------
// Step 1: Normalize the equalities.
// Entering: `LinearValueEqCandidate`s `α · V + Σ_t c_t · β_t == rhs`.
// Leaving: `OrderingExpr`s `V = b_i + Σ w_l · l` with all `w_l >= 1`
// (Example 1: `C_0 = 7 + 7 δ_{1,0} + 2 δ_{2,0}`).
// -----------------------------------------------------------------------------

// Rewrites `α · V + Σ_t c_t · β_t == rhs` as
// `V = rhs / α + Σ_t (-c_t / α) · β_t`, then moves every negative weight `w`
// onto the negated literal (`w · β_t = w + (-w) · ¬β_t`). Returns
// `std::nullopt` if `α` does not divide `rhs` or some `c_t`, or if the
// constant `b_i` overflows. (When the row was divided by its gcd, `α = ±1`.)
std::optional<OrderingExpr> NormalizeOrderingEquality(
    const LinearValueEqCandidate& cand) {
  DCHECK_GE(cand.bool_terms.size(), 2);
  DCHECK_NE(cand.alpha, 0);
  if (cand.rhs % cand.alpha != 0) return std::nullopt;
  OrderingExpr expr{.p_var = cand.p_var, .base = cand.rhs / cand.alpha};
  for (const auto& [bool_var, c_t] : cand.bool_terms) {
    if (c_t % cand.alpha != 0) return std::nullopt;
    // `c_t` is a non-zero multiple of `α`, hence `w_signed != 0`.
    const int64_t w_signed = -(c_t / cand.alpha);
    DCHECK_NE(w_signed, 0);
    if (w_signed > 0) {
      expr.lit_to_weight[bool_var] = w_signed;
      continue;
    }
    if (AddOverflows(expr.base, w_signed)) return std::nullopt;
    expr.base += w_signed;
    expr.lit_to_weight[NegatedRef(bool_var)] = -w_signed;
  }
  // Canonical linear constraints have distinct variables.
  DCHECK_EQ(expr.lit_to_weight.size(), cand.bool_terms.size());
  return expr;
}

// -----------------------------------------------------------------------------
// Step 2: Index the transitivity clauses.
// Entering: the canonical model.
// Leaving: `TransitivityIndex` keyed by the implications `l_1 ∧ l_2 ⇒ l_3` of
// every un-enforced 3-literal clause (Example 1: the 6 implications
// `δ_{i,j} ∧ δ_{j,k} ⇒ δ_{i,k}`).
// -----------------------------------------------------------------------------

// Key `(min(l_1, l_2), max(l_1, l_2), l_3)` encodes `l_1 ∧ l_2 ⇒ l_3`. The
// value lists the source constraint indices that may be removed (Lemma 2), or
// `-1` for a two-sided `kLinear` row that carries another bound and must be
// kept.
using TransitivityIndex =
    absl::flat_hash_map<std::tuple<int, int, int>, absl::InlinedVector<int, 2>>;

// Records the 3 implications `¬clause[q] ∧ ¬clause[r] ⇒ clause[p]` of the
// clause `clause[0] ∨ clause[1] ∨ clause[2]`, tagged with `tag`.
void AddClauseImplications(const int clause[3], int tag,
                           TransitivityIndex* index) {
  for (int p = 0; p < 3; ++p) {
    const int l_1 = NegatedRef(clause[(p + 1) % 3]);
    const int l_2 = NegatedRef(clause[(p + 2) % 3]);
    (*index)[{std::min(l_1, l_2), std::max(l_1, l_2), clause[p]}].push_back(
        tag);
  }
}

// Parses an un-enforced `kLinear` row `Σ_{i<3} c_i · v_i ∈ [lb, ub]` with
// Boolean `v_i` and `c_i = ±1` into its clause(s). With `l_i = v_i` if
// `c_i = 1` and `l_i = ¬v_i` otherwise, the row reads
// `Σ l_i ∈ [lb + num_neg, ub + num_neg]`: an upper bound of 2 is the clause
// `¬l_0 ∨ ¬l_1 ∨ ¬l_2`, and a lower bound of 1 is `l_0 ∨ l_1 ∨ l_2`. Each
// clause is removable (tag `c`) only if the other bound is vacuous.
void AddLinearClauseImplications(const PresolveContext& context, int c,
                                 TransitivityIndex* index) {
  const LinearConstraintProto& lin = context.Constraint(c).linear();
  if (lin.vars_size() != 3 || lin.domain_size() != 2) return;
  int lits[3];
  int num_neg = 0;
  for (int i = 0; i < 3; ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (!context.CanBeUsedAsLiteral(var) || std::abs(coeff) != 1) return;
    lits[i] = coeff == 1 ? var : NegatedRef(var);
    if (coeff == -1) ++num_neg;
  }
  // Bounds are compared without adding `num_neg` to avoid overflow.
  const int64_t lb = lin.domain(0);
  const int64_t ub = lin.domain(1);
  if (ub == 2 - num_neg) {
    const int clause[3] = {NegatedRef(lits[0]), NegatedRef(lits[1]),
                           NegatedRef(lits[2])};
    AddClauseImplications(clause, lb <= -num_neg ? c : -1, index);
  }
  if (lb == 1 - num_neg) {
    AddClauseImplications(lits, ub >= 3 - num_neg ? c : -1, index);
  }
}

// Builds the transitivity index. Returns an empty index if the time limit is
// reached.
TransitivityIndex CollectTransitivityClauses(const PresolveContext& context,
                                             TimeLimit* time_limit) {
  const absl::Span<const int> bool_ors =
      context.ConstraintsOfType(ConstraintProto::kBoolOr);
  const absl::Span<const int> linears =
      context.ConstraintsOfType(ConstraintProto::kLinear);
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit,
                                              bool_ors.size() + linears.size());
  TransitivityIndex index;
  for (const int c : bool_ors) {
    if (time_limit->LimitReached()) return {};
    const ConstraintProto& ct = context.Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    const auto& lits = ct.bool_or().literals();
    if (lits.size() != 3) continue;
    const int clause[3] = {lits[0], lits[1], lits[2]};
    AddClauseImplications(clause, c, &index);
  }
  for (const int c : linears) {
    if (time_limit->LimitReached()) return {};
    if (HasEnforcementLiteral(context.Constraint(c))) continue;
    AddLinearClauseImplications(context, c, &index);
  }
  return index;
}

// -----------------------------------------------------------------------------
// Step 3: Collect explicit tournament partners (H3).
// Entering: the model and the size-2 linear `== 1` rows of Step 1.
// Leaving: `l -> {l' : l + l' == 1}` (negation partners are implicit).
// -----------------------------------------------------------------------------

absl::flat_hash_map<int, std::vector<int>> CollectTournamentPartners(
    const PresolveContext& context,
    absl::Span<const std::vector<int>> linear_exos) {
  absl::flat_hash_map<int, std::vector<int>> partners;
  const auto add_pair = [&](int a, int b) {
    if (a == b || a == NegatedRef(b)) return;
    partners[a].push_back(b);
    partners[b].push_back(a);
  };
  for (const int c : context.ConstraintsOfType(ConstraintProto::kExactlyOne)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (HasEnforcementLiteral(ct) || ct.exactly_one().literals().size() != 2) {
      continue;
    }
    add_pair(ct.exactly_one().literals(0), ct.exactly_one().literals(1));
  }
  for (const std::vector<int>& exo : linear_exos) {
    if (exo.size() == 2) add_pair(exo[0], exo[1]);
  }
  return partners;
}

// -----------------------------------------------------------------------------
// Step 4: Pair links.
// Entering: the `OrderingExpr`s and the tournament partners.
// Leaving: `PairLinks` `(i, j) -> (δ_{j,i}, δ_{i,j}, d_j, d_i)` for `i < j`
// (Example 1: `(0, 1) -> (δ_{1,0}, δ_{0,1}, 7, 4)`).
// -----------------------------------------------------------------------------

// Link between the equalities `i < j` (indices into the `OrderingExpr`s).
struct PairOrderLink {
  int lit_ji = 0;   // δ_{j,i} ∈ T_i, with weight `d_j`.
  int lit_ij = 0;   // δ_{i,j} ∈ T_j, with weight `d_i`.
  int64_t d_j = 0;  // 0 iff the entry is not set yet (weights are >= 1).
  int64_t d_i = 0;
  bool ambiguous = false;  // Two different literal pairs link `i` and `j`.
};
using PairLinks = absl::flat_hash_map<std::pair<int, int>, PairOrderLink>;

// Finds, for every `l ∈ T_i` and every tournament partner `l'` of `l`
// (including `¬l`), the equalities `j > i` with `l' ∈ T_j`. Returns
// `std::nullopt` if the work exceeds `work_limit` or the time limit is
// reached (see the header for the possible quadratic blow-up).
std::optional<PairLinks> BuildPairLinks(
    absl::Span<const OrderingExpr> exprs,
    const absl::flat_hash_map<int, std::vector<int>>& partners,
    int64_t work_limit, TimeLimit* time_limit) {
  // `l -> [(j, w_l)]` for every `l ∈ T_j`.
  absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>> lit_to_exprs;
  for (int j = 0; j < exprs.size(); ++j) {
    for (const auto& [lit, w] : exprs[j].lit_to_weight) {
      lit_to_exprs[lit].push_back({j, w});
    }
  }

  PairLinks links;
  int64_t work = 0;
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit);
  for (int i = 0; i < exprs.size(); ++i) {
    if (work > work_limit || time_limit->LimitReached()) return std::nullopt;
    const int64_t work_before = work;
    for (const auto& [lit_ji, d_j] : exprs[i].lit_to_weight) {
      const auto link_with = [&](int lit_ij) {
        const auto it = lit_to_exprs.find(lit_ij);
        if (it == lit_to_exprs.end()) return;
        work += it->second.size();
        for (const auto& [j, d_i] : it->second) {
          if (j <= i || exprs[i].p_var == exprs[j].p_var) continue;
          PairOrderLink& entry = links[{i, j}];
          if (entry.d_j == 0) {
            entry = PairOrderLink{
                .lit_ji = lit_ji, .lit_ij = lit_ij, .d_j = d_j, .d_i = d_i};
          } else if (entry.lit_ji != lit_ji || entry.lit_ij != lit_ij) {
            entry.ambiguous = true;
          }
        }
      };
      link_with(NegatedRef(lit_ji));
      if (const auto it = partners.find(lit_ji); it != partners.end()) {
        for (const int lit_ij : it->second) link_with(lit_ij);
      }
    }
    timer.Advance(work - work_before + exprs[i].lit_to_weight.size());
  }
  return links;
}

// Returns `(δ_{a,b}, d_a)`: the literal "a precedes b" (a term of `T_b`) and
// its weight. `links` must contain the pair `{min(a, b), max(a, b)}`.
std::pair<int, int64_t> LinkBefore(const PairLinks& links, int a, int b) {
  if (a < b) {
    const PairOrderLink& link = links.at({a, b});
    return {link.lit_ij, link.d_i};
  }
  const PairOrderLink& link = links.at({b, a});
  return {link.lit_ji, link.d_j};
}

// -----------------------------------------------------------------------------
// Step 6: Verify one clique `K` (positions `a, b, c` index `clique`).
// Entering: a clique of the link graph (every pair has an unambiguous link).
// Leaving: `d`, `s` and the removable transitivity rows, or a rejection.
// -----------------------------------------------------------------------------

// Returns `d` with `d[a]` the common weight of `δ_{a,b}` in every `T_b`,
// `b ≠ a`, or `std::nullopt` if two peers disagree.
std::optional<std::vector<int64_t>> UniformDurations(
    absl::Span<const int> clique, const PairLinks& links) {
  const int m = clique.size();
  std::vector<int64_t> d(m);
  for (int a = 0; a < m; ++a) {
    d[a] = LinkBefore(links, clique[a], clique[a == 0 ? 1 : 0]).second;
    DCHECK_GE(d[a], 1);
    for (int b = 0; b < m; ++b) {
      if (b == a) continue;
      if (LinkBefore(links, clique[a], clique[b]).second != d[a]) {
        return std::nullopt;
      }
    }
  }
  return d;
}

// (H2): returns the shifts `s` (`s[a] = 0` in start form, `s[a] = -d[a]` in
// completion form), or `std::nullopt` if neither form holds. Start form is
// tried first.
std::optional<std::vector<int64_t>> UniformFormShifts(
    absl::Span<const int> clique, absl::Span<const OrderingExpr> exprs,
    absl::Span<const int64_t> d) {
  const int m = clique.size();
  const auto base = [&](int a) { return exprs[clique[a]].base; };
  bool is_start_form = true;
  for (int a = 1; a < m; ++a) {
    if (base(a) != base(0)) is_start_form = false;
  }
  if (is_start_form) return std::vector<int64_t>(m, 0);

  std::vector<int64_t> s(m);
  for (int a = 0; a < m; ++a) {
    if (SubOverflows(base(a), d[a])) return std::nullopt;
    if (base(a) - d[a] != base(0) - d[0]) return std::nullopt;
    s[a] = -d[a];
  }
  return s;
}

// (H1): returns true iff every `T_a` is exactly the set of the `m - 1` peer
// literals `δ_{b,a}`. Since `T_a` has distinct keys, `|T_a| = m - 1` plus
// containment of every peer literal implies that the peer literals are
// distinct and that there is no extra term (Example 3).
bool EqualitiesAreExact(absl::Span<const int> clique,
                        absl::Span<const OrderingExpr> exprs,
                        const PairLinks& links) {
  const int m = clique.size();
  for (int a = 0; a < m; ++a) {
    const OrderingExpr& expr = exprs[clique[a]];
    if (expr.lit_to_weight.size() != m - 1) return false;
    for (int b = 0; b < m; ++b) {
      if (b == a) continue;
      if (!expr.lit_to_weight.contains(
              LinkBefore(links, clique[b], clique[a]).first)) {
        return false;
      }
    }
  }
  return true;
}

// (H4): returns the removable source rows of the implications
// `δ_{a,b} ∧ δ_{b,c} ⇒ δ_{a,c}` for all ordered triples of distinct
// positions, or `std::nullopt` if one implication is missing. The rows may
// contain duplicates.
std::optional<std::vector<int>> CollectTransitivityRows(
    absl::Span<const int> clique, const PairLinks& links,
    const TransitivityIndex& transitivity) {
  const int m = clique.size();
  std::vector<int> rows;
  for (int a = 0; a < m; ++a) {
    for (int b = 0; b < m; ++b) {
      if (b == a) continue;
      const int lit_ab = LinkBefore(links, clique[a], clique[b]).first;
      for (int c = 0; c < m; ++c) {
        if (c == a || c == b) continue;
        const int lit_bc = LinkBefore(links, clique[b], clique[c]).first;
        const int lit_ac = LinkBefore(links, clique[a], clique[c]).first;
        const auto it = transitivity.find(
            {std::min(lit_ab, lit_bc), std::max(lit_ab, lit_bc), lit_ac});
        if (it == transitivity.end()) return std::nullopt;
        for (const int row : it->second) {
          if (row >= 0) rows.push_back(row);
        }
      }
    }
  }
  return rows;
}

// -----------------------------------------------------------------------------
// Step 7: Emission and cleanup.
// Entering: a verified clique with `d`, `s` and its removable rows.
// Leaving: the `kNoOverlap` / `kAllDiff` added (Lemma 1), and the rows
// cleared when (H5) holds (Lemma 2).
// -----------------------------------------------------------------------------

// Adds the constraint of Lemma 1 and returns true iff (H5) now holds: either
// this function added the exact constraint, or an equivalent `all_diff`
// exists (`IsUnitMandatoryCliqueCoveredByAllDiff()` compares offsets).
// `IsCliqueCovered()` ignores offsets and sizes (Example 4): it only skips a
// duplicate emission and never justifies a removal.
bool EmitOrderingClique(absl::Span<const RecoveredInterval> items,
                        absl::Span<const TaskNode> nodes, bool all_unit,
                        NoOverlapCoverageIndex* coverage_index,
                        PresolveContext* context) {
  std::vector<CoveredNoOverlapClique> unused_emitted_cliques;
  if (all_unit) {
    EmitAllDiffClique(items, coverage_index, context, &unused_emitted_cliques);
    return true;
  }
  if (coverage_index->IsCliqueCovered(nodes)) return false;
  EmitNoOverlapClique(items, nodes, /*has_optional=*/false, coverage_index,
                      context, &unused_emitted_cliques);
  context->UpdateRuleStats("no_overlap: detected from linear ordering");
  return true;
}

// Clears the (sorted, distinct) removable transitivity `rows` that are still
// present.
void RemoveTransitivityRows(absl::Span<const int> rows,
                            PresolveContext* context) {
  int num_removed = 0;
  for (const int row : rows) {
    if (context->Constraint(row).constraint_case() ==
        ConstraintProto::CONSTRAINT_NOT_SET) {
      continue;
    }
    context->ClearConstraint(row);
    ++num_removed;
  }
  if (num_removed > 0) {
    context->UpdateRuleStats(
        "no_overlap: removed redundant linear ordering transitivity",
        num_removed);
  }
}

// Steps 6-7 on one clique. Note that a row cleared for an earlier clique
// stays in `transitivity`: it is implied by the constraints kept for that
// clique, so it still certifies (H4) here.
void ProcessClique(absl::Span<const int> clique,
                   absl::Span<const OrderingExpr> exprs, const PairLinks& links,
                   const TransitivityIndex& transitivity,
                   NoOverlapCoverageIndex* coverage_index,
                   PresolveContext* context) {
  const std::optional<std::vector<int64_t>> d = UniformDurations(clique, links);
  if (!d.has_value()) return;
  const std::optional<std::vector<int64_t>> s =
      UniformFormShifts(clique, exprs, *d);
  if (!s.has_value()) return;
  if (!EqualitiesAreExact(clique, exprs, links)) return;
  std::optional<std::vector<int>> rows =
      CollectTransitivityRows(clique, links, transitivity);
  if (!rows.has_value()) return;

  const int m = clique.size();
  std::vector<RecoveredInterval> items;
  std::vector<TaskNode> nodes;
  items.reserve(m);
  nodes.reserve(m);
  bool all_unit = true;
  for (int a = 0; a < m; ++a) {
    const int p_var = exprs[clique[a]].p_var;
    if (!CanSafelyCreateInterval(context->MinOf(p_var), context->MaxOf(p_var),
                                 (*s)[a], (*d)[a])) {
      return;
    }
    if ((*d)[a] != 1) all_unit = false;
    const TaskNode node{.var = p_var, .presence_lit = kNoLiteral};
    items.push_back(RecoveredInterval{
        .node_id = a, .node = node, .offset = (*s)[a], .size = (*d)[a]});
    nodes.push_back(node);
  }
  if (!EmitOrderingClique(items, nodes, all_unit, coverage_index, context)) {
    return;
  }
  gtl::STLSortAndRemoveDuplicates(&*rows);
  RemoveTransitivityRows(*rows, context);
}

// Steps 2-7 on the normalized equalities of Step 1.
void DetectLinearOrderingCliques(absl::Span<const OrderingExpr> exprs,
                                 absl::Span<const std::vector<int>> linear_exos,
                                 PresolveContext* context,
                                 TimeLimit* time_limit) {
  const TransitivityIndex transitivity =
      CollectTransitivityClauses(*context, time_limit);
  if (transitivity.empty() || time_limit->LimitReached()) return;

  const int64_t work_limit =
      SafeDoubleToInt64(context->params().merge_no_overlap_work_limit());
  const std::optional<PairLinks> links =
      BuildPairLinks(exprs, CollectTournamentPartners(*context, linear_exos),
                     work_limit, time_limit);
  if (!links.has_value()) return;

  // Step 5: maximal cliques of the unambiguous link graph, restricted to the
  // equalities with at least 2 links (a clique has `m >= 3`).
  const int num_exprs = exprs.size();
  std::vector<std::vector<std::pair<int, int>>> adj(num_exprs);
  for (const auto& [ij, link] : *links) {
    if (link.ambiguous) continue;
    adj[ij.first].push_back({ij.second, 0});
    adj[ij.second].push_back({ij.first, 0});
  }
  std::vector<int> alive_exprs;
  std::vector<bool> alive(num_exprs, false);
  for (int i = 0; i < num_exprs; ++i) {
    if (adj[i].size() < 2) continue;
    alive[i] = true;
    alive_exprs.push_back(i);
  }
  if (alive_exprs.size() < 3 || time_limit->LimitReached()) return;
  const std::vector<std::vector<int>> cliques = FindCliquesInComponent(
      alive_exprs, adj, alive, context->params().merge_no_overlap_work_limit(),
      time_limit);

  NoOverlapCoverageIndex coverage_index;
  coverage_index.Build(*context);
  for (const std::vector<int>& clique : cliques) {
    DCHECK_GE(clique.size(), 3);
    if (time_limit->LimitReached()) return;
    const int64_t m = clique.size();
    if (m * m * m > work_limit) continue;
    DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit,
                                                m * (m - 1) * (m - 2));
    ProcessClique(clique, exprs, *links, transitivity, &coverage_index,
                  context);
  }
}

}  // namespace

FeasibilityStatus DetectLinearOrderingNoOverlapConstraints(
    PresolveContext* context, SolverLogger* logger, TimeLimit* time_limit) {
  if (!context->params().infer_all_diffs() || time_limit->LimitReached()) {
    return kOk;
  }
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  // Step 1: collect and normalize the equalities, and the size-2 linear
  // tournament rows used in Step 3.
  std::vector<LinearValueEqCandidate> candidates;
  std::vector<std::vector<int>> linear_exos;
  std::vector<std::vector<int>> unused_linear_amos;
  const absl::Span<const int> linear_cts =
      context->ConstraintsOfType(ConstraintProto::kLinear);
  DeterministicTimer<{.scale = 1.5e-8}> timer(time_limit, linear_cts.size());
  for (const int c : linear_cts) {
    if (time_limit->LimitReached()) return kOk;
    const ConstraintProto& ct = context->Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2 || lin.domain(0) != lin.domain(1)) continue;
    if (lin.vars_size() == 2) {
      TryCollectLinearBooleanCardinality(*context, lin, &linear_exos,
                                         &unused_linear_amos);
    } else if (lin.vars_size() >= 3) {
      TryCollectLinearValueEq(*context, lin, &candidates);
    }
  }
  if (candidates.size() < 3) return kOk;

  ScopedTimeLogger scoped_logger(__FUNCTION__, logger, time_limit);
  std::vector<OrderingExpr> exprs;
  exprs.reserve(candidates.size());
  for (const LinearValueEqCandidate& cand : candidates) {
    std::optional<OrderingExpr> expr = NormalizeOrderingEquality(cand);
    if (expr.has_value()) exprs.push_back(*std::move(expr));
  }
  if (exprs.size() < 3) return kOk;
  DetectLinearOrderingCliques(exprs, linear_exos, context, time_limit);
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
