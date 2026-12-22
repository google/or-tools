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

#include "ortools/sat/constraint_encodings/detect_no_overlap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/macros.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/constraint_encodings/encoding_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

int LiteralToDenseIndex(int lit) {
  return lit >= 0 ? 2 * lit : 2 * NegatedRef(lit) + 1;
}

std::pair<int, int> MakeSortedEnforcementPair(int lit1, int lit2) {
  if (lit1 == kNoLiteral) return {lit2, kNoLiteral};
  if (lit2 == kNoLiteral) return {lit1, kNoLiteral};
  DCHECK_NE(lit1, lit2);
  return lit1 < lit2 ? std::make_pair(lit1, lit2) : std::make_pair(lit2, lit1);
}

// Normalizes up to 3 enforcement literals into canonical `(e1, e2, e3)` order
// (`kNoLiteral` sorted last). Returns `std::nullopt` on contradictory literals
// (`l` and `~l`) or if more than 3 distinct literals remain.
std::optional<std::tuple<int, int, int>> MakeSortedEnforcementTuple(
    absl::Span<const int> lits) {
  absl::InlinedVector<int, 4> active;
  for (const int lit : lits) {
    if (lit != kNoLiteral) active.push_back(lit);
  }
  gtl::STLSortAndRemoveDuplicates(&active);
  if (active.empty() || active.size() > 3) return std::nullopt;
  for (int i = 0; i < active.size(); ++i) {
    for (int j = i + 1; j < active.size(); ++j) {
      if (active[i] == NegatedRef(active[j])) return std::nullopt;
    }
  }
  return std::make_tuple(active[0], active.size() >= 2 ? active[1] : kNoLiteral,
                         active.size() >= 3 ? active[2] : kNoLiteral);
}

// Negates `[lb, ub]` in place (sign flip of the whole row). Returns false,
// leaving the bounds unchanged, if they cannot be negated without overflow
// (`[kint64min, kint64max]`, `lb == kint64max` or `ub == kint64min`).
bool NegateLinearBounds(int64_t* lb, int64_t* ub) {
  if (*lb == kint64min && *ub == kint64max) return false;
  if (*lb == kint64max || *ub == kint64min) return false;
  const int64_t new_lb = (*ub == kint64max) ? kint64min : -(*ub);
  const int64_t new_ub = (*lb == kint64min) ? kint64max : -(*lb);
  *lb = new_lb;
  *ub = new_ub;
  return true;
}

// Directed precedence edge extracted from linear constraints before pairing:
//   forward == true  =>  (enf1 ∧ enf2 ∧ enf3) => (u + lag ≤ v)
//   forward == false =>  (enf1 ∧ enf2 ∧ enf3) => (v + lag ≤ u)
// Canonical invariants: `u < v`, `enf1 ≠ kNoLiteral`, and `enf1 ≤ enf2 ≤ enf3`
// among real literals with `kNoLiteral` (⊤) sorted last.
struct DirectedPrecedence {
  int u;
  int v;
  int enf1;
  int enf2;
  int enf3;
  int64_t lag;
  bool forward;
};

// Disjunctive gap extracted by pairing opposite precedences or un-enforced
// holed/one-sided constraints: `(g1 ∧ g2) => (u + a ≤ v ∨ v + b ≤ u)`.
// `kint64max` in `a` or `b` denotes `+inf` (unconditional one-sided
// precedence).
struct DisjunctiveEdge {
  int u;
  int v;
  int g1;
  int g2;
  int64_t a;
  int64_t b;
};

// Partner literal `other_lit` linked to a key literal via a binary clause,
// `bool_and`, size-2 `at_most_one`, or size-3/4 clause, under guard literals
// `(g1, g2)` ordered `g1 ≤ g2` (`kNoLiteral` denotes ⊤).
struct ClausePartner {
  int other_lit;
  int g1;
  int g2;

  bool operator<(const ClausePartner& o) const {
    return std::tie(other_lit, g1, g2) < std::tie(o.other_lit, o.g1, o.g2);
  }
  bool operator==(const ClausePartner& o) const = default;
};

// Adjacency index of clause relationships among enforcement literals:
//   - `partners[l]`: literals `l'` with `(g1 ∧ g2) => (l ∨ l')`.
//   - `shared_to_guards[s]`: pairs `(g1, g2)` from 3-clauses `(s ∨ ~g1 ∨ ~g2)`
//     weakening a 2-literal `[s ∧ l] / [s ∧ ~l]` pair into `[g1 ∧ g2]`.
struct ClauseLinks {
  absl::flat_hash_map<int, std::vector<ClausePartner>> partners;
  absl::flat_hash_map<int, std::vector<std::pair<int, int>>> shared_to_guards;
};

// Oriented disjunctive edge between task node indices `na < nb`:
//   `nodes[na].var + a_ab ≤ nodes[nb].var  ∨  nodes[nb].var + b_ba ≤
//   nodes[na].var`
// when both `nodes[na]` and `nodes[nb]` are present.
struct OrientedEdge {
  int na;
  int nb;
  int64_t a_ab;
  int64_t b_ba;
};

// Closed excluded interval `u - v ∉ [left, right]` under guard pair `(g1, g2)`
// (`g1 ≤ g2`), where `left == kint64min` or `right == kint64max` represents a
// half-infinite one-sided precedence (Lemma 1(2)).
struct GuardedInterval {
  int g1;
  int g2;
  int64_t left;
  int64_t right;
};

// ============================================================================
// Step 1: Precedence and clause link collection
//
// State entering Step 1: the canonical model in `*context`.
// State leaving Step 1: directed precedences `(u, v, e_1, e_2, e_3, lag)`,
// un-enforced two-sided / one-sided `DisjunctiveEdge`s, the raw positional and
// assignment patterns (`PositionalAssignmentRaw`) used in Step 6, and the
// `ClauseLinks` index used in Step 2.
// ============================================================================

// Canonical difference form of two linear terms `c0 * v0 + c1 * v1` with
// `c1 == -c0`: the terms equal `+g * (u - v)` if `!negated` and `-g * (u - v)`
// if `negated`, with `u < v` and `g > 0`. When `negated`, the row domain must
// be negated to read it as a domain of `g * (u - v)`.
struct NormalizedDifference {
  int u;
  int v;
  int64_t g;
  bool negated;
};

// Returns the canonical difference form of `c0 * v0 + c1 * v1`, or
// `std::nullopt` unless `v0 != v1`, `c0 ∉ {0, kint64min}` and `c1 == -c0`.
std::optional<NormalizedDifference> NormalizeDifference(int v0, int64_t c0,
                                                        int v1, int64_t c1) {
  if (v0 == v1 || c0 == 0 || c0 == kint64min || c1 != -c0) return std::nullopt;
  const int64_t c_u = v0 < v1 ? c0 : c1;
  return NormalizedDifference{.u = std::min(v0, v1),
                              .v = std::max(v0, v1),
                              .g = c_u > 0 ? c_u : -c_u,
                              .negated = c_u < 0};
}

// Returns true iff `(u, v)` can carry a scheduling difference: neither is
// fixed and they are not both Boolean.
bool IsSchedulingPair(const PresolveContext& context, int u, int v) {
  return !(context.CanBeUsedAsLiteral(u) && context.CanBeUsedAsLiteral(v)) &&
         !context.IsFixed(u) && !context.IsFixed(v);
}

// Normalizes `g * (u - v) ∈ [lb, ub]` into `DirectedPrecedence` entries with
// `u < v` and skips bounds already implied by `[min_diff, max_diff]`.
void EmitNormalizedDifferencePrecedence(
    const PresolveContext& context, int u, int v, int64_t g, int enf1, int enf2,
    int enf3, int64_t lb, int64_t ub, bool check_lb, bool check_ub,
    std::vector<DirectedPrecedence>* precedences) {
  DCHECK_LT(u, v);
  DCHECK_GT(g, 0);
  DCHECK_NE(enf1, kNoLiteral);
  const int64_t min_diff = CapSub(context.MinOf(u), context.MaxOf(v));
  const int64_t max_diff = CapSub(context.MaxOf(u), context.MinOf(v));

  if (check_ub && ub < kint64max && ub > kint64min) {
    const int64_t rhs = FloorRatio(IntegerValue(ub), IntegerValue(g)).value();
    if (rhs < max_diff && rhs > kint64min) {
      precedences->push_back(DirectedPrecedence{
          .u = u,
          .v = v,
          .enf1 = enf1,
          .enf2 = enf2,
          .enf3 = enf3,
          .lag = -rhs,
          .forward = true,
      });
    }
  }
  if (check_lb && lb > kint64min && lb < kint64max) {
    const int64_t lhs = CeilRatio(IntegerValue(lb), IntegerValue(g)).value();
    if (lhs > min_diff) {
      precedences->push_back(DirectedPrecedence{
          .u = u,
          .v = v,
          .enf1 = enf1,
          .enf2 = enf2,
          .enf3 = enf3,
          .lag = lhs,
          .forward = false,
      });
    }
  }
}

// Extracts up to two directed precedences from an enforced 2-variable row
// `(e_1 ∧ e_2 ∧ e_3) => c * (u - v) ∈ [lb, ub]` (holes ignored: the hull is
// weaker than the row).
void ExtractFromEnforcedLinear2(const PresolveContext& context,
                                const ConstraintProto& ct,
                                std::vector<DirectedPrecedence>* precedences) {
  const LinearConstraintProto& lin = ct.linear();
  DCHECK(RefIsPositive(lin.vars(0)) && RefIsPositive(lin.vars(1)));
  const std::optional<NormalizedDifference> diff = NormalizeDifference(
      lin.vars(0), lin.coeffs(0), lin.vars(1), lin.coeffs(1));
  if (!diff.has_value() || !IsSchedulingPair(context, diff->u, diff->v)) {
    return;
  }
  int64_t lb = lin.domain(0);
  int64_t ub = lin.domain(lin.domain_size() - 1);
  if (diff->negated && !NegateLinearBounds(&lb, &ub)) return;

  const std::optional<std::tuple<int, int, int>> enfs =
      MakeSortedEnforcementTuple(ct.enforcement_literal());
  if (!enfs.has_value()) return;
  const auto [enf1, enf2, enf3] = *enfs;
  EmitNormalizedDifferencePrecedence(context, diff->u, diff->v, diff->g, enf1,
                                     enf2, enf3, lb, ub, /*check_lb=*/true,
                                     /*check_ub=*/true, precedences);
}

// Extracts directed precedences from 3- to 5-variable big-M rows combining
// difference terms `g * (u - v)` with 1..3 Boolean indicator variables and
// outer enforcement literals (`num_bools + num_enfs <= 3`), covering mixed
// enforced+big-M constraints as well as Ozguven / Ku-Beck FJSSP constraints.
void ExtractFromMultiBoolBigMLinear(
    const PresolveContext& context, const ConstraintProto& ct,
    std::vector<DirectedPrecedence>* precedences) {
  int u = -1;
  int v = -1;
  int64_t c_u = 0;
  int64_t c_v = 0;
  absl::InlinedVector<std::pair<int, int64_t>, 3> bool_terms;

  const int num_vars = ct.linear().vars().size();
  const int num_enfs = ct.enforcement_literal().size();
  for (int i = 0; i < num_vars; ++i) {
    const int var = ct.linear().vars(i);
    DCHECK(RefIsPositive(var));
    if (context.IsFixed(var)) return;
    const int64_t coeff = ct.linear().coeffs(i);
    if (coeff == 0 || coeff == kint64min) return;
    if (context.CanBeUsedAsLiteral(var)) {
      if (bool_terms.size() >= 3) return;
      bool_terms.push_back({var, coeff});
    } else if (u == -1) {
      u = var;
      c_u = coeff;
    } else if (v == -1) {
      v = var;
      c_v = coeff;
    } else {
      return;
    }
  }
  if (bool_terms.empty() || bool_terms.size() + num_enfs > 3) return;
  if (u == -1 || v == -1) return;
  const std::optional<NormalizedDifference> diff =
      NormalizeDifference(u, c_u, v, c_v);
  if (!diff.has_value()) return;
  u = diff->u;
  v = diff->v;
  int64_t lb = ct.linear().domain(0);
  int64_t ub = ct.linear().domain(ct.linear().domain_size() - 1);
  if (diff->negated) {
    for (auto& [b_var, c_b] : bool_terms) c_b = -c_b;
    if (!NegateLinearBounds(&lb, &ub)) return;
  }
  const int64_t g = diff->g;

  // Now `g * (u - v) + sum(c_b * b) in [lb, ub]` with `g > 0`, `u < v`.
  const auto emit_for_extreme = [&](bool check_ub) {
    const int64_t bound = check_ub ? ub : lb;
    if (bound <= kint64min || bound >= kint64max) return;
    int64_t extreme_sum = 0;
    absl::InlinedVector<int, 5> lits;
    for (const auto& [b_var, c_b] : bool_terms) {
      // For UB: maximize sum(c_b * b) so (ub - sum) is as small as possible.
      // For LB: minimize sum(c_b * b) so (lb - sum) is as large as possible.
      const bool take_one = check_ub ? (c_b > 0) : (c_b < 0);
      lits.push_back(take_one ? b_var : NegatedRef(b_var));
      if (take_one) {
        if (AddOverflows(extreme_sum, c_b)) return;
        extreme_sum = TwosComplementAddition(extreme_sum, c_b);
      }
    }
    if (SubOverflows(bound, extreme_sum)) return;
    const int64_t eff_bound = TwosComplementSubtraction(bound, extreme_sum);
    if (eff_bound <= kint64min || eff_bound >= kint64max) return;
    for (const int outer_enf : ct.enforcement_literal()) {
      lits.push_back(outer_enf);
    }
    const std::optional<std::tuple<int, int, int>> enfs =
        MakeSortedEnforcementTuple(lits);
    if (!enfs.has_value()) return;
    const auto [enf1, enf2, enf3] = *enfs;
    EmitNormalizedDifferencePrecedence(
        context, u, v, g, enf1, enf2, enf3, check_ub ? kint64min : eff_bound,
        check_ub ? eff_bound : kint64max,
        /*check_lb=*/!check_ub, /*check_ub=*/check_ub, precedences);
  };

  emit_for_extreme(/*check_ub=*/true);
  emit_for_extreme(/*check_ub=*/false);
}

// Extracts the widest excluded interval of an un-enforced 2-variable row
// `c * (u - v) ∈ D` as an unguarded `DisjunctiveEdge`: a two-sided gap when
// the feasible differences avoid a finite interval, or a one-sided edge (`a`
// or `b` is `+inf`) when they exclude a half-line containing 0.
void ExtractFromUnenforcedLinear2(
    const PresolveContext& context, const ConstraintProto& ct,
    std::vector<DisjunctiveEdge>* two_sided_edges,
    std::vector<DisjunctiveEdge>* one_sided_edges) {
  const LinearConstraintProto& lin = ct.linear();
  DCHECK(RefIsPositive(lin.vars(0)) && RefIsPositive(lin.vars(1)));
  const std::optional<NormalizedDifference> diff = NormalizeDifference(
      lin.vars(0), lin.coeffs(0), lin.vars(1), lin.coeffs(1));
  if (!diff.has_value() || !IsSchedulingPair(context, diff->u, diff->v)) {
    return;
  }
  const int u = diff->u;
  const int v = diff->v;
  Domain domain = ReadDomainFromProto(lin);
  if (diff->negated) domain = domain.Negation();

  const Domain diff_dom = domain.InverseMultiplicationBy(diff->g);
  if (diff_dom.IsEmpty()) return;

  const int64_t min_diff = CapSub(context.MinOf(u), context.MaxOf(v));
  const int64_t max_diff = CapSub(context.MaxOf(u), context.MinOf(v));
  if (min_diff > max_diff) return;
  const Domain valid_diff =
      diff_dom.IntersectionWith(Domain(min_diff, max_diff));
  if (valid_diff.IsEmpty()) return;

  Domain exclusion;
  if (!valid_diff.Contains(0)) {
    // Excludes 0: either a two-sided gap straddling 0, or a half-infinite
    // unconditional one-sided precedence (`u + a <= v` or `v + b <= u`).
    exclusion = valid_diff.Complement().PartAroundZero();
  } else if (valid_diff.NumIntervals() >= 2) {
    int64_t best_width = -1;
    for (int i = 0; i + 1 < valid_diff.NumIntervals(); ++i) {
      const int64_t hole_start = valid_diff[i].end + 1;
      const int64_t hole_end = valid_diff[i + 1].start - 1;
      const int64_t width = CapSub(hole_end, hole_start);
      if (hole_start <= hole_end && width > best_width) {
        best_width = width;
        exclusion = Domain(hole_start, hole_end);
      }
    }
  }
  if (exclusion.IsEmpty()) return;

  const int64_t a =
      exclusion.Min() == kint64min ? kint64max : CapSub(1, exclusion.Min());
  const int64_t b =
      exclusion.Max() == kint64max ? kint64max : CapAdd(exclusion.Max(), 1);
  if (a == kint64max && b == kint64max) return;
  if (a == kint64max) {
    if (b < 1 || b >= kint64max) return;
    one_sided_edges->push_back(DisjunctiveEdge{
        .u = u, .v = v, .g1 = kNoLiteral, .g2 = kNoLiteral, .a = a, .b = b});
  } else if (b == kint64max) {
    if (a < 1 || a >= kint64max) return;
    one_sided_edges->push_back(DisjunctiveEdge{
        .u = u, .v = v, .g1 = kNoLiteral, .g2 = kNoLiteral, .a = a, .b = b});
  } else {
    if (a <= kint64min || a >= kint64max || b <= kint64min || b >= kint64max) {
      return;
    }
    const int64_t sum = CapAdd(a, b);
    if (sum < 2 || sum >= kint64max) return;
    two_sided_edges->push_back(DisjunctiveEdge{
        .u = u, .v = v, .g1 = kNoLiteral, .g2 = kNoLiteral, .a = a, .b = b});
  }
}

// Raw slot-chain inequality of a positional encoding (Lemma 5), read from an
// un-enforced row `h_next - h_cur + sum_k c_k * b_k ≥ bound` with unit
// coefficients on the two slot dates. Rewritten with positive weights:
//   `h_next ≥ h_cur + const_off + sum_{(l, d) ∈ lit_durs} d * l`,
// where every `d > 0` and `const_off ≥ 0`, so the slot dates are
// non-decreasing along the chain `h_cur -> h_next`.
struct SlotChainEdge {
  int ct_index = -1;
  bool two_sided = false;
  int h_cur = -1;
  int h_next = -1;
  int64_t const_off = 0;
  std::vector<std::pair<int, int64_t>> lit_durs;  // (literal, d > 0).
};

// `[lit] => p_var == val` from a 1-variable enforced equality (Lemma 6).
struct EnforcedValueEqCandidate {
  int p_var = -1;
  int lit = kNoLiteral;
  int64_t val = 0;
};

// Raw patterns collected in Step 1 and consumed by Step 6 (Lemmas 5 and 6).
struct PositionalAssignmentRaw {
  std::vector<SlotChainEdge> slot_chain_edges;
  std::vector<LinearValueEqCandidate> linear_value_eqs;
  std::vector<EnforcedValueEqCandidate> enforced_value_eqs;
  std::vector<std::vector<int>> linear_exos;  // Sorted, distinct literals.
  std::vector<std::vector<int>> linear_amos;  // Sorted, distinct literals.
};

// Appends the (up to two) `SlotChainEdge`s of an un-enforced row
// `h_0 - h_1 + sum_k c_k * b_k ∈ [lb, ub]` (or `h_1 - h_0 + ...`): the `lb`
// side gives a chain step oriented towards the slot date with coefficient
// `+1`, the `ub` side the opposite one. Steps whose constant part would be
// negative (non-monotone chain) are rejected.
void TryCollectSlotChainEdge(int ct_index, const PresolveContext& context,
                             const LinearConstraintProto& lin,
                             std::vector<SlotChainEdge>* out) {
  if (lin.domain_size() != 2 || lin.vars_size() < 3) return;
  int v0 = -1;
  int v1 = -1;
  int64_t c0 = 0;
  int64_t c1 = 0;
  std::vector<std::pair<int, int64_t>> bool_terms;
  bool_terms.reserve(lin.vars_size() - 2);
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (context.IsFixed(var) || coeff == 0 || coeff == kint64min) return;
    if (context.CanBeUsedAsLiteral(var)) {
      bool_terms.push_back({var, coeff});
    } else if (v0 == -1) {
      v0 = var;
      c0 = coeff;
    } else if (v1 == -1) {
      v1 = var;
      c1 = coeff;
    } else {
      return;
    }
  }
  if (v0 == -1 || v1 == -1 || v0 == v1 || c1 != -c0 || bool_terms.empty()) {
    return;
  }
  const int64_t g = std::abs(c0);
  if (g != 1)
    return;  // Standard slot-date inequalities have unit coefficients.
  int64_t min_act = 0;
  int64_t max_act = 0;
  bool act_overflow = false;
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int var = lin.vars(i);
    const int64_t c = lin.coeffs(i);
    const int64_t t_min = c > 0 ? context.MinOf(var) : context.MaxOf(var);
    const int64_t t_max = c > 0 ? context.MaxOf(var) : context.MinOf(var);
    int64_t p_min = 0;
    int64_t p_max = 0;
    if (MulIntoOverflow(c, t_min, &p_min) ||
        MulIntoOverflow(c, t_max, &p_max) || AddIntoOverflow(p_min, &min_act) ||
        AddIntoOverflow(p_max, &max_act)) {
      act_overflow = true;
      break;
    }
  }
  const bool lb_active =
      lin.domain(0) > kint64min && (act_overflow || lin.domain(0) > min_act);
  const bool ub_active =
      lin.domain(1) < kint64max && (act_overflow || lin.domain(1) < max_act);
  const bool two_sided = lb_active && ub_active;
  const auto emit_dir = [&](int h_cur, int h_next, int64_t bound,
                            int64_t coeff_sign) {
    if (bound <= kint64min + 1 || bound >= kint64max) return;
    int64_t rhs_const = bound;
    std::vector<std::pair<int, int64_t>> lit_durs;
    lit_durs.reserve(bool_terms.size());
    for (const auto& [b_var, raw_c] : bool_terms) {
      const int64_t c = coeff_sign * raw_c;
      if (c < 0) {
        lit_durs.push_back({b_var, -c});
      } else {
        if (SubOverflows(rhs_const, c)) return;
        rhs_const -= c;
        lit_durs.push_back({NegatedRef(b_var), c});
      }
    }
    if (rhs_const < 0) return;
    out->push_back(SlotChainEdge{
        .ct_index = ct_index,
        .two_sided = two_sided,
        .h_cur = h_cur,
        .h_next = h_next,
        .const_off = rhs_const,
        .lit_durs = std::move(lit_durs),
    });
  };
  if (lin.domain(0) > kint64min) {
    // c0 * (v0 - v1) + sum >= domain(0).
    if (c0 > 0) {
      emit_dir(v1, v0, lin.domain(0), 1);
    } else {
      emit_dir(v0, v1, lin.domain(0), 1);
    }
  }
  if (lin.domain(1) < kint64max && lin.domain(1) > kint64min) {
    // -c0 * (v0 - v1) - sum >= -domain(1). `domain(1) == kint64min` cannot be
    // negated; `emit_dir` would reject the resulting bound anyway.
    const int64_t neg_ub = -lin.domain(1);
    if (c0 > 0) {
      emit_dir(v0, v1, neg_ub, -1);
    } else {
      emit_dir(v1, v0, neg_ub, -1);
    }
  }
}

// Scans every `kLinear` constraint once and dispatches it by shape: enforced
// and big-M rows give directed precedences (returned), un-enforced 2-variable
// rows give unguarded `DisjunctiveEdge`s, and the remaining patterns
// (cardinalities, value equalities, slot chains) feed `pos_raw` for Step 6.
std::vector<DirectedPrecedence> CollectDirectedPrecedences(
    const PresolveContext& context,
    std::vector<DisjunctiveEdge>* two_sided_edges,
    std::vector<DisjunctiveEdge>* one_sided_edges,
    PositionalAssignmentRaw* pos_raw, TimeLimit* time_limit) {
  std::vector<DirectedPrecedence> precedences;
  const absl::Span<const int> linear_cts =
      context.ConstraintsOfType(ConstraintProto::kLinear);
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(time_limit, linear_cts.size());
  for (const int c : linear_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.linear().domain().empty()) continue;

    const int num_vars = ct.linear().vars().size();
    const int num_enfs = ct.enforcement_literal().size();
    if (num_vars == 1 && num_enfs == 1) {
      const LinearConstraintProto& lin = ct.linear();
      const int var = lin.vars(0);
      const int64_t coeff = lin.coeffs(0);
      // `kint64min % -1` is UB: reject it (its quotient overflows anyway).
      if (lin.domain_size() == 2 && lin.domain(0) == lin.domain(1) &&
          coeff != 0 && !context.IsFixed(var) &&
          !context.CanBeUsedAsLiteral(var) &&
          !(lin.domain(0) == kint64min && coeff == -1) &&
          lin.domain(0) % coeff == 0) {
        pos_raw->enforced_value_eqs.push_back(EnforcedValueEqCandidate{
            .p_var = var,
            .lit = ct.enforcement_literal(0),
            .val = lin.domain(0) / coeff,
        });
      }
    } else if (num_vars == 2) {
      if (num_enfs == 0) {
        TryCollectLinearBooleanCardinality(
            context, ct.linear(), &pos_raw->linear_exos, &pos_raw->linear_amos);
        // Fast-path skip for single-interval domains containing 0.
        if (ct.linear().domain().size() == 2 && ct.linear().domain(0) <= 0 &&
            ct.linear().domain(1) >= 0) {
          continue;
        }
        ExtractFromUnenforcedLinear2(context, ct, two_sided_edges,
                                     one_sided_edges);
      } else if (num_enfs >= 1 && num_enfs <= 3) {
        ExtractFromEnforcedLinear2(context, ct, &precedences);
      }
    } else if (num_vars >= 3) {
      if (num_vars <= 5 && num_enfs <= 2 && (num_vars - 2) + num_enfs <= 3) {
        ExtractFromMultiBoolBigMLinear(context, ct, &precedences);
      }
      if (num_enfs == 0) {
        TryCollectLinearBooleanCardinality(
            context, ct.linear(), &pos_raw->linear_exos, &pos_raw->linear_amos);
        TryCollectLinearValueEq(context, ct.linear(),
                                &pos_raw->linear_value_eqs);
        TryCollectSlotChainEdge(c, context, ct.linear(),
                                &pos_raw->slot_chain_edges);
      }
    }
  }
  return precedences;
}

// Projects 1-hop unconditional completion-time inequalities `s + p <= c`
// (`p >= 1`) into `(E) => s + p + lag <= w` when `c` has a unique
// unconditional predecessor and never appears as the RHS (`w' + lag <= c`)
// of a directed precedence. Avoids makespan hubs (`in_degree >= 2`) and leaves
// `precedences` unaffected when no such proxy variable exists.
void ProjectCompletionVariablePrecedences(
    const PresolveContext& context,
    absl::Span<const DisjunctiveEdge> one_sided_edges,
    std::vector<DirectedPrecedence>* precedences) {
  if (one_sided_edges.empty() || precedences->empty()) return;

  const int num_vars = context.NumVariables();
  std::vector<int> in_count(num_vars, 0);
  std::vector<int> pred_var(num_vars, -1);
  std::vector<int64_t> pred_dur(num_vars, 0);
  for (const DisjunctiveEdge& edge : one_sided_edges) {
    if (edge.g1 != kNoLiteral || edge.g2 != kNoLiteral) continue;
    int s = -1;
    int c = -1;
    int64_t p = 0;
    if (edge.a < kint64max && edge.b == kint64max) {
      s = edge.u;
      c = edge.v;
      p = edge.a;
    } else if (edge.b < kint64max && edge.a == kint64max) {
      s = edge.v;
      c = edge.u;
      p = edge.b;
    }
    if (s == -1 || p < 1) continue;
    if (in_count[c]++ == 0) {
      pred_var[c] = s;
      pred_dur[c] = p;
    }
  }

  std::vector<bool> is_large_var(num_vars, false);
  for (const DirectedPrecedence& prec : *precedences) {
    const int large = prec.forward ? prec.v : prec.u;
    is_large_var[large] = true;
  }

  const int orig_size = precedences->size();
  for (int i = 0; i < orig_size; ++i) {
    const DirectedPrecedence prec = (*precedences)[i];
    const int c = prec.forward ? prec.u : prec.v;
    if (in_count[c] != 1 || is_large_var[c]) continue;
    const int s = pred_var[c];
    const int w = prec.forward ? prec.v : prec.u;
    if (s == w || AddOverflows(pred_dur[c], prec.lag)) continue;
    const int64_t new_lag = TwosComplementAddition(pred_dur[c], prec.lag);
    if (new_lag <= kint64min + 1 || new_lag >= kint64max) continue;
    const auto [u, v] = std::minmax(s, w);
    const bool forward = (s < w);
    const int64_t max_diff = CapSub(context.MaxOf(u), context.MinOf(v));
    const int64_t min_diff = CapSub(context.MinOf(u), context.MaxOf(v));
    if (forward && -new_lag >= max_diff) continue;
    if (!forward && new_lag <= min_diff) continue;
    precedences->push_back(DirectedPrecedence{
        .u = u,
        .v = v,
        .enf1 = prec.enf1,
        .enf2 = prec.enf2,
        .enf3 = prec.enf3,
        .lag = new_lag,
        .forward = forward,
    });
  }
}

// Appends the symmetric clause partner links `l_a <-> l_b` under guards
// `(g1, g2)` (`g1 ≤ g2`, `kNoLiteral` = ⊤), i.e. `(g1 ∧ g2) => (l_a ∨ l_b)`.
void AddClausePartnerPair(int l_a, int l_b, int g1, int g2,
                          ClauseLinks* links) {
  DCHECK_LE(g1, g2);
  links->partners[l_a].push_back(ClausePartner{l_b, g1, g2});
  links->partners[l_b].push_back(ClausePartner{l_a, g1, g2});
}

// Records binary partner and 3-clause guard links implied by a single
// `bool_or` or `exactly_one` clause of size 2, 3, or 4 (Lemma 1(3)).
void RecordClausePartnersForClause(
    const google::protobuf::RepeatedField<int32_t>& lits,
    const std::vector<bool>& is_1lit_enf,
    const std::vector<bool>& is_shared_enf, ClauseLinks* links) {
  const auto is_enf1 = [&](int lit) {
    return is_1lit_enf[LiteralToDenseIndex(lit)];
  };
  const auto is_shared = [&](int lit) {
    return is_shared_enf[LiteralToDenseIndex(lit)];
  };

  const int clause_size = lits.size();
  if (clause_size == 2) {
    if (is_enf1(lits[0]) && is_enf1(lits[1])) {
      AddClausePartnerPair(lits[0], lits[1], kNoLiteral, kNoLiteral, links);
    }
    return;
  }
  if (clause_size == 3) {
    // `(s ∨ l_1 ∨ l_2)` weakens a 2-lit shared `[s ∧ ...]` pair to `(~l_1 ∧
    // ~l_2)`.
    for (int k = 0; k < 3; ++k) {
      const int shared = lits[k];
      if (!is_shared(shared)) continue;
      links->shared_to_guards[shared].push_back(std::minmax(
          NegatedRef(lits[(k + 1) % 3]), NegatedRef(lits[(k + 2) % 3])));
    }
    for (int i = 0; i < 3; ++i) {
      if (!is_enf1(lits[i])) continue;
      for (int j = i + 1; j < 3; ++j) {
        if (!is_enf1(lits[j])) continue;
        const int third = lits[3 - i - j];
        AddClausePartnerPair(lits[i], lits[j], kNoLiteral, NegatedRef(third),
                             links);
      }
    }
    return;
  }
  if (clause_size == 4) {
    for (int i = 0; i < 4; ++i) {
      if (!is_enf1(lits[i])) continue;
      for (int j = i + 1; j < 4; ++j) {
        if (!is_enf1(lits[j])) continue;
        int other[2];
        int idx = 0;
        for (int k = 0; k < 4; ++k) {
          if (k != i && k != j) other[idx++] = lits[k];
        }
        const auto [g1, g2] =
            std::minmax({NegatedRef(other[0]), NegatedRef(other[1])});
        AddClausePartnerPair(lits[i], lits[j], g1, g2, links);
      }
    }
  }
}

// Builds the `ClauseLinks` index over the enforcement literals flagged in
// `is_1lit_enf` (partner candidates) and `is_shared_enf` (2-literal pivots)
// from un-enforced `bool_and` (1 enforcement), `at_most_one` (size 2),
// `bool_or` and `exactly_one` (size 2..4) constraints. Partner lists are
// sorted and deduplicated.
ClauseLinks CollectClauseLinks(const PresolveContext& context,
                               const std::vector<bool>& is_1lit_enf,
                               const std::vector<bool>& is_shared_enf,
                               TimeLimit* time_limit) {
  ClauseLinks links;
  const auto is_enf1 = [&](int lit) {
    return is_1lit_enf[LiteralToDenseIndex(lit)];
  };

  const absl::Span<const int> bool_and_cts =
      context.ConstraintsOfType(ConstraintProto::kBoolAnd);
  const absl::Span<const int> amo_cts =
      context.ConstraintsOfType(ConstraintProto::kAtMostOne);
  const absl::Span<const int> bool_or_cts =
      context.ConstraintsOfType(ConstraintProto::kBoolOr);
  const absl::Span<const int> exo_cts =
      context.ConstraintsOfType(ConstraintProto::kExactlyOne);
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(
      time_limit, bool_and_cts.size() + amo_cts.size() + bool_or_cts.size() +
                      exo_cts.size());

  for (const int c : bool_and_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal().size() != 1) continue;
    const int neg_enf = NegatedRef(ct.enforcement_literal(0));
    if (!is_enf1(neg_enf)) continue;
    for (const int rhs : ct.bool_and().literals()) {
      if (rhs != neg_enf && is_enf1(rhs)) {
        AddClausePartnerPair(neg_enf, rhs, kNoLiteral, kNoLiteral, &links);
      }
    }
  }
  for (const int c : amo_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty() ||
        ct.at_most_one().literals().size() != 2) {
      continue;
    }
    const int neg_l0 = NegatedRef(ct.at_most_one().literals(0));
    const int neg_l1 = NegatedRef(ct.at_most_one().literals(1));
    if (is_enf1(neg_l0) && is_enf1(neg_l1)) {
      AddClausePartnerPair(neg_l0, neg_l1, kNoLiteral, kNoLiteral, &links);
    }
  }
  for (const int c : bool_or_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal().empty()) {
      RecordClausePartnersForClause(ct.bool_or().literals(), is_1lit_enf,
                                    is_shared_enf, &links);
    }
  }
  for (const int c : exo_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal().empty()) {
      RecordClausePartnersForClause(ct.exactly_one().literals(), is_1lit_enf,
                                    is_shared_enf, &links);
    }
  }

  for (auto& [_, list] : links.partners) {
    gtl::STLSortAndRemoveDuplicates(&list);
  }
  for (auto& [_, list] : links.shared_to_guards) {
    gtl::STLSortAndRemoveDuplicates(&list);
  }
  return links;
}

// ============================================================================
// Step 2: Disjunctive interval pairing and merging (Lemma 1)
//
// State entering Step 2: the directed precedences and `ClauseLinks` of Step 1.
// State leaving Step 2: one strengthened `DisjunctiveEdge` per
// `(u, v, g_1, g_2)` (Example 1: `[0, 99]` and `[-99, 0]` merge into
// `[-99, 99]`, i.e. `(a*, b*) = (100, 100)`), plus folded one-sided edges.
// ============================================================================

// Appends the excluded interval `u - v ∉ [1 - a, b - 1]` of the disjunction
// `(g1 ∧ g2) => (u + a ≤ v ∨ v + b ≤ u)` (`kint64max` = `+inf` for a
// one-sided precedence). Drops the disjunction when it excludes nothing, when
// both sides are infinite (contradiction, left to other presolve rules), or
// when the lags are too close to `kint64min` to be negated safely.
void AppendGuardedInterval(int g1, int g2, int64_t a, int64_t b,
                           std::vector<GuardedInterval>* out) {
  const bool a_inf = (a == kint64max);
  const bool b_inf = (b == kint64max);
  if (a_inf && b_inf) return;
  if (!a_inf && a <= kint64min + 1) return;
  if (!b_inf && b <= kint64min + 1) return;
  if (a_inf) {
    // Unconditional one-sided v + b <= u (u - v not in [-inf, b - 1]).
    if (b < 1) return;
    out->push_back(GuardedInterval{
        .g1 = g1, .g2 = g2, .left = kint64min, .right = CapSub(b, 1)});
    return;
  }
  if (b_inf) {
    // Unconditional one-sided u + a <= v (u - v not in [1 - a, +inf]).
    if (a < 1) return;
    out->push_back(GuardedInterval{
        .g1 = g1, .g2 = g2, .left = CapSub(1, a), .right = kint64max});
    return;
  }
  const int64_t gap = CapAdd(a, b);
  if (gap < 2 || gap >= kint64max) return;
  const int64_t left = CapSub(1, a);
  const int64_t right = CapSub(b, 1);
  if (left > right) return;
  out->push_back(GuardedInterval{
      .g1 = g1,
      .g2 = g2,
      .left = left,
      .right = right,
  });
}

// Merges overlapping or adjacent closed intervals in sorted range `[begin,
// end)` and returns `(a*, b*)` corresponding to the widest merged interval
// `[L*, R*]`. Supports half-infinite one-sided intervals (`left == kint64min`
// or `right == kint64max`), which always dominate finite intervals. Returns
// false if the range is empty, if merging covers all of `[-inf, +inf]`
// (contradiction), if `a*` / `b*` are not representable, or if the result
// excludes nothing (`a* + b* < 2`, or a one-sided lag `< 1`).
bool SelectWidestMergedInterval(
    std::vector<GuardedInterval>::const_iterator begin,
    std::vector<GuardedInterval>::const_iterator end, int64_t* a_out,
    int64_t* b_out) {
  if (begin == end) return false;
  const auto is_wider = [](int64_t l1, int64_t r1, int64_t l2, int64_t r2) {
    const bool inf1 = (l1 == kint64min || r1 == kint64max);
    const bool inf2 = (l2 == kint64min || r2 == kint64max);
    if (inf1 != inf2) return inf1;
    return CapSub(r1, l1) > CapSub(r2, l2);
  };

  int64_t curr_left = begin->left;
  int64_t curr_right = begin->right;
  int64_t best_left = curr_left;
  int64_t best_right = curr_right;

  for (auto it = std::next(begin); it != end; ++it) {
    if (it->left <= CapAdd(curr_right, 1)) {
      curr_right = std::max(curr_right, it->right);
    } else {
      if (is_wider(curr_left, curr_right, best_left, best_right)) {
        best_left = curr_left;
        best_right = curr_right;
      }
      curr_left = it->left;
      curr_right = it->right;
    }
  }
  if (is_wider(curr_left, curr_right, best_left, best_right)) {
    best_left = curr_left;
    best_right = curr_right;
  }

  const bool a_inf = (best_left == kint64min);
  const bool b_inf = (best_right == kint64max);
  if (a_inf && b_inf) return false;
  const int64_t a_star = a_inf ? kint64max : CapSub(1, best_left);
  const int64_t b_star = b_inf ? kint64max : CapAdd(best_right, 1);
  if (!a_inf && (a_star <= kint64min || a_star >= kint64max)) return false;
  if (!b_inf && (b_star <= kint64min || b_star >= kint64max)) return false;
  if (a_inf) {
    if (b_star < 1) return false;
  } else if (b_inf) {
    if (a_star < 1) return false;
  } else {
    const int64_t gap = CapAdd(a_star, b_star);
    if (gap < 2 || gap >= kint64max) return false;
  }
  *a_out = a_star;
  *b_out = b_star;
  return true;
}

// Sorts `precedences` by `(u, v, forward, enf1, enf2, enf3, lag)` and keeps
// only the strongest (maximum) lag for each duplicate key.
void SortAndDeduplicatePrecedences(
    std::vector<DirectedPrecedence>* precedences) {
  std::sort(precedences->begin(), precedences->end(),
            [](const DirectedPrecedence& p1, const DirectedPrecedence& p2) {
              return std::tie(p1.u, p1.v, p1.forward, p1.enf1, p1.enf2, p1.enf3,
                              p1.lag) < std::tie(p2.u, p2.v, p2.forward,
                                                 p2.enf1, p2.enf2, p2.enf3,
                                                 p2.lag);
            });
  int new_size = 0;
  for (int i = 0; i < precedences->size(); ++i) {
    const DirectedPrecedence& cur = (*precedences)[i];
    if (i + 1 < precedences->size()) {
      const DirectedPrecedence& next = (*precedences)[i + 1];
      if (cur.u == next.u && cur.v == next.v && cur.forward == next.forward &&
          cur.enf1 == next.enf1 && cur.enf2 == next.enf2 &&
          cur.enf3 == next.enf3) {
        continue;
      }
    }
    (*precedences)[new_size++] = cur;
  }
  precedences->resize(new_size);
}

// Applies Lemma 1(1): same-direction 1-literal precedences `[l] => a_1` and
// `[~l] => a_2` fold into an unconditional one-sided precedence `min(a_1,
// a_2)`.
void FoldSameDirectionComplementaryPrecedences(
    absl::Span<const DirectedPrecedence> slice, int u, int v, bool forward,
    absl::flat_hash_map<int, int64_t>* lit_to_lag,
    std::vector<DisjunctiveEdge>* one_sided_edges) {
  if (slice.size() < 2) return;
  lit_to_lag->clear();
  for (const DirectedPrecedence& prec : slice) {
    if (prec.enf2 == kNoLiteral && prec.enf3 == kNoLiteral) {
      (*lit_to_lag)[prec.enf1] = prec.lag;
    }
  }
  for (const auto& [lit, lag] : *lit_to_lag) {
    if (!RefIsPositive(lit)) continue;
    const auto it = lit_to_lag->find(NegatedRef(lit));
    if (it == lit_to_lag->end()) continue;
    const int64_t min_lag = std::min(lag, it->second);
    if (min_lag < 1 || min_lag >= kint64max) continue;
    one_sided_edges->push_back(DisjunctiveEdge{
        .u = u,
        .v = v,
        .g1 = kNoLiteral,
        .g2 = kNoLiteral,
        .a = forward ? min_lag : kint64max,
        .b = forward ? kint64max : min_lag,
    });
  }
}

constexpr int64_t kMaxPairingWork = 10'000'000;
constexpr int kMaxRawIntervalsPerPair = 1'000'000;

// Returns true iff a clause partner guarded by `(pg1, pg2)` can be resolved
// against a 3-literal pair whose remaining literals are `{s1, s2}`: every
// partner guard must be `⊤`, `s1` or `s2`, so the resolvent stays guarded by
// `s1 ∧ s2` (Lemma 1(3)).
bool ClausePartnersCanCombine(int s1, int s2, int pg1, int pg2) {
  const auto ok = [&](int g) { return g == kNoLiteral || g == s1 || g == s2; };
  return ok(pg1) && ok(pg2);
}

// Appends `AppendGuardedInterval(g1, g2, a, b)` unless `out` already holds
// `kMaxRawIntervalsPerPair` intervals.
void AppendGuardedIntervalIfRoom(int g1, int g2, int64_t a, int64_t b,
                                 std::vector<GuardedInterval>* out) {
  if (out->size() < kMaxRawIntervalsPerPair) {
    AppendGuardedInterval(g1, g2, a, b, out);
  }
}

// Per-`(u, v)` scratch state of the opposite-direction pairing, reused across
// pairs to avoid reallocations. Keys are sorted enforcement tuples
// `(e_1[, e_2[, e_3]])` of the precedences of the current pair; values are
// their lags.
struct PairingScratch {
  absl::flat_hash_map<int, int64_t> b_1lit;  // Backward, 1 literal.
  absl::flat_hash_map<std::pair<int, int>, int64_t> b_2lit;
  absl::flat_hash_map<std::tuple<int, int, int>, int64_t> b_3lit;
  // Forward 1-/2-literal precedences, only indexed when `b_3lit` is non-empty
  // (they are needed by the backward 3-literal pass only).
  absl::flat_hash_map<int, int64_t> f_1lit;
  absl::flat_hash_map<std::pair<int, int>, int64_t> f_2lit;
  // Excluded intervals of the current pair (at most kMaxRawIntervalsPerPair).
  std::vector<GuardedInterval> raw_intervals;
  // Scratch map of `FoldSameDirectionComplementaryPrecedences()`.
  absl::flat_hash_map<int, int64_t> lit_to_lag;
};

// Pairing work budget shared by all `(u, v)` pairs of Step 2.
struct PairingBudget {
  DeterministicTimer<{.scale = 5.0e-8}>* timer;
  TimeLimit* time_limit;
  int64_t total_work = 0;

  // Charges `work` units. Returns false once the time limit is reached or the
  // total work exceeds `kMaxPairingWork`.
  bool Charge(int64_t work) {
    timer->Advance(work);
    total_work += work;
    return !time_limit->LimitReached() && total_work <= kMaxPairingWork;
  }

  // Returns true iff no new unit of pairing work may start.
  bool Exhausted() const {
    return time_limit->LimitReached() || total_work >= kMaxPairingWork;
  }
};

// Lemma 1(3) for a forward 1-literal precedence `[e] => u + lag ≤ v`: pairs it
// with the backward `[~e] => v + b ≤ u` (resolution on `e`, guards `⊤`), and
// with every backward `[e'] => v + b ≤ u` such that `(g_1 ∧ g_2) => (e ∨ e')`
// is a clause partner link (guards `(g_1, g_2)`). Returns false iff the budget
// is exhausted.
bool PairForward1Lit(const DirectedPrecedence& f, const ClauseLinks& links,
                     PairingScratch* scratch, PairingBudget* budget) {
  const int e1 = f.enf1;
  if (const auto it = scratch->b_1lit.find(NegatedRef(e1));
      it != scratch->b_1lit.end()) {
    AppendGuardedIntervalIfRoom(kNoLiteral, kNoLiteral, f.lag, it->second,
                                &scratch->raw_intervals);
  }
  const auto pit = links.partners.find(e1);
  if (pit == links.partners.end()) return true;
  if (!budget->Charge(pit->second.size())) return false;
  for (const ClausePartner& partner : pit->second) {
    if (scratch->raw_intervals.size() >= kMaxRawIntervalsPerPair) break;
    if (const auto bit = scratch->b_1lit.find(partner.other_lit);
        bit != scratch->b_1lit.end()) {
      AppendGuardedInterval(partner.g1, partner.g2, f.lag, bit->second,
                            &scratch->raw_intervals);
    }
  }
  return true;
}

// Lemma 1(3) for a forward 2-literal precedence `[s ∧ l] => u + lag ≤ v`: for
// each choice of the shared pivot `s ∈ {e_1, e_2}`, pairs it with the backward
// `[s ∧ ~l] => v + b ≤ u` (guards `(⊤, s)`), and with the weakened guards
// `(g_1, g_2)` of every 3-clause `(s ∨ ~g_1 ∨ ~g_2)` in `shared_to_guards[s]`.
// Returns false iff the budget is exhausted.
bool PairForward2Lit(const DirectedPrecedence& f, const ClauseLinks& links,
                     PairingScratch* scratch, PairingBudget* budget) {
  for (const auto [shared, lit] :
       {std::make_pair(f.enf1, f.enf2), std::make_pair(f.enf2, f.enf1)}) {
    // `MakeSortedEnforcementTuple()` rejects contradictory enforcements.
    DCHECK_NE(NegatedRef(lit), shared);
    const auto bit = scratch->b_2lit.find(
        MakeSortedEnforcementPair(shared, NegatedRef(lit)));
    if (bit == scratch->b_2lit.end()) continue;
    AppendGuardedIntervalIfRoom(kNoLiteral, shared, f.lag, bit->second,
                                &scratch->raw_intervals);
    const auto git = links.shared_to_guards.find(shared);
    if (git == links.shared_to_guards.end()) continue;
    if (!budget->Charge(git->second.size())) return false;
    for (const auto& [g1, g2] : git->second) {
      if (scratch->raw_intervals.size() >= kMaxRawIntervalsPerPair) break;
      AppendGuardedInterval(g1, g2, f.lag, bit->second,
                            &scratch->raw_intervals);
    }
  }
  return true;
}

// Lemma 1(3) for a forward 3-literal precedence `[l ∧ s_1 ∧ s_2] => u + lag ≤
// v`: for each pivot `l ∈ {e_1, e_2, e_3}` (the other two being `s_1 < s_2`),
// pairs it under guards `(s_1, s_2)` with backward precedences enforced by
// `[~l]`, `[s ∧ ~l]` (`s ∈ {s_1, s_2}`), `[s_1 ∧ s_2 ∧ ~l]`, and
// `[s_1 ∧ s_2 ∧ l']` for every clause partner `l'` of `l` whose guards are
// within `{⊤, s_1, s_2}`. Returns false iff the budget is exhausted.
bool PairForward3Lit(const DirectedPrecedence& f, const ClauseLinks& links,
                     PairingScratch* scratch, PairingBudget* budget) {
  std::vector<GuardedInterval>* raw = &scratch->raw_intervals;
  const int e[3] = {f.enf1, f.enf2, f.enf3};
  for (int p = 0; p < 3; ++p) {
    const int lit = e[p];
    const auto [s1, s2] = std::minmax(e[(p + 1) % 3], e[(p + 2) % 3]);
    const int neg_lit = NegatedRef(lit);
    if (const auto b1 = scratch->b_1lit.find(neg_lit);
        b1 != scratch->b_1lit.end()) {
      AppendGuardedIntervalIfRoom(s1, s2, f.lag, b1->second, raw);
    }
    if (!scratch->b_2lit.empty()) {
      // `MakeSortedEnforcementTuple()` rejects contradictory enforcements.
      DCHECK(neg_lit != s1 && neg_lit != s2);
      for (const int s : {s1, s2}) {
        if (const auto b2 =
                scratch->b_2lit.find(MakeSortedEnforcementPair(s, neg_lit));
            b2 != scratch->b_2lit.end()) {
          AppendGuardedIntervalIfRoom(s1, s2, f.lag, b2->second, raw);
        }
      }
    }
    if (scratch->b_3lit.empty()) continue;
    if (const auto key = MakeSortedEnforcementTuple({s1, s2, neg_lit});
        key.has_value()) {
      if (const auto b3 = scratch->b_3lit.find(*key);
          b3 != scratch->b_3lit.end()) {
        AppendGuardedIntervalIfRoom(s1, s2, f.lag, b3->second, raw);
      }
    }
    const auto pit = links.partners.find(lit);
    if (pit == links.partners.end()) continue;
    if (!budget->Charge(pit->second.size())) return false;
    for (const ClausePartner& partner : pit->second) {
      if (raw->size() >= kMaxRawIntervalsPerPair) break;
      if (!ClausePartnersCanCombine(s1, s2, partner.g1, partner.g2)) continue;
      if (const auto key =
              MakeSortedEnforcementTuple({s1, s2, partner.other_lit});
          key.has_value()) {
        if (const auto b3 = scratch->b_3lit.find(*key);
            b3 != scratch->b_3lit.end()) {
          AppendGuardedInterval(s1, s2, f.lag, b3->second, raw);
        }
      }
    }
  }
  return true;
}

// Reverse direction of `PairForward3Lit()`: pairs a backward 3-literal
// precedence `[l ∧ s_1 ∧ s_2] => v + b_lag ≤ u` under guards `(s_1, s_2)` with
// the forward precedences enforced by `[~l]` and `[s ∧ ~l]`
// (`s ∈ {s_1, s_2}`), for each pivot `l` of `triple`.
void PairBackward3LitWithForward12(const std::tuple<int, int, int>& triple,
                                   int64_t b_lag, PairingScratch* scratch) {
  std::vector<GuardedInterval>* raw = &scratch->raw_intervals;
  const int e[3] = {std::get<0>(triple), std::get<1>(triple),
                    std::get<2>(triple)};
  for (int p = 0; p < 3; ++p) {
    const int neg_lit = NegatedRef(e[p]);
    const auto [s1, s2] = std::minmax(e[(p + 1) % 3], e[(p + 2) % 3]);
    if (const auto f1 = scratch->f_1lit.find(neg_lit);
        f1 != scratch->f_1lit.end()) {
      AppendGuardedIntervalIfRoom(s1, s2, f1->second, b_lag, raw);
    }
    if (scratch->f_2lit.empty()) continue;
    // `MakeSortedEnforcementTuple()` rejects contradictory enforcements.
    DCHECK(neg_lit != s1 && neg_lit != s2);
    for (const int s : {s1, s2}) {
      if (const auto f2 =
              scratch->f_2lit.find(MakeSortedEnforcementPair(s, neg_lit));
          f2 != scratch->f_2lit.end()) {
        AppendGuardedIntervalIfRoom(s1, s2, f2->second, b_lag, raw);
      }
    }
  }
}

// Pairs opposite-direction precedences (`forward` vs `backward`) of a single
// `(u, v)` slice (Lemma 1(3)) and fills `scratch->raw_intervals` with the
// excluded `[L, R]` intervals. Forward precedences are processed in slice
// order, then backward 3-literal ones in `b_3lit` order. Returns false iff the
// time limit or the pairing work limit is reached (partial results must then
// be discarded by the caller).
bool CollectPairGuardedIntervals(
    absl::Span<const DirectedPrecedence> backward_slice,
    absl::Span<const DirectedPrecedence> forward_slice,
    const ClauseLinks& links, PairingScratch* scratch, PairingBudget* budget) {
  scratch->b_1lit.clear();
  scratch->b_2lit.clear();
  scratch->b_3lit.clear();
  scratch->raw_intervals.clear();
  for (const DirectedPrecedence& b : backward_slice) {
    if (b.enf2 == kNoLiteral) {
      DCHECK_EQ(b.enf3, kNoLiteral);
      scratch->b_1lit[b.enf1] = b.lag;
    } else if (b.enf3 == kNoLiteral) {
      scratch->b_2lit[{b.enf1, b.enf2}] = b.lag;
    } else {
      scratch->b_3lit[{b.enf1, b.enf2, b.enf3}] = b.lag;
    }
  }
  const bool need_f_index = !scratch->b_3lit.empty();
  if (need_f_index) {
    scratch->f_1lit.clear();
    scratch->f_2lit.clear();
  }
  for (const DirectedPrecedence& f : forward_slice) {
    if (budget->Exhausted()) return false;
    if (f.enf2 == kNoLiteral) {
      DCHECK_EQ(f.enf3, kNoLiteral);
      if (need_f_index) scratch->f_1lit[f.enf1] = f.lag;
      if (scratch->b_1lit.empty()) continue;
      if (!PairForward1Lit(f, links, scratch, budget)) return false;
    } else if (f.enf3 == kNoLiteral) {
      if (need_f_index) scratch->f_2lit[{f.enf1, f.enf2}] = f.lag;
      if (scratch->b_2lit.empty()) continue;
      if (!PairForward2Lit(f, links, scratch, budget)) return false;
    } else {
      if (scratch->b_3lit.empty() && scratch->b_2lit.empty() &&
          scratch->b_1lit.empty()) {
        continue;
      }
      if (!PairForward3Lit(f, links, scratch, budget)) return false;
    }
  }
  if (need_f_index && (!scratch->f_1lit.empty() || !scratch->f_2lit.empty())) {
    for (const auto& [triple, b_lag] : scratch->b_3lit) {
      if (budget->Exhausted()) return false;
      PairBackward3LitWithForward12(triple, b_lag, scratch);
    }
  }
  return true;
}

// Sorts `intervals` by `(g1, g2, left, right)` and, for every group sharing the
// same key `(g1, g2)`, calls `emit(g1, g2, a*, b*)` with the widest merged
// excluded interval of the group (Lemma 1(2)) when it is valid.
template <typename EmitFn>
void ForEachWidestMergedIntervalByKey(std::vector<GuardedInterval>* intervals,
                                      EmitFn&& emit) {
  std::sort(intervals->begin(), intervals->end(),
            [](const GuardedInterval& a, const GuardedInterval& b) {
              return std::tie(a.g1, a.g2, a.left, a.right) <
                     std::tie(b.g1, b.g2, b.left, b.right);
            });
  for (int start = 0; start < intervals->size();) {
    const int g1 = (*intervals)[start].g1;
    const int g2 = (*intervals)[start].g2;
    int end = start + 1;
    while (end < intervals->size() && (*intervals)[end].g1 == g1 &&
           (*intervals)[end].g2 == g2) {
      ++end;
    }
    int64_t a_star = 0;
    int64_t b_star = 0;
    if (SelectWidestMergedInterval(intervals->begin() + start,
                                   intervals->begin() + end, &a_star,
                                   &b_star)) {
      emit(g1, g2, a_star, b_star);
    }
    start = end;
  }
}

// Step 2 driver. Sorts and deduplicates `precedences`, then for every `(u, v)`
// slice: folds same-direction complementary pairs into `one_sided_edges`
// (Lemma 1(1)), pairs opposite directions (Lemma 1(3)) and merges the excluded
// intervals per guard pair (Lemma 1(2)). Returns the strengthened two-sided or
// one-sided edges found before the time / work limit is reached.
std::vector<DisjunctiveEdge> PairOppositePrecedencesAndMergeIntervals(
    std::vector<DirectedPrecedence>& precedences, const ClauseLinks& links,
    std::vector<DisjunctiveEdge>* one_sided_edges, TimeLimit* time_limit) {
  SortAndDeduplicatePrecedences(&precedences);

  std::vector<DisjunctiveEdge> edges;
  PairingScratch scratch;
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit, precedences.size());
  PairingBudget budget{.timer = &timer, .time_limit = time_limit};

  const absl::Span<const DirectedPrecedence> all_precs(precedences);
  for (int start = 0; start < precedences.size();) {
    if (budget.Exhausted()) return edges;
    const int u = precedences[start].u;
    const int v = precedences[start].v;
    int end = start + 1;
    while (end < precedences.size() && precedences[end].u == u &&
           precedences[end].v == v) {
      ++end;
    }
    // Backward precedences sort before forward ones (`forward` is a key).
    int split = start;
    while (split < end && !precedences[split].forward) {
      ++split;
    }
    const auto backward_slice = all_precs.subspan(start, split - start);
    const auto forward_slice = all_precs.subspan(split, end - split);
    FoldSameDirectionComplementaryPrecedences(
        backward_slice, u, v,
        /*forward=*/false, &scratch.lit_to_lag, one_sided_edges);
    FoldSameDirectionComplementaryPrecedences(
        forward_slice, u, v,
        /*forward=*/true, &scratch.lit_to_lag, one_sided_edges);
    if (!backward_slice.empty() && !forward_slice.empty()) {
      if (!CollectPairGuardedIntervals(backward_slice, forward_slice, links,
                                       &scratch, &budget)) {
        return edges;
      }
      if (!scratch.raw_intervals.empty()) {
        if (!budget.Charge(scratch.raw_intervals.size())) return edges;
        ForEachWidestMergedIntervalByKey(
            &scratch.raw_intervals,
            [&](int g1, int g2, int64_t a_star, int64_t b_star) {
              edges.push_back(DisjunctiveEdge{.u = u,
                                              .v = v,
                                              .g1 = g1,
                                              .g2 = g2,
                                              .a = a_star,
                                              .b = b_star});
            });
      }
    }
    start = end;
  }
  return edges;
}

// ============================================================================
// Step 3: Edge orientation and 2-core peeling (Lemma 2)
//
// State entering Step 3: the `DisjunctiveEdge`s of Steps 1 and 2 on variable
// pairs `(u, v)` with guard pairs `(g_1, g_2)`.
// State leaving Step 3: task nodes `p = (u, g)`, oriented edges between them,
// and the connected components of size `≥ 3` of their peeled 2-core (Example
// 2: the source `u_3` and the sink `u_4` are peeled).
// ============================================================================

struct RawOrientedEdge {
  TaskNode node_u;
  TaskNode node_v;
  int64_t a;
  int64_t b;
};

// Assigns presence guards `(pu, pv)` to each disjunctive edge using incident
// `(var, guard_lit)` counts (≥ 2 required for optional membership) and returns
// both the oriented edges and distinct task nodes.
std::vector<RawOrientedEdge> OrientEdgesByPresenceCounts(
    absl::Span<const DisjunctiveEdge> edges, std::vector<TaskNode>* nodes) {
  absl::flat_hash_map<std::pair<int, int>, int> var_lit_count;
  for (const DisjunctiveEdge& e : edges) {
    if (e.g1 != kNoLiteral) {
      var_lit_count[{e.u, e.g1}]++;
      var_lit_count[{e.v, e.g1}]++;
    }
    if (e.g2 != kNoLiteral && e.g2 != e.g1) {
      var_lit_count[{e.u, e.g2}]++;
      var_lit_count[{e.v, e.g2}]++;
    }
  }
  const auto count_of = [&](int var, int lit) -> int {
    const auto it = var_lit_count.find({var, lit});
    return it == var_lit_count.end() ? 0 : it->second;
  };

  std::vector<RawOrientedEdge> raw_oriented;
  raw_oriented.reserve(edges.size());
  for (const DisjunctiveEdge& e : edges) {
    int pu = kNoLiteral;
    int pv = kNoLiteral;
    if (e.g1 == kNoLiteral && e.g2 == kNoLiteral) {
      // Unconditional mandatory pair.
    } else if (e.g1 == kNoLiteral) {
      const int cu = count_of(e.u, e.g2);
      const int cv = count_of(e.v, e.g2);
      if (cu < 2 && cv < 2) continue;
      if (cu >= 2) pu = e.g2;
      if (cv >= 2) pv = e.g2;
    } else if (e.g1 == e.g2) {
      if (count_of(e.u, e.g1) < 2 || count_of(e.v, e.g1) < 2) continue;
      pu = e.g1;
      pv = e.g1;
    } else {
      const int score_direct =
          std::min(count_of(e.u, e.g1), count_of(e.v, e.g2));
      const int score_swapped =
          std::min(count_of(e.u, e.g2), count_of(e.v, e.g1));
      if (score_direct >= 2 && score_direct > score_swapped) {
        pu = e.g1;
        pv = e.g2;
      } else if (score_swapped >= 2 && score_swapped > score_direct) {
        pu = e.g2;
        pv = e.g1;
      } else {
        continue;
      }
    }
    raw_oriented.push_back(RawOrientedEdge{
        .node_u = TaskNode{e.u, pu},
        .node_v = TaskNode{e.v, pv},
        .a = e.a,
        .b = e.b,
    });
    nodes->push_back(TaskNode{e.u, pu});
    nodes->push_back(TaskNode{e.v, pv});
  }
  return raw_oriented;
}

// Deduplicates oriented edges on identical node pairs `(na < nb)` and merges
// overlapping excluded intervals via Lemma 1(2).
void DeduplicateOrientedEdges(absl::Span<const TaskNode> nodes,
                              absl::Span<const RawOrientedEdge> raw_oriented,
                              std::vector<OrientedEdge>* oriented_edges) {
  absl::flat_hash_map<TaskNode, int> node_to_id;
  node_to_id.reserve(nodes.size());
  for (int i = 0; i < nodes.size(); ++i) {
    node_to_id[nodes[i]] = i;
  }

  // The merge key of these intervals is the node pair: `GuardedInterval::g1`
  // and `g2` hold the node indices `na < nb` here, not guard literals.
  std::vector<GuardedInterval> pair_intervals;
  pair_intervals.reserve(raw_oriented.size());
  for (const RawOrientedEdge& r : raw_oriented) {
    int id_a = node_to_id[r.node_u];
    int id_b = node_to_id[r.node_v];
    int64_t a = r.a;
    int64_t b = r.b;
    if (id_a > id_b) {
      std::swap(id_a, id_b);
      std::swap(a, b);
    }
    AppendGuardedInterval(id_a, id_b, a, b, &pair_intervals);
  }
  ForEachWidestMergedIntervalByKey(
      &pair_intervals, [&](int na, int nb, int64_t a_star, int64_t b_star) {
        oriented_edges->push_back(OrientedEdge{na, nb, a_star, b_star});
      });
}

void OrientAndDeduplicateEdges(absl::Span<const DisjunctiveEdge> edges,
                               std::vector<TaskNode>* nodes,
                               std::vector<OrientedEdge>* oriented_edges) {
  nodes->clear();
  oriented_edges->clear();
  const std::vector<RawOrientedEdge> raw_oriented =
      OrientEdgesByPresenceCounts(edges, nodes);
  gtl::STLSortAndRemoveDuplicates(nodes);
  if (nodes->size() < 3) {
    nodes->clear();
    return;
  }
  DeduplicateOrientedEdges(*nodes, raw_oriented, oriented_edges);
}

int64_t DirectedLagBetween(const OrientedEdge& edge, int from_node) {
  return edge.na == from_node ? edge.a_ab : edge.b_ba;
}

// Peels nodes with `deg < 2` or `two_sided_deg == 0` (Lemma 2) and returns
// surviving connected components of size ≥ 3 (e.g. Example 2).
std::vector<std::vector<int>> PruneTwoCoreAndFindComponents(
    int num_nodes, absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<bool>* alive) {
  alive->assign(num_nodes, true);
  std::vector<int> deg(num_nodes, 0);
  // Also peel nodes with no incident two-sided edge (e.g., pure sinks like a
  // makespan variable or pure sources). In any clique, such a node is strictly
  // ordered against every other member, so
  // SplitNoOverlapAndCumulativeConstraints would immediately split it off as a
  // singleton.
  std::vector<int> two_sided_deg(num_nodes, 0);
  std::deque<int> peel_queue;
  const auto is_two_sided = [&](int edge_idx) {
    return edges[edge_idx].a_ab != kint64max &&
           edges[edge_idx].b_ba != kint64max;
  };
  for (int i = 0; i < num_nodes; ++i) {
    deg[i] = adj[i].size();
    for (const auto& [nbr, edge_idx] : adj[i]) {
      if (is_two_sided(edge_idx)) ++two_sided_deg[i];
    }
    if (deg[i] < 2 || two_sided_deg[i] == 0) {
      (*alive)[i] = false;
      peel_queue.push_back(i);
    }
  }
  while (!peel_queue.empty()) {
    const int cur = peel_queue.front();
    peel_queue.pop_front();
    for (const auto& [nbr, edge_idx] : adj[cur]) {
      if (!(*alive)[nbr]) continue;
      --deg[nbr];
      if (is_two_sided(edge_idx)) --two_sided_deg[nbr];
      if (deg[nbr] < 2 || two_sided_deg[nbr] == 0) {
        (*alive)[nbr] = false;
        peel_queue.push_back(nbr);
      }
    }
  }

  std::vector<bool> visited(num_nodes, false);
  std::vector<std::vector<int>> components;
  std::vector<int> bfs_queue;
  for (int start = 0; start < num_nodes; ++start) {
    if (!(*alive)[start] || visited[start]) continue;
    visited[start] = true;
    bfs_queue.clear();
    bfs_queue.push_back(start);
    for (int qi = 0; qi < bfs_queue.size(); ++qi) {
      const int u = bfs_queue[qi];
      for (const auto& [v, _] : adj[u]) {
        if ((*alive)[v] && !visited[v]) {
          visited[v] = true;
          bfs_queue.push_back(v);
        }
      }
    }
    if (bfs_queue.size() >= 3) {
      std::sort(bfs_queue.begin(), bfs_queue.end());
      components.push_back(bfs_queue);
    }
  }
  return components;
}

// ============================================================================
// Step 4: Maximal clique extraction
//
// State entering Step 4: the peeled components of Step 3.
// State leaving Step 4: maximal cliques of size `m ≥ 3`, each split into the
// connected components (of size `≥ 3`) of its two-sided edges and sorted by
// decreasing size.
// ============================================================================

// Splits `clique` into connected components of its two-sided (incomparable)
// edges and returns those of size >= 3. Every cross-component pair in `clique`
// is unconditionally ordered by a one-sided precedence, so
// SplitNoOverlapAndCumulativeConstraints() would split them apart anyway.
std::vector<std::vector<int>> SplitCliqueByTwoSidedComponents(
    absl::Span<const int> clique, absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<int>* node_to_clique_pos) {
  const int k = clique.size();
  if (k < 3) return {};
  for (int i = 0; i < k; ++i) {
    (*node_to_clique_pos)[clique[i]] = i;
  }
  std::vector<bool> visited(k, false);
  std::vector<int> bfs_queue;
  std::vector<std::vector<int>> result;
  for (int start = 0; start < k; ++start) {
    if (visited[start]) continue;
    visited[start] = true;
    bfs_queue.clear();
    bfs_queue.push_back(start);
    for (int qi = 0; qi < bfs_queue.size(); ++qi) {
      const int u = clique[bfs_queue[qi]];
      for (const auto& [v, edge_idx] : adj[u]) {
        const int v_pos = (*node_to_clique_pos)[v];
        if (v_pos < 0 || visited[v_pos]) continue;
        if (edges[edge_idx].a_ab == kint64max ||
            edges[edge_idx].b_ba == kint64max) {
          continue;
        }
        visited[v_pos] = true;
        bfs_queue.push_back(v_pos);
      }
    }
    if (bfs_queue.size() >= 3) {
      std::vector<int> comp;
      comp.reserve(bfs_queue.size());
      for (const int pos : bfs_queue) comp.push_back(clique[pos]);
      std::sort(comp.begin(), comp.end());
      result.push_back(std::move(comp));
    }
  }
  for (const int node_id : clique) {
    (*node_to_clique_pos)[node_id] = -1;
  }
  return result;
}

// ============================================================================
// Step 5: Shift & size recovery, time-window splitting and emission (Lemma 3)
//
// State entering Step 5: one clique `K` of Step 4.
// State leaving Step 5: `kAllDiff` or `kInterval` + `kNoOverlap` constraints
// for the sub-cliques of `K` not already covered, recorded in
// `emitted_cliques` and in the coverage index.
// ============================================================================

// Recovers `(s[i], d[i])` for clique `K` of size `m ≥ 3` from pairwise lags
// `o(i, j)` via `ComputeCliqueShiftsAndSizes()` (Lemma 3). Returns the
// recovered intervals that are safe to create (possibly fewer than `m`), or
// nothing if `m^2` exceeds the matrix limit, `K` is not a clique of `edges`,
// or no shifts exist. Sizes are reset to 1 when their sum could overflow.
std::vector<RecoveredInterval> RecoverCliqueIntervals(
    const PresolveContext& context, absl::Span<const int> clique,
    absl::Span<const TaskNode> nodes, absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<int>* node_to_clique_pos) {
  const int k = clique.size();
  if (k < 3) return {};
  constexpr int64_t kMaxMatrixEntries = 16'000'000;
  const int64_t work_limit =
      SafeDoubleToInt64(context.params().merge_no_overlap_work_limit());
  if (static_cast<int64_t>(k) * k > std::min(kMaxMatrixEntries, work_limit)) {
    return {};
  }

  for (int pos = 0; pos < k; ++pos) {
    (*node_to_clique_pos)[clique[pos]] = pos;
  }
  auto cleanup = [&]() {
    for (const int node_id : clique) {
      (*node_to_clique_pos)[node_id] = -1;
    }
  };

  std::vector<int64_t> offset_matrix(static_cast<size_t>(k) * k, kint64max);
  for (int pos_i = 0; pos_i < k; ++pos_i) {
    const int u = clique[pos_i];
    int deg_in_clique = 0;
    for (const auto& [v, edge_idx] : adj[u]) {
      const int pos_j = (*node_to_clique_pos)[v];
      if (pos_j < 0) continue;
      DCHECK_NE(pos_j, pos_i);
      ++deg_in_clique;
      offset_matrix[static_cast<size_t>(pos_i) * k + pos_j] =
          DirectedLagBetween(edges[edge_idx], u);
    }
    if (deg_in_clique != k - 1) {
      cleanup();
      return {};
    }
  }
  cleanup();

  std::vector<int64_t> shifts;
  std::vector<int64_t> sizes;
  if (!ComputeCliqueShiftsAndSizes(k, offset_matrix, &shifts, &sizes)) {
    return {};
  }

  int64_t sum_sizes = 0;
  for (int pos_i = 0; pos_i < k; ++pos_i) {
    // Every node of a two-sided component has a finite lag to some member.
    DCHECK_LT(sizes[pos_i], kint64max);
    sum_sizes = CapAdd(sum_sizes, sizes[pos_i]);
  }
  if (sum_sizes > kSafeIntervalBound) {
    sizes.assign(k, 1);
  }

  std::vector<RecoveredInterval> result;
  result.reserve(k);
  for (int pos_i = 0; pos_i < k; ++pos_i) {
    const TaskNode& node = nodes[clique[pos_i]];
    if (CanSafelyCreateInterval(context.MinOf(node.var),
                                context.MaxOf(node.var), shifts[pos_i],
                                sizes[pos_i])) {
      result.push_back(RecoveredInterval{
          .node_id = clique[pos_i],
          .node = node,
          .offset = shifts[pos_i],
          .size = sizes[pos_i],
      });
    }
  }
  return result;
}

// Debug-only check of Lemma 3 on an emitted component: every pair `(i, j)` is
// adjacent and `d[i] + s[i] - s[j] ≤ o(i, j)`.
void VerifyComponentSoundness(
    absl::Span<const int> comp_node_ids, absl::Span<const int64_t> comp_offsets,
    absl::Span<const int64_t> comp_sizes, absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<int>* node_to_clique_pos) {
  const int m = comp_node_ids.size();
  for (int i = 0; i < m; ++i) {
    (*node_to_clique_pos)[comp_node_ids[i]] = i;
  }
  for (int i = 0; i < m; ++i) {
    DCHECK_GE(comp_sizes[i], 1);
    const int u = comp_node_ids[i];
    int checked = 0;
    for (const auto& [v, edge_idx] : adj[u]) {
      const int j = (*node_to_clique_pos)[v];
      if (j < 0) continue;
      ++checked;
      const int64_t a_ij = DirectedLagBetween(edges[edge_idx], u);
      DCHECK_LE(CapAdd(comp_sizes[i], CapSub(comp_offsets[i], comp_offsets[j])),
                a_ij);
    }
    DCHECK_EQ(checked, m - 1);
  }
  for (const int node_id : comp_node_ids) {
    (*node_to_clique_pos)[node_id] = -1;
  }
}

// Filters `time_comp` to `sub_nodes`, checks coverage & soundness, and emits
// either `kAllDiff` (Lemma 3 specialization) or `kNoOverlap`.
void EmitRecoveredSubClique(
    absl::Span<const int> time_comp, absl::Span<const int> sub_nodes,
    absl::Span<const RecoveredInterval> recovered,
    absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<int>* node_to_clique_pos,
    NoOverlapCoverageIndex* coverage_index, PresolveContext* context,
    std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  for (int i = 0; i < sub_nodes.size(); ++i) {
    (*node_to_clique_pos)[sub_nodes[i]] = i;
  }
  std::vector<RecoveredInterval> comp_items;
  std::vector<TaskNode> comp_nodes;
  comp_items.reserve(sub_nodes.size());
  comp_nodes.reserve(sub_nodes.size());
  bool has_optional = false;
  bool all_unit_size = true;
  for (const int idx : time_comp) {
    const RecoveredInterval& item = recovered[idx];
    if ((*node_to_clique_pos)[item.node_id] < 0) continue;
    if (item.node.presence_lit != kNoLiteral) has_optional = true;
    if (item.size != 1) all_unit_size = false;
    comp_items.push_back(item);
    comp_nodes.push_back(item.node);
  }
  for (const int node_id : sub_nodes) {
    (*node_to_clique_pos)[node_id] = -1;
  }
  if (comp_items.size() < 3) return;
  // `IsCliqueCovered()` only matches `(var, presence)` and ignores offsets and
  // sizes: a weaker existing constraint suppresses this emission (a missed
  // strengthening, never unsound since nothing is removed here).
  if (coverage_index->IsCliqueCovered(comp_nodes)) return;

  if (DEBUG_MODE) {
    std::vector<int> comp_node_ids;
    std::vector<int64_t> comp_offsets;
    std::vector<int64_t> comp_sizes;
    comp_node_ids.reserve(comp_items.size());
    comp_offsets.reserve(comp_items.size());
    comp_sizes.reserve(comp_items.size());
    for (const RecoveredInterval& item : comp_items) {
      comp_node_ids.push_back(item.node_id);
      comp_offsets.push_back(item.offset);
      comp_sizes.push_back(item.size);
    }
    VerifyComponentSoundness(comp_node_ids, comp_offsets, comp_sizes, edges,
                             adj, node_to_clique_pos);
  }

  if (!has_optional && all_unit_size) {
    EmitAllDiffClique(comp_items, coverage_index, context, emitted_cliques);
  } else {
    EmitNoOverlapClique(comp_items, comp_nodes, has_optional, coverage_index,
                        context, emitted_cliques);
  }
}

// Splits `recovered` by time-window connected components and two-sided edges
// (Lemma 2) to match `SplitNoOverlapAndCumulativeConstraints()`, then emits
// each surviving component.
void SplitAndEmitRecoveredClique(
    int orig_clique_size, absl::Span<const RecoveredInterval> recovered,
    absl::Span<const OrientedEdge> edges,
    const std::vector<std::vector<std::pair<int, int>>>& adj,
    std::vector<int>* node_to_clique_pos,
    NoOverlapCoverageIndex* coverage_index, PresolveContext* context,
    std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  std::vector<IndexedInterval> indexed;
  indexed.reserve(recovered.size());
  for (int i = 0; i < recovered.size(); ++i) {
    const RecoveredInterval& item = recovered[i];
    const int64_t end_offset = CapAdd(item.offset, item.size);
    indexed.push_back(IndexedInterval{
        .index = i,
        .start =
            IntegerValue(CapAdd(context->MinOf(item.node.var), item.offset)),
        .end = IntegerValue(CapAdd(context->MaxOf(item.node.var), end_offset)),
    });
  }
  std::vector<std::vector<int>> time_components;
  GetOverlappingIntervalComponents(&indexed, &time_components);

  for (const std::vector<int>& time_comp : time_components) {
    if (time_comp.size() < 3) continue;
    std::vector<int> time_node_ids;
    time_node_ids.reserve(time_comp.size());
    for (const int idx : time_comp) {
      time_node_ids.push_back(recovered[idx].node_id);
    }
    const std::vector<std::vector<int>> sub_cliques =
        (recovered.size() == orig_clique_size && time_components.size() == 1)
            ? std::vector<std::vector<int>>{time_node_ids}
            : SplitCliqueByTwoSidedComponents(time_node_ids, edges, adj,
                                              node_to_clique_pos);
    for (const std::vector<int>& sub_nodes : sub_cliques) {
      EmitRecoveredSubClique(time_comp, sub_nodes, recovered, edges, adj,
                             node_to_clique_pos, coverage_index, context,
                             emitted_cliques);
    }
  }
}

// Steps 3–5 for one layer of edges: orients `disjunctive_edges` into task
// nodes, peels the 2-core, extracts maximal cliques per component and emits
// their recovered sub-cliques.
void DetectNoOverlapFromEdges(
    absl::Span<const DisjunctiveEdge> disjunctive_edges,
    PresolveContext* context, TimeLimit* time_limit,
    NoOverlapCoverageIndex* coverage_index,
    std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  std::vector<TaskNode> nodes;
  std::vector<OrientedEdge> edges;
  OrientAndDeduplicateEdges(disjunctive_edges, &nodes, &edges);
  if (nodes.size() < 3 || edges.empty()) return;

  const int num_nodes = nodes.size();
  std::vector<std::vector<std::pair<int, int>>> adj(num_nodes);
  for (int e_idx = 0; e_idx < edges.size(); ++e_idx) {
    adj[edges[e_idx].na].push_back({edges[e_idx].nb, e_idx});
    adj[edges[e_idx].nb].push_back({edges[e_idx].na, e_idx});
  }

  std::vector<bool> alive;
  const std::vector<std::vector<int>> components =
      PruneTwoCoreAndFindComponents(num_nodes, edges, adj, &alive);
  if (components.empty()) return;

  std::vector<int> node_to_clique_pos(num_nodes, -1);
  const double work_limit = context->params().merge_no_overlap_work_limit();
  for (const std::vector<int>& comp : components) {
    if (time_limit->LimitReached()) return;
    const std::vector<std::vector<int>> raw_cliques =
        FindCliquesInComponent(comp, adj, alive, work_limit, time_limit);
    std::vector<std::vector<int>> cliques;
    for (const std::vector<int>& raw_clique : raw_cliques) {
      for (std::vector<int>& two_sided_comp : SplitCliqueByTwoSidedComponents(
               raw_clique, edges, adj, &node_to_clique_pos)) {
        cliques.push_back(std::move(two_sided_comp));
      }
    }
    if (cliques.size() > 1) {
      std::sort(cliques.begin(), cliques.end(),
                [](const std::vector<int>& a, const std::vector<int>& b) {
                  if (a.size() != b.size()) return a.size() > b.size();
                  return a < b;
                });
    }

    for (const std::vector<int>& clique : cliques) {
      if (time_limit->LimitReached()) return;
      std::vector<TaskNode> raw_nodes;
      raw_nodes.reserve(clique.size());
      for (const int node_id : clique) {
        raw_nodes.push_back(nodes[node_id]);
      }
      if (DEBUG_MODE) {
        absl::flat_hash_set<int> seen_vars;
        for (const TaskNode& node : raw_nodes) {
          DCHECK(seen_vars.insert(node.var).second);
        }
      }
      // Skips emission only (see `EmitRecoveredSubClique()`).
      if (coverage_index->IsCliqueCovered(raw_nodes)) continue;

      const std::vector<RecoveredInterval> recovered = RecoverCliqueIntervals(
          *context, clique, nodes, edges, adj, &node_to_clique_pos);
      if (recovered.size() < 3) continue;
      SplitAndEmitRecoveredClique(clique.size(), recovered, edges, adj,
                                  &node_to_clique_pos, coverage_index, context,
                                  emitted_cliques);
    }
  }
}

// ============================================================================
// Step 6: Positional slot chains and assignment matrices (Lemmas 5 and 6)
//
// State entering Step 6: the precedences and `PositionalAssignmentRaw` of
// Step 1, and the coverage index (built lazily below if Steps 3–5 did not
// build it).
// State leaving Step 6: `kNoOverlap` / `kAllDiff` constraints over positional
// job starts (Part A, Example 4) and assignment-matrix variables (Part B,
// Example 5), all recorded in `emitted_cliques` for Step 7.
// ============================================================================

// Builds `coverage_index` from the current model on first use.
void EnsureCoverageIndexBuilt(const PresolveContext& context,
                              NoOverlapCoverageIndex* coverage_index,
                              bool* coverage_built) {
  if (*coverage_built) return;
  coverage_index->Build(context);
  *coverage_built = true;
}

// Un-enforced `exactly_one` / `at_most_one` literal groups shared by Part A
// (slot capacity) and Part B (row and column exclusivity).
struct LiteralGroupIndex {
  // Sorted, distinct literals of each `exactly_one`: `kExactlyOne`
  // constraints first, then linear cardinalities (`linear_exos`).
  std::vector<std::vector<int>> exos;
  // Variable -> indices of the `exos` containing one of its literals, in
  // increasing order.
  absl::flat_hash_map<int, std::vector<int>> var_to_exos;
  // Literal -> strictly increasing indices of the groups containing it, where
  // groups are numbered `exos`, then `kAtMostOne`, then `linear_amos`.
  absl::flat_hash_map<int, std::vector<int>> lit_to_amos;

  // Returns true iff `l1` and `l2` are two distinct literals of a common
  // group, i.e. they can never be true together. A literal is never mutually
  // exclusive with itself (the same literal can encode a value of two
  // different rows).
  bool ShareAmo(int l1, int l2) const {
    if (l1 == l2) return false;
    const auto it1 = lit_to_amos.find(l1);
    const auto it2 = lit_to_amos.find(l2);
    if (it1 == lit_to_amos.end() || it2 == lit_to_amos.end()) return false;
    const std::vector<int>& a = it1->second;
    const std::vector<int>& b = it2->second;
    int i = 0;
    int j = 0;
    while (i < a.size() && j < b.size()) {
      if (a[i] == b[j]) return true;
      if (a[i] < b[j]) {
        ++i;
      } else {
        ++j;
      }
    }
    return false;
  }

  // Returns the increasing, distinct indices of the `exos` containing a
  // literal on the variable of some literal of `lits`. Every exo whose
  // literals all belong to `lits` is in the result, so scanning it in order
  // is equivalent to scanning all `exos` in order for such an exo.
  std::vector<int> ExosTouching(absl::Span<const int> lits) const {
    std::vector<int> result;
    for (const int lit : lits) {
      const auto it = var_to_exos.find(PositiveRef(lit));
      if (it == var_to_exos.end()) continue;
      result.insert(result.end(), it->second.begin(), it->second.end());
    }
    gtl::STLSortAndRemoveDuplicates(&result);
    return result;
  }
};

// Collects the literal groups of the model and of `pos_raw`. Returns
// `std::nullopt` if fewer than 3 `exactly_one` groups exist (Lemmas 5 and 6
// both need at least 3 of them).
std::optional<LiteralGroupIndex> BuildLiteralGroupIndex(
    const PresolveContext& context, const PositionalAssignmentRaw& pos_raw) {
  LiteralGroupIndex index;
  const absl::Span<const int> exo_cts =
      context.ConstraintsOfType(ConstraintProto::kExactlyOne);
  index.exos.reserve(exo_cts.size() + pos_raw.linear_exos.size());
  for (const int c : exo_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty() ||
        ct.exactly_one().literals().size() < 2) {
      continue;
    }
    std::vector<int> lits(ct.exactly_one().literals().begin(),
                          ct.exactly_one().literals().end());
    gtl::STLSortAndRemoveDuplicates(&lits);
    index.exos.push_back(std::move(lits));
  }
  for (const std::vector<int>& lits : pos_raw.linear_exos) {
    index.exos.push_back(lits);
  }
  if (index.exos.size() < 3) return std::nullopt;

  for (int ei = 0; ei < index.exos.size(); ++ei) {
    for (const int lit : index.exos[ei]) {
      index.var_to_exos[PositiveRef(lit)].push_back(ei);
    }
  }

  int group_index = 0;
  const auto add_group = [&](absl::Span<const int> lits) {
    for (const int lit : lits) index.lit_to_amos[lit].push_back(group_index);
    ++group_index;
  };
  for (const std::vector<int>& lits : index.exos) add_group(lits);
  for (const int c : context.ConstraintsOfType(ConstraintProto::kAtMostOne)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty() ||
        ct.at_most_one().literals().size() < 2) {
      continue;
    }
    std::vector<int> lits(ct.at_most_one().literals().begin(),
                          ct.at_most_one().literals().end());
    gtl::STLSortAndRemoveDuplicates(&lits);
    add_group(lits);
  }
  for (const std::vector<int>& lits : pos_raw.linear_amos) add_group(lits);
  return index;
}

// --- Part A: Wagner / Wilson / Fattahi positional scheduling (Lemma 5) ---

// Collects the `[lit] => S == h` links of Lemma 5(1): for every 1-literal
// pair with both `[lit] => u + lag_1 ≤ v` and `[lit] => v + lag_2 ≤ u`
// (`lag_1, lag_2 ≥ 0`, hence `[lit] => u == v`), records `(lit, v)` under `u`
// and `(lit, u)` under `v`. Ordered maps: their scan order fixes the job,
// chain and row numbering, hence the extracted cliques, which must be
// deterministic.
absl::btree_map<int, std::vector<std::pair<int, int>>> CollectSlotEqualityLinks(
    absl::Span<const DirectedPrecedence> precedences) {
  // `(lit, u, v) -> (seen forward, seen backward)` with a lag `≥ 0`.
  absl::btree_map<std::tuple<int, int, int>, std::pair<bool, bool>> seen_lags;
  for (const DirectedPrecedence& prec : precedences) {
    if (prec.enf2 != kNoLiteral || prec.enf3 != kNoLiteral || prec.lag < 0) {
      continue;
    }
    auto& entry = seen_lags[{prec.enf1, prec.u, prec.v}];
    (prec.forward ? entry.first : entry.second) = true;
  }
  absl::btree_map<int, std::vector<std::pair<int, int>>> var_slot_links;
  for (const auto& [key, seen] : seen_lags) {
    if (!seen.first || !seen.second) continue;
    const auto [lit, u, v] = key;
    var_slot_links[u].push_back({lit, v});
    var_slot_links[v].push_back({lit, u});
  }
  return var_slot_links;
}

// A maximal simple chain `h_0 -> h_1 -> ... -> h_{K-1}` of slot dates where
// `nodes[s] -> nodes[s + 1]` is `slot_chain_edges[edge_indices[s]]`.
struct SlotChain {
  std::vector<int> nodes;
  std::vector<int> edge_indices;
};

// Follows the unique outgoing chain step from `start_h` while the current
// slot date has exactly one outgoing step and no slot date repeats.
SlotChain TraceSlotChain(
    int start_h,
    const absl::flat_hash_map<int, std::vector<std::pair<int, int>>>&
        h_out_edges) {
  SlotChain chain;
  chain.nodes.push_back(start_h);
  absl::flat_hash_set<int> in_chain = {start_h};
  int cur = start_h;
  while (true) {
    const auto it = h_out_edges.find(cur);
    if (it == h_out_edges.end() || it->second.size() != 1) break;
    const auto [nxt, ei] = it->second[0];
    if (!in_chain.insert(nxt).second) break;
    chain.edge_indices.push_back(ei);
    chain.nodes.push_back(nxt);
    cur = nxt;
  }
  return chain;
}

// A job whose start `s_var` is linked to distinct slots of a chain by the
// literals of one `exactly_one` (Lemma 5(2)).
struct PositionalJob {
  int s_var;
  // Minimum slot duration `min_s d(job, s)` over the job's non-last slots.
  int64_t duration;
  // `(slot_pos, lit)` in exo literal order; slot positions are distinct.
  std::vector<std::pair<int, int>> slot_lits;
};

// Lemma 5(2): returns the job of `s_var` if every literal of `exo` links
// `s_var` to a distinct chain slot (`lit_to_slot`), every non-last slot gives
// it a duration `≥ 1` (`slot_lit_durs`), at least 2 of its slots are non-last,
// and the resulting interval is safe to create.
std::optional<PositionalJob> TryMatchJobOnExo(
    const PresolveContext& context, int s_var, absl::Span<const int> exo,
    const absl::flat_hash_map<int, int>& lit_to_slot,
    absl::Span<const absl::flat_hash_map<int, int64_t>> slot_lit_durs,
    int num_slots) {
  int64_t min_dur = kint64max;
  int non_last_count = 0;
  std::vector<std::pair<int, int>> slot_lits;
  slot_lits.reserve(exo.size());
  absl::flat_hash_set<int> used_slots;
  for (const int lit : exo) {
    const auto sit = lit_to_slot.find(lit);
    if (sit == lit_to_slot.end() || !used_slots.insert(sit->second).second) {
      return std::nullopt;
    }
    const int slot = sit->second;
    slot_lits.push_back({slot, lit});
    if (slot + 1 < num_slots) {
      const auto dit = slot_lit_durs[slot].find(lit);
      if (dit == slot_lit_durs[slot].end()) return std::nullopt;
      ++non_last_count;
      min_dur = std::min(min_dur, dit->second);
    }
  }
  if (non_last_count < 2 || min_dur < 1 ||
      !CanSafelyCreateInterval(context.MinOf(s_var), context.MaxOf(s_var), 0,
                               min_dur)) {
    return std::nullopt;
  }
  return PositionalJob{
      .s_var = s_var, .duration = min_dur, .slot_lits = std::move(slot_lits)};
}

// Finds the jobs of `chain` (Lemma 5(2)): for each linked variable (in
// `var_slot_links` order) that is not itself a slot date, the first exo (in
// index order) matched by `TryMatchJobOnExo()`.
std::vector<PositionalJob> MatchPositionalJobs(
    const PresolveContext& context, const SlotChain& chain,
    absl::Span<const SlotChainEdge> slot_chain_edges,
    const absl::btree_map<int, std::vector<std::pair<int, int>>>&
        var_slot_links,
    const LiteralGroupIndex& groups, TimeLimit* time_limit) {
  const int num_slots = chain.nodes.size();
  absl::flat_hash_map<int, int> h_to_slot_pos;
  for (int s = 0; s < num_slots; ++s) h_to_slot_pos[chain.nodes[s]] = s;

  // `slot_lit_durs[s][lit] = max(const_off + d)` over the step `s -> s + 1`
  // terms `d * lit` with a positive total (`s = 0 .. K - 2`).
  std::vector<absl::flat_hash_map<int, int64_t>> slot_lit_durs(num_slots - 1);
  for (int s = 0; s + 1 < num_slots; ++s) {
    const SlotChainEdge& e = slot_chain_edges[chain.edge_indices[s]];
    for (const auto& [lit, d] : e.lit_durs) {
      const int64_t total_d = CapAdd(e.const_off, d);
      if (total_d >= 1) {
        slot_lit_durs[s][lit] = std::max(slot_lit_durs[s][lit], total_d);
      }
    }
  }

  std::vector<PositionalJob> jobs;
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(time_limit,
                                              var_slot_links.size());
  std::vector<int> linked_lits;
  for (const auto& [s_var, links] : var_slot_links) {
    if (time_limit->LimitReached()) return {};
    if (h_to_slot_pos.contains(s_var)) continue;
    if (links.size() < 3) continue;
    // Later links overwrite earlier ones.
    absl::flat_hash_map<int, int> lit_to_slot;
    for (const auto& [lit, target_h] : links) {
      const auto hit = h_to_slot_pos.find(target_h);
      if (hit != h_to_slot_pos.end()) lit_to_slot[lit] = hit->second;
    }
    if (lit_to_slot.size() < 3) continue;
    linked_lits.clear();
    for (const auto& [lit, slot] : lit_to_slot) linked_lits.push_back(lit);
    const std::vector<int> candidate_exos = groups.ExosTouching(linked_lits);
    timer.Advance(candidate_exos.size());
    for (const int ei : candidate_exos) {
      const std::vector<int>& exo = groups.exos[ei];
      if (exo.size() > num_slots || exo.size() < 3) continue;
      std::optional<PositionalJob> job = TryMatchJobOnExo(
          context, s_var, exo, lit_to_slot, slot_lit_durs, num_slots);
      if (job.has_value()) {
        jobs.push_back(*std::move(job));
        break;
      }
    }
  }
  return jobs;
}

// Removes slot date variables `h_t` and positional Booleans `x_{j, t}` when
// the entire chain forms a single covered clique and every constraint touching
// `h_t` / `x_{j, t}` is part of the positional encoding.
void TryRemovePositionalChain(const SlotChain& chain,
                              absl::Span<const PositionalJob> jobs,
                              absl::Span<const SlotChainEdge> slot_chain_edges,
                              PresolveContext* context) {
  if (context->params().keep_all_feasible_solutions_in_presolve() ||
      context->params().keep_symmetry_in_presolve() ||
      context->params().search_branching() == SatParameters::FIXED_SEARCH) {
    return;
  }
  const int num_slots = chain.nodes.size();
  const int num_jobs = jobs.size();
  if (num_jobs != num_slots) return;

  // Verify every job has all `num_slots` slots and exact durations on every
  // non-last slot edge.
  absl::flat_hash_set<int> chain_ct_indices;
  std::vector<absl::flat_hash_map<int, int64_t>> slot_lit_durs(num_slots - 1);
  for (int s = 0; s + 1 < num_slots; ++s) {
    const SlotChainEdge& e = slot_chain_edges[chain.edge_indices[s]];
    if (e.two_sided || e.const_off < 0) return;
    chain_ct_indices.insert(e.ct_index);
    for (const auto& [lit, d] : e.lit_durs) {
      const int64_t total_d = CapAdd(e.const_off, d);
      slot_lit_durs[s][lit] = std::max(slot_lit_durs[s][lit], total_d);
    }
  }
  for (const PositionalJob& job : jobs) {
    if (job.slot_lits.size() != num_slots) return;
    for (const auto& [slot, lit] : job.slot_lits) {
      if (slot + 1 < num_slots) {
        const auto it = slot_lit_durs[slot].find(lit);
        if (it == slot_lit_durs[slot].end() || it->second != job.duration) {
          return;
        }
      }
    }
  }

  // Every `h_t` must have a single-interval domain implied by `no_overlap`
  // bounds on the `t`-th sorted job start.
  int64_t min_s = kint64max;
  int64_t max_s = kint64min;
  std::vector<int64_t> sorted_durs;
  sorted_durs.reserve(num_jobs);
  for (const PositionalJob& job : jobs) {
    min_s = std::min(min_s, context->MinOf(job.s_var));
    max_s = std::max(max_s, context->MaxOf(job.s_var));
    sorted_durs.push_back(job.duration);
  }
  std::sort(sorted_durs.begin(), sorted_durs.end());
  std::vector<int64_t> prefix_dur(num_slots, 0);
  std::vector<int64_t> suffix_dur(num_slots, 0);
  for (int s = 1; s < num_slots; ++s) {
    prefix_dur[s] = CapAdd(prefix_dur[s - 1], sorted_durs[s - 1]);
  }
  for (int s = num_slots - 2; s >= 0; --s) {
    suffix_dur[s] = CapAdd(suffix_dur[s + 1], sorted_durs[num_slots - 2 - s]);
  }
  absl::flat_hash_map<int, int> h_to_slot;
  for (int s = 0; s < num_slots; ++s) {
    const int h = chain.nodes[s];
    const Domain& h_dom = context->DomainOf(h);
    if (h_dom.NumIntervals() != 1 ||
        h_dom.Min() > CapAdd(min_s, prefix_dur[s]) ||
        h_dom.Max() < CapSub(max_s, suffix_dur[s])) {
      return;
    }
    h_to_slot[h] = s;
  }

  // Map `(slot, lit) -> s_var` and collect all positional Boolean variables.
  absl::flat_hash_map<int, std::pair<int, int>> pos_var_to_job_slot;
  absl::flat_hash_map<std::pair<int, int>, int> lit_h_to_s_var;
  for (int j = 0; j < num_jobs; ++j) {
    for (const auto& [slot, lit] : jobs[j].slot_lits) {
      const int bvar = PositiveRef(lit);
      if (!pos_var_to_job_slot.emplace(bvar, std::make_pair(j, slot)).second) {
        return;  // Shared variable across jobs/slots.
      }
      lit_h_to_s_var[{lit, chain.nodes[slot]}] = jobs[j].s_var;
    }
  }

  const std::vector<bool> search_vars = MarkSearchStrategyVariables(*context);
  absl::flat_hash_set<int> cts_to_delete(chain_ct_indices.begin(),
                                         chain_ct_indices.end());

  const auto is_slot_eq_ct = [&](int c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.enforcement_literal_size() != 1 || ct.linear().vars_size() != 2 ||
        ct.linear().domain_size() != 2 || ct.linear().domain(0) != 0 ||
        ct.linear().domain(1) != 0) {
      return false;
    }
    const int v0 = ct.linear().vars(0);
    const int v1 = ct.linear().vars(1);
    const int64_t c0 = ct.linear().coeffs(0);
    const int64_t c1 = ct.linear().coeffs(1);
    if (!((c0 == 1 && c1 == -1) || (c0 == -1 && c1 == 1))) return false;
    const int enf = ct.enforcement_literal(0);
    auto check_pair = [&](int h_var, int s_var) {
      const auto it = lit_h_to_s_var.find({enf, h_var});
      return it != lit_h_to_s_var.end() && it->second == s_var;
    };
    return check_pair(v0, v1) || check_pair(v1, v0);
  };

  const auto is_positional_card_ct = [&](int c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (HasEnforcementLiteral(ct)) return false;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne ||
        ct.constraint_case() == ConstraintProto::kAtMostOne) {
      const auto& lits = ct.constraint_case() == ConstraintProto::kExactlyOne
                             ? ct.exactly_one().literals()
                             : ct.at_most_one().literals();
      for (const int lit : lits) {
        if (!pos_var_to_job_slot.contains(PositiveRef(lit))) return false;
      }
      return true;
    }
    if (ct.constraint_case() == ConstraintProto::kLinear &&
        ct.linear().domain_size() == 2) {
      for (const int var : ct.linear().vars()) {
        if (!pos_var_to_job_slot.contains(var)) return false;
      }
      return true;
    }
    return false;
  };

  for (const int h : chain.nodes) {
    if (h < search_vars.size() && search_vars[h]) return;
    for (const int c : context->VarToConstraints(h)) {
      if (c < 0) return;
      if (chain_ct_indices.contains(c)) continue;
      if (is_slot_eq_ct(c)) {
        cts_to_delete.insert(c);
      } else {
        return;
      }
    }
  }
  for (const auto& [bvar, _] : pos_var_to_job_slot) {
    if (bvar < search_vars.size() && search_vars[bvar]) return;
    for (const int c : context->VarToConstraints(bvar)) {
      if (c < 0) return;
      if (cts_to_delete.contains(c)) continue;
      if (is_slot_eq_ct(c) || is_positional_card_ct(c)) {
        cts_to_delete.insert(c);
      } else {
        return;
      }
    }
  }

  // Postsolve reconstruction (reverse replay order):
  // 1) `h_t = S_{slot_to_job_t}` via `kElement`
  std::vector<int> slot_to_job(num_slots);
  for (int t = 0; t < num_slots; ++t) {
    slot_to_job[t] = context->NewIntVar(Domain(0, num_jobs - 1));
    ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
    ElementConstraintProto* elem = map_ct->mutable_element();
    elem->mutable_linear_index()->add_vars(slot_to_job[t]);
    elem->mutable_linear_index()->add_coeffs(1);
    elem->mutable_linear_target()->add_vars(chain.nodes[t]);
    elem->mutable_linear_target()->add_coeffs(1);
    for (int j = 0; j < num_jobs; ++j) {
      LinearExpressionProto* expr = elem->add_exprs();
      expr->add_vars(jobs[j].s_var);
      expr->add_coeffs(1);
    }
  }
  // 2) `slot_to_job_t = sum_{j} j * x_{j, t}`
  for (int t = 0; t < num_slots; ++t) {
    ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
    LinearConstraintProto* lin = map_ct->mutable_linear();
    lin->add_vars(slot_to_job[t]);
    lin->add_coeffs(1);
    int64_t rhs = 0;
    for (int j = 0; j < num_jobs; ++j) {
      for (const auto& [slot, lit] : jobs[j].slot_lits) {
        if (slot != t) continue;
        if (RefIsPositive(lit)) {
          lin->add_vars(lit);
          lin->add_coeffs(-j);
        } else {
          // -j * (1 - b) = -j + j * b
          lin->add_vars(PositiveRef(lit));
          lin->add_coeffs(j);
          rhs += j;
        }
      }
    }
    lin->add_domain(rhs);
    lin->add_domain(rhs);
  }
  // 3) `[x_{j, t}] => r_j == t`
  std::vector<int> rank_vars(num_jobs);
  for (int j = 0; j < num_jobs; ++j) {
    rank_vars[j] = context->NewIntVar(Domain(0, num_jobs - 1));
    for (const auto& [slot, lit] : jobs[j].slot_lits) {
      ConstraintProto* map_ct =
          context->NewMappingConstraint(__FILE__, __LINE__);
      map_ct->add_enforcement_literal(lit);
      LinearConstraintProto* lin = map_ct->mutable_linear();
      lin->add_vars(rank_vars[j]);
      lin->add_coeffs(1);
      lin->add_domain(slot);
      lin->add_domain(slot);
    }
  }
  // 3) `r_j = sum_{a < j} b_{a, j} + sum_{b > j} (1 - b_{j, b})`
  std::vector<std::vector<int>> lt_bool(num_jobs,
                                        std::vector<int>(num_jobs, -1));
  for (int a = 0; a < num_jobs; ++a) {
    for (int b = a + 1; b < num_jobs; ++b) {
      lt_bool[a][b] = context->NewBoolVar("pos_postsolve_lt");
    }
  }
  for (int j = 0; j < num_jobs; ++j) {
    ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
    LinearConstraintProto* lin = map_ct->mutable_linear();
    lin->add_vars(rank_vars[j]);
    lin->add_coeffs(1);
    for (int a = 0; a < j; ++a) {
      lin->add_vars(lt_bool[a][j]);
      lin->add_coeffs(-1);
    }
    for (int b = j + 1; b < num_jobs; ++b) {
      lin->add_vars(lt_bool[j][b]);
      lin->add_coeffs(1);
    }
    const int64_t rhs = num_jobs - 1 - j;
    lin->add_domain(rhs);
    lin->add_domain(rhs);
  }
  // 4) `[b_{a, b}] => S_a - S_b <= -1` and `[~b_{a, b}] => S_a - S_b >= 1`
  for (int a = 0; a < num_jobs; ++a) {
    for (int b = a + 1; b < num_jobs; ++b) {
      const int b_var = lt_bool[a][b];
      const int64_t min_diff =
          CapSub(context->MinOf(jobs[a].s_var), context->MaxOf(jobs[b].s_var));
      const int64_t max_diff =
          CapSub(context->MaxOf(jobs[a].s_var), context->MinOf(jobs[b].s_var));
      {
        ConstraintProto* map_ct =
            context->NewMappingConstraint(__FILE__, __LINE__);
        if (min_diff > -1) {
          map_ct->mutable_bool_or()->add_literals(NegatedRef(b_var));
        } else {
          map_ct->add_enforcement_literal(b_var);
          LinearConstraintProto* lin = map_ct->mutable_linear();
          lin->add_vars(jobs[a].s_var);
          lin->add_vars(jobs[b].s_var);
          lin->add_coeffs(1);
          lin->add_coeffs(-1);
          lin->add_domain(min_diff);
          lin->add_domain(std::min<int64_t>(-1, max_diff));
        }
      }
      {
        ConstraintProto* map_ct =
            context->NewMappingConstraint(__FILE__, __LINE__);
        if (max_diff < 1) {
          map_ct->mutable_bool_or()->add_literals(b_var);
        } else {
          map_ct->add_enforcement_literal(NegatedRef(b_var));
          LinearConstraintProto* lin = map_ct->mutable_linear();
          lin->add_vars(jobs[a].s_var);
          lin->add_vars(jobs[b].s_var);
          lin->add_coeffs(1);
          lin->add_coeffs(-1);
          lin->add_domain(std::max<int64_t>(1, min_diff));
          lin->add_domain(max_diff);
        }
      }
    }
  }

  for (const int c : cts_to_delete) {
    context->ClearConstraint(c);
  }
  for (const int h : chain.nodes) {
    DCHECK(context->VariableIsNotUsedAnymore(h));
    context->MarkVariableAsRemoved(h);
  }
  for (const auto& [bvar, _] : pos_var_to_job_slot) {
    DCHECK(context->VariableIsNotUsedAnymore(bvar));
    context->MarkVariableAsRemoved(bvar);
  }
  for (const int r : rank_vars) context->MarkVariableAsRemoved(r);
  for (const int s2j : slot_to_job) context->MarkVariableAsRemoved(s2j);
  for (int a = 0; a < num_jobs; ++a) {
    for (int b = a + 1; b < num_jobs; ++b) {
      context->MarkVariableAsRemoved(lt_bool[a][b]);
    }
  }
  context->UpdateRuleStats("no_overlap: removed redundant positional encoding");
}

// Lemma 5(3): links jobs `a, b` iff, on every slot they share, their literals
// are mutually exclusive (`ShareAmo()`), then emits `kAllDiff` (all durations
// 1) or `kNoOverlap` for each maximal clique of `m ≥ 3` jobs.
bool EmitPositionalJobCliques(absl::Span<const PositionalJob> jobs,
                              const LiteralGroupIndex& groups,
                              PresolveContext* context, TimeLimit* time_limit,
                              NoOverlapCoverageIndex* coverage_index,
                              bool* coverage_built,
                              std::vector<CoveredNoOverlapClique>* emitted) {
  const int num_jobs = jobs.size();
  std::vector<absl::flat_hash_map<int, int>> job_slot_lit(num_jobs);
  for (int j = 0; j < num_jobs; ++j) {
    for (const auto& [slot, lit] : jobs[j].slot_lits) {
      job_slot_lit[j][slot] = lit;
    }
  }
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(time_limit, num_jobs);
  std::vector<std::vector<std::pair<int, int>>> adj(num_jobs);
  for (int a = 0; a < num_jobs; ++a) {
    if (time_limit->LimitReached()) return false;
    timer.Advance(static_cast<uint64_t>(num_jobs - a) * job_slot_lit[a].size());
    for (int b = a + 1; b < num_jobs; ++b) {
      bool all_slots_mutex = true;
      for (const auto& [slot, lit_a] : job_slot_lit[a]) {
        const auto bit = job_slot_lit[b].find(slot);
        if (bit != job_slot_lit[b].end() &&
            !groups.ShareAmo(lit_a, bit->second)) {
          all_slots_mutex = false;
          break;
        }
      }
      if (all_slots_mutex) {
        adj[a].push_back({b, 0});
        adj[b].push_back({a, 0});
      }
    }
  }
  std::vector<int> alive_nodes;
  std::vector<bool> alive(num_jobs, false);
  for (int j = 0; j < num_jobs; ++j) {
    if (adj[j].size() >= 2) {
      alive[j] = true;
      alive_nodes.push_back(j);
    }
  }
  if (alive_nodes.size() < 3) return false;
  EnsureCoverageIndexBuilt(*context, coverage_index, coverage_built);
  const std::vector<std::vector<int>> cliques = FindCliquesInComponent(
      alive_nodes, adj, alive, context->params().merge_no_overlap_work_limit(),
      time_limit);
  bool single_full_clique = false;
  for (const std::vector<int>& clique : cliques) {
    if (clique.size() < 3) continue;
    std::vector<RecoveredInterval> items;
    std::vector<TaskNode> nodes;
    bool all_unit = true;
    for (const int j : clique) {
      if (jobs[j].duration != 1) all_unit = false;
      const TaskNode node{jobs[j].s_var, kNoLiteral};
      items.push_back(RecoveredInterval{
          .node_id = j, .node = node, .offset = 0, .size = jobs[j].duration});
      nodes.push_back(node);
    }
    if (all_unit) {
      EmitAllDiffClique(items, coverage_index, context, emitted);
      if (clique.size() == num_jobs) single_full_clique = true;
    } else if (!coverage_index->IsCliqueCovered(nodes)) {
      EmitNoOverlapClique(items, nodes, /*has_optional=*/false, coverage_index,
                          context, emitted);
      context->UpdateRuleStats("no_overlap: detected from positional encoding");
      if (clique.size() == num_jobs) single_full_clique = true;
    } else if (clique.size() == num_jobs) {
      single_full_clique = true;
    }
  }
  return single_full_clique;
}

// Part A driver (Lemma 5): traces every maximal slot chain of `K ≥ 3` slot
// dates starting at an in-degree-0 date (in increasing date order), matches
// its jobs and emits their cliques.
void DetectPositionalNoOverlap(absl::Span<const DirectedPrecedence> precedences,
                               const PositionalAssignmentRaw& pos_raw,
                               const LiteralGroupIndex& groups,
                               PresolveContext* context, TimeLimit* time_limit,
                               NoOverlapCoverageIndex* coverage_index,
                               bool* coverage_built,
                               std::vector<CoveredNoOverlapClique>* emitted) {
  const absl::btree_map<int, std::vector<std::pair<int, int>>> var_slot_links =
      CollectSlotEqualityLinks(precedences);
  if (var_slot_links.empty()) return;

  // Index chain steps `h_cur -> (h_next, edge_idx)` and in-degrees.
  absl::flat_hash_map<int, std::vector<std::pair<int, int>>> h_out_edges;
  absl::btree_map<int, int> h_in_deg;
  for (int ei = 0; ei < pos_raw.slot_chain_edges.size(); ++ei) {
    const SlotChainEdge& e = pos_raw.slot_chain_edges[ei];
    h_out_edges[e.h_cur].push_back({e.h_next, ei});
    h_in_deg[e.h_next]++;
    h_in_deg.try_emplace(e.h_cur, 0);
  }

  for (const auto& [start_h, in_d] : h_in_deg) {
    if (in_d != 0) continue;
    if (time_limit->LimitReached()) return;
    const SlotChain chain = TraceSlotChain(start_h, h_out_edges);
    if (chain.nodes.size() < 3) continue;
    const std::vector<PositionalJob> jobs =
        MatchPositionalJobs(*context, chain, pos_raw.slot_chain_edges,
                            var_slot_links, groups, time_limit);
    if (jobs.size() < 3) continue;
    if (EmitPositionalJobCliques(jobs, groups, context, time_limit,
                                 coverage_index, coverage_built, emitted)) {
      TryRemovePositionalChain(chain, jobs, pos_raw.slot_chain_edges, context);
    }
  }
}

// --- Part B: bipartite assignment / permutation matrix (Lemma 6) ---

// Row of an assignment matrix: `p_var == val` iff `lit`, for each
// `(val, lit)` of `val_lits` (sorted by value, distinct values), and exactly
// one `lit` is true.
struct AssignmentRow {
  int p_var = -1;
  int exo_index = -1;
  std::vector<std::pair<int64_t, int>> val_lits;
};

// Sorts `val_lits` and returns true iff its values are pairwise distinct.
bool SortByValueAndCheckDistinct(
    std::vector<std::pair<int64_t, int>>* val_lits) {
  std::sort(val_lits->begin(), val_lits->end());
  for (int i = 1; i < val_lits->size(); ++i) {
    if ((*val_lits)[i].first == (*val_lits)[i - 1].first) return false;
  }
  return true;
}

// Lemma 6(1a): given `alpha * P + sum_k c_k * b_k == rhs` and an exo whose
// literals cover exactly the `k` Booleans `b_k` (plus at most one extra
// literal of coefficient 0), returns the `(value of P, lit)` pairs implied by
// each literal of the exo being the true one, or `std::nullopt` if some value
// is not an integer or overflows.
std::optional<std::vector<std::pair<int64_t, int>>> TryReadRowValues(
    const LinearValueEqCandidate& cand, absl::Span<const int> exo,
    const absl::flat_hash_map<int, int64_t>& var_coeff) {
  const int k_vars = cand.bool_terms.size();
  if (exo.size() < k_vars || exo.size() > k_vars + 1) return std::nullopt;
  // `base_const = sum_k c_k * b_k` when every exo literal is false: a
  // negated literal `~b_k` being false means `b_k = 1`.
  int matched_vars = 0;
  int64_t base_const = 0;
  for (const int lit : exo) {
    const auto cit = var_coeff.find(PositiveRef(lit));
    if (cit == var_coeff.end()) continue;
    ++matched_vars;
    if (!RefIsPositive(lit)) {
      if (AddOverflows(base_const, cit->second)) return std::nullopt;
      base_const += cit->second;
    }
  }
  if (matched_vars != k_vars) return std::nullopt;

  std::vector<std::pair<int64_t, int>> val_lits;
  val_lits.reserve(exo.size());
  for (const int lit : exo) {
    const auto cit = var_coeff.find(PositiveRef(lit));
    const int64_t c = cit == var_coeff.end() ? 0 : cit->second;
    const int64_t delta = RefIsPositive(lit) ? c : -c;
    if (AddOverflows(base_const, delta)) return std::nullopt;
    const int64_t active_sum = base_const + delta;
    if (SubOverflows(cand.rhs, active_sum)) return std::nullopt;
    const int64_t num = cand.rhs - active_sum;
    // `kint64min % -1` is UB (and its quotient overflows).
    if (num == kint64min && cand.alpha == -1) return std::nullopt;
    if (num % cand.alpha != 0) return std::nullopt;
    val_lits.push_back({num / cand.alpha, lit});
  }
  return val_lits;
}

// Lemma 6(1a): appends one row per `LinearValueEqCandidate` whose first
// Boolean's exos (in index order) contain a matching exo with distinct values.
void CollectRowsFromLinearValueEqs(const PositionalAssignmentRaw& pos_raw,
                                   const LiteralGroupIndex& groups,
                                   std::vector<AssignmentRow>* rows,
                                   absl::flat_hash_set<int>* seen_p_vars) {
  for (const LinearValueEqCandidate& cand : pos_raw.linear_value_eqs) {
    if (seen_p_vars->contains(cand.p_var)) continue;
    const auto it_exo_list = groups.var_to_exos.find(cand.bool_terms[0].first);
    if (it_exo_list == groups.var_to_exos.end()) continue;

    absl::flat_hash_map<int, int64_t> var_coeff;
    for (const auto& [bvar, c] : cand.bool_terms) var_coeff[bvar] = c;

    for (const int ei : it_exo_list->second) {
      std::optional<std::vector<std::pair<int64_t, int>>> val_lits =
          TryReadRowValues(cand, groups.exos[ei], var_coeff);
      if (!val_lits.has_value() || !SortByValueAndCheckDistinct(&*val_lits)) {
        continue;
      }
      seen_p_vars->insert(cand.p_var);
      rows->push_back(AssignmentRow{.p_var = cand.p_var,
                                    .exo_index = ei,
                                    .val_lits = *std::move(val_lits)});
      break;
    }
  }
}

// Lemma 6(1b): for every `p_var` (in increasing order) not yet in a row and
// with at least 2 `[lit] => p_var == val` equalities, appends a row for the
// first exo (in index order) whose literals all have such an equality and
// whose values are distinct.
void CollectRowsFromEnforcedValueEqs(const PositionalAssignmentRaw& pos_raw,
                                     const LiteralGroupIndex& groups,
                                     std::vector<AssignmentRow>* rows,
                                     absl::flat_hash_set<int>* seen_p_vars) {
  absl::btree_map<int, std::vector<std::pair<int, int64_t>>> pvar_lit_vals;
  for (const EnforcedValueEqCandidate& ev : pos_raw.enforced_value_eqs) {
    if (!seen_p_vars->contains(ev.p_var)) {
      pvar_lit_vals[ev.p_var].push_back({ev.lit, ev.val});
    }
  }
  std::vector<int> lits;
  for (const auto& [p_var, lvs] : pvar_lit_vals) {
    if (lvs.size() < 2) continue;
    // Keeps the first value of a duplicated literal.
    const absl::flat_hash_map<int, int64_t> lit_val(lvs.begin(), lvs.end());
    lits.clear();
    for (const auto& [lit, val] : lvs) lits.push_back(lit);
    for (const int ei : groups.ExosTouching(lits)) {
      const std::vector<int>& exo = groups.exos[ei];
      if (exo.size() > lvs.size() || exo.size() < 2) continue;
      bool all_ok = true;
      std::vector<std::pair<int64_t, int>> val_lits;
      val_lits.reserve(exo.size());
      for (const int lit : exo) {
        const auto vit = lit_val.find(lit);
        if (vit == lit_val.end()) {
          all_ok = false;
          break;
        }
        val_lits.push_back({vit->second, lit});
      }
      if (!all_ok || !SortByValueAndCheckDistinct(&val_lits)) continue;
      seen_p_vars->insert(p_var);
      rows->push_back(AssignmentRow{
          .p_var = p_var, .exo_index = ei, .val_lits = std::move(val_lits)});
      break;
    }
  }
}

// Lemma 6(2): links rows `r_1, r_2` iff they share at least one value and, for
// every shared value, their literals are mutually exclusive (`ShareAmo()`),
// then emits `all_diff` on each maximal clique of `m ≥ 3` rows not already
// covered by an existing `all_diff`.
void EmitAssignmentCliques(absl::Span<const AssignmentRow> rows,
                           const LiteralGroupIndex& groups,
                           PresolveContext* context, TimeLimit* time_limit,
                           NoOverlapCoverageIndex* coverage_index,
                           bool* coverage_built,
                           std::vector<CoveredNoOverlapClique>* emitted) {
  // Group `(row_idx, lit)` by value to check column exclusions.
  absl::flat_hash_map<int64_t, std::vector<std::pair<int, int>>> val_to_col;
  for (int ri = 0; ri < rows.size(); ++ri) {
    for (const auto& [v, lit] : rows[ri].val_lits) {
      val_to_col[v].push_back({ri, lit});
    }
  }
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(time_limit, val_to_col.size());
  absl::flat_hash_set<std::pair<int, int>> blocked_pairs;
  absl::flat_hash_set<std::pair<int, int>> shared_val_pairs;
  for (const auto& [v, col] : val_to_col) {
    if (col.size() < 2) continue;
    if (time_limit->LimitReached()) return;
    timer.Advance(static_cast<uint64_t>(col.size()) * col.size());
    for (int i = 0; i < col.size(); ++i) {
      for (int j = i + 1; j < col.size(); ++j) {
        const int r1 = std::min(col[i].first, col[j].first);
        const int r2 = std::max(col[i].first, col[j].first);
        shared_val_pairs.insert({r1, r2});
        if (rows[r1].exo_index == rows[r2].exo_index ||
            !groups.ShareAmo(col[i].second, col[j].second)) {
          blocked_pairs.insert({r1, r2});
        }
      }
    }
  }
  const int num_rows = rows.size();
  std::vector<std::vector<std::pair<int, int>>> adj(num_rows);
  for (const auto& [r1, r2] : shared_val_pairs) {
    if (blocked_pairs.contains({r1, r2})) continue;
    adj[r1].push_back({r2, 0});
    adj[r2].push_back({r1, 0});
  }
  std::vector<int> alive_rows;
  std::vector<bool> alive(num_rows, false);
  for (int ri = 0; ri < num_rows; ++ri) {
    if (adj[ri].size() >= 2) {
      alive[ri] = true;
      alive_rows.push_back(ri);
    }
  }
  if (alive_rows.size() < 3) return;
  EnsureCoverageIndexBuilt(*context, coverage_index, coverage_built);
  const std::vector<std::vector<int>> cliques = FindCliquesInComponent(
      alive_rows, adj, alive, context->params().merge_no_overlap_work_limit(),
      time_limit);
  for (const std::vector<int>& clique : cliques) {
    if (clique.size() < 3) continue;
    std::vector<RecoveredInterval> items;
    items.reserve(clique.size());
    for (const int ri : clique) {
      items.push_back(RecoveredInterval{
          .node_id = ri,
          .node = TaskNode{.var = rows[ri].p_var, .presence_lit = kNoLiteral},
          .offset = 0,
          .size = 1,
      });
    }
    if (!coverage_index->IsUnitMandatoryCliqueCoveredByAllDiff(items)) {
      EmitAllDiffClique(items, coverage_index, context, emitted);
      context->UpdateRuleStats("all_diff: detected from assignment matrix");
    }
  }
}

// Step 6 driver: Part A (Lemma 5) then Part B (Lemma 6).
void DetectPositionalNoOverlapAndAssignmentAllDiff(
    absl::Span<const DirectedPrecedence> precedences,
    const PositionalAssignmentRaw& pos_raw, PresolveContext* context,
    TimeLimit* time_limit, NoOverlapCoverageIndex* coverage_index,
    bool* coverage_built,
    std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  const bool need_pos =
      !pos_raw.slot_chain_edges.empty() && !precedences.empty();
  const bool need_alldiff =
      !pos_raw.linear_value_eqs.empty() || !pos_raw.enforced_value_eqs.empty();
  if (!need_pos && !need_alldiff) return;

  const std::optional<LiteralGroupIndex> groups =
      BuildLiteralGroupIndex(*context, pos_raw);
  if (!groups.has_value()) return;

  if (need_pos && !time_limit->LimitReached()) {
    DetectPositionalNoOverlap(precedences, pos_raw, *groups, context,
                              time_limit, coverage_index, coverage_built,
                              emitted_cliques);
  }

  if (need_alldiff && !time_limit->LimitReached()) {
    std::vector<AssignmentRow> rows;
    absl::flat_hash_set<int> seen_p_vars;
    CollectRowsFromLinearValueEqs(pos_raw, *groups, &rows, &seen_p_vars);
    CollectRowsFromEnforcedValueEqs(pos_raw, *groups, &rows, &seen_p_vars);
    if (rows.size() >= 3 && !time_limit->LimitReached()) {
      EmitAssignmentCliques(rows, *groups, context, time_limit, coverage_index,
                            coverage_built, emitted_cliques);
    }
  }
}

// ============================================================================
// Step 7: Covered big-M removal (Lemma 4)
//
// State entering Step 7: the precedences of Step 1 and the cliques emitted in
// Steps 5 and 6 (`emitted_cliques`), plus existing un-enforced `kNoOverlap` /
// `kAllDiff` constraints.
// State leaving Step 7 (Example 3): every candidate Boolean whose big-M rows
// are covered by a shared clique is removed together with those rows (and its
// clauses in Lemma 4(b)); its value is rebuilt in postsolve from the mapping
// rows, and only a tighter outer box on `u - v` may be added to the model.
// ============================================================================

// Shifts finite endpoints of `dom` by `delta` while preserving `kint64min` and
// `kint64max` infinities cleanly.
Domain ShiftLinearDomainPreservingInfinities(const Domain& dom, int64_t delta) {
  if (dom.IsEmpty() || delta == 0) return dom;
  std::vector<ClosedInterval> shifted;
  shifted.reserve(dom.NumIntervals());
  for (int i = 0; i < dom.NumIntervals(); ++i) {
    int64_t s = dom[i].start;
    if (s != kint64min) {
      if (AddOverflows(s, delta)) {
        if (delta > 0) continue;
        s = kint64min;
      } else {
        s += delta;
      }
    }
    int64_t e = dom[i].end;
    if (e != kint64max) {
      if (AddOverflows(e, delta)) {
        if (delta < 0) continue;
        e = kint64max;
      } else {
        e += delta;
      }
    }
    if (s <= e) shifted.push_back({s, e});
  }
  return Domain::FromIntervals(shifted);
}

// Calls `callback(clique_id, pos_u, pos_v)` for every pair of entries of
// `u_cliques` and `v_cliques` (both sorted by clique id) in the same clique at
// distinct positions.
template <typename Fn>
void ForEachSharedClique(absl::Span<const std::pair<int, int>> u_cliques,
                         absl::Span<const std::pair<int, int>> v_cliques,
                         Fn&& callback) {
  int i = 0;
  int j = 0;
  while (i < u_cliques.size() && j < v_cliques.size()) {
    if (u_cliques[i].first < v_cliques[j].first) {
      ++i;
    } else if (v_cliques[j].first < u_cliques[i].first) {
      ++j;
    } else {
      const int clique_id = u_cliques[i].first;
      int i_end = i + 1;
      while (i_end < u_cliques.size() && u_cliques[i_end].first == clique_id) {
        ++i_end;
      }
      int j_end = j + 1;
      while (j_end < v_cliques.size() && v_cliques[j_end].first == clique_id) {
        ++j_end;
      }
      for (int ii = i; ii < i_end; ++ii) {
        for (int jj = j; jj < j_end; ++jj) {
          if (u_cliques[ii].second == v_cliques[jj].second) continue;
          callback(clique_id, u_cliques[ii].second, v_cliques[jj].second);
        }
      }
      i = i_end;
      j = j_end;
    }
  }
}

// Returns true iff `u` and `v` occupy distinct positions of a common clique.
bool PairSharesClique(absl::Span<const std::pair<int, int>> u_cliques,
                      absl::Span<const std::pair<int, int>> v_cliques) {
  bool shared = false;
  ForEachSharedClique(u_cliques, v_cliques,
                      [&](int, int, int) { shared = true; });
  return shared;
}

// Appends the un-enforced existing `kNoOverlap` (intervals with unit-coeff
// starts and size `≥ 1`) and `kAllDiff` (unit-coeff expressions, as size-1
// items) constraints with at least 2 usable items to `cliques`. Unit-capacity
// `kCumulative` constraints are not appended (they only suppress emission).
void AppendExistingNoOverlapAndAllDiffCliques(
    const PresolveContext& context,
    std::vector<CoveredNoOverlapClique>* cliques) {
  for (const int c : context.ConstraintsOfType(ConstraintProto::kNoOverlap)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    CoveredNoOverlapClique clique;
    clique.items.reserve(ct.no_overlap().intervals_size());
    for (const int interval_idx : ct.no_overlap().intervals()) {
      const std::optional<RecoveredInterval> item =
          ExtractUnitCoeffIntervalItem(context, interval_idx);
      if (item.has_value() && item->size >= 1) {
        clique.items.push_back(*item);
      }
    }
    if (clique.items.size() >= 2) {
      cliques->push_back(std::move(clique));
    }
  }
  for (const int c : context.ConstraintsOfType(ConstraintProto::kAllDiff)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    CoveredNoOverlapClique clique;
    clique.items.reserve(ct.all_diff().exprs_size());
    for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
      if (expr.vars().size() != 1 || expr.coeffs(0) != 1) continue;
      const int var = expr.vars(0);
      DCHECK(RefIsPositive(var));
      clique.items.push_back(RecoveredInterval{
          .node_id = -1,
          .node = TaskNode{.var = var, .presence_lit = kNoLiteral},
          .offset = expr.offset(),
          .size = 1,
      });
    }
    if (clique.items.size() >= 2) {
      cliques->push_back(std::move(clique));
    }
  }
}

// Exact difference summary of a candidate Boolean `b` of Lemma 4: every row
// of `b` is on the pair `(u, v)`, and under guards `G = guards` (sorted,
// possibly empty) they imply `(b = 0) => u - v ∈ dom0` and
// `(b = 1) => u - v ∈ dom1`, both intersected with
// `var_diff_dom = [min(u) - max(v), max(u) - min(v)]`.
struct BigMLinearDiffSummary {
  int u = -1;
  int v = -1;
  Domain var_diff_dom;
  Domain dom0 = Domain::AllValues();
  Domain dom1 = Domain::AllValues();
  absl::InlinedVector<int, 2> guards;
};

// Accumulates into `dom1` (if `is_pos`) or `dom0` the difference domain
// `u - v ∈ D / g` implied by an enforced 2-variable row `g * (u - v) ∈ D`
// (up to sign). Returns false if the row is not a difference or is on another
// pair than the `(*u, *v)` already fixed by previous rows (set on first call).
bool AccumulateLinear2Diff(const LinearConstraintProto& lin, bool is_pos,
                           int* u, int* v, Domain* dom0, Domain* dom1) {
  DCHECK(RefIsPositive(lin.vars(0)) && RefIsPositive(lin.vars(1)));
  const std::optional<NormalizedDifference> diff = NormalizeDifference(
      lin.vars(0), lin.coeffs(0), lin.vars(1), lin.coeffs(1));
  if (!diff.has_value()) return false;
  if (*u == -1) {
    *u = diff->u;
    *v = diff->v;
  } else if (*u != diff->u || *v != diff->v) {
    return false;
  }
  Domain scaled_dom = ReadDomainFromProto(lin);
  if (diff->negated) scaled_dom = scaled_dom.Negation();
  const Domain diff_dom = scaled_dom.InverseMultiplicationBy(diff->g);
  if (is_pos) {
    *dom1 = dom1->IntersectionWith(diff_dom);
  } else {
    *dom0 = dom0->IntersectionWith(diff_dom);
  }
  return true;
}

// Extracts `guards` and polarity `is_pos` of `b_var` from `enforcement_literal`
// of an enforced 2-variable linear row. Returns false if `b_var` is absent or
// duplicated.
bool SplitEnforcementAroundBoolVar(const ConstraintProto& ct, int b_var,
                                   bool* is_pos,
                                   absl::InlinedVector<int, 2>* guards) {
  guards->clear();
  bool found_b = false;
  for (const int enf : ct.enforcement_literal()) {
    if (PositiveRef(enf) == b_var) {
      if (found_b) return false;
      found_b = true;
      *is_pos = RefIsPositive(enf);
    } else {
      guards->push_back(enf);
    }
  }
  if (!found_b) return false;
  std::sort(guards->begin(), guards->end());
  return true;
}

// Intersects the conditional domains `(b = 0) => u - v ∈ dom0` and
// `(b = 1) => u - v ∈ dom1` implied by an un-enforced 3-variable big-M row
// `g * (u - v) + c_b * b ∈ D` (up to sign). Returns false if the row has
// another shape or is on another pair than the `(*u, *v)` already fixed.
bool AccumulateBigMLinear3Diff(const ConstraintProto& ct, int b_var, int* u,
                               int* v, Domain* dom0, Domain* dom1) {
  int pair_vars[2] = {-1, -1};
  int64_t pair_coeffs[2] = {0, 0};
  int pair_count = 0;
  int64_t coeff_b = 0;
  bool found_b = false;
  for (int i = 0; i < 3; ++i) {
    const int var = ct.linear().vars(i);
    DCHECK(RefIsPositive(var));
    const int64_t coeff = ct.linear().coeffs(i);
    if (var == b_var) {
      if (found_b || coeff == 0 || coeff == kint64min) return false;
      found_b = true;
      coeff_b = coeff;
    } else {
      if (pair_count == 2) return false;
      pair_vars[pair_count] = var;
      pair_coeffs[pair_count] = coeff;
      ++pair_count;
    }
  }
  if (!found_b || pair_count != 2) return false;
  const std::optional<NormalizedDifference> diff = NormalizeDifference(
      pair_vars[0], pair_coeffs[0], pair_vars[1], pair_coeffs[1]);
  if (!diff.has_value()) return false;
  if (*u == -1) {
    *u = diff->u;
    *v = diff->v;
  } else if (*u != diff->u || *v != diff->v) {
    return false;
  }
  Domain raw_dom = ReadDomainFromProto(ct.linear());
  if (diff->negated) {
    coeff_b = -coeff_b;
    raw_dom = raw_dom.Negation();
  }
  *dom0 = dom0->IntersectionWith(raw_dom.InverseMultiplicationBy(diff->g));
  *dom1 = dom1->IntersectionWith(
      ShiftLinearDomainPreservingInfinities(raw_dom, -coeff_b)
          .InverseMultiplicationBy(diff->g));
  return true;
}

// Extracts the exact `dom_0`, `dom_1` difference summary for `b_var` across all
// linear constraints `linear_cts` in which it appears (Lemma 4). Either every
// row is an enforced 2-variable row `[G, b or ~b] => ...` sharing the same
// non-empty guard set `G` (Lemma 4(c), `summary->guards = G`), or every row
// is a 1-enforcement `[b or ~b] => ...` row or an un-enforced 3-variable
// big-M row (`summary->guards` empty). Returns false if some row has another
// shape, if the rows are not all on the same pair `(u, v)`, if `(u, v)` is not
// a scheduling pair, or if a polarity of `b` gives an empty domain. Guarded
// summaries are also rejected when one polarity imposes nothing (`dom_0` or
// `dom_1` equals `var_diff_dom`), so Lemma 4(b) never sees a guarded summary.
bool ExtractBigMBoolLinearDiffSummary(const PresolveContext& context, int b_var,
                                      absl::Span<const int> linear_cts,
                                      BigMLinearDiffSummary* summary) {
  if (linear_cts.empty()) return false;
  int u = -1;
  int v = -1;
  Domain dom0 = Domain::AllValues();
  Domain dom1 = Domain::AllValues();
  absl::InlinedVector<int, 2> shared_guards;
  bool expect_guarded = false;
  for (int idx = 0; idx < linear_cts.size(); ++idx) {
    const int c = linear_cts[idx];
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.linear().domain().empty()) {
      return false;
    }
    const int num_vars = ct.linear().vars().size();
    const int num_enfs = ct.enforcement_literal().size();
    if (idx == 0 && num_vars == 2 && num_enfs >= 2) {
      expect_guarded = true;
    }
    if (expect_guarded) {
      if (num_vars != 2 || num_enfs < 2) return false;
      bool is_pos = false;
      absl::InlinedVector<int, 2> row_guards;
      if (!SplitEnforcementAroundBoolVar(ct, b_var, &is_pos, &row_guards)) {
        return false;
      }
      if (idx == 0) {
        shared_guards = std::move(row_guards);
      } else if (row_guards != shared_guards) {
        return false;
      }
      if (!AccumulateLinear2Diff(ct.linear(), is_pos, &u, &v, &dom0, &dom1)) {
        return false;
      }
    } else if (num_vars == 2 && num_enfs == 1) {
      const int enf = ct.enforcement_literal(0);
      if (PositiveRef(enf) != b_var ||
          !AccumulateLinear2Diff(ct.linear(), RefIsPositive(enf), &u, &v, &dom0,
                                 &dom1)) {
        return false;
      }
    } else if (num_vars == 3 && num_enfs == 0) {
      if (!AccumulateBigMLinear3Diff(ct, b_var, &u, &v, &dom0, &dom1)) {
        return false;
      }
    } else {
      return false;
    }
  }

  if (u < 0 || v < 0 || u == b_var || v == b_var) return false;
  for (const int g : shared_guards) {
    if (PositiveRef(g) == u || PositiveRef(g) == v) return false;
  }
  if (!IsSchedulingPair(context, u, v)) return false;
  const int64_t min_diff = CapSub(context.MinOf(u), context.MaxOf(v));
  const int64_t max_diff = CapSub(context.MaxOf(u), context.MinOf(v));
  if (min_diff == kint64min || max_diff == kint64max) return false;
  const Domain var_diff_dom(min_diff, max_diff);
  dom0 = dom0.IntersectionWith(var_diff_dom);
  dom1 = dom1.IntersectionWith(var_diff_dom);
  if (dom0.IsEmpty() || dom1.IsEmpty()) return false;
  if (expect_guarded && (dom0 == var_diff_dom || dom1 == var_diff_dom)) {
    return false;
  }

  summary->u = u;
  summary->v = v;
  summary->var_diff_dom = var_diff_dom;
  summary->dom0 = std::move(dom0);
  summary->dom1 = std::move(dom1);
  summary->guards = std::move(shared_guards);
  return true;
}

// Returns true iff an interval with presence literal `presence_lit` is
// present whenever all `guards` hold: it is mandatory (`kNoLiteral`) or its
// presence literal is one of `guards`. Guard entries equal to `kNoLiteral` are
// ignored.
bool IsPresenceImpliedByGuards(int presence_lit, absl::Span<const int> guards) {
  return presence_lit == kNoLiteral ||
         absl::c_linear_search(guards, presence_lit);
}

// Computes `D_noov` of Lemma 4: the values of `u - v` in `var_diff_dom` left
// by the no-overlap of every shared clique pair `(item_u, item_v)` whose two
// intervals are present whenever `guards` hold (`IsPresenceImpliedByGuards`).
// Returns `(has_shared_clique, D_noov)`, where `has_shared_clique` is false iff
// no such pair exists. Only `(offset, size)` of the items are used here: this
// is the exact excluded interval of each pair.
std::pair<bool, Domain> ComputeNoOverlapDiffDomain(
    const Domain& var_diff_dom,
    absl::Span<const CoveredNoOverlapClique> cliques,
    absl::Span<const std::pair<int, int>> u_cliques,
    absl::Span<const std::pair<int, int>> v_cliques,
    absl::Span<const int> guards) {
  bool has_shared_clique = false;
  Domain d_noov = var_diff_dom;
  ForEachSharedClique(
      u_cliques, v_cliques, [&](int clique_id, int pos_u, int pos_v) {
        const RecoveredInterval& item_u = cliques[clique_id].items[pos_u];
        const RecoveredInterval& item_v = cliques[clique_id].items[pos_v];
        if (!IsPresenceImpliedByGuards(item_u.node.presence_lit, guards) ||
            !IsPresenceImpliedByGuards(item_v.node.presence_lit, guards)) {
          return;
        }
        has_shared_clique = true;
        const int64_t a_cov =
            CapAdd(item_u.size, CapSub(item_u.offset, item_v.offset));
        const int64_t b_cov =
            CapAdd(item_v.size, CapSub(item_v.offset, item_u.offset));
        const int64_t left = CapSub(1, a_cov);
        const int64_t right = CapSub(b_cov, 1);
        if (left <= right) {
          d_noov = d_noov.IntersectionWith(Domain(left, right).Complement());
        }
      });
  return {has_shared_clique, std::move(d_noov)};
}

// Adds the postsolve row `[enfs] => u - v ∈ [min(dom), max(dom)]` to the
// mapping model.
void AddMappingEnforcedDiff(absl::Span<const int> enfs, int u, int v,
                            const Domain& dom, PresolveContext* context) {
  ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
  for (const int enf_lit : enfs) {
    map_ct->add_enforcement_literal(enf_lit);
  }
  LinearConstraintProto* lin = map_ct->mutable_linear();
  lin->add_vars(u);
  lin->add_vars(v);
  lin->add_coeffs(1);
  lin->add_coeffs(-1);
  lin->add_domain(dom.Min());
  lin->add_domain(dom.Max());
}

// Lemma 4(a) / 4(c): removes `b_var` and all its linear rows `ct_indices` if
// both polarities give single-interval difference domains (not both fixed)
// whose union covers `D_noov ∩ outer_box` for the cliques whose intervals are
// present under the guards `G` of the rows. Adds the mapping rows
// `[G, b] => dom_1` then `[G, ~b] => dom_0`, and `[G] => outer_box` when it is
// tighter than `var_diff_dom`.
void TryRemoveCoveredBigMBoolVar(
    int b_var, absl::Span<const int> ct_indices,
    absl::Span<const CoveredNoOverlapClique> cliques,
    absl::Span<const std::vector<std::pair<int, int>>> var_to_clique_pos,
    PresolveContext* context) {
  BigMLinearDiffSummary summary;
  if (!ExtractBigMBoolLinearDiffSummary(*context, b_var, ct_indices,
                                        &summary)) {
    return;
  }
  if (summary.dom0.NumIntervals() != 1 || summary.dom1.NumIntervals() != 1) {
    return;
  }
  // Do not remove an exact 2-value equality `u - v == c0 + (c1 - c0) * b_var`:
  // unlike a big-M inequality, replacing it with an outer box loses the tight
  // linear relation and binary branching variable for `u - v`.
  if (summary.dom0.IsFixed() && summary.dom1.IsFixed()) return;

  const auto [has_shared_clique, d_noov] = ComputeNoOverlapDiffDomain(
      summary.var_diff_dom, cliques, var_to_clique_pos[summary.u],
      var_to_clique_pos[summary.v], summary.guards);
  if (!has_shared_clique) return;

  const Domain d_union = summary.dom0.UnionWith(summary.dom1);
  const Domain outer_box(d_union.Min(), d_union.Max());
  if (!d_noov.IntersectionWith(outer_box).IsIncludedIn(d_union)) return;

  const bool need_lb = d_union.Min() > summary.var_diff_dom.Min();
  const bool need_ub = d_union.Max() < summary.var_diff_dom.Max();

  // Postsolve contract (Lemma 4): mapping rows are replayed in reverse order,
  // and `SetEnforcementLiteralToFalse()` falsifies the *first* unassigned
  // enforcement literal of a violated row. Guards are already fixed at that
  // point, so they must come before `b_var` in the enforcement lists. Push
  // `[G, b] => dom1` first and `[G, ~b] => dom0` second so postsolve checks
  // the latter first when `G` holds: if `u - v ∈ dom0` the row is satisfied
  // and its free enforcement `~b` is fixed to true (`b = 0`); otherwise `~b`
  // is falsified (`b = 1`), and `u - v ∈ dom1` then holds by coverage.
  absl::InlinedVector<int, 3> enfs1(summary.guards.begin(),
                                    summary.guards.end());
  enfs1.push_back(b_var);
  absl::InlinedVector<int, 3> enfs0(summary.guards.begin(),
                                    summary.guards.end());
  enfs0.push_back(NegatedRef(b_var));
  AddMappingEnforcedDiff(enfs1, summary.u, summary.v, summary.dom1, context);
  AddMappingEnforcedDiff(enfs0, summary.u, summary.v, summary.dom0, context);

  for (const int c : ct_indices) {
    context->ClearConstraint(c);
  }
  DCHECK(context->VariableIsNotUsedAnymore(b_var));
  context->MarkVariableAsRemoved(b_var);

  if (need_lb || need_ub) {
    context->AddConstraint([&](ConstraintProto* new_ct) {
      for (const int g : summary.guards) new_ct->add_enforcement_literal(g);
      LinearConstraintProto* lin = new_ct->mutable_linear();
      lin->add_vars(summary.u);
      lin->add_vars(summary.v);
      lin->add_coeffs(1);
      lin->add_coeffs(-1);
      lin->add_domain(need_lb ? d_union.Min() : kint64min);
      lin->add_domain(need_ub ? d_union.Max() : kint64max);
    });
    context->UpdateRuleStats("no_overlap: replaced big-M with outer bound");
  } else {
    context->UpdateRuleStats("no_overlap: removed redundant big-M constraints");
  }
}

// Splits the constraints using `var` into sorted `linear_cts` and sorted
// `clause_cts` (every non-linear constraint). Returns false if `var` is
// unused, or used by the objective, an affine relation or the assumptions
// (negative indices), which all block its removal.
bool CollectSortedVarConstraints(const PresolveContext& context, int var,
                                 std::vector<int>* linear_cts,
                                 std::vector<int>* clause_cts) {
  const absl::flat_hash_set<int>& used_cts = context.VarToConstraints(var);
  if (used_cts.empty()) return false;
  linear_cts->clear();
  clause_cts->clear();
  for (const int c : used_cts) {
    // Negative indices encode kObjectiveConstraint, kAffineRelationConstraint,
    // or kAssumptionsConstraint, which block removal.
    if (c < 0) return false;
    if (context.Constraint(c).constraint_case() == ConstraintProto::kLinear) {
      linear_cts->push_back(c);
    } else {
      clause_cts->push_back(c);
    }
  }
  std::sort(linear_cts->begin(), linear_cts->end());
  std::sort(clause_cts->begin(), clause_cts->end());
  return true;
}

// Presence guards `(g1, g2)` (`kNoLiteral` = ⊤) required for a `(l1 ∨ l2)`
// disjunction clause to be active (Lemma 4(b)).
struct TwoBoolDisjunctionClause {
  int g1 = kNoLiteral;
  int g2 = kNoLiteral;
};

// Verifies every clause in `clause_cts` encodes either `(g1 ∧ g2) => (lit1 ∨
// lit2)` or a mutex on `(lit1, lit2)`, populating `disjunctions`. Returns false
// if `clause_cts` contains unsupported clauses or zero disjunctions.
bool ValidateAndParseTwoBoolClauses(
    const PresolveContext& context, int lit1, int lit2,
    absl::Span<const int> clause_cts,
    std::vector<TwoBoolDisjunctionClause>* disjunctions) {
  DCHECK_NE(PositiveRef(lit1), PositiveRef(lit2));
  disjunctions->clear();
  for (const int c : clause_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.constraint_case() == ConstraintProto::kBoolOr &&
        ct.enforcement_literal().empty()) {
      const auto& lits = ct.bool_or().literals();
      if (lits.size() < 2 || lits.size() > 4) return false;
      bool has1 = false;
      bool has2 = false;
      TwoBoolDisjunctionClause clause;
      for (const int l : lits) {
        if (l == lit1) {
          has1 = true;
        } else if (l == lit2) {
          has2 = true;
        } else {
          const int req = NegatedRef(l);
          if (clause.g1 == kNoLiteral) {
            clause.g1 = req;
          } else if (clause.g2 == kNoLiteral) {
            clause.g2 = req;
          } else {
            return false;
          }
        }
      }
      if (!has1 || !has2) return false;
      disjunctions->push_back(clause);
    } else if (ct.constraint_case() == ConstraintProto::kExactlyOne &&
               ct.enforcement_literal().empty() &&
               ct.exactly_one().literals().size() == 2) {
      const int l0 = ct.exactly_one().literals(0);
      const int l1 = ct.exactly_one().literals(1);
      if (!((l0 == lit1 && l1 == lit2) || (l0 == lit2 && l1 == lit1))) {
        return false;
      }
      disjunctions->push_back(TwoBoolDisjunctionClause{});
    } else if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
               ct.enforcement_literal().empty() &&
               ct.at_most_one().literals().size() == 2) {
      const int l0 = ct.at_most_one().literals(0);
      const int l1 = ct.at_most_one().literals(1);
      if (!((l0 == lit1 && l1 == lit2) || (l0 == lit2 && l1 == lit1))) {
        return false;
      }
    } else if (ct.constraint_case() == ConstraintProto::kBoolAnd &&
               ct.enforcement_literal().size() == 1 &&
               ct.bool_and().literals().size() == 1) {
      const int enf = ct.enforcement_literal(0);
      const int rhs = ct.bool_and().literals(0);
      if ((enf == NegatedRef(lit1) && rhs == lit2) ||
          (enf == NegatedRef(lit2) && rhs == lit1)) {
        disjunctions->push_back(TwoBoolDisjunctionClause{});
      } else if ((enf == lit1 && rhs == NegatedRef(lit2)) ||
                 (enf == lit2 && rhs == NegatedRef(lit1))) {
        // Pairwise mutex between lit1 and lit2.
      } else {
        return false;
      }
    } else {
      return false;
    }
  }
  return !disjunctions->empty();
}

// Extracts candidate literals for `lit2` paired with `lit1` (`var b1`) from
// its first clause constraint (`bool_or`, `exactly_one`, `bool_and`, or
// `at_most_one`).
absl::InlinedVector<int, 4> CollectTwoBoolPartnerCandidates(
    const PresolveContext& context, int first_clause_idx, int b1, int lit1) {
  absl::InlinedVector<int, 4> candidates;
  const ConstraintProto& first_ct = context.Constraint(first_clause_idx);
  if (first_ct.constraint_case() == ConstraintProto::kBoolOr &&
      first_ct.enforcement_literal().empty()) {
    if (first_ct.bool_or().literals().size() >= 2 &&
        first_ct.bool_or().literals().size() <= 4) {
      for (const int l : first_ct.bool_or().literals()) {
        if (PositiveRef(l) != b1) candidates.push_back(l);
      }
    }
    return candidates;
  }
  if ((first_ct.constraint_case() == ConstraintProto::kExactlyOne ||
       first_ct.constraint_case() == ConstraintProto::kAtMostOne) &&
      first_ct.enforcement_literal().empty()) {
    const auto& lits =
        first_ct.constraint_case() == ConstraintProto::kExactlyOne
            ? first_ct.exactly_one().literals()
            : first_ct.at_most_one().literals();
    if (lits.size() == 2) {
      if (lits[0] == lit1) {
        candidates.push_back(lits[1]);
      } else if (lits[1] == lit1) {
        candidates.push_back(lits[0]);
      }
    }
    return candidates;
  }
  if (first_ct.constraint_case() == ConstraintProto::kBoolAnd &&
      first_ct.enforcement_literal().size() == 1 &&
      first_ct.bool_and().literals().size() == 1) {
    const int enf = first_ct.enforcement_literal(0);
    const int rhs = first_ct.bool_and().literals(0);
    if (enf == NegatedRef(lit1)) {
      candidates.push_back(rhs);
    } else if (rhs == lit1) {
      candidates.push_back(NegatedRef(enf));
    } else if (enf == lit1) {
      candidates.push_back(NegatedRef(rhs));
    } else if (rhs == NegatedRef(lit1)) {
      candidates.push_back(enf);
    }
  }
  return candidates;
}

// Verifies every guarded or unguarded clause `(l1 ∨ l2)` in `disjunctions`
// has `D_noov(g1, g2) ∩ outer_box ⊆ d_union` (Lemma 4(b)), where
// `D_noov(g1, g2)` only uses intervals present whenever `g1 ∧ g2` holds.
// Guarded clauses cannot justify an unconditional outer box, so the check
// fails if `need_outer_box` and some clause is guarded. Sets `*has_any_guard`
// iff some clause scanned before returning is guarded.
bool AllDisjunctionClausesCoveredByNoOverlap(
    int u, int v, const Domain& var_diff_dom, const Domain& d_union,
    const Domain& outer_box, bool need_outer_box,
    absl::Span<const TwoBoolDisjunctionClause> disjunctions,
    absl::Span<const CoveredNoOverlapClique> cliques,
    absl::Span<const std::vector<std::pair<int, int>>> var_to_clique_pos,
    bool* has_any_guard) {
  *has_any_guard = false;
  for (const TwoBoolDisjunctionClause& clause : disjunctions) {
    if (clause.g1 != kNoLiteral || clause.g2 != kNoLiteral) {
      *has_any_guard = true;
      if (need_outer_box) return false;
    }
    const int clause_guards[2] = {clause.g1, clause.g2};
    const auto [has_shared, d_noov] =
        ComputeNoOverlapDiffDomain(var_diff_dom, cliques, var_to_clique_pos[u],
                                   var_to_clique_pos[v], clause_guards);
    if (!has_shared ||
        !d_noov.IntersectionWith(outer_box).IsIncludedIn(d_union)) {
      return false;
    }
  }
  return true;
}

// For Lemma 4(b), returns the active literal `l` of `b` (`b` or `~b`) and its
// single-interval domain `dom_l` when the opposite polarity imposes nothing
// beyond `var_diff_dom` and `dom_l` does; returns `std::nullopt` otherwise.
std::optional<std::pair<int, Domain>> ActiveLiteralAndDomain(
    const BigMLinearDiffSummary& summary, int b) {
  if (summary.dom0 == summary.var_diff_dom &&
      summary.dom1 != summary.var_diff_dom &&
      summary.dom1.NumIntervals() == 1) {
    return std::make_pair(b, summary.dom1);
  }
  if (summary.dom1 == summary.var_diff_dom &&
      summary.dom0 != summary.var_diff_dom &&
      summary.dom0.NumIntervals() == 1) {
    return std::make_pair(NegatedRef(b), summary.dom0);
  }
  return std::nullopt;
}

// Applies a validated Lemma 4(b) removal: adds the mapping rows `[l1] => dom1`
// and `[l2] => dom2`, clears every linear and clause row of `b1 = |l1|` and
// `b2 = |l2|`, removes both variables, and adds the unconditional outer box
// `u - v ∈ [min(d_union), max(d_union)]` when `need_lb || need_ub` (only
// allowed when no clause is guarded, see
// `AllDisjunctionClausesCoveredByNoOverlap()`).
void ApplyTwoBoolRemoval(int u, int v, int lit1, const Domain& dom1, int lit2,
                         const Domain& dom2, const Domain& d_union,
                         bool need_lb, bool need_ub,
                         absl::Span<const int> linear_cts1,
                         absl::Span<const int> linear_cts2,
                         absl::Span<const int> clause_cts,
                         PresolveContext* context) {
  AddMappingEnforcedDiff({lit1}, u, v, dom1, context);
  AddMappingEnforcedDiff({lit2}, u, v, dom2, context);
  for (const int c : linear_cts1) context->ClearConstraint(c);
  for (const int c : linear_cts2) context->ClearConstraint(c);
  for (const int c : clause_cts) context->ClearConstraint(c);
  const int b1 = PositiveRef(lit1);
  const int b2 = PositiveRef(lit2);
  DCHECK(context->VariableIsNotUsedAnymore(b1));
  DCHECK(context->VariableIsNotUsedAnymore(b2));
  context->MarkVariableAsRemoved(b1);
  context->MarkVariableAsRemoved(b2);

  if (need_lb || need_ub) {
    context->AddConstraint([&](ConstraintProto* new_ct) {
      LinearConstraintProto* lin = new_ct->mutable_linear();
      lin->add_vars(u);
      lin->add_vars(v);
      lin->add_coeffs(1);
      lin->add_coeffs(-1);
      lin->add_domain(need_lb ? d_union.Min() : kint64min);
      lin->add_domain(need_ub ? d_union.Max() : kint64max);
    });
    context->UpdateRuleStats(
        "no_overlap: replaced 2-bool big-M with outer bound");
  } else {
    context->UpdateRuleStats(
        "no_overlap: removed redundant 2-bool clause disjunction");
  }
}

// Attempts Lemma 4(b) elimination for active Boolean `b1` participating in a
// shared 2-Boolean disjunction clause set `clause_cts` with a partner `b2`
// taken (in order) from the first clause of `clause_cts`. Removes at most one
// pair.
void TryRemoveCoveredTwoBoolClause(
    int b1, absl::Span<const int> linear_cts1, absl::Span<const int> clause_cts,
    const std::vector<bool>& var_in_search_strategy,
    absl::Span<const CoveredNoOverlapClique> cliques,
    absl::Span<const std::vector<std::pair<int, int>>> var_to_clique_pos,
    PresolveContext* context) {
  BigMLinearDiffSummary summary1;
  if (!ExtractBigMBoolLinearDiffSummary(*context, b1, linear_cts1, &summary1)) {
    return;
  }
  const std::optional<std::pair<int, Domain>> active1 =
      ActiveLiteralAndDomain(summary1, b1);
  if (!active1.has_value()) return;
  const auto& [lit1, dom1] = *active1;

  const absl::InlinedVector<int, 4> partner_candidates =
      CollectTwoBoolPartnerCandidates(*context, clause_cts[0], b1, lit1);

  std::vector<int> linear_cts2;
  std::vector<int> clause_cts2;
  std::vector<TwoBoolDisjunctionClause> disjunctions;
  for (const int lit2 : partner_candidates) {
    const int b2 = PositiveRef(lit2);
    if (b2 == b1 || context->VariableIsNotUsedAnymore(b2) ||
        context->IsFixed(b2) || context->DomainOf(b2) != Domain(0, 1) ||
        var_in_search_strategy[b2]) {
      continue;
    }
    if (!ValidateAndParseTwoBoolClauses(*context, lit1, lit2, clause_cts,
                                        &disjunctions)) {
      continue;
    }
    if (!CollectSortedVarConstraints(*context, b2, &linear_cts2,
                                     &clause_cts2) ||
        clause_cts2 != clause_cts) {
      continue;
    }

    BigMLinearDiffSummary summary2;
    if (!ExtractBigMBoolLinearDiffSummary(*context, b2, linear_cts2,
                                          &summary2) ||
        summary2.u != summary1.u || summary2.v != summary1.v) {
      continue;
    }
    // Lemma 4(b) handles unguarded linear rows only: the mapping rows
    // `[l_i] => dom_i` and the clause guards would otherwise ignore the row
    // guards. Guarded summaries never reach this point today (they are
    // rejected when one polarity equals `var_diff_dom`, which
    // `ActiveLiteralAndDomain()` requires), so this check does not change the
    // result; it makes the requirement explicit.
    if (!summary1.guards.empty() || !summary2.guards.empty()) continue;
    const std::optional<std::pair<int, Domain>> active2 =
        ActiveLiteralAndDomain(summary2, b2);
    if (!active2.has_value() || active2->first != lit2) continue;
    const Domain& dom2 = active2->second;
    if (!dom1.IntersectionWith(dom2).IsEmpty()) continue;

    const Domain d_union = dom1.UnionWith(dom2);
    const Domain outer_box(d_union.Min(), d_union.Max());
    const bool need_lb = d_union.Min() > summary1.var_diff_dom.Min();
    const bool need_ub = d_union.Max() < summary1.var_diff_dom.Max();
    bool has_any_guard = false;
    if (!AllDisjunctionClausesCoveredByNoOverlap(
            summary1.u, summary1.v, summary1.var_diff_dom, d_union, outer_box,
            need_lb || need_ub, disjunctions, cliques, var_to_clique_pos,
            &has_any_guard)) {
      continue;
    }
    // A guarded clause makes the check above fail when an outer box is needed.
    DCHECK(!has_any_guard || !(need_lb || need_ub));
    ApplyTwoBoolRemoval(summary1.u, summary1.v, lit1, dom1, lit2, dom2, d_union,
                        need_lb, need_ub, linear_cts1, linear_cts2, clause_cts,
                        context);
    return;
  }
}

// Step 7 driver: collects the Booleans enforcing a precedence on a pair that
// shares a clique (in increasing variable order) and tries Lemma 4(a)/(c)
// (no clause) or Lemma 4(b) (clauses) on each.
void RemoveCoveredBigMConstraints(
    absl::Span<const DirectedPrecedence> precedences,
    absl::Span<const CoveredNoOverlapClique> emitted_cliques,
    PresolveContext* context, TimeLimit* time_limit) {
  std::vector<CoveredNoOverlapClique> cliques(emitted_cliques.begin(),
                                              emitted_cliques.end());
  AppendExistingNoOverlapAndAllDiffCliques(*context, &cliques);
  if (cliques.empty()) return;

  std::vector<std::vector<std::pair<int, int>>> var_to_clique_pos(
      context->NumVariables());
  for (int clique_id = 0; clique_id < cliques.size(); ++clique_id) {
    const auto& items = cliques[clique_id].items;
    for (int pos = 0; pos < items.size(); ++pos) {
      var_to_clique_pos[items[pos].node.var].push_back({clique_id, pos});
    }
  }

  std::vector<int> candidate_bools;
  for (const DirectedPrecedence& prec : precedences) {
    if (PairSharesClique(var_to_clique_pos[prec.u],
                         var_to_clique_pos[prec.v])) {
      candidate_bools.push_back(PositiveRef(prec.enf1));
      if (prec.enf2 != kNoLiteral) {
        candidate_bools.push_back(PositiveRef(prec.enf2));
      }
      if (prec.enf3 != kNoLiteral) {
        candidate_bools.push_back(PositiveRef(prec.enf3));
      }
    }
  }
  gtl::STLSortAndRemoveDuplicates(&candidate_bools);

  const std::vector<bool> var_in_search_strategy =
      MarkSearchStrategyVariables(*context);

  std::vector<int> linear_cts;
  std::vector<int> clause_cts;
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit,
                                              candidate_bools.size());
  for (const int b_var : candidate_bools) {
    if (time_limit->LimitReached()) break;
    if (context->VariableIsNotUsedAnymore(b_var) || context->IsFixed(b_var) ||
        context->DomainOf(b_var) != Domain(0, 1) ||
        var_in_search_strategy[b_var]) {
      continue;
    }
    if (!CollectSortedVarConstraints(*context, b_var, &linear_cts,
                                     &clause_cts)) {
      continue;
    }
    if (clause_cts.empty()) {
      TryRemoveCoveredBigMBoolVar(b_var, linear_cts, cliques, var_to_clique_pos,
                                  context);
    } else {
      TryRemoveCoveredTwoBoolClause(b_var, linear_cts, clause_cts,
                                    var_in_search_strategy, cliques,
                                    var_to_clique_pos, context);
    }
  }
}

// Step 2 setup: flags the enforcement literals that may be clause partners
// (those of 1- and 3-literal precedences) or shared pivots (those of
// 2-literal precedences), indexed by `LiteralToDenseIndex()`.
void FlagPairingEnforcementLiterals(
    absl::Span<const DirectedPrecedence> precedences, int num_vars,
    std::vector<bool>* is_partner_enf, std::vector<bool>* is_shared_enf) {
  is_partner_enf->assign(2 * num_vars, false);
  is_shared_enf->assign(2 * num_vars, false);
  for (const DirectedPrecedence& prec : precedences) {
    DCHECK_NE(prec.enf1, kNoLiteral);
    if (prec.enf2 == kNoLiteral) {
      DCHECK_EQ(prec.enf3, kNoLiteral);
      (*is_partner_enf)[LiteralToDenseIndex(prec.enf1)] = true;
    } else if (prec.enf3 == kNoLiteral) {
      (*is_shared_enf)[LiteralToDenseIndex(prec.enf1)] = true;
      (*is_shared_enf)[LiteralToDenseIndex(prec.enf2)] = true;
    } else {
      (*is_partner_enf)[LiteralToDenseIndex(prec.enf1)] = true;
      (*is_partner_enf)[LiteralToDenseIndex(prec.enf2)] = true;
      (*is_partner_enf)[LiteralToDenseIndex(prec.enf3)] = true;
    }
  }
}

// Steps 3–5 driver. Adds to `disjunctive_edges` the one-sided edges between
// variables that both appear in a two-sided edge, builds the coverage index,
// then runs `DetectNoOverlapFromEdges()` in two layers: Layer 1 on the
// non-unit edges (`a + b ≥ 3`, one-sided included) if one of them is
// two-sided, so longer intervals claim cliques first, then Layer 2 on all
// edges if a unit edge (`a + b == 2`) exists.
void DetectNoOverlapInTwoLayers(
    absl::Span<const DisjunctiveEdge> one_sided_edges,
    std::vector<DisjunctiveEdge>* disjunctive_edges, PresolveContext* context,
    TimeLimit* time_limit, NoOverlapCoverageIndex* coverage_index,
    bool* coverage_built,
    std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  if (!one_sided_edges.empty()) {
    std::vector<bool> in_two_sided(context->NumVariables(), false);
    for (const DisjunctiveEdge& edge : *disjunctive_edges) {
      in_two_sided[edge.u] = true;
      in_two_sided[edge.v] = true;
    }
    for (const DisjunctiveEdge& edge : one_sided_edges) {
      if (in_two_sided[edge.u] && in_two_sided[edge.v]) {
        disjunctive_edges->push_back(edge);
      }
    }
  }
  EnsureCoverageIndexBuilt(*context, coverage_index, coverage_built);

  bool has_unit_edge = false;
  bool has_non_unit_two_sided = false;
  std::vector<DisjunctiveEdge> non_unit_edges;
  non_unit_edges.reserve(disjunctive_edges->size());
  for (const DisjunctiveEdge& edge : *disjunctive_edges) {
    const bool is_one_sided = (edge.a == kint64max || edge.b == kint64max);
    const int64_t sum = is_one_sided ? kint64max : CapAdd(edge.a, edge.b);
    if (sum >= 3) {
      non_unit_edges.push_back(edge);
      if (!is_one_sided) has_non_unit_two_sided = true;
    } else if (sum == 2) {
      has_unit_edge = true;
    }
  }
  if (has_non_unit_two_sided) {
    DetectNoOverlapFromEdges(non_unit_edges, context, time_limit,
                             coverage_index, emitted_cliques);
  }
  if (has_unit_edge && !time_limit->LimitReached()) {
    DetectNoOverlapFromEdges(*disjunctive_edges, context, time_limit,
                             coverage_index, emitted_cliques);
  }
}

}  // namespace

FeasibilityStatus DetectNoOverlapConstraints(PresolveContext* context,
                                             SolverLogger* logger,
                                             TimeLimit* time_limit) {
  if (!context->params().infer_all_diffs()) return kOk;
  if (time_limit->LimitReached()) return kOk;
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger scoped_logger(__FUNCTION__, logger, time_limit);

  // Step 1: Collect directed precedences, un-enforced disjunctions, raw
  // positional / assignment patterns, and 1-hop completion projections.
  std::vector<DisjunctiveEdge> disjunctive_edges;
  std::vector<DisjunctiveEdge> one_sided_edges;
  PositionalAssignmentRaw pos_raw;
  std::vector<DirectedPrecedence> precedences = CollectDirectedPrecedences(
      *context, &disjunctive_edges, &one_sided_edges, &pos_raw, time_limit);
  ProjectCompletionVariablePrecedences(*context, one_sided_edges, &precedences);

  NoOverlapCoverageIndex coverage_index;
  bool coverage_built = false;
  std::vector<CoveredNoOverlapClique> emitted_cliques;

  if ((precedences.empty() && disjunctive_edges.empty()) ||
      time_limit->LimitReached()) {
    if (!time_limit->LimitReached()) {
      DetectPositionalNoOverlapAndAssignmentAllDiff(
          precedences, pos_raw, context, time_limit, &coverage_index,
          &coverage_built, &emitted_cliques);
    }
    return kOk;
  }

  // Step 2: Index clause links, fold complementary 1-literal lags (Lemma
  // 1(1)), pair opposite precedences (Lemma 1(3)), and merge excluded
  // intervals (Lemma 1(2)).
  if (!precedences.empty()) {
    std::vector<bool> is_partner_enf;
    std::vector<bool> is_shared_enf;
    FlagPairingEnforcementLiterals(precedences, context->NumVariables(),
                                   &is_partner_enf, &is_shared_enf);
    const ClauseLinks links =
        CollectClauseLinks(*context, is_partner_enf, is_shared_enf, time_limit);
    if (time_limit->LimitReached()) return kOk;

    std::vector<DisjunctiveEdge> paired_edges =
        PairOppositePrecedencesAndMergeIntervals(precedences, links,
                                                 &one_sided_edges, time_limit);
    if (time_limit->LimitReached()) return kOk;
    disjunctive_edges.insert(disjunctive_edges.end(), paired_edges.begin(),
                             paired_edges.end());
  }

  // Steps 3–5: Orientation + 2-core peeling (Lemma 2), maximal cliques, and
  // shift / size recovery + emission (Lemma 3), in two layers.
  if (!disjunctive_edges.empty() && !time_limit->LimitReached()) {
    DetectNoOverlapInTwoLayers(one_sided_edges, &disjunctive_edges, context,
                               time_limit, &coverage_index, &coverage_built,
                               &emitted_cliques);
  }

  // Step 6: Positional slot chains (Lemma 5) and assignment matrices (Lemma 6).
  if (!time_limit->LimitReached()) {
    DetectPositionalNoOverlapAndAssignmentAllDiff(
        precedences, pos_raw, context, time_limit, &coverage_index,
        &coverage_built, &emitted_cliques);
  }

  // Step 7: Remove covered big-M Booleans and 2-Boolean clause disjunctions
  // (Lemma 4, Example 3) when solution multiplicity, symmetry, and fixed
  // search permit.
  if (!precedences.empty() && !time_limit->LimitReached() &&
      !context->params().keep_all_feasible_solutions_in_presolve() &&
      !context->params().keep_symmetry_in_presolve() &&
      context->params().search_branching() != SatParameters::FIXED_SEARCH) {
    if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
    RemoveCoveredBigMConstraints(precedences, emitted_cliques, context,
                                 time_limit);
  }
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
