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

#include "ortools/sat/cuts.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

// TODO(user): the function ToDouble() does some testing for min/max integer
// value and we don't need that here.
double AsDouble(IntegerValue v) { return static_cast<double>(v.value()); }

// Fills `indices` with the positions of the terms of `cut` that are not simple
// Booleans, i.e. the only terms that can be large-domain negative terms or
// implied-bound slacks. Complementing a term or adjusting its coefficient never
// changes this property, so the result stays valid as long as cut.terms is not
// reordered.
void FillLargeDomainIndices(const CutData& cut, std::vector<int>* indices) {
  indices->clear();
  const int num_terms = cut.terms.size();
  for (int i = 0; i < num_terms; ++i) {
    const CutTerm& term = cut.terms[i];
    if (term.bound_diff > 1 || !term.IsSimple()) indices->push_back(i);
  }
}

// Returns true if `cut` already has a negative non-simple slack term (such as
// -c_i * S_i from an earlier X_i = d_i * (1 - B_i) - S_i implied-bound
// expansion), or if `ib_processor != nullptr` and a negative integer term has a
// cached implied lower bound that PostprocessWithImpliedBound() will decompose
// into -c_i * d_i * B_i - c_i * S_i. Only the terms at `large_domain_indices`
// (see FillLargeDomainIndices()) are inspected.
bool WillHaveNegativeIbSlack(const CutData& cut,
                             absl::Span<const int> large_domain_indices,
                             const ImpliedBoundsProcessor* ib_processor) {
  for (const int i : large_domain_indices) {
    const CutTerm& term = cut.terms[i];
    if (term.coeff >= 0) continue;
    if (!term.IsSimple()) return true;
    if (ib_processor != nullptr && term.bound_diff > 1 &&
        term.cached_implied_lb >= 0) {
      return true;
    }
  }
  return false;
}

// Safely converts a rounded double to an IntegerValue in
// [0, max(0, bound_diff)] without float-to-int64_t overflow UB (at >= 2^63) or
// IEEE-754 upward-rounding drift when bound_diff > 2^53.
IntegerValue ClampRoundedDoubleToBound(double rounded,
                                       IntegerValue bound_diff) {
  if (!(rounded > 0.0) || bound_diff <= 0) return IntegerValue(0);
  // 2^63 is the smallest positive double not representable in signed int64_t.
  constexpr double kTwoPow63 = 9223372036854775808.0;
  if (rounded >= kTwoPow63) return bound_diff;
  return std::min(bound_diff, IntegerValue(static_cast<int64_t>(rounded)));
}

constexpr IntegerValue kSafeActivityCap = kMaxIntegerValue / 4;
constexpr absl::int128 kMaxSafeCutInt128 =
    absl::MakeInt128(int64_t{1} << 61, 0);

// Returns true iff a * b >= rhs in exact integer arithmetic, for a, b >= 0.
bool NonNegativeProdGe(IntegerValue a, IntegerValue b, IntegerValue rhs) {
  DCHECK_GE(a, 0);
  DCHECK_GE(b, 0);
  IntegerValue prod;
  return MulIntoOverflow(a, b, &prod) || prod >= rhs;
}

// Computes the divisor-independent contribution of a single `term` (with
// `mag = |term.coeff| > 0`) to ComputeMaxSafeUnscaledScaling(). Returns false
// if `var_span` alone exceeds `kSafeActivityCap` (in which case even
// scaling = 1 cannot keep the term's activity within `kSafeActivityCap`).
bool ComputeTermUnscaledSafety(const CutData& cut, const CutTerm& term,
                               IntegerValue mag, absl::int128* term_max_mag,
                               absl::int128* term_span,
                               absl::int128* term_var_span) {
  DCHECK_GT(mag, 0);
  if (term.expr_offset.value() == kint64min) return false;
  const int64_t max_expr = cut.SubstitutedInfinityNorm(term).value();
  const int64_t bound_diff = std::max<int64_t>(0, term.bound_diff.value());
  const absl::int128 var_span =
      2 * (absl::int128(bound_diff) + absl::int128(max_expr)) +
      absl::int128(std::abs(term.expr_offset.value()));
  if (var_span > absl::int128(kSafeActivityCap.value())) return false;

  const absl::int128 m(mag.value());
  *term_var_span = var_span;
  // Since m < 2^63 and var_span <= kSafeActivityCap < 2^61, m * var_span <
  // 2^124.
  *term_span = m * var_span;
  absl::int128 max_m = std::max(m, m * absl::int128(max_expr));
  if (term.IsSimple() && bound_diff > 1 &&
      (term.cached_implied_lb >= 0 || term.cached_implied_ub >= 0)) {
    max_m = std::max(max_m, m * absl::int128(bound_diff));
  }
  *term_max_mag = max_m;
  return true;
}

// Precomputes the divisor-independent `terms_max_mag`, `terms_span`
// (`sum |c_i| * var_span_i`), and `terms_var_span` (`sum var_span_i`) of
// `cut.terms` for ComputeMaxSafeUnscaledScaling(). Sets `*terms_span` to
// `kMaxSafeCutInt128 + 1` on overflow.
void ComputeUnscaledSafetyTerms(const CutData& cut, absl::int128* terms_max_mag,
                                absl::int128* terms_span,
                                absl::int128* terms_var_span) {
  *terms_max_mag = 0;
  absl::int128 total_span = 0;
  absl::int128 total_var_span = 0;
  const absl::int128 cap(kSafeActivityCap.value());
  for (const CutTerm& term : cut.terms) {
    if (term.coeff.value() == kint64min) {
      *terms_span = kMaxSafeCutInt128 + 1;
      *terms_var_span = 0;
      return;
    }
    const IntegerValue mag = IntTypeAbs(term.coeff);
    if (mag == 0) continue;
    absl::int128 term_max_mag;
    absl::int128 term_span;
    absl::int128 term_var_span;
    if (!ComputeTermUnscaledSafety(cut, term, mag, &term_max_mag, &term_span,
                                   &term_var_span) ||
        total_span + term_span > kMaxSafeCutInt128 ||
        total_var_span + term_var_span > cap) {
      *terms_span = kMaxSafeCutInt128 + 1;
      *terms_var_span = 0;
      return;
    }
    *terms_max_mag = std::max(*terms_max_mag, term_max_mag);
    total_span += term_span;
    total_var_span += term_var_span;
  }
  *terms_span = total_span;
  *terms_var_span = total_var_span;
}

// Updates cached `(terms_span, terms_var_span)` in O(1) when a single
// `old_term` of `cut` is complemented into `new_term` (`terms_max_mag` is
// invariant under CutTerm::Complement()).
void UpdateUnscaledSafetyTermsForComplement(const CutData& cut,
                                            const CutTerm& old_term,
                                            const CutTerm& new_term,
                                            absl::int128* terms_span,
                                            absl::int128* terms_var_span) {
  if (*terms_span < 0) return;
  if (*terms_span > kMaxSafeCutInt128) {
    // Complementing a term can shrink |expr_offset|; recompute lazily if
    // needed.
    *terms_span = -1;
    return;
  }
  const IntegerValue mag = IntTypeAbs(old_term.coeff);
  if (mag == 0) return;
  absl::int128 old_max_mag;
  absl::int128 old_span;
  absl::int128 old_var_span;
  const bool old_ok = ComputeTermUnscaledSafety(
      cut, old_term, mag, &old_max_mag, &old_span, &old_var_span);
  DCHECK(old_ok);
  DCHECK_LE(old_span, *terms_span);
  DCHECK_LE(old_var_span, *terms_var_span);

  absl::int128 new_max_mag;
  absl::int128 new_span;
  absl::int128 new_var_span;
  if (!ComputeTermUnscaledSafety(cut, new_term, mag, &new_max_mag, &new_span,
                                 &new_var_span)) {
    *terms_span = kMaxSafeCutInt128 + 1;
    *terms_var_span = 0;
    return;
  }
  DCHECK_EQ(old_max_mag, new_max_mag);
  const absl::int128 updated_span = *terms_span - old_span + new_span;
  const absl::int128 updated_var_span =
      *terms_var_span - old_var_span + new_var_span;
  if (updated_span > kMaxSafeCutInt128 ||
      updated_var_span > absl::int128(kSafeActivityCap.value())) {
    *terms_span = kMaxSafeCutInt128 + 1;
    *terms_var_span = 0;
  } else {
    *terms_span = updated_span;
    *terms_var_span = updated_var_span;
  }
}

// Computes the largest safe `max_scaling` (for t = 1 MIR / strengthening
// functions, which satisfy |f(v)| <= |v| and |f(v)| <= (|v| / d + 1) * s when
// f(d) <= s <= d) so that negative implied-bound slacks -c_i * S_i are not
// diluted when `divisor` is large (e.g. c_i * U_i ~ 5e13 under
// mip_scale_for_precision), while keeping all post-f coefficients in exact
// 53-bit IEEE-754 integer range once LP slacks are substituted back by their
// rows (see CutData::SubstitutedInfinityNorm()) and keeping the final cut's
// activity span + |f(rhs)| within `kSafeActivityCap`.
IntegerValue ComputeMaxSafeUnscaledScaling(absl::int128 rhs,
                                           absl::int128 terms_max_mag,
                                           absl::int128 terms_span,
                                           absl::int128 terms_var_span,
                                           IntegerValue divisor) {
  DCHECK_GT(divisor, 0);
  DCHECK_GE(terms_span, 0);
  constexpr int64_t kMaxExactDoubleScaling = int64_t{1} << 51;
  constexpr int64_t kMaxPostFCoeff = int64_t{1} << 52;
  if (terms_span > kMaxSafeCutInt128 || rhs < -kMaxSafeCutInt128 ||
      rhs > kMaxSafeCutInt128) {
    return IntegerValue(1);
  }

  const absl::int128 d128(divisor.value());
  const absl::int128 max_mag = std::max(d128, terms_max_mag);
  const absl::int128 max_multiple = (max_mag + d128 - 1) / d128 + 2;
  if (max_multiple > kMaxPostFCoeff) return IntegerValue(1);
  int64_t safe_scaling = std::min<int64_t>(
      kMaxExactDoubleScaling,
      static_cast<int64_t>(absl::int128(kMaxPostFCoeff) / max_multiple));
  if (safe_scaling <= 1) return IntegerValue(1);

  const absl::int128 cap(kSafeActivityCap.value());
  const absl::int128 abs_rhs = rhs >= 0 ? rhs : -rhs;
  if (abs_rhs + terms_span > cap) {
    // Raw |rhs| + terms_span exceeds kSafeActivityCap, but after dividing by d
    // we still have |f(rhs)| <= (|rhs| / d + 2) * s and
    // sum |f(c_i)| * var_span_i <= (ceil(terms_span / d) + terms_var_span) * s.
    // Note that d * activity_mult > |rhs| + terms_span > cap, so
    // cap / activity_mult < d automatically.
    const absl::int128 rhs_mult = abs_rhs / d128 + 2;
    const absl::int128 terms_mult =
        (terms_span + d128 - 1) / d128 + terms_var_span;
    const absl::int128 activity_mult = rhs_mult + terms_mult;
    if (activity_mult > cap) return IntegerValue(1);
    const absl::int128 activity_scaling = cap / activity_mult;
    if (activity_scaling <= 1) return IntegerValue(1);
    safe_scaling = std::min<int64_t>(
        safe_scaling, static_cast<int64_t>(std::min<absl::int128>(
                          activity_scaling, safe_scaling)));
  }
  return IntegerValue(std::max<int64_t>(1, safe_scaling));
}

IntegerValue ComputeMaxSafeUnscaledScaling(const CutData& cut,
                                           IntegerValue divisor) {
  DCHECK_GT(divisor, 0);
  if (cut.rhs < -kMaxSafeCutInt128 || cut.rhs > kMaxSafeCutInt128) {
    return IntegerValue(1);
  }
  absl::int128 terms_max_mag;
  absl::int128 terms_span;
  absl::int128 terms_var_span;
  ComputeUnscaledSafetyTerms(cut, &terms_max_mag, &terms_span, &terms_var_span);
  return ComputeMaxSafeUnscaledScaling(cut.rhs, terms_max_mag, terms_span,
                                       terms_var_span, divisor);
}

// Returns true if rounding `cut` by `divisor` (with `rhs_remainder` in
// [0, divisor)) using `max_scaling` buckets or `GetFactorT() > 1` would dilute
// a negative implied-bound slack or a large-domain negative term (such as a
// discretized continuous flow/inventory variable or LP row slack) compared to
// exact t = 1 unscaled MIR. Only the terms at `large_domain_indices` (see
// FillLargeDomainIndices()) are inspected. `adjusted_coeffs` (sorted by term
// index) optionally overrides `cut.terms[i]` coefficients during
// GetScaledViolation().
bool NeedsUnscaledRounding(
    const CutData& cut, absl::Span<const int> large_domain_indices,
    IntegerValue divisor, IntegerValue rhs_remainder, IntegerValue max_scaling,
    bool has_neg_ib_slack,
    absl::Span<const std::pair<int, IntegerValue>> adjusted_coeffs = {}) {
  if (has_neg_ib_slack) return true;
  const IntegerValue size = divisor - rhs_remainder;
  const IntegerValue t = GetFactorT(rhs_remainder, divisor);
  if (size <= max_scaling && t <= 1) return false;

  int adj_idx = 0;
  for (const int i : large_domain_indices) {
    const CutTerm& term = cut.terms[i];
    IntegerValue coeff = term.coeff;
    while (adj_idx < adjusted_coeffs.size() &&
           adjusted_coeffs[adj_idx].first < i) {
      ++adj_idx;
    }
    if (adj_idx < adjusted_coeffs.size() &&
        adjusted_coeffs[adj_idx].first == i) {
      coeff = adjusted_coeffs[adj_idx].second;
    }
    if (coeff >= 0 || term.bound_diff <= 1) continue;
    const IntegerValue rem = PositiveRemainder(coeff, divisor);
    if (rem == 0 || rem <= rhs_remainder) continue;
    const IntegerValue neg_rem = divisor - rem;
    if (!NonNegativeProdGe(neg_rem, term.bound_diff, size)) continue;
    if (term.bound_diff <= max_scaling &&
        NonNegativeProdGe(neg_rem, max_scaling, size)) {
      continue;
    }
    if (size > max_scaling || (t > 1 && !NonNegativeProdGe(t, neg_rem, size))) {
      return true;
    }
  }
  return false;
}

// Same as NeedsUnscaledRounding() for flow-cover coefficient strengthening in
// TrySingleNodeFlow(), where all complemented cover / slack terms have
// `term.coeff < 0` against `-positive_rhs`.
bool NeedsUnscaledStrengthening(const CutData& cut,
                                absl::Span<const int> large_domain_indices,
                                IntegerValue positive_rhs,
                                IntegerValue scaled_cap,
                                const ImpliedBoundsProcessor* ib_processor) {
  if (WillHaveNegativeIbSlack(cut, large_domain_indices, ib_processor)) {
    return true;
  }
  if (positive_rhs <= scaled_cap) return false;
  for (const int i : large_domain_indices) {
    const CutTerm& term = cut.terms[i];
    if (term.coeff >= 0 || term.bound_diff <= 1) continue;
    const IntegerValue mag = -term.coeff;
    if (mag >= positive_rhs) continue;
    if (!NonNegativeProdGe(mag, term.bound_diff, positive_rhs)) continue;
    if (term.bound_diff <= scaled_cap &&
        NonNegativeProdGe(mag, scaled_cap, positive_rhs)) {
      continue;
    }
    return true;
  }
  return false;
}

// When bucket scaling or t > 1 would dilute a large-domain negative term (see
// NeedsUnscaledRounding()), returns the number of t = 1 rounding buckets to use
// instead: the exact unscaled `size` when it is safe, or otherwise the largest
// safe scaling from ComputeMaxSafeUnscaledScaling() if it still improves on
// `max_scaling`. Returns 0 when the caller should keep its default scaling.
IntegerValue GetUnscaledOrSafeScaling(absl::int128 rhs,
                                      absl::int128 terms_max_mag,
                                      absl::int128 terms_span,
                                      absl::int128 terms_var_span,
                                      IntegerValue divisor, IntegerValue size,
                                      IntegerValue max_scaling) {
  const IntegerValue safe_scaling = ComputeMaxSafeUnscaledScaling(
      rhs, terms_max_mag, terms_span, terms_var_span, divisor);
  if (size <= safe_scaling) return std::max(IntegerValue(1), size);
  if (safe_scaling <= max_scaling) return IntegerValue(0);
  return safe_scaling;
}

IntegerValue GetUnscaledOrSafeScaling(const CutData& cut, IntegerValue divisor,
                                      IntegerValue size,
                                      IntegerValue max_scaling) {
  const IntegerValue safe_scaling = ComputeMaxSafeUnscaledScaling(cut, divisor);
  if (size <= safe_scaling) return std::max(IntegerValue(1), size);
  if (safe_scaling <= max_scaling) return IntegerValue(0);
  return safe_scaling;
}

}  // namespace

std::string CutTerm::DebugString() const {
  return absl::StrCat("coeff=", coeff.value(), " lp=", lp_value,
                      " range=", bound_diff.value(), " expr=[",
                      expr_coeffs[0].value(), ",", expr_coeffs[1].value(), "]",
                      " * [V", expr_vars[0].value(), ",V", expr_vars[1].value(),
                      "]", " + ", expr_offset.value());
}

std::string CutData::DebugString() const {
  std::string result = absl::StrCat("CutData rhs=", rhs, "\n");
  for (const CutTerm& term : terms) {
    absl::StrAppend(&result, term.DebugString(), "\n");
  }
  return result;
}

void CutTerm::Complement(absl::int128* rhs) {
  // We replace coeff * X by coeff * (X - bound_diff + bound_diff)
  // which gives -coeff * complement(X) + coeff * bound_diff;
  *rhs -= absl::int128(coeff.value()) * absl::int128(bound_diff.value());

  // We keep the same expression variable.
  for (int i = 0; i < 2; ++i) {
    expr_coeffs[i] = -expr_coeffs[i];
  }
  expr_offset = bound_diff - expr_offset;

  // Note that this is not involutive because of floating-point errors. Fix?
  lp_value = static_cast<double>(bound_diff.value()) - lp_value;
  coeff = -coeff;

  // Swap the implied bound info.
  std::swap(cached_implied_lb, cached_implied_ub);
}

void CutTerm::ReplaceExpressionByLiteral(IntegerVariable var) {
  CHECK_EQ(bound_diff, 1);
  expr_coeffs[1] = 0;
  if (VariableIsPositive(var)) {
    expr_vars[0] = var;
    expr_coeffs[0] = 1;
    expr_offset = 0;
  } else {
    expr_vars[0] = PositiveVariable(var);
    expr_coeffs[0] = -1;
    expr_offset = 1;
  }
}

IntegerVariable CutTerm::GetUnderlyingLiteralOrNone() const {
  if (expr_coeffs[1] != 0) return kNoIntegerVariable;
  if (bound_diff != 1) return kNoIntegerVariable;

  if (expr_coeffs[0] > 0) {
    if (expr_coeffs[0] != 1) return kNoIntegerVariable;
    if (expr_offset != 0) return kNoIntegerVariable;
    CHECK(VariableIsPositive(expr_vars[0]));
    return expr_vars[0];
  }

  if (expr_coeffs[0] != -1) return kNoIntegerVariable;
  if (expr_offset != 1) return kNoIntegerVariable;
  CHECK(VariableIsPositive(expr_vars[0]));
  return NegationOf(expr_vars[0]);
}

// To try to minimize the risk of overflow, we switch to the bound closer
// to the lp_value. Since most of our base constraints for cuts are tight,
// hopefully this is not too bad.
bool CutData::AppendOneTerm(IntegerVariable var, IntegerValue coeff,
                            double lp_value, IntegerValue lb, IntegerValue ub) {
  if (coeff == 0) return true;
  const IntegerValue bound_diff = ub - lb;

  // Complement the variable so that it has a positive coefficient.
  const bool complement = coeff < 0;

  // See formula below, the constant term is either coeff * lb or coeff * ub.
  rhs -= absl::int128(coeff.value()) *
         absl::int128(complement ? ub.value() : lb.value());

  // Deal with fixed variables; no need to shift back in this case, we can
  // just remove the term.
  if (bound_diff == 0) return true;

  CutTerm entry;
  entry.expr_vars[0] = var;
  entry.expr_coeffs[1] = 0;
  entry.bound_diff = bound_diff;
  if (complement) {
    // X = -(UB - X) + UB
    entry.expr_coeffs[0] = -IntegerValue(1);
    entry.expr_offset = ub;
    entry.coeff = -coeff;
    entry.lp_value = static_cast<double>(ub.value()) - lp_value;
  } else {
    // C = (X - LB) + LB
    entry.expr_coeffs[0] = IntegerValue(1);
    entry.expr_offset = -lb;
    entry.coeff = coeff;
    entry.lp_value = lp_value - static_cast<double>(lb.value());
  }
  terms.push_back(entry);
  return true;
}

bool CutData::FillFromLinearConstraint(
    const LinearConstraint& base_ct,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    IntegerTrail* integer_trail) {
  rhs = absl::int128(base_ct.ub.value());
  terms.clear();
  first_slack = kNoSlackVariable;
  slack_infinity_norms.clear();
  const int num_terms = base_ct.num_terms;
  for (int i = 0; i < num_terms; ++i) {
    const IntegerVariable var = base_ct.vars[i];
    if (!AppendOneTerm(var, base_ct.coeffs[i], lp_values[base_ct.vars[i]],
                       integer_trail->LevelZeroLowerBound(var),
                       integer_trail->LevelZeroUpperBound(var))) {
      return false;
    }
  }
  return true;
}

bool CutData::FillFromParallelVectors(
    IntegerValue ub, absl::Span<const IntegerVariable> vars,
    absl::Span<const IntegerValue> coeffs, absl::Span<const double> lp_values,
    absl::Span<const IntegerValue> lower_bounds,
    absl::Span<const IntegerValue> upper_bounds) {
  rhs = absl::int128(ub.value());
  terms.clear();
  first_slack = kNoSlackVariable;
  slack_infinity_norms.clear();

  const int size = lp_values.size();
  if (size == 0) return true;

  CHECK_EQ(vars.size(), size);
  CHECK_EQ(coeffs.size(), size);
  CHECK_EQ(lower_bounds.size(), size);
  CHECK_EQ(upper_bounds.size(), size);

  for (int i = 0; i < size; ++i) {
    if (!AppendOneTerm(vars[i], coeffs[i], lp_values[i], lower_bounds[i],
                       upper_bounds[i])) {
      return false;
    }
  }

  return true;
}

IntegerValue CutData::SubstitutedInfinityNorm(const CutTerm& term) const {
  IntegerValue result = IntTypeAbs(term.expr_coeffs[1]);
  const IntegerValue coeff0 = IntTypeAbs(term.expr_coeffs[0]);
  if (coeff0 == 0) return result;
  if (term.expr_vars[0] >= first_slack) {
    const int index = (term.expr_vars[0] - first_slack).value() / 2;
    DCHECK_LT(index, slack_infinity_norms.size());
    IntegerValue prod;
    if (MulIntoOverflow(coeff0, slack_infinity_norms[index], &prod)) {
      return IntegerValue(kint64max);
    }
    return std::max(result, prod);
  }
  return std::max(result, coeff0);
}

void CutData::ComplementForPositiveCoefficients() {
  for (CutTerm& term : terms) {
    if (term.coeff >= 0) continue;
    term.Complement(&rhs);
  }
}

void CutData::ComplementForSmallerLpValues() {
  for (CutTerm& term : terms) {
    if (term.lp_value <= term.LpDistToMaxValue()) continue;
    term.Complement(&rhs);
  }
}

bool CutData::AllCoefficientsArePositive() const {
  for (const CutTerm& term : terms) {
    if (term.coeff < 0) return false;
  }
  return true;
}

void CutData::RemoveZeroTerms() {
  int new_size = 0;
  for (const CutTerm& term : terms) {
    if (term.coeff == 0) continue;
    terms[new_size++] = term;
  }
  terms.resize(new_size);
}

void CutData::SortRelevantEntries() {
  num_relevant_entries = 0;
  max_magnitude = 0;
  for (CutTerm& entry : terms) {
    max_magnitude = std::max(max_magnitude, IntTypeAbs(entry.coeff));
    if (entry.HasRelevantLpValue()) {
      std::swap(terms[num_relevant_entries], entry);
      ++num_relevant_entries;
    }
  }

  // Sort by larger lp_value first.
  std::sort(terms.begin(), terms.begin() + num_relevant_entries,
            [](const CutTerm& a, const CutTerm& b) {
              return a.lp_value > b.lp_value;
            });
}

double CutData::ComputeViolation() const {
  double violation = -static_cast<double>(rhs);
  for (const CutTerm& term : terms) {
    violation += term.lp_value * static_cast<double>(term.coeff.value());
  }
  return violation;
}

double CutData::ComputeEfficacy() const {
  double violation = -static_cast<double>(rhs);
  double norm = 0.0;
  for (const CutTerm& term : terms) {
    const double coeff = static_cast<double>(term.coeff.value());
    violation += term.lp_value * coeff;
    norm += coeff * coeff;
  }
  return norm == 0.0 ? 0.0 : violation / std::sqrt(norm);
}

// We can only merge the terms if term.coeff + old_coeff does not overflow.
//
// If we cannot merge the terms, we will keep them separate. The produced cut
// will be less strong, but can still be used.
bool CutDataBuilder::MergeIfPossible(CutTerm& to_add, CutTerm& target) {
  DCHECK_EQ(to_add.expr_vars[0], target.expr_vars[0]);
  DCHECK_EQ(to_add.expr_coeffs[0], target.expr_coeffs[0]);

  if (!AddTo(to_add.coeff, &target.coeff)) {
    return false;
  }

  to_add.coeff = 0;  // Clear since we merge it.
  return true;
}

// We only deal with coeff * Bool or coeff * (1 - Bool)
//
// TODO(user): Because of merges, we might have entries with a coefficient of
// zero that are not useful. Remove them?
int CutDataBuilder::AddOrMergeBooleanTerms(absl::Span<CutTerm> new_terms,
                                           CutData* cut) {
  if (new_terms.empty()) return 0;

  bool_index_.clear();
  secondary_bool_index_.clear();
  int num_merges = 0;

  // Fill the maps.
  int i = 0;
  for (CutTerm& term : new_terms) {
    const IntegerVariable var = term.expr_vars[0];
    auto& map = term.expr_coeffs[0] > 0 ? bool_index_ : secondary_bool_index_;
    const auto [it, inserted] = map.insert({var, i});
    if (!inserted) {
      if (MergeIfPossible(term, new_terms[it->second])) {
        ++num_merges;
      }
    }
    ++i;
  }

  // Loop over the cut now. Note that we loop with indices as we might add new
  // terms in the middle of the loop.
  for (CutTerm& term : cut->terms) {
    if (term.bound_diff != 1) continue;
    if (!term.IsSimple()) continue;

    const IntegerVariable var = term.expr_vars[0];
    auto& map = term.expr_coeffs[0] > 0 ? bool_index_ : secondary_bool_index_;
    auto it = map.find(var);
    if (it == map.end()) continue;

    // We found a match, try to merge the map entry into the cut.
    // Note that we don't waste time erasing this entry from the map since
    // we should have no duplicates in the original cut.
    if (MergeIfPossible(new_terms[it->second], term)) {
      ++num_merges;
    }
  }

  // Finally add the terms we couldn't merge.
  for (const CutTerm& term : new_terms) {
    if (term.coeff == 0) continue;
    cut->terms.push_back(term);
  }

  return num_merges;
}

// TODO(user): Divide by gcd first to avoid possible overflow in the
// conversion? It is however unlikely given that our coeffs should be small.
[[deprecated("Only used in tests, this will be removed.")]]
bool CutDataBuilder::ConvertToLinearConstraint(const CutData& cut,
                                               LinearConstraint* output) {
  tmp_map_.clear();
  if (cut.rhs > absl::int128(kint64max) || cut.rhs <= absl::int128(kint64min)) {
    return false;
  }
  IntegerValue new_rhs = static_cast<int64_t>(cut.rhs);
  for (const CutTerm& term : cut.terms) {
    for (int i = 0; i < 2; ++i) {
      if (term.expr_coeffs[i] == 0) continue;
      if (!AddProductTo(term.coeff, term.expr_coeffs[i],
                        &tmp_map_[term.expr_vars[i]])) {
        return false;
      }
    }
    if (!AddProductTo(-term.coeff, term.expr_offset, &new_rhs)) {
      return false;
    }
  }

  output->lb = kMinIntegerValue;
  output->ub = new_rhs;
  output->resize(tmp_map_.size());
  int new_size = 0;
  for (const auto [var, coeff] : tmp_map_) {
    if (coeff == 0) continue;
    output->vars[new_size] = var;
    output->coeffs[new_size] = coeff;
    ++new_size;
  }
  output->resize(new_size);
  DivideByGCD(output);
  return true;
}

namespace {

// Minimum amount of violation of the cut constraint by the solution. This
// is needed to avoid numerical issues and adding cuts with minor effect.
const double kMinCutViolation = 1e-4;

// Largest |coeff| for which f(coeff), GetBumpedCoeff(), and ApplyGubLifting()
// stay strictly within int64_t bounds without checking inside f().
IntegerValue MaxSafeCoeffForFunction(IntegerValue divisor,
                                     IntegerValue f_divisor) {
  DCHECK_GT(divisor, 0);
  const int64_t denom = std::max<int64_t>(1, IntTypeAbs(f_divisor).value());
  const int64_t max_quotient_plus_one =
      (kMaxIntegerValue.value() / 4) / denom - 2;
  if (max_quotient_plus_one <= 0) return IntegerValue(0);
  if (max_quotient_plus_one > kint64max / divisor.value()) {
    return IntegerValue(kint64max);
  }
  return IntegerValue(max_quotient_plus_one * divisor.value() - 1);
}

bool CanApplyToInt128Safely(IntegerValue divisor, IntegerValue f_divisor,
                            absl::int128 value) {
  if (value >= -absl::int128(kint64max) && value <= absl::int128(kint64max)) {
    return true;
  }
  if (value < -kMaxSafeCutInt128 || value > kMaxSafeCutInt128) return false;
  if (f_divisor <= divisor) return true;
  const absl::int128 abs_val = value >= 0 ? value : -value;
  const absl::int128 max_q = abs_val / absl::int128(divisor.value()) + 2;
  return max_q <= kMaxSafeCutInt128 / absl::int128(f_divisor.value());
}

IntegerValue PositiveRemainder(absl::int128 dividend,
                               IntegerValue positive_divisor) {
  DCHECK_GT(positive_divisor, 0);
  const IntegerValue m =
      static_cast<int64_t>(dividend % absl::int128(positive_divisor.value()));
  return m < 0 ? m + positive_divisor : m;
}

// We use the fact that f(k * divisor + rest) = k * f(divisor) + f(rest)
absl::int128 ApplyToInt128(const std::function<IntegerValue(IntegerValue)>& f,
                           IntegerValue divisor, absl::int128 value) {
  const IntegerValue rest = PositiveRemainder(value, divisor);
  const absl::int128 k =
      (value - absl::int128(rest.value())) / absl::int128(divisor.value());
  const absl::int128 result =
      k * absl::int128(f(divisor).value()) + absl::int128(f(rest).value());
  return result;
}

// Apply f() to the cut with a potential improvement for one Boolean:
//
// If we have a Boolean X, and a cut: terms + a * X <= b;
// By setting X to true or false, we have two inequalities:
//   terms <= b      if X == 0
//   terms <= b - a  if X == 1
// We can apply f to both inequalities and recombine:
//   f(terms) <= f(b) * (1 - X) + f(b - a) * X
// Which changes the final coeff of X from f(a) to [f(b) - f(b - a)].
// This can only improve the cut since f(b) >= f(b - a) + f(a)
IntegerValue GetBumpedCoeff(const std::function<IntegerValue(IntegerValue)>& f,
                            const IntegerValue divisor,
                            const IntegerValue f_divisor,
                            const IntegerValue remainder,
                            const IntegerValue f_remainder,
                            const IntegerValue coeff) {
  if (coeff >= 0) return f_remainder - f(remainder - coeff);
  IntegerValue k = -(coeff / divisor);
  IntegerValue rest = (remainder - divisor) - coeff % divisor;
  if (rest >= 0) {
    ++k;
  } else {
    rest += divisor;
  }
  return f_remainder - k * f_divisor - f(rest);
}

}  // namespace

int ZeroLossCoefficientAdjuster::Adjust(
    IntegerValue divisor, IntegerValue factor_t, IntegerValue max_scaling,
    CutData* cut, std::function<IntegerValue(IntegerValue)>* f) {
  const IntegerValue rhs_remainder = PositiveRemainder(cut->rhs, divisor);
  const IntegerValue max_rem_cap =
      rhs_remainder + (divisor - 1 - factor_t * rhs_remainder) / (2 * factor_t);
  if (max_rem_cap <= rhs_remainder) return 0;

  bool has_adjustable_neg = false;
  IntegerValue sum_active_neg_prod(0);
  for (const CutTerm& entry : cut->terms) {
    DCHECK_GE(entry.bound_diff, 0);
    if (entry.coeff >= 0) continue;
    const IntegerValue remainder = PositiveRemainder(entry.coeff, divisor);
    if (remainder == 0) continue;
    has_adjustable_neg = true;
    if (entry.lp_value > 1e-6) {
      const IntegerValue prod = CapProdI(divisor - remainder, entry.bound_diff);
      sum_active_neg_prod = CapAddI(sum_active_neg_prod, prod);
    }
  }
  if (!has_adjustable_neg) return 0;

  // Returns the largest rhs remainder in [rhs_remainder, max_rem_cap] for
  // which the rebuilt rounding function agrees with *f on the divisor and on
  // the remainders of all terms with a non-zero LP value (optionally ignoring
  // negative terms, which we are about to adjust anyway).
  const IntegerValue f_divisor = (*f)(divisor);
  const auto find_max_zero_loss_rem = [&](bool protect_negative_terms) {
    remainders_.clear();
    for (const CutTerm& entry : cut->terms) {
      if (entry.lp_value <= 1e-6) continue;
      if (!protect_negative_terms && entry.coeff < 0) continue;
      const IntegerValue r = PositiveRemainder(entry.coeff, divisor);
      if (r > 0) remainders_.push_back(r);
    }
    gtl::STLSortAndRemoveDuplicates(&remainders_);
    best_rs_.clear();
    for (const IntegerValue r : remainders_) {
      best_rs_.push_back((*f)(r));
    }

    const auto preserves_f = [&](IntegerValue rem) {
      const auto g =
          GetSuperAdditiveRoundingFunction(rem, divisor, factor_t, max_scaling);
      if (g(divisor) != f_divisor) return false;
      for (int i = 0; i < remainders_.size(); ++i) {
        if (g(remainders_[i]) != best_rs_[i]) return false;
      }
      return true;
    };

    if (!preserves_f(rhs_remainder + 1)) return rhs_remainder;
    if (preserves_f(max_rem_cap)) return max_rem_cap;
    IntegerValue low = rhs_remainder + 1;
    IntegerValue high = max_rem_cap;
    while (high - low > 1) {
      const IntegerValue mid = low + (high - low) / 2;
      if (preserves_f(mid)) {
        low = mid;
      } else {
        high = mid;
      }
    }
    return low;
  };

  IntegerValue slack_budget =
      find_max_zero_loss_rem(/*protect_negative_terms=*/false) - rhs_remainder;
  const bool adjust_all_active_neg = sum_active_neg_prod <= slack_budget;
  if (!adjust_all_active_neg && slack_budget > 0) {
    slack_budget =
        find_max_zero_loss_rem(/*protect_negative_terms=*/true) - rhs_remainder;
  }
  if (slack_budget <= 0) return 0;

  adjusts_.clear();
  const int num_terms = cut->terms.size();
  for (int i = 0; i < num_terms; ++i) {
    const CutTerm& entry = cut->terms[i];
    if (entry.coeff >= 0) continue;
    const IntegerValue remainder = PositiveRemainder(entry.coeff, divisor);
    if (remainder == 0) continue;
    const IntegerValue prod = CapProdI(divisor - remainder, entry.bound_diff);
    if (prod <= slack_budget) adjusts_.push_back({i, prod});
  }
  if (adjusts_.empty()) return 0;

  // Adjust the cheapest terms first (and when everything active fits, the
  // active ones first) so that the budget benefits as many terms as possible.
  std::sort(
      adjusts_.begin(), adjusts_.end(),
      [cut, adjust_all_active_neg](const std::pair<int, IntegerValue>& a,
                                   const std::pair<int, IntegerValue>& b) {
        if (adjust_all_active_neg) {
          const bool active_a = cut->terms[a.first].lp_value > 1e-6;
          const bool active_b = cut->terms[b.first].lp_value > 1e-6;
          if (active_a != active_b) return active_a;
        }
        if (a.second != b.second) return a.second < b.second;
        const double lp_a = cut->terms[a.first].lp_value;
        const double lp_b = cut->terms[b.first].lp_value;
        if (lp_a != lp_b) return lp_a > lp_b;
        return a.first < b.first;
      });
  int num_adjusts = 0;
  for (const auto [index, prod] : adjusts_) {
    if (prod > slack_budget) break;
    slack_budget -= prod;
    ++num_adjusts;
    CutTerm& entry = cut->terms[index];
    entry.coeff += divisor - PositiveRemainder(entry.coeff, divisor);
    cut->rhs += absl::int128(prod.value());
  }
  if (num_adjusts > 0) {
    *f = GetSuperAdditiveRoundingFunction(PositiveRemainder(cut->rhs, divisor),
                                          divisor, factor_t, max_scaling);
  }
  return num_adjusts;
}

GUBHelper::~GUBHelper() {
  if (!VLOG_IS_ON(1)) return;
  if (shared_stats_ == nullptr) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"gub/num_improvements", num_improvements_});
  stats.push_back({"gub/num_duplicates", num_duplicates_});
  stats.push_back({"gub/num_both_complements", num_both_complements_});
  shared_stats_->AddStats(stats);
}

void GUBHelper::ExtractAndSortAmoLiterals(const CutData& cut) {
  {
    DeterministicTimer2<{.scale1 = 1.7e-07, .scale2 = 2.1e-08}> timer(
        time_limit_);
    literals_.clear();
    amo_count_.clear();

    // Recover the LiteralIndex corresponding to the simple Boolean terms.
    const int num_terms = cut.terms.size();
    const int limit = integer_encoder_->NumVariables();
    uint64_t stage2_work = 0;
    uint64_t stage3_work = 0;
    for (int i = 0; i < num_terms; ++i) {
      const CutTerm& entry = cut.terms[i];
      if (entry.bound_diff != 1) continue;
      if (!entry.IsSimple()) continue;
      if (!VariableIsPositive(entry.expr_vars[0])) continue;
      if (entry.expr_vars[0] >= limit) continue;
      if (integer_trail_->LevelZeroLowerBound(entry.expr_vars[0]) != 0)
        continue;
      if (integer_trail_->LevelZeroUpperBound(entry.expr_vars[0]) != 1)
        continue;

      bool complemented;
      if (entry.expr_offset == 0 && entry.expr_coeffs[0] == 1) {
        complemented = false;
      } else if (entry.expr_offset == 1 && entry.expr_coeffs[0] == -1) {
        complemented = true;
      } else {
        continue;
      }
      ++stage2_work;

      // TODO(user): Make this faster by keeping a vector in
      // integer_encoder_.
      const LiteralIndex literal_index = integer_encoder_->GetAssociatedLiteral(
          IntegerLiteral::GreaterOrEqual(entry.expr_vars[0], 1));
      if (literal_index != -1) {
        const Literal literal(literal_index);
        absl::Span<const int> indices =
            implications_->AtMostOneIndices(literal);
        if (!indices.empty() ||
            (complemented &&
             !implications_->AtMostOneIndices(literal.Negated()).empty())) {
          literals_.push_back({i, literal, initial_coeffs_[i], complemented});
          if (!complemented) {
            // Because we mainly lift uncomplemented terms in an AMO with one
            // complemented term, as a heuristic we only count the
            // uncomplemented entries in each AMO.
            stage3_work += indices.size();
            for (const int index : indices) amo_count_[index]++;
          }
        }
      }
    }
    timer.Advance(stage2_work, stage3_work);
  }

  // Sort complemented literals first, then by decreasing coefficient magnitude.
  std::sort(literals_.begin(), literals_.end(),
            [](const LiteralInCut a, LiteralInCut b) {
              if (a.complemented != b.complemented) return a.complemented;
              return IntTypeAbs(a.original_coeff) >
                     IntTypeAbs(b.original_coeff);
            });

  // Corner case where sometimes we have a term and its complement.
  // Ideally they should be merged as it should be always beneficial to do
  // so ? Add a step for this.
  already_seen_.clear();
  int new_size = 0;
  for (const LiteralInCut& curr : literals_) {
    if (!already_seen_.insert(curr.literal).second) {
      ++num_duplicates_;
      continue;
    }
    literals_[new_size++] = curr;
  }
  literals_.resize(new_size);
}

void GUBHelper::ApplyGubLifting(
    const std::function<IntegerValue(IntegerValue)>& f,
    const IntegerValue divisor, const IntegerValue f_divisor,
    absl::int128* original_rhs, CutData* cut) {
  // Partition the literals into AMOs.
  // The index is the one of the "representative", i.e. the first literal.
  //
  // The idea is that if X + Y <= 1, then in the cut, we can complement both
  // into 1 - (C = 1 - X + Y) and apply the cut on this formula since C >= 0.
  // This is better than complementing both individually, or complementing
  // just one. Note that if the coeff of X and Y are different, we can lower
  // the higher one to try to apply this too.
  //
  // TODO(user): If a literal can go into more than one amo, choose in a wiser
  // way :)
  {
    DeterministicTimer2<{.scale1 = 1.2e-07, .scale2 = 2.8e-08}> timer(
        time_limit_);
    const int num_literals = literals_.size();
    uint64_t inner_iters = 0;
    for (int i = 0; i < num_literals; ++i) {
      int best = -1;
      int64_t best_sum = 0;
      bool was_lifted = false;
      LiteralInCut& curr = literals_[i];

      const IntegerValue uncomplemented_coeff =
          curr.complemented ? -curr.original_coeff : curr.original_coeff;
      const IntegerValue x_d = uncomplemented_coeff / divisor;
      const IntegerValue x_r = uncomplemented_coeff % divisor;
      for (const int amo_index :
           implications_->AtMostOneIndices(curr.literal)) {
        ++inner_iters;
        const int64_t count_or_index = amo_count_[amo_index];

        // Tricky/Optim: we use negative amo_count_ to indicate if this amo was
        // already used and encode the index as -1 -count_or_index.
        if (count_or_index < 0) {
          // We have a potential simplification!
          const int rep_index_in_literals = -count_or_index - 1;
          CHECK_LT(rep_index_in_literals, i);
          LiteralInCut& rep = literals_[rep_index_in_literals];
          DCHECK(rep.complemented);

          // We can split the uncomplemented term in "two": one goes with the
          // at-most-one in the term that is complemented, the rest gets through
          // f() normally.
          //
          // So this replaces f(b) with -f(-a) + f(b - a), which is always
          // beneficial by super-additivity. To avoid overflow when computing
          // f(b - a), we use f(k * divisor + rest) = k * f(divisor) + f(rest).
          const IntegerValue f_rep = cut->terms[rep.index].coeff;
          IntegerValue y_d = rep.original_coeff / divisor;
          IntegerValue y_r = rep.original_coeff % divisor;
          // We never want to apply f() outside [-divisor, divisor].
          if (x_r > 0 && y_r > 0) {
            y_r -= divisor;
            y_d += 1;
          } else if (x_r < 0 && y_r < 0) {
            y_r += divisor;
            y_d -= 1;
          }
          const IntegerValue new_coeff =
              -f_rep + (x_d + y_d) * f_divisor + f(x_r + y_r);

          if (!curr.complemented) {
            // Note that it is okay if we already lifted this term, we can
            // lift it further by selecting a different at-most-one.
            if (new_coeff > cut->terms[curr.index].coeff) {
              was_lifted = true;
              rep.can_bump = false;
              used_in_gub_[rep.index] = true;
              used_in_gub_[curr.index] = true;
              ++last_stats_.num_gubs;
              ++num_improvements_;
              cut->terms[curr.index].coeff = new_coeff;  // Lifting
              curr.original_coeff = x_r + y_r;
              curr.lifted_amo = amo_index;
            }
          } else if (rep.original_coeff < 0 && uncomplemented_coeff > 0) {
            // Both rep (1 - X) and curr (1 - Y) are complemented in the same
            // AMO (X + Y <= 1) with pre-rounded terms -a(1 - X) - b(1 - Y) <=
            // rhs (a, b > 0). We can uncomplement Y back to +b*Y (shifting
            // original_rhs by +b) and GUB-lift Y with X:
            //   -a(1 - X - Y) + (b - a)Y <= rhs + b
            // Applying f() gives:
            //   f(-a)(1 - X) + (-f(-a) + f(b - a))Y <= f(rhs + b).
            ++num_both_complements_;
            const absl::int128 new_original_rhs =
                *original_rhs + absl::int128(uncomplemented_coeff.value());
            if (!CanApplyToInt128Safely(divisor, f_divisor, new_original_rhs)) {
              continue;
            }
            const absl::int128 new_cut_rhs =
                ApplyToInt128(f, divisor, new_original_rhs);
            const IntegerValue delta_rhs(
                static_cast<int64_t>(cut->rhs - new_cut_rhs));
            CutTerm& term = cut->terms[curr.index];
            const IntegerValue gain_at_y0 = delta_rhs - term.coeff;
            const IntegerValue gain_at_y1 = delta_rhs + new_coeff;
            DCHECK_GE(gain_at_y0, 0);
            if (gain_at_y1 >= 0 && (gain_at_y0 > 0 || gain_at_y1 > 0)) {
              absl::int128 unused_rhs = 0;
              term.Complement(&unused_rhs);
              term.coeff = new_coeff;
              *original_rhs = new_original_rhs;
              cut->rhs = new_cut_rhs;
              curr.complemented = false;
              curr.original_coeff = x_r + y_r;
              curr.lifted_amo = amo_index;
              rep.can_bump = false;
              used_in_gub_[rep.index] = true;
              used_in_gub_[curr.index] = true;
              was_lifted = true;
              ++last_stats_.num_gubs;
              ++num_improvements_;
              break;
            }
          }
        } else {
          if (count_or_index > best_sum) {
            best_sum = count_or_index;
            best = amo_index;
          }
        }
      }
      if (was_lifted) continue;

      // Select a new AMO for this term.
      // All future terms will try "lifting" with this entry on that AMO.
      if (curr.complemented && best != -1) {
        amo_count_[best] = -i - 1;
      }
    }
    timer.Advance(num_literals, inner_iters);
  }
}

void GUBHelper::ApplyBump(const std::function<IntegerValue(IntegerValue)>& f,
                          const IntegerValue divisor,
                          const IntegerValue f_divisor,
                          const absl::int128 original_rhs, CutData* cut) {
  DeterministicTimer<{.scale = 5.9e-08}> timer(time_limit_, cut->terms.size());
  // Bump all Booleans in one AMO simultaneously, or a single Boolean term.
  const IntegerValue remainder = PositiveRemainder(original_rhs, divisor);
  const IntegerValue f_remainder = f(remainder);
  amo_score_.clear();
  int best_amo = -1;
  double best_score = 0.0;
  for (LiteralInCut& curr : literals_) {
    if (!curr.can_bump) continue;
    const IntegerValue gain = GetBumpedCoeff(f, divisor, f_divisor, remainder,
                                             f_remainder, curr.original_coeff) -
                              f(curr.original_coeff);
    if (gain <= 0) {
      curr.can_bump = false;
      continue;
    }

    curr.bumped_coeff = cut->terms[curr.index].coeff + gain;
    const double score =
        ToDouble(gain) * (cut->terms[curr.index].lp_value + 1e-9);
    if (curr.lifted_amo != -1) {
      const double new_score = (amo_score_[curr.lifted_amo] += score);
      if (new_score > best_score) {
        best_score = new_score;
        best_amo = curr.lifted_amo;
      }
      continue;
    }
    const Literal cut_literal =
        curr.complemented ? curr.literal.Negated() : curr.literal;
    for (const int amo_index : implications_->AtMostOneIndices(cut_literal)) {
      const double new_score = (amo_score_[amo_index] += score);
      if (new_score > best_score) {
        best_score = new_score;
        best_amo = amo_index;
      }
    }
  }

  // See if a single bump outside AMO is better.
  int bump_index = -1;
  IntegerValue bump_coeff = 0;
  const int num_terms = cut->terms.size();
  for (int i = 0; i < num_terms; ++i) {
    const CutTerm& entry = cut->terms[i];
    if (entry.bound_diff != 1 || used_in_gub_[i]) continue;
    const IntegerValue alternative = GetBumpedCoeff(
        f, divisor, f_divisor, remainder, f_remainder, initial_coeffs_[i]);
    if (alternative > entry.coeff) {
      const double score = ToDouble(alternative - entry.coeff) * entry.lp_value;
      if (score > best_score) {
        best_score = score;
        bump_index = i;
        bump_coeff = alternative;
      }
    }
  }

  if (bump_index != -1) {
    ++last_stats_.num_bumps;
    cut->terms[bump_index].coeff = bump_coeff;
  } else if (best_amo != -1) {
    for (const LiteralInCut& curr : literals_) {
      if (!curr.can_bump) continue;
      if (curr.lifted_amo != -1) {
        if (curr.lifted_amo == best_amo) {
          ++last_stats_.num_bumps;
          ++num_improvements_;
          cut->terms[curr.index].coeff = curr.bumped_coeff;
        }
        continue;
      }
      const Literal cut_literal =
          curr.complemented ? curr.literal.Negated() : curr.literal;
      for (const int amo_index : implications_->AtMostOneIndices(cut_literal)) {
        if (amo_index == best_amo) {
          ++last_stats_.num_bumps;
          ++num_improvements_;
          cut->terms[curr.index].coeff = curr.bumped_coeff;
          break;
        }
      }
    }
  }
}

bool GUBHelper::ApplyWithPostprocessing(
    const std::function<IntegerValue(IntegerValue)>& f,
    const IntegerValue divisor, ImpliedBoundsProcessor* ib_processor,
    CutData* cut) {
  // Reset stats.
  last_stats_ = {};
  cut->RemoveZeroTerms();
  const IntegerValue f_divisor = f(divisor);
  const IntegerValue max_safe_coeff =
      MaxSafeCoeffForFunction(divisor, f_divisor);

  if (ib_processor != nullptr) {
    DeterministicTimer<{.scale = 2.4e-08, .offset = 8.3e-07}> ib_timer(
        time_limit_, cut->terms.size());
    const auto [num_lb, num_ub, num_merges] =
        ib_processor->PostprocessWithImpliedBound(f, cut, max_safe_coeff);
    last_stats_.num_lb_ibs = num_lb;
    last_stats_.num_ub_ibs = num_ub;
    last_stats_.num_merges = num_merges;
    cut->RemoveZeroTerms();
  }

  // Keep initial coeffs and apply f().
  absl::int128 original_rhs = cut->rhs;
  if (!CanApplyToInt128Safely(divisor, f_divisor, original_rhs)) return false;
  double initial_violation = 0.0;
  {
    const int num_terms = cut->terms.size();
    DeterministicTimer<{.scale = 3.4e-08, .offset = 5.7e-08}> timer(time_limit_,
                                                                    num_terms);
    cut->rhs = ApplyToInt128(f, divisor, original_rhs);

    initial_coeffs_.resize(num_terms);
    used_in_gub_.assign(num_terms, false);
    for (int i = 0; i < num_terms; ++i) {
      CutTerm& entry = cut->terms[i];
      if (entry.coeff.value() == kint64min ||
          IntTypeAbs(entry.coeff) > max_safe_coeff) {
        return false;
      }
      initial_coeffs_[i] = entry.coeff;
      entry.coeff = f(entry.coeff);
      if (initial_coeffs_[i] > 0 && entry.coeff > 0) ++last_stats_.num_lifts;
    }

    // Do not spend extra effort if we don't have a violated cut at this stage.
    initial_violation = cut->ComputeViolation();
    if (initial_violation <= 1e-6) return false;
  }

  // GUB lifting needs at-most-ones; skip the per-literal lookups otherwise.
  if (implications_->HasAtMostOnes()) {
    ExtractAndSortAmoLiterals(*cut);
    ApplyGubLifting(f, divisor, f_divisor, &original_rhs, cut);
  } else {
    literals_.clear();
  }
  ApplyBump(f, divisor, f_divisor, original_rhs, cut);
  if (last_stats_.num_gubs == 0 && last_stats_.num_bumps == 0) {
    return initial_violation >= kMinCutViolation;
  }
  return cut->ComputeViolation() >= kMinCutViolation;
}

// Compute the largest t <= max_t such that t * rhs_remainder >= divisor / 2.
//
// This is just a separate function as it is slightly faster to compute the
// result only once.
IntegerValue GetFactorT(IntegerValue rhs_remainder, IntegerValue divisor) {
  if (rhs_remainder == 0) return IntegerValue(1);
  return std::min(kint64max / divisor, CeilRatio(divisor / 2, rhs_remainder));
}

std::function<IntegerValue(IntegerValue)> GetSuperAdditiveRoundingFunction(
    IntegerValue rhs_remainder, IntegerValue divisor, IntegerValue t,
    IntegerValue max_scaling) {
  DCHECK_GE(max_scaling, 1);
  DCHECK_GE(t, 1);

  // Adjust after the multiplication by t.
  rhs_remainder *= t;
  DCHECK_LT(rhs_remainder, divisor);

  const IntegerValue size = divisor - rhs_remainder;
  if (t == 1 && size > 1 && size <= max_scaling &&
      size <= kMaxIntegerValue / 16) {
    return [size, rhs_remainder, divisor](IntegerValue coeff) {
      const IntegerValue ratio = FloorRatio(coeff, divisor);
      const IntegerValue remainder = PositiveRemainder(coeff, divisor);
      const IntegerValue bucket =
          std::max(IntegerValue(0), remainder - rhs_remainder);
      return ratio >= 0 ? size * ratio + bucket
                        : size * (ratio + 1) + (bucket - size);
    };
  }

  // Make sure we don't have an integer overflow below. Note that we assume that
  // divisor and the maximum coeff magnitude are not too different (maybe a
  // factor 1000 at most) so that the final result will never overflow.
  max_scaling =
      std::min({max_scaling, IntegerValue(kint64max) / divisor,
                (kMaxIntegerValue / 16) / std::max(IntegerValue(1), t)});

  if (max_scaling == 1 || size == 1) {
    if (t == 1) {
      return
          [divisor](IntegerValue coeff) { return FloorRatio(coeff, divisor); };
    }
    return [t, divisor](IntegerValue coeff) {
      const IntegerValue outer_ratio = FloorRatio(coeff, divisor);
      const IntegerValue outer_remainder = PositiveRemainder(coeff, divisor);
      return t * outer_ratio + FloorRatio(t * outer_remainder, divisor);
    };
  } else if (size <= max_scaling) {
    return [size, rhs_remainder, t, divisor](IntegerValue coeff) {
      const IntegerValue outer_ratio = FloorRatio(coeff, divisor);
      const IntegerValue outer_remainder = PositiveRemainder(coeff, divisor);
      const IntegerValue t_coeff = t * outer_remainder;
      const IntegerValue ratio = t * outer_ratio + FloorRatio(t_coeff, divisor);
      const IntegerValue remainder = PositiveRemainder(t_coeff, divisor);
      const IntegerValue bucket =
          std::max(IntegerValue(0), remainder - rhs_remainder);
      return ratio >= 0 ? size * ratio + bucket
                        : size * (ratio + 1) + (bucket - size);
    };
  } else if (max_scaling.value() * rhs_remainder.value() < divisor) {
    // Because of our max_t limitation, the rhs_remainder might stay small.
    //
    // If it is "too small" we cannot use the code below because it will not be
    // valid. So we just divide divisor into max_scaling bucket. The
    // rhs_remainder will be in the bucket 0.
    //
    // NOTE(user): This seems the same as just increasing t, modulo integer
    // overflows. Maybe we should just always do the computation like this so
    // that we can use larger t even if coeff is close to kint64max.
    return [t, divisor, max_scaling](IntegerValue coeff) {
      const IntegerValue outer_ratio = FloorRatio(coeff, divisor);
      const IntegerValue outer_remainder = PositiveRemainder(coeff, divisor);
      const IntegerValue t_coeff = t * outer_remainder;
      const IntegerValue ratio = t * outer_ratio + FloorRatio(t_coeff, divisor);
      const IntegerValue remainder = PositiveRemainder(t_coeff, divisor);
      const IntegerValue bucket = FloorRatio(remainder * max_scaling, divisor);
      return max_scaling * ratio + bucket;
    };
  } else {
    // We divide (size = divisor - rhs_remainder) into (max_scaling - 1) buckets
    // and increase the function by 1 / max_scaling for each of them.
    //
    // Note that for different values of max_scaling, we get a family of
    // functions that do not dominate each other. So potentially, a max scaling
    // as low as 2 could lead to the better cut (this is exactly the Letchford &
    // Lodi function).
    //
    // Another interesting fact, is that if we want to compute the maximum alpha
    // for a constraint with 2 terms like:
    //    divisor * Y + (ratio * divisor + remainder) * X
    //               <= rhs_ratio * divisor + rhs_remainder
    // so that we have the cut:
    //              Y + (ratio + alpha) * X  <= rhs_ratio
    // This is the same as computing the maximum alpha such that for all integer
    // X > 0 we have CeilRatio(alpha * divisor * X, divisor)
    //    <= CeilRatio(remainder * X - rhs_remainder, divisor).
    // We can prove that this alpha is of the form (n - 1) / n, and it will
    // be reached by such function for a max_scaling of n.
    //
    // At exact multiples diff * (max_scaling - 1) == k * size, the ceiling
    // formula leaves a complementary slack f(r) + f(divisor + rhs_remainder -
    // r) == max_scaling - 1 < max_scaling. When max_scaling * rhs_remainder >
    // divisor, shifting the numerator by +1 in the lower half (2 * diff < size)
    // bumps those exact multiples by 1, closing this slack and making the
    // function maximal while preserving super-additivity.
    const bool bump_lower_half =
        max_scaling.value() * rhs_remainder.value() > divisor;
    return [size, rhs_remainder, t, divisor, max_scaling,
            bump_lower_half](IntegerValue coeff) {
      const IntegerValue outer_ratio = FloorRatio(coeff, divisor);
      const IntegerValue outer_remainder = PositiveRemainder(coeff, divisor);
      const IntegerValue t_coeff = t * outer_remainder;
      const IntegerValue ratio = t * outer_ratio + FloorRatio(t_coeff, divisor);
      const IntegerValue remainder = PositiveRemainder(t_coeff, divisor);
      const IntegerValue diff = remainder - rhs_remainder;
      const IntegerValue bucket =
          diff > 0
              ? CeilRatio(diff * (max_scaling - 1) +
                              IntegerValue(bump_lower_half && 2 * diff < size),
                          size)
              : IntegerValue(0);
      return max_scaling * ratio + bucket;
    };
  }
}

std::function<IntegerValue(IntegerValue)> GetSuperAdditiveStrengtheningFunction(
    IntegerValue positive_rhs, IntegerValue min_magnitude) {
  CHECK_GT(positive_rhs, 0);
  CHECK_GT(min_magnitude, 0);

  if (min_magnitude >= CeilRatio(positive_rhs, 2)) {
    return [positive_rhs](IntegerValue v) {
      if (v >= 0) return IntegerValue(0);
      if (v > -positive_rhs) return IntegerValue(-1);
      return IntegerValue(-2);
    };
  }

  // The transformation only works if 2 * second_threshold >= positive_rhs.
  //
  // TODO(user): Limit the number of values used with scaling like above.
  min_magnitude = std::min(min_magnitude, FloorRatio(positive_rhs, 2));
  const IntegerValue second_threshold = positive_rhs - min_magnitude;
  return [positive_rhs, min_magnitude, second_threshold](IntegerValue v) {
    if (v >= 0) return IntegerValue(0);
    if (v <= -positive_rhs) return -positive_rhs;
    if (v <= -second_threshold) return -second_threshold;

    // This should actually never happen by the definition of min_magnitude.
    // But with it, the function is super-additive even if min_magnitude is not
    // correct.
    if (v >= -min_magnitude) return -min_magnitude;

    // TODO(user): we might want to introduce some step to reduce the final
    // magnitude of the cut.
    return v;
  };
}

std::function<IntegerValue(IntegerValue)>
GetSuperAdditiveStrengtheningMirFunction(IntegerValue positive_rhs,
                                         IntegerValue scaling) {
  if (scaling >= positive_rhs) {
    // Simple case, no scaling required.
    return [positive_rhs](IntegerValue v) {
      if (v >= 0) return IntegerValue(0);
      if (v <= -positive_rhs) return -positive_rhs;
      return v;
    };
  }

  // We need to scale.
  scaling = std::min(scaling, IntegerValue(kint64max) / positive_rhs);
  if (scaling <= 1) {
    return [](IntegerValue v) {
      if (v >= 0) return IntegerValue(0);
      return IntegerValue(-1);
    };
  }

  // We divide [-positive_rhs + 1, 0] into (scaling - 1) buckets.
  return [positive_rhs, scaling](IntegerValue v) {
    if (v >= 0) return IntegerValue(0);
    if (v <= -positive_rhs) return -scaling;
    return FloorRatio(v * (scaling - 1), (positive_rhs - 1));
  };
}

IntegerRoundingCutHelper::~IntegerRoundingCutHelper() {
  if (!VLOG_IS_ON(1)) return;
  if (shared_stats_ == nullptr) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"rounding_cut/num_initial_ibs_", total_num_initial_ibs_});
  stats.push_back(
      {"rounding_cut/num_initial_merges_", total_num_initial_merges_});
  stats.push_back(
      {"rounding_cut/num_post_complements", total_num_post_complements_});
  stats.push_back({"rounding_cut/num_adjusts", total_num_coeff_adjust_});
  stats.push_back(
      {"rounding_cut/num_zero_loss_adjusts", total_num_zero_loss_adjust_});
  stats.push_back({"rounding_cut/num_dominating_f", total_num_dominating_f_});
  postprocessing_stats_.AppendToStats("rounding_cut/", &stats);
  shared_stats_->AddStats(stats);
}

IntegerValue IntegerRoundingCutHelper::GetCachedUnscaledOrSafeScaling(
    IntegerValue divisor, IntegerValue size, IntegerValue max_scaling) {
  if (unscaled_terms_span_ < 0) {
    ComputeUnscaledSafetyTerms(cut_, &unscaled_terms_max_mag_,
                               &unscaled_terms_span_,
                               &unscaled_terms_var_span_);
  }
  DCHECK_EQ(ComputeMaxSafeUnscaledScaling(cut_.rhs, unscaled_terms_max_mag_,
                                          unscaled_terms_span_,
                                          unscaled_terms_var_span_, divisor),
            ComputeMaxSafeUnscaledScaling(cut_, divisor));
  return GetUnscaledOrSafeScaling(
      cut_.rhs, unscaled_terms_max_mag_, unscaled_terms_span_,
      unscaled_terms_var_span_, divisor, size, max_scaling);
}

double IntegerRoundingCutHelper::GetScaledViolation(
    IntegerValue divisor, IntegerValue max_scaling,
    IntegerValue remainder_threshold, bool unscaled_neg_slack,
    const CutData& cut) {
  absl::int128 rhs = cut.rhs;
  const IntegerValue initial_rhs_remainder = PositiveRemainder(rhs, divisor);
  if (initial_rhs_remainder < remainder_threshold) return 0.0;

  // We will adjust coefficients that are just under an exact multiple of
  // divisor to an exact multiple. This is meant to get rid of small errors
  // that appear due to rounding error in our exact computation of the
  // initial constraint given to this class.
  //
  // Each adjustment will cause the initial_rhs_remainder to increase, and we
  // do not want to increase it above divisor. Our threshold below guarantees
  // this. Note that the higher the rhs_remainder becomes, the more the
  // function f() has a chance to reduce the violation, so it is not always a
  // good idea to use all the slack we have between initial_rhs_remainder and
  // divisor.
  //
  // TODO(user): We could see if for a fixed function f, the increase is
  // interesting?
  // before: f(rhs) - f(coeff) * lp_value
  // after: f(rhs + increase * bound_diff) - f(coeff + increase) * lp_value.
  adjusted_coeffs_.clear();
  const IntegerValue adjust_threshold =
      (divisor - initial_rhs_remainder - 1) /
      IntegerValue(std::max(1000, cut.num_relevant_entries));
  if (adjust_threshold > 0) {
    // Even before we finish the adjust, we can have a lower bound on the
    // activity loss using this divisor, and so we can abort early. This is
    // similar to what is done below.
    double max_violation = static_cast<double>(initial_rhs_remainder.value());
    for (int i = 0; i < cut.num_relevant_entries; ++i) {
      const CutTerm& entry = cut.terms[i];
      const IntegerValue remainder = PositiveRemainder(entry.coeff, divisor);
      if (remainder == 0) continue;
      if (remainder <= initial_rhs_remainder) {
        // We do not know exactly f() yet, but it will always round to the
        // floor of the division by divisor in this case.
        max_violation -=
            static_cast<double>(remainder.value()) * entry.lp_value;
        if (max_violation <= 1e-3) return 0.0;
        continue;
      }

      // Adjust coeff of the form k * divisor - epsilon.
      const IntegerValue adjust = divisor - remainder;
      IntegerValue prod;
      if (!MulIntoOverflow(adjust, entry.bound_diff, &prod) &&
          prod <= adjust_threshold) {
        // TODO(user): This overflow seems pretty rare and might be avoidable
        // more efficiently.
        IntegerValue new_coeff = entry.coeff;
        if (AddTo(adjust, &new_coeff)) {
          rhs += absl::int128(prod.value());
          adjusted_coeffs_.push_back({i, new_coeff});
        }
      }
    }
  }

  const IntegerValue rhs_remainder = PositiveRemainder(rhs, divisor);
  const IntegerValue size = divisor - rhs_remainder;

  // Normally we pick `t` via GetFactorT() and cap the number of rounding
  // buckets at `max_scaling` to keep cut coefficients small. However, when
  // `max_scaling < size`, bucket-scaled rounding maps any small negative
  // coefficient `-c_i` (with `c_i * (max_scaling - 1) < size`) to `-1` while
  // mapping `divisor` to `max_scaling`. Normalized by `f(divisor)`, a negative
  // implied-bound slack `-c_i * S_i` gets weight `-1 / max_scaling` instead of
  // `-c_i / size`, diluting the cut by up to `size / max_scaling` when `S_i` is
  // substituted back on finely scaled variables (large `divisor`, small `c_i`).
  //
  // When `unscaled_neg_slack` is true or such a term exists, we instead keep
  // `t = 1` and raise `effective_max_scaling` to `size` (the exact unscaled
  // MIR function, with `f(divisor) = size` and `f(-c_i) = -min(c_i, size)` for
  // `0 < c_i <= divisor`), or to the largest scaling that keeps all post-f
  // coefficients within the 53-bit double and int64_t safety bounds from
  // ComputeMaxSafeUnscaledScaling() when `size` itself is too large.
  IntegerValue t = IntegerValue(1);
  IntegerValue effective_max_scaling(0);
  if (NeedsUnscaledRounding(cut, large_domain_indices_, divisor, rhs_remainder,
                            max_scaling, unscaled_neg_slack,
                            adjusted_coeffs_)) {
    DCHECK_EQ(&cut, &cut_);
    effective_max_scaling =
        GetCachedUnscaledOrSafeScaling(divisor, size, max_scaling);
  }
  if (effective_max_scaling <= 0) {
    effective_max_scaling = max_scaling;
    t = GetFactorT(rhs_remainder, divisor);
  }
  const auto f = GetSuperAdditiveRoundingFunction(rhs_remainder, divisor, t,
                                                  effective_max_scaling);

  // As we round coefficients, we will compute the loss compared to the
  // current scaled constraint activity. As soon as this loss crosses the
  // slack, then we know that there is no violation and we can abort early.
  //
  // TODO(user): modulo the scaling, we could compute the exact threshold
  // using our current best cut. Note that we also have to account for the
  // change in slack due to the adjust code above.
  const IntegerValue f_divisor = f(divisor);
  const IntegerValue max_safe_coeff =
      MaxSafeCoeffForFunction(divisor, f_divisor);
  if (max_safe_coeff.value() < kint64max &&
      cut.max_magnitude > max_safe_coeff - divisor) {
    return 0.0;
  }
  if (!CanApplyToInt128Safely(divisor, f_divisor, rhs)) return 0.0;
  const double scaling = ToDouble(f_divisor) / ToDouble(divisor);
  double max_violation = scaling * ToDouble(rhs_remainder);

  // Apply f() to the cut and compute the cut violation. Note that it is
  // okay to just look at the relevant indices since the others have an lp
  // value which is almost zero. Doing it like this is faster, and even if
  // the max_magnitude might be off it should still be relevant enough.
  double violation = -static_cast<double>(ApplyToInt128(f, divisor, rhs));
  double l2_norm = 0.0;
  int adjusted_coeffs_index = 0;
  for (int i = 0; i < cut.num_relevant_entries; ++i) {
    const CutTerm& entry = cut.terms[i];

    // Adjust coeff according to our previous computation if needed.
    IntegerValue coeff = entry.coeff;
    if (adjusted_coeffs_index < adjusted_coeffs_.size() &&
        adjusted_coeffs_[adjusted_coeffs_index].first == i) {
      coeff = adjusted_coeffs_[adjusted_coeffs_index].second;
      adjusted_coeffs_index++;
    }

    if (coeff == 0) continue;
    const IntegerValue new_coeff = f(coeff);
    const double new_coeff_double = ToDouble(new_coeff);
    const double lp_value = entry.lp_value;

    // TODO(user): Shall we compute the norm after slacks are substituted back?
    // it might be widely different. Another reason why this might not be
    // the best measure.
    l2_norm += new_coeff_double * new_coeff_double;
    violation += new_coeff_double * lp_value;
    max_violation -= (scaling * ToDouble(coeff) - new_coeff_double) * lp_value;
    if (max_violation <= 1e-3) return 0.0;
  }
  if (l2_norm == 0.0) return 0.0;

  // Here we scale by the L2 norm over the "relevant" positions. This seems
  // to work slightly better in practice.
  //
  // NOTE(user): The non-relevant positions have an LP value of zero. If their
  // coefficient is positive, it seems good not to take it into account in the
  // norm since the larger this coeff is, the stronger the cut. If the coeff
  // is negative though, a large coeff means a small increase from zero of the
  // lp value will make the cut satisfied, so we might want to look at them.
  return violation / sqrt(l2_norm);
}

// TODO(user): This is slow, 50% of run time on a2c1s1.pb.gz. Optimize!
bool IntegerRoundingCutHelper::ComputeCut(
    RoundingOptions options, const CutData& base_ct,
    ImpliedBoundsProcessor* ib_processor) {
  // Try IB before heuristic?
  // This should be better except it can mess up the norm and the divisors.
  cut_ = base_ct;
  if (options.use_ib_before_heuristic && ib_processor != nullptr) {
    DeterministicTimer<{.scale = 1.6e-08, .offset = 1.2e-09}> timer(
        time_limit_);
    bool some_positive_ib = false;
    std::vector<CutTerm>* new_bool_terms =
        ib_processor->ClearedMutableTempTerms();
    CutTerm lb_bool_term;
    CutTerm lb_slack_term;
    for (CutTerm& term : cut_.terms) {
      if (term.bound_diff <= 1) continue;
      if (!term.HasRelevantLpValue()) continue;

      if (options.prefer_positive_ib && term.coeff < 0) {
        bool try_complement = true;
        if (options.use_tight_upper_ib &&
            ib_processor->DecomposeWithImpliedLowerBound(term, lb_bool_term,
                                                         lb_slack_term)) {
          absl::int128 unused_rhs = 0;
          CutTerm comp = term;
          comp.Complement(&unused_rhs);
          CutTerm comp_bool;
          CutTerm comp_slack;
          if (!ib_processor->DecomposeWithImpliedLowerBound(comp, comp_bool,
                                                            comp_slack) ||
              lb_slack_term.lp_value + 1e-2 < comp_slack.lp_value) {
            try_complement = false;
          }
        }
        if (try_complement) {
          // We complement the term before trying the implied bound. Because
          // CutTerm::Complement() is not exactly involutive in floating point
          // (lp_value = bound_diff - lp_value loses precision when bound_diff
          // is large), we restore the saved copy on failure.
          const CutTerm saved_term = term;
          const absl::int128 saved_rhs = cut_.rhs;
          term.Complement(&cut_.rhs);
          if (ib_processor->TryToExpandWithLowerImpliedbound(
                  /*complement=*/true, &term, &cut_.rhs, new_bool_terms)) {
            ++total_num_initial_ibs_;
            some_positive_ib = true;
            continue;
          }
          term = saved_term;
          cut_.rhs = saved_rhs;
        }
      }

      if (ib_processor->TryToExpandWithImpliedBound(
              options.use_tight_upper_ib, /*complement=*/true, &term, &cut_.rhs,
              new_bool_terms)) {
        ++total_num_initial_ibs_;
      }
    }
    timer.Advance(cut_.terms.size());

    // TODO(user): We assume that this is called with and without the option
    // use_ib_before_heuristic, so that we can abort if no IB has been applied
    // since then we will redo the computation. This is not really clean.
    if (new_bool_terms->empty()) return false;
    if (options.prefer_positive_ib && !some_positive_ib) return false;
    total_num_initial_merges_ +=
        ib_processor->MutableCutBuilder()->AddOrMergeBooleanTerms(
            absl::MakeSpan(*new_bool_terms), &cut_);
  }

  // Our heuristic will try to generate a few different cuts, and we will keep
  // the most violated one scaled by the l2 norm of the relevant position.
  //
  // TODO(user): Experiment for the best value of this initial violation
  // threshold. Note also that we use the l2 norm on the restricted position
  // here. Maybe we should change that? On that note, the L2 norm usage seems
  // a bit weird to me since it grows with the number of terms in the cut. And
  // often, we already have a good cut, and we make it stronger by adding
  // extra terms that do not change its activity.
  //
  // The discussion above only concerns the best_scaled_violation initial
  // value. The remainder_threshold allows not considering cuts for which the
  // final efficacy is clearly lower than 1e-3 (it is a bound, so we could
  // generate cuts with a lower efficacy than this).
  //
  // TODO(user): If the rhs is small and close to zero, we might want to
  // consider different ways of complementing the variables.
  cut_.SortRelevantEntries();
  const IntegerValue remainder_threshold(
      std::max(IntegerValue(1), cut_.max_magnitude / 1000));
  if (cut_.rhs >= 0 && cut_.rhs < remainder_threshold.value()) {
    return false;
  }

  // There is no point trying twice the same divisor or a divisor that is too
  // small. Note that we use a higher threshold than the remainder_threshold
  // because we can boost the remainder thanks to our adjusting heuristic
  // below and also because this allows having cuts with a small range of
  // coefficients.
  divisors_.clear();
  for (const CutTerm& entry : cut_.terms) {
    // Note that because of the slacks, initial coeff are here too.
    const IntegerValue magnitude = IntTypeAbs(entry.coeff);
    if (magnitude <= remainder_threshold) continue;
    divisors_.push_back(magnitude);
  }
  if (divisors_.empty()) return false;
  {
    const uint64_t n = divisors_.size();
    DeterministicTimer<{.scale = 1.8e-09}> timer(time_limit_,
                                                 n * absl::bit_width(n));
    gtl::STLSortAndRemoveDuplicates(&divisors_, std::greater<IntegerValue>());
  }
  if (divisors_.size() > 50) {
    // Keep the largest distinct magnitudes (such as integer batch / setup
    // capacities) as well as the distinct magnitudes of the highest-LP-value
    // fractional and relevant terms so > 50 continuous terms never crowd out
    // integer divisors.
    divisors_.resize(25);
    const auto add_unique_divisor = [&](IntegerValue mag) {
      if (mag <= remainder_threshold) return;
      if (std::find(divisors_.begin(), divisors_.end(), mag) ==
          divisors_.end()) {
        divisors_.push_back(mag);
      }
    };
    for (int i = 0; i < cut_.num_relevant_entries && divisors_.size() <= 50;
         ++i) {
      if (!cut_.terms[i].IsFractional()) continue;
      add_unique_divisor(IntTypeAbs(cut_.terms[i].coeff));
    }
    for (const CutTerm& entry : cut_.terms) {
      if (divisors_.size() > 50) break;
      add_unique_divisor(IntTypeAbs(entry.coeff));
    }
    std::sort(divisors_.begin(), divisors_.end(), std::greater<IntegerValue>());
  }

  // Note that most of the time is spent here since we call this function on
  // many linear equations, and just a few of them have a good enough scaled
  // violation. We can spend more time afterwards to tune the cut.
  //
  // TODO(user): Avoid quadratic algorithm? Note that we are quadratic in
  // relevant positions not the full cut size, but this is still too much on
  // some problems.
  FillLargeDomainIndices(cut_, &large_domain_indices_);
  unscaled_terms_max_mag_ = 0;
  unscaled_terms_span_ = -1;
  unscaled_terms_var_span_ = 0;
  const auto has_unscaled_neg_slack = [&]() {
    return options.use_tight_upper_ib &&
           WillHaveNegativeIbSlack(cut_, large_domain_indices_, ib_processor);
  };
  IntegerValue best_divisor(0);
  double best_scaled_violation = 1e-3;
  const bool initial_unscaled_neg_slack = has_unscaled_neg_slack();
  {
    DeterministicTimer<{.scale = 5.6e-07}> timer(time_limit_, divisors_.size());
    for (const IntegerValue divisor : divisors_) {
      // Note that the function will abort right away if PositiveRemainder() is
      // not good enough, so it is quick for a bad divisor.
      const double violation =
          GetScaledViolation(divisor, options.max_scaling, remainder_threshold,
                             initial_unscaled_neg_slack, cut_);
      if (violation > best_scaled_violation) {
        best_scaled_violation = violation;
        best_adjusted_coeffs_ = adjusted_coeffs_;
        best_divisor = divisor;
      }
    }
  }
  if (best_divisor == 0) return false;

  // Try best_divisor divided by small number.
  const IntegerValue base_divisor = best_divisor;
  for (int div = 2; div < 9; ++div) {
    const IntegerValue divisor = base_divisor / IntegerValue(div);
    if (divisor <= 1) continue;
    const double violation =
        GetScaledViolation(divisor, options.max_scaling, remainder_threshold,
                           initial_unscaled_neg_slack, cut_);
    if (violation > best_scaled_violation) {
      best_scaled_violation = violation;
      best_adjusted_coeffs_ = adjusted_coeffs_;
      best_divisor = divisor;
    }
  }

  // Retry complementation on the transformed cut.
  // TODO(user): This can be quadratic! We don't want to try too many of them.
  // Or optimize the algo, we should be able to be more incremental here.
  // See on g200x740.pb.gz for instance.
  for (CutTerm& entry : cut_.terms) {
    if (!entry.HasRelevantLpValue()) break;
    if (entry.coeff % best_divisor == 0) continue;

    // Temporary complement this variable. We keep a copy to restore it exactly
    // since CutTerm::Complement() is not involutive in floating point.
    const CutTerm saved_entry = entry;
    const absl::int128 saved_rhs = cut_.rhs;
    const absl::int128 saved_terms_span = unscaled_terms_span_;
    const absl::int128 saved_terms_var_span = unscaled_terms_var_span_;
    entry.Complement(&cut_.rhs);
    UpdateUnscaledSafetyTermsForComplement(cut_, saved_entry, entry,
                                           &unscaled_terms_span_,
                                           &unscaled_terms_var_span_);

    const double violation =
        GetScaledViolation(best_divisor, options.max_scaling,
                           remainder_threshold, has_unscaled_neg_slack(), cut_);
    if (violation > best_scaled_violation) {
      // keep the change.
      ++total_num_post_complements_;
      best_scaled_violation = violation;
      best_adjusted_coeffs_ = adjusted_coeffs_;
    } else {
      // Restore.
      entry = saved_entry;
      cut_.rhs = saved_rhs;
      unscaled_terms_span_ = saved_terms_span;
      unscaled_terms_var_span_ = saved_terms_var_span;
    }
  }

  // Adjust coefficients as computed by the best GetScaledViolation().
  if (!best_adjusted_coeffs_.empty()) {
    unscaled_terms_span_ = -1;
  }
  for (const auto [index, new_coeff] : best_adjusted_coeffs_) {
    ++total_num_coeff_adjust_;
    CutTerm& entry = cut_.terms[index];
    const IntegerValue remainder = new_coeff - entry.coeff;
    CHECK_GT(remainder, 0);
    entry.coeff = new_coeff;
    cut_.rhs += absl::int128(remainder.value()) *
                absl::int128(entry.bound_diff.value());
    cut_.max_magnitude = std::max(cut_.max_magnitude, IntTypeAbs(new_coeff));
  }

  // Create the base super-additive function f(), matching the unscaled negative
  // slack / large-domain handling in GetScaledViolation() above.
  const IntegerValue rhs_remainder = PositiveRemainder(cut_.rhs, best_divisor);
  const IntegerValue size = best_divisor - rhs_remainder;
  IntegerValue factor_t(1);
  IntegerValue best_scaling(0);
  if (NeedsUnscaledRounding(cut_, large_domain_indices_, best_divisor,
                            rhs_remainder, options.max_scaling,
                            has_unscaled_neg_slack())) {
    best_scaling =
        GetCachedUnscaledOrSafeScaling(best_divisor, size, options.max_scaling);
  }
  const bool use_unscaled = best_scaling > 0;
  if (!use_unscaled) {
    factor_t = GetFactorT(rhs_remainder, best_divisor);
    best_scaling = std::min(options.max_scaling, kint64max / best_divisor);
  }
  auto f = GetSuperAdditiveRoundingFunction(rhs_remainder, best_divisor,
                                            factor_t, best_scaling);

  // Look amongst all our possible functions f() for one that dominates greedily
  // our current best one. Note that we prefer a lower scaling factor since that
  // results in a cut with lower coefficients.
  //
  // We only look at relevant positions and ignore the others. Not sure this is
  // the best approach.
  remainders_.clear();
  for (const CutTerm& entry : cut_.terms) {
    if (!entry.HasRelevantLpValue()) break;
    const IntegerValue coeff = entry.coeff;
    const IntegerValue r = PositiveRemainder(coeff, best_divisor);
    if (r > rhs_remainder) remainders_.push_back(r);
  }
  gtl::STLSortAndRemoveDuplicates(&remainders_);
  if (!use_unscaled && remainders_.size() <= 100) {
    best_rs_.clear();
    for (const IntegerValue r : remainders_) {
      best_rs_.push_back(f(r));
    }
    IntegerValue best_d = f(best_divisor);

    // Note that the complexity seems high 100 * 2 * options.max_scaling, but
    // this only runs on cuts that are already efficient and the inner loop
    // tends to abort quickly. I didn't see this code in the cpu profile so far.
    for (const IntegerValue t :
         {IntegerValue(1), GetFactorT(rhs_remainder, best_divisor)}) {
      for (IntegerValue s(2); s <= options.max_scaling; ++s) {
        const auto g =
            GetSuperAdditiveRoundingFunction(rhs_remainder, best_divisor, t, s);
        int num_strictly_better = 0;
        rs_.clear();
        const IntegerValue d = g(best_divisor);
        for (int i = 0; i < best_rs_.size(); ++i) {
          const IntegerValue temp = g(remainders_[i]);
          const absl::int128 lhs =
              absl::int128(temp.value()) * absl::int128(best_d.value());
          const absl::int128 rhs =
              absl::int128(best_rs_[i].value()) * absl::int128(d.value());
          if (lhs < rhs) break;
          if (lhs > rhs) num_strictly_better++;
          rs_.push_back(temp);
        }
        if (rs_.size() == best_rs_.size() && num_strictly_better > 0) {
          ++total_num_dominating_f_;
          f = g;
          factor_t = t;
          best_scaling = std::min(s, kint64max / best_divisor);
          best_rs_ = rs_;
          best_d = d;
        }
      }
    }
  }

  // Adjust negative coefficients up to an exact multiple of best_divisor with
  // zero loss of LP violation (see ZeroLossCoefficientAdjuster).
  const int num_zero_loss_adjusts = zero_loss_adjuster_.Adjust(
      best_divisor, factor_t, best_scaling, &cut_, &f);

  if (!gub_helper_.ApplyWithPostprocessing(f, best_divisor, ib_processor,
                                           &cut_)) {
    return false;
  }
  total_num_zero_loss_adjust_ += num_zero_loss_adjusts;
  const CutPostprocessingStats& last = gub_helper_.last_stats();
  postprocessing_stats_.Add(last);
  num_ib_used_ = last.num_lb_ibs + last.num_ub_ibs;
  return true;
}

CoverCutHelper::~CoverCutHelper() {
  if (!VLOG_IS_ON(1)) return;
  if (shared_stats_ == nullptr) return;

  std::vector<std::pair<std::string, int64_t>> stats;
  const auto add_stats = [&stats](absl::string_view name, const CutStats& s) {
    stats.push_back(
        {absl::StrCat(name, "num_overflows"), s.num_overflow_aborts});
    stats.push_back({absl::StrCat(name, "num_initial_ib"), s.num_initial_ibs});
    stats.push_back({absl::StrCat(name, "num_cuts"), s.num_cuts});
    stats.push_back(
        {absl::StrCat(name, "num_zero_loss_adjusts"), s.num_zero_loss_adjusts});
    s.postprocessing_stats.AppendToStats(name, &stats);
  };
  add_stats("cover_cut/", cover_stats_);
  add_stats("flow_cut/", flow_stats_);
  add_stats("ls_cut/", ls_stats_);
  shared_stats_->AddStats(stats);
}

namespace {

struct LargeCoeffFirst {
  bool operator()(const CutTerm& a, const CutTerm& b) const {
    if (a.coeff == b.coeff) {
      return a.LpDistToMaxValue() > b.LpDistToMaxValue();
    }
    return a.coeff > b.coeff;
  }
};

double RelativeContrib(const CutTerm& term) {
  if (term.bound_diff <= 0) return 0.0;
  return (term.lp_value / static_cast<double>(term.bound_diff.value())) *
         static_cast<double>(term.coeff.value());
}

struct LargeContribFirst {
  bool operator()(const CutTerm& a, const CutTerm& b) const {
    return RelativeContrib(a) > RelativeContrib(b);
  }
};

struct LargeLpValueFirst {
  bool operator()(const CutTerm& a, const CutTerm& b) const {
    if (a.lp_value == b.lp_value) {
      // Prefer high coefficients if the distance is the same.
      // We have more chance to get a cover this way.
      return a.coeff > b.coeff;
    }
    return a.lp_value > b.lp_value;
  }
};

// When building or minimizing a cover we score each candidate by its normalized
// distance to upper bound (lp_dist / bound_diff) divided by the effective
// coefficient that strengthening can truncate. When a variable has a cached
// implied bound (e.g. X <= bound_diff * B), TrySingleNodeFlow() decomposes it
// into a Boolean term of size coeff * bound_diff; otherwise strengthening only
// truncates coeff itself (e.g. general integers or discretized continuous flow
// / inventory slacks), so dividing by bound_diff^2 would spuriously prioritize
// huge-domain slacks near zero ahead of fractional integer or Boolean terms.
double EffectiveKnapsackDenom(const CutTerm& term) {
  const double bound_diff = static_cast<double>(term.bound_diff.value());
  double effective_coeff = static_cast<double>(term.coeff.value());
  if (term.cached_implied_lb >= 0 || term.cached_implied_ub >= 0) {
    effective_coeff *= bound_diff;
  }
  return effective_coeff * bound_diff;
}

struct KnapsackAdd {
  bool operator()(const CutTerm& a, const CutTerm& b) const {
    return a.LpDistToMaxValue() / EffectiveKnapsackDenom(a) <
           b.LpDistToMaxValue() / EffectiveKnapsackDenom(b);
  }
};
struct KnapsackRemove {
  bool operator()(const CutTerm& a, const CutTerm& b) const {
    return a.LpDistToMaxValue() / EffectiveKnapsackDenom(a) >
           b.LpDistToMaxValue() / EffectiveKnapsackDenom(b);
  }
};

}  // namespace.

// Transform to a minimal cover. We want to greedily remove the largest coeff
// first, so we have more chance for the "lifting" below which can increase
// the cut violation. If the coeffs are the same, we prefer to remove high
// distance from upper bound first.
template <class Compare>
int CoverCutHelper::MinimizeCover(int cover_size, absl::int128 slack) {
  CHECK_GT(slack, 0);
  DeterministicTimer<{.scale = 4.4e-08}> timer(time_limit_, cover_size);
  absl::Span<CutTerm> terms = absl::MakeSpan(cut_.terms);
  std::sort(terms.begin(), terms.begin() + cover_size, Compare());
  int new_cover_size = 0;
  for (int i = 0; i < cover_size; ++i) {
    const CutTerm& t = terms[i];
    const absl::int128 contrib =
        absl::int128(t.bound_diff.value()) * absl::int128(t.coeff.value());
    if (contrib < slack) {
      slack -= contrib;
    } else {
      std::swap(terms[i], terms[new_cover_size++]);
    }
  }
  DCHECK_GT(new_cover_size, 0);
  return new_cover_size;
}

template <class CompareAdd, class CompareRemove>
int CoverCutHelper::GetCoverSize(int relevant_size,
                                 const ImpliedBoundsProcessor* ib_processor) {
  if (relevant_size == 0) return 0;
  const int initial_relevant_size = relevant_size;
  DeterministicTimer2<{.scale1 = 1.3e-08, .scale2 = 1.3e-08, .offset = 1.6e-07}>
      timer(time_limit_);
  absl::Span<CutTerm> terms = absl::MakeSpan(cut_.terms);

  // Take first all variables at upper bound, and ignore the ones at lower
  // bound.
  int part1 = 0;
  for (int i = 0; i < relevant_size;) {
    CutTerm& term = terms[i];
    if (term.coeff <= 0 || term.bound_diff <= 0) {
      // Exclude non-positive or fixed slack terms from the cover (part 3).
      --relevant_size;
      std::swap(term, terms[relevant_size]);
      continue;
    }
    const double dist = term.LpDistToMaxValue();
    if (dist < 1e-6) {
      // Move to part 1.
      std::swap(term, terms[part1]);
      ++i;
      ++part1;
    } else if (term.lp_value > 1e-6) {
      // Keep in part 2.
      ++i;
    } else {
      // Exclude entirely (part 3).
      --relevant_size;
      std::swap(term, terms[relevant_size]);
    }
  }
  const uint64_t sort_size = relevant_size - part1;
  std::sort(terms.begin() + part1, terms.begin() + relevant_size, CompareAdd());

  // We subtract the initial rhs to avoid overflow.
  DCHECK_GE(cut_.rhs, 0);
  absl::int128 max_shifted_activity = -cut_.rhs;
  absl::int128 shifted_round_up = -cut_.rhs;
  int cover_size = 0;
  for (; cover_size < relevant_size; ++cover_size) {
    if (max_shifted_activity > 0) break;
    const CutTerm& term = terms[cover_size];
    max_shifted_activity += absl::int128(term.coeff.value()) *
                            absl::int128(term.bound_diff.value());
    const IntegerValue rounded_up =
        ib_processor != nullptr
            ? ib_processor->ImpliedRoundedUpValue(term)
            : ClampRoundedDoubleToBound(std::ceil(term.lp_value - 1e-6),
                                        term.bound_diff);
    shifted_round_up +=
        absl::int128(term.coeff.value()) * absl::int128(rounded_up.value());
  }
  timer.Advance(initial_relevant_size + cover_size,
                sort_size * absl::bit_width(sort_size));

  DCHECK_GE(cover_size, 0);
  if (shifted_round_up <= 0) {
    return 0;
  }
  return MinimizeCover<CompareRemove>(cover_size, max_shifted_activity);
}

// Try a simple cover heuristic.
// Look for violated CUT of the form: sum (UB - X) or (X - LB) >= 1.
int CoverCutHelper::GetCoverSizeForBooleans() {
  DeterministicTimer<{.scale = 1.3e-08, .offset = 1.9e-07}> timer(time_limit_);
  absl::Span<CutTerm> terms = absl::MakeSpan(cut_.terms);

  // Sorting can be slow, so we start by splitting the vector in 3 parts
  // - Can always be in cover
  // - Candidates that need sorting
  // - At most one can be in cover (we keep the max).
  int part1 = 0;
  int relevant_size = terms.size();
  int best_in_part3 = -1;
  const double threshold = 1.0 - 1.0 / static_cast<double>(terms.size());
  for (int i = 0; i < relevant_size;) {
    const double lp_value = terms[i].lp_value;

    // Exclude non-Boolean or non-positive terms.
    if (terms[i].bound_diff != 1 || terms[i].coeff <= 0) {
      --relevant_size;
      std::swap(terms[i], terms[relevant_size]);
      continue;
    }

    if (lp_value >= threshold) {
      // Move to part 1.
      std::swap(terms[i], terms[part1]);
      ++i;
      ++part1;
    } else if (lp_value > 0.5) {
      // Keep in part 2.
      ++i;
    } else {
      // Only keep the max (part 3).
      --relevant_size;
      std::swap(terms[i], terms[relevant_size]);

      if (best_in_part3 == -1 ||
          LargeLpValueFirst()(terms[relevant_size], terms[best_in_part3])) {
        best_in_part3 = relevant_size;
      }
    }
  }

  if (best_in_part3 != -1) {
    std::swap(terms[relevant_size], terms[best_in_part3]);
    ++relevant_size;
  }

  // Sort by decreasing Lp value.
  std::sort(terms.begin() + part1, terms.begin() + relevant_size,
            LargeLpValueFirst());

  double activity = 0.0;
  int cover_size = relevant_size;
  absl::int128 slack = -cut_.rhs;
  for (int i = 0; i < relevant_size; ++i) {
    const CutTerm& term = terms[i];
    activity += term.LpDistToMaxValue();

    // As a heuristic we select all the terms so that the sum of distances
    // to the upper bound is <= 1.0. If the corresponding slack is positive,
    // then we will have a cut of violation at least 0.0. Note that this
    // violation can be improved by the lifting.
    //
    // TODO(user): experiment with different thresholds (even greater than one).
    // Or come up with an algo that incorporates the lifting into the heuristic.
    if (activity > 0.9999) {
      cover_size = i;  // before this entry.
      break;
    }

    // TODO(user): Stop if we overflow int128 max! Note that because we scale
    // things so that the max coeff is 2^52, this is unlikely.
    slack += absl::int128(term.coeff.value()) *
             absl::int128(term.bound_diff.value());
  }
  timer.Advance(terms.size() + cover_size);

  // If the rhs is now negative, we have a cut.
  //
  // NOTE(user): past this point, now that a given "base" cover has been chosen,
  // we basically compute the cut (of the form sum X <= bound) with the maximum
  // possible violation. Note also that we lift as much as possible, so we don't
  // necessarily optimize for the cut efficacy though. But we do get a
  // stronger cut.
  if (slack <= 0) {
    return 0;
  }
  if (cover_size == 0) return 0;
  return MinimizeCover<LargeCoeffFirst>(cover_size, slack);
}

void CoverCutHelper::InitializeCut(const CutData& input_ct) {
  DeterministicTimer<{.scale = 1.2e-08}> timer(time_limit_,
                                               input_ct.terms.size());
  cut_ = input_ct;
  num_lifting_ = 0;

  // We should have dealt with an infeasible constraint before.
  // Note that because of our scaling, it is unlikely we will overflow int128.
  CHECK_GE(cut_.rhs, 0);
  DCHECK(cut_.AllCoefficientsArePositive());
}

bool CoverCutHelper::TrySimpleKnapsack(const CutData& input_ct,
                                       ImpliedBoundsProcessor* ib_processor) {
  InitializeCut(input_ct);
  const bool use_tight_upper_ib =
      parameters_.use_tight_upper_implied_bounds_in_cuts();

  // Tricky: This only works because the cut absl::int128 rhs is not changed by
  // these operations.
  if (ib_processor != nullptr) {
    DeterministicTimer<{.scale = 2.2e-08, .offset = 2.5e-07}> ib_timer(
        time_limit_, cut_.terms.size());
    std::vector<CutTerm>* new_bool_terms =
        ib_processor->ClearedMutableTempTerms();
    for (CutTerm& term : cut_.terms) {
      // We only look at non-Boolean with an lp value not close to the upper
      // bound.
      if (term.bound_diff <= 1) continue;
      if (term.lp_value + 1e-4 > AsDouble(term.bound_diff)) continue;

      if (ib_processor->TryToExpandWithImpliedBound(
              use_tight_upper_ib, /*complement=*/false, &term, &cut_.rhs,
              new_bool_terms)) {
        ++cover_stats_.num_initial_ibs;
      }
    }
    ib_processor->MutableCutBuilder()->AddOrMergeBooleanTerms(
        absl::MakeSpan(*new_bool_terms), &cut_);
  }

  bool has_relevant_int = false;
  {
    DeterministicTimer<{.scale = 6.3e-09}> scan_timer(time_limit_);
    int scanned = 0;
    for (const CutTerm& term : cut_.terms) {
      ++scanned;
      if (term.HasRelevantLpValue() && term.bound_diff > 1) {
        has_relevant_int = true;
        break;
      }
    }
    scan_timer.Advance(scanned);
  }

  const int base_size = static_cast<int>(cut_.terms.size());
  const int cover_size = has_relevant_int
                             ? GetCoverSize<LargeContribFirst, LargeCoeffFirst>(
                                   base_size, ib_processor)
                             : GetCoverSizeForBooleans();
  if (!has_relevant_int && ib_processor == nullptr) {
    // If some implied bound substitutions are possible, we do not cache
    // anything currently because the logic is currently slightly different
    // between the two codes. Fix?
    has_bool_base_ct_ = true;
    bool_cover_size_ = cover_size;
    if (cover_size == 0) return false;
    bool_base_ct_ = cut_;
  }
  if (cover_size == 0) return false;

  // The cut is just obtained by complementing the variable in the cover and
  // applying the MIR super additive function with the largest coefficient in
  // the cover as divisor.
  //
  // Note that since all coeffs in the cover will now be negative. If we do no
  // scaling, and if we use max_coeff_in_cover to construct f(), they will be
  // mapped by f() to -1 and we get the classical cover inequality. With scaling
  // we can get a strictly dominating cut though.
  //
  // TODO(user): we don't have to pick max_coeff_in_cover and could use the
  // coefficient of the most fractional variable. Or like in the MIR code try
  // a few of them. Currently, the cut in the test is worse if we don't take
  // the max_coeff_in_cover though, so we need more understanding.
  //
  // TODO(user): It seems we could use a more advanced lifting function
  // described later in the paper. Investigate.
  IntegerValue max_coeff_in_cover(0);
  for (int i = 0; i < cover_size; ++i) {
    CutTerm& term = cut_.terms[i];
    max_coeff_in_cover = std::max(max_coeff_in_cover, term.coeff);
    term.Complement(&cut_.rhs);
  }
  CHECK_LT(cut_.rhs, 0);  // Because we complemented a cover.
  const IntegerValue divisor = max_coeff_in_cover;

  // TODO(user): experiment with different values of scaling and param t.
  std::function<IntegerValue(IntegerValue)> f;
  IntegerValue max_scaling;
  {
    IntegerValue max_magnitude = 0;
    for (const CutTerm& term : cut_.terms) {
      max_magnitude = std::max(max_magnitude, IntTypeAbs(term.coeff));
    }
    const IntegerValue remainder = PositiveRemainder(cut_.rhs, divisor);
    const IntegerValue size = divisor - remainder;
    const IntegerValue scaled_cap = std::max(
        IntegerValue(1),
        std::min(IntegerValue(6000),
                 FloorRatio(kMaxIntegerValue,
                            std::max(IntegerValue(1), max_magnitude))));
    FillLargeDomainIndices(cut_, &large_domain_indices_);
    const bool has_neg_ib_slack =
        use_tight_upper_ib &&
        WillHaveNegativeIbSlack(cut_, large_domain_indices_, ib_processor);
    max_scaling = IntegerValue(0);
    if (NeedsUnscaledRounding(cut_, large_domain_indices_, divisor, remainder,
                              scaled_cap, has_neg_ib_slack)) {
      max_scaling = GetUnscaledOrSafeScaling(cut_, divisor, size, scaled_cap);
    }
    if (max_scaling <= 0) max_scaling = scaled_cap;
    f = GetSuperAdditiveRoundingFunction(remainder, divisor, IntegerValue(1),
                                         max_scaling);
  }

  // Adjust negative coefficients up to an exact multiple of the divisor with
  // zero loss of LP violation (see ZeroLossCoefficientAdjuster).
  const int num_zero_loss_adjusts = zero_loss_adjuster_.Adjust(
      divisor, IntegerValue(1), max_scaling, &cut_, &f);

  // TODO(user): It might be better to merge terms in AMO before the cover
  // heuristic rather than after the fact?
  if (!gub_helper_.ApplyWithPostprocessing(f, divisor, ib_processor, &cut_)) {
    return false;
  }
  cover_stats_.num_zero_loss_adjusts += num_zero_loss_adjusts;
  cover_stats_.postprocessing_stats.Add(gub_helper_.last_stats());
  num_lifting_ = gub_helper_.last_stats().num_lifts;
  ++cover_stats_.num_cuts;
  return true;
}

bool CoverCutHelper::TrySingleNodeFlow(const CutData& input_ct,
                                       ImpliedBoundsProcessor* ib_processor) {
  InitializeCut(input_ct);

  const int base_size = static_cast<int>(cut_.terms.size());
  const int cover_size =
      GetCoverSize<KnapsackAdd, KnapsackRemove>(base_size, ib_processor);
  if (cover_size == 0) return false;

  DeterministicTimer2<{.scale1 = 7.0e-09, .scale2 = 1.9e-08, .offset = 4.0e-07}>
      timer(time_limit_);

  // After complementing the term in the cover, we have
  // sum -ci.X + other_terms <= -slack;
  for (int i = 0; i < cover_size; ++i) {
    cut_.terms[i].Complement(&cut_.rhs);

    // We do not support complex terms, but we shouldn't get any.
    if (cut_.terms[i].expr_coeffs[1] != 0) {
      timer.Advance(i + 1, 0);
      return false;
    }
  }

  // The algorithm goes as follows:
  // - Compute heuristically a minimal cover.
  // - We have sum_cover ci.Xi >= slack  where Xi is distance to upper bound.
  // - Apply coefficient strengthening if ci > slack.
  //
  // Using implied bound we have two cases (all coeffs positive):
  // 1/ ci.Xi = ci.fi.Bi + ci.Si : always good.
  // 2/ ci.Xi = ci.di.Bi - ci.Si <= di.Bi: good if Si lp_value is zero.
  //
  // Note that if everything is Boolean, we just get a normal cover and coeff
  // strengthening just results in all coeffs at 1, so worse than our cover
  // heuristic.
  CHECK_LT(cut_.rhs, 0);
  if (cut_.rhs <= absl::int128(kint64min)) {
    timer.Advance(cover_size, 0);
    return false;
  }

  // Decompose complemented cover terms with their implied lower bounds (which
  // correspond to the original variables' implied upper bounds, e.g.
  // X_i <= d_i * Z_i => complement(X_i) = d_i * (1 - Z_i) + S_i) before
  // computing the strengthening function and its period when (1 - Z_i) has a
  // non-zero LP value, so that -c_i * d_i does not wrap across multiple
  // negative periods in ExtendNegativeFunction() and so we avoid diluting the
  // cut with X_i - d_i * Z_i <= 0 via kScaling. When (1 - Z_i) has zero LP
  // value (Z_i == 1), deferring decomposition to PostprocessWithImpliedBound()
  // avoids inflating base_period without losing any LP violation on Z_i.
  if (ib_processor != nullptr) {
    const bool use_tight_upper_ib =
        parameters_.use_tight_upper_implied_bounds_in_cuts();
    std::vector<CutTerm>* new_bool_terms =
        ib_processor->ClearedMutableTempTerms();
    CutTerm bool_term;
    CutTerm slack_term;
    for (int i = 0; i < cover_size; ++i) {
      const bool decomposed = ib_processor->DecomposeWithImpliedLowerBound(
                                  cut_.terms[i], bool_term, slack_term) ||
                              (use_tight_upper_ib &&
                               ib_processor->DecomposeWithImpliedUpperBound(
                                   cut_.terms[i], bool_term, slack_term) &&
                               !slack_term.HasRelevantLpValue());
      if (decomposed && bool_term.HasRelevantLpValue()) {
        cut_.terms[i] = slack_term;
        new_bool_terms->push_back(bool_term);
        ++flow_stats_.num_initial_ibs;
      }
    }
    ib_processor->MutableCutBuilder()->AddOrMergeBooleanTerms(
        absl::MakeSpan(*new_bool_terms), &cut_);
  }

  // TODO(user): Shouldn't we just use rounding f() with maximum coeff to allow
  // lifting all other terms? But then except for the heuristic the cut is
  // really similar to the cover cut.
  const IntegerValue positive_rhs = -static_cast<int64_t>(cut_.rhs);
  IntegerValue max_magnitude = positive_rhs;
  IntegerValue min_magnitude = kMaxIntegerValue;
  IntegerValue base_period = positive_rhs;
  for (const CutTerm& term : cut_.terms) {
    const IntegerValue magnitude = IntTypeAbs(term.coeff);
    max_magnitude = std::max(max_magnitude, magnitude);
    if (term.coeff < 0) {
      min_magnitude = std::min(min_magnitude, magnitude);
      base_period = std::max(base_period, magnitude);
    }
  }
  if (min_magnitude == kMaxIntegerValue) {
    timer.Advance(2 * cover_size, cut_.terms.size());
    return false;
  }

  const IntegerValue scaled_cap =
      std::min(IntegerValue(6000), kint64max / positive_rhs);
  const bool has_large_coeff = max_magnitude > 1'000'000;
  FillLargeDomainIndices(cut_, &large_domain_indices_);
  IntegerValue max_scaling(0);
  if (NeedsUnscaledStrengthening(cut_, large_domain_indices_, positive_rhs,
                                 scaled_cap, ib_processor)) {
    max_scaling =
        GetUnscaledOrSafeScaling(cut_, base_period, positive_rhs, scaled_cap);

    // GetSuperAdditiveStrengtheningMirFunction() caps its scaling at
    // kint64max / positive_rhs. The period computed below must be derived from
    // the same value, otherwise ExtendNegativeFunction() is not super-additive
    // and the lifted positive coefficients are invalid. When this cap does not
    // improve on scaled_cap, keep the default scaling.
    if (max_scaling < positive_rhs) {
      max_scaling = std::min(max_scaling, kint64max / positive_rhs);
      if (max_scaling <= scaled_cap) max_scaling = IntegerValue(0);
    }
  }
  // Only use the unscaled GetSuperAdditiveStrengtheningFunction() when exact
  // unscaled coefficients up to positive_rhs are safe; when ComputeMaxSafe
  // capped max_scaling below positive_rhs, use the scaled MIR function so the
  // safe scaling cap is actually enforced.
  const bool use_exact_unscaled = max_scaling >= positive_rhs;
  const bool use_capped_unscaled = max_scaling > 0 && !use_exact_unscaled;
  if (max_scaling == 0) max_scaling = scaled_cap;
  const bool use_scaling = use_capped_unscaled ||
                           (!use_exact_unscaled && has_large_coeff) ||
                           min_magnitude == 1 || min_magnitude >= positive_rhs;
  auto f =
      use_scaling
          ? GetSuperAdditiveStrengtheningMirFunction(positive_rhs, max_scaling)
          : GetSuperAdditiveStrengtheningFunction(positive_rhs, min_magnitude);

  // When f() is the identity on (-positive_rhs, 0) except for the truncation of
  // large magnitudes (the two "exact" cases below), it satisfies f(v) >= v for
  // v < 0, f(-positive_rhs) = -positive_rhs and, once extended, f(c) <= c for
  // c > 0. So if no complemented cover term is strictly strengthened and no
  // implied bound can decompose one into a larger Boolean coefficient, the cut
  // is dominated by the base constraint. Detecting this here avoids producing
  // "cuts" that are only violated by floating point drift, which was common on
  // finely discretized continuous variables.
  const bool f_is_exact = use_scaling
                              ? max_scaling >= positive_rhs
                              : min_magnitude < CeilRatio(positive_rhs, 2);
  if (f_is_exact) {
    bool strengthened = false;
    for (const CutTerm& term : cut_.terms) {
      if (term.coeff >= 0) continue;
      if (f(term.coeff) > term.coeff ||
          (ib_processor != nullptr &&
           (term.cached_implied_lb >= 0 || term.cached_implied_ub >= 0))) {
        strengthened = true;
        break;
      }
    }
    if (!strengthened) return false;
  }

  // Extend f() periodically so we can lift positive coefficients too. We
  // compute the minimum period >= max(positive_rhs, max_{c_i < 0} -c_i) for
  // which ExtendNegativeFunction(f, period) remains super-additive.
  IntegerValue period = base_period;
  if (use_scaling) {
    if (max_scaling > 1 && max_scaling < positive_rhs) {
      period = std::max(period,
                        CapAddI(positive_rhs - 1,
                                CeilRatio(positive_rhs - 1, max_scaling - 1)));
    }
  } else {
    if (CapProdI(3, min_magnitude) <= positive_rhs) {
      period = std::max(period, CapAddI(positive_rhs, 2 * min_magnitude - 2));
    } else {
      period = std::max(period, CapAddI(positive_rhs, positive_rhs - 2));
    }
  }
  timer.Advance(2 * cover_size,
                (ib_processor != nullptr ? 2 : 1) * cut_.terms.size());
  if (AtMinOrMaxInt64I(period)) return false;
  f = ExtendNegativeFunction(f, period);

  // Generate the cut.
  if (!gub_helper_.ApplyWithPostprocessing(f, period, ib_processor, &cut_)) {
    return false;
  }
  flow_stats_.postprocessing_stats.Add(gub_helper_.last_stats());
  ++flow_stats_.num_cuts;
  return true;
}

bool CoverCutHelper::TryWithLetchfordSouliLifting(
    const CutData& input_ct, ImpliedBoundsProcessor* ib_processor) {
  int cover_size;
  if (has_bool_base_ct_) {
    // We already called GetCoverSizeForBooleans() and ib_processor was nullptr,
    // so reuse that info.
    CHECK(ib_processor == nullptr);
    cover_size = bool_cover_size_;
    if (cover_size == 0) return false;
    InitializeCut(bool_base_ct_);
  } else {
    InitializeCut(input_ct);

    // Perform IB expansion with no restriction, all coeff should still be
    // positive.
    //
    // TODO(user): Merge Boolean terms that are complement of each other.
    if (ib_processor != nullptr) {
      DeterministicTimer<{.scale = 1.9e-08, .offset = 2.8e-07}> ib_timer(
          time_limit_, cut_.terms.size());
      std::vector<CutTerm>* new_bool_terms =
          ib_processor->ClearedMutableTempTerms();
      for (CutTerm& term : cut_.terms) {
        if (term.bound_diff <= 1) continue;
        if (ib_processor->TryToExpandWithLowerImpliedbound(
                /*complement=*/false, &term, &cut_.rhs, new_bool_terms)) {
          ++ls_stats_.num_initial_ibs;
        }
      }
      ib_processor->MutableCutBuilder()->AddOrMergeBooleanTerms(
          absl::MakeSpan(*new_bool_terms), &cut_);
    }

    // TODO(user): we currently only deal with Boolean in the cover. Fix.
    cover_size = GetCoverSizeForBooleans();
  }
  if (cover_size == 0) return false;

  const absl::int128 rhs = cut_.rhs;

  // Collect the weight in the cover.
  // Each weight is <= kMaxIntegerValue (< 2^63) and cover_size < 2^31, so sum
  // and all intermediate 128-bit products below stay strictly below 2^125.
  absl::int128 sum = 0;
  std::vector<IntegerValue> cover_weights;
  cover_weights.reserve(cover_size);
  for (int i = 0; i < cover_size; ++i) {
    CHECK_EQ(cut_.terms[i].bound_diff, 1);
    CHECK_GT(cut_.terms[i].coeff, 0);
    cover_weights.push_back(cut_.terms[i].coeff);
    sum += absl::int128(cut_.terms[i].coeff.value());
  }
  CHECK_GT(sum, rhs);

  // Compute the correct threshold so that if we round down larger weights to
  // p/q. We have sum of the weight in cover == base_rhs.
  absl::int128 p = 0;
  int64_t q = 0;
  absl::int128 previous_sum = 0;
  std::sort(cover_weights.begin(), cover_weights.end());
  for (int i = 0; i < cover_size; ++i) {
    q = static_cast<int64_t>(cover_weights.size() - i);
    if (previous_sum +
            absl::int128(cover_weights[i].value()) * absl::int128(q) >
        rhs) {
      p = rhs - previous_sum;
      break;
    }
    previous_sum += absl::int128(cover_weights[i].value());
  }
  CHECK_GE(q, 1);
  DCHECK_GE(p, 0);

  // Compute thresholds.
  // For the first q values, thresholds[i] is the smallest integer such that
  // q * thresholds[i] > p * (i + 1), i.e. floor(p * (i + 1) / q) + 1.
  // Decomposing p = (p / q) * q + (p % q) keeps every 128-bit product small.
  std::vector<absl::int128> thresholds;
  thresholds.reserve(cover_size);
  const absl::int128 q128(q);
  const absl::int128 p_div_q = p / q128;
  const absl::int128 p_mod_q = p % q128;
  for (int64_t i = 0; i < q; ++i) {
    const absl::int128 k(i + 1);
    thresholds.push_back(p_div_q * k + (p_mod_q * k) / q128 + 1);
  }

  // For the other values, we just add the weights.
  std::reverse(cover_weights.begin(), cover_weights.end());
  for (int i = static_cast<int>(q); i < cover_size; ++i) {
    thresholds.push_back(thresholds.back() +
                         absl::int128(cover_weights[i].value()));
  }
  CHECK_EQ(thresholds.back(), rhs + 1);

  // Generate the cut.
  //
  // Our algo is quadratic in worst case, but large coefficients should be
  // rare, and in practice we don't really see this.
  //
  // Note that this works for non-Booleans since we can just "theoretically"
  // split them as a sum of Booleans :) Probably a cleaner proof exists by just
  // using the super-additivity of the lifting function on [0, rhs].
  temp_cut_.rhs = cover_size - 1;
  temp_cut_.terms.clear();

  int num_lifts = 0;
  const int base_size = static_cast<int>(cut_.terms.size());
  DCHECK(std::is_sorted(thresholds.begin(), thresholds.end()));
  for (int i = 0; i < base_size; ++i) {
    const CutTerm& term = cut_.terms[i];
    const absl::int128 coeff(term.coeff.value());
    IntegerValue cut_coeff(1);
    if (coeff < thresholds[0]) {
      if (i >= cover_size) continue;
    } else {
      // The coefficient is the number of thresholds <= coeff.
      //
      // TODO(user): For exact multiple of p/q we can increase the coeff by 1/2.
      // See section in the paper on getting maximal super additive function.
      cut_coeff = IntegerValue(
          std::upper_bound(thresholds.begin(), thresholds.end(), coeff) -
          thresholds.begin());
      if (i >= cover_size) {
        ++num_lifts;
      } else if (cut_coeff > 1) {
        ++num_lifts;  // happens?
      }
    }

    temp_cut_.terms.push_back(term);
    temp_cut_.terms.back().coeff = cut_coeff;
  }

  if (temp_cut_.ComputeViolation() < kMinCutViolation) return false;
  cut_ = temp_cut_;
  ls_stats_.postprocessing_stats.num_lifts += num_lifts;
  ++ls_stats_.num_cuts;
  return true;
}

BoolRLTCutHelper::~BoolRLTCutHelper() {
  if (!VLOG_IS_ON(1)) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"bool_rlt/num_tried", num_tried_});
  stats.push_back({"bool_rlt/num_tried_factors", num_tried_factors_});
  shared_stats_->AddStats(stats);
}

void BoolRLTCutHelper::Initialize(absl::Span<const IntegerVariable> lp_vars) {
  product_detector_->InitializeBooleanRLTCuts(lp_vars, *lp_values_);
  enabled_ = product_detector_->HasSomeCandidates();
}

// TODO(user): do less work, add more stats.
bool BoolRLTCutHelper::TrySimpleSeparation(const CutData& input_ct) {
  if (!enabled_) return false;

  ++num_tried_;
  DCHECK(input_ct.AllCoefficientsArePositive());

  // We will list the interesting "factor" to try to multiply + linearize the
  // input constraint with.
  absl::flat_hash_set<IntegerVariable> to_try_set;
  std::vector<IntegerVariable> to_try;

  // We can look at the linearized factor * term and bound the activity delta
  // rescaled by 1 / factor.
  //
  // CASE          linearized_term       delta = term/factor - previous
  //
  // DROP,                             0                               0 - X
  // MC_CORMICK,  factor * ub - (ub - X)      (ub - X) * (1 - 1/factor) <= 0
  // SQUARE,                    factor=X                               1 - X
  // RLT,                     factor - P               1 - X - P/X  <= 1 - X
  //
  // TODO(user): detect earlier that a factor is not worth checking because
  // we already lose too much with the DROP/MC_CORMICK cases? Filter more?
  // I think we can probably evaluate the factor efficiency during the first
  // loop which usually has a small complexity compared to num_factor_to_try
  // times num filtered terms.
  filtered_input_.terms.clear();
  filtered_input_.rhs = input_ct.rhs;

  for (const CutTerm& term : input_ct.terms) {
    // The only options are DROP or MC_CORMICK, but the latter will unlikely
    // win.
    //
    // TODO(user): we never use factor with lp value < 1e-4, but we could use a
    // factor equal to 1.0 I think. Double check.
    if (!term.IsBoolean() && term.lp_value <= 1e-6) {
      continue;
    }

    // Here the MC_CORMICK will not lose much. And SQUARE or RLT cannot win
    // much, so we can assume there is no loss and just look for violated
    // subconstraint.
    if (term.LpDistToMaxValue() <= 1e-6) {
      filtered_input_.rhs -= absl::int128(term.coeff.value()) *
                             absl::int128(term.bound_diff.value());
      continue;
    }

    // Convert to var or -var (to mean 1 - var).
    //
    // TODO(user): We could keep for each factor the max gain, so that we
    // can decide if it is not even worth trying a factor.
    const IntegerVariable var = term.GetUnderlyingLiteralOrNone();
    if (var != kNoIntegerVariable) {
      for (const IntegerVariable factor :
           product_detector_->BoolRLTCandidates(NegationOf(var))) {
        if (to_try_set.insert(factor).second) to_try.push_back(factor);
      }
    }
    filtered_input_.terms.push_back(term);
  }

  // TODO(user): Avoid constructing the cut just to evaluate its efficacy.
  double best_efficacy = 1e-3;
  IntegerVariable best_factor = kNoIntegerVariable;
  for (const IntegerVariable factor : to_try) {
    ++num_tried_factors_;
    if (!TryProduct(factor, filtered_input_)) continue;

    // TODO(user): The computation of the norm is wrong if we have duplicate
    // terms.
    const double efficacy = cut_.ComputeEfficacy();
    if (efficacy > best_efficacy) {
      best_efficacy = efficacy;
      best_factor = factor;
    }
  }

  // If we found a good factor, apply it to the non-filtered base constraint.
  if (best_factor != kNoIntegerVariable) {
    return TryProduct(best_factor, input_ct);
  }
  return false;
}

namespace {

// Each bool * term can be linearized in a couple of ways.
// We will choose the best one.
enum class LinearizationOption {
  DROP,
  MC_CORMICK,
  IMPLICATION,
  RLT,
  RLT_ALT,
  SQUARE,
};

}  // namespace

double BoolRLTCutHelper::GetLiteralLpValue(IntegerVariable var) const {
  if (VariableIsPositive(var)) return (*lp_values_)[var];
  return 1.0 - (*lp_values_)[PositiveVariable(var)];
}

bool BoolRLTCutHelper::TryProduct(IntegerVariable factor,
                                  const CutData& input) {
  DeterministicTimer<{.scale = 5.3e-08, .offset = 1.3e-06}> timer(
      time_limit_, input.terms.size());
  cut_.terms.clear();
  cut_.rhs = 0;
  absl::int128 old_rhs = input.rhs;

  const double factor_lp = GetLiteralLpValue(factor);

  // Consider each term in sequence and linearize them.
  for (CutTerm term : input.terms) {
    LinearizationOption best_option = LinearizationOption::DROP;

    // Recover the "IntegerVariable" literal if any.
    const IntegerVariable var = term.GetUnderlyingLiteralOrNone();
    const bool is_literal = var != kNoIntegerVariable;

    // First option is if factor == var.
    if (factor == var) {
      // The term can be left unchanged.
      // Note that we "win" (factor_lp - factor_lp ^ 2) * coeff activity.
      best_option = LinearizationOption::SQUARE;
      cut_.terms.push_back(term);
      continue;
    }

    // If factor == NegationOf(var) our best linearization is unfortunately
    // just product >= 0.
    if (NegationOf(factor) == var) {
      best_option = LinearizationOption::DROP;
      continue;
    }

    // We start by the lp value for the drop option: simply dropping the term
    // since we know it is >= 0. We will choose the option with the highest
    // lp value, which is the one that "loses" the least activity.
    double best_lp = 0.0;

    // Second option, is complement it and use x * (1 - y) <= (1 - y):
    // x * [1 - (1 - y)] = x - x * (1 - y) >= x - (1 - y)
    const double complement_lp =
        static_cast<double>(term.bound_diff.value()) - term.lp_value;
    const double mc_cormick_lp = factor_lp - complement_lp;
    if (mc_cormick_lp > best_lp) {
      best_option = LinearizationOption::MC_CORMICK;
      best_lp = mc_cormick_lp;
    }

    if (is_literal) {
      // One option is to complement the term y and use a relation x * (1 - y)
      // <= u. so the lp is x - u. Note that this can be higher than x * y if
      // the bilinear relation is violated by the lp solution.
      const IntegerVariable ub_lit =
          product_detector_->LiteralProductUpperBound(factor, NegationOf(var));
      if (ub_lit != kNoIntegerVariable) {
        const double lit_lp = GetLiteralLpValue(ub_lit);
        if (factor_lp - lit_lp > best_lp) {
          best_option = LinearizationOption::RLT;
          best_lp = factor_lp - lit_lp;
        }
      }

      // We can actually also do:
      // x * y = (1 - (1 - x)) * y = y - (1 - x) * y >= y - u
      // Where (1 - x) * y <= u
      //
      // However this increase the number of non-zero of the cut.
      // TODO(user): Is this always good?
      const IntegerVariable other_option_lit =
          product_detector_->LiteralProductUpperBound(NegationOf(factor), var);
      if (other_option_lit != kNoIntegerVariable) {
        const double lit_lp = GetLiteralLpValue(other_option_lit);
        if (term.lp_value - lit_lp > best_lp) {
          best_option = LinearizationOption::RLT_ALT;
          best_lp = term.lp_value - lit_lp;
        }
      }

      // If l implies x and y, we have x * y >= l. We want to choose a l with
      // the highest lp value possible. Note that this covers x => y or y => x.
      //
      // Assuming we have proper clique cut, the lp value of l should be lower
      // than the one of x and y, so there is no point trying this "expensive
      // test" if we already have good bound.
      IntegerVariable lb_lit;
      if (std::min(factor_lp, term.lp_value) > best_lp + 1e-6) {
        // Note that it is important that factor is first for caching reasons.
        // See the implementation of LiteralProductLowerBound().
        lb_lit = product_detector_->LiteralProductLowerBound(factor, var);
        if (lb_lit != kNoIntegerVariable) {
          const double lb_value = GetLiteralLpValue(lb_lit);
          if (lb_value > best_lp) {
            best_option = LinearizationOption::IMPLICATION;
            best_lp = lb_value;
          }
        }
      }

      if (best_option == LinearizationOption::RLT) {
        // First complement to update rhs.
        term.Complement(&old_rhs);

        // Now we replace the term data.
        term.lp_value = GetLiteralLpValue(ub_lit);
        term.ReplaceExpressionByLiteral(ub_lit);
        cut_.terms.push_back(term);
        continue;
      }

      if (best_option == LinearizationOption::RLT_ALT) {
        // We use y - u.
        cut_.terms.push_back(term);

        CutTerm minus_u;
        minus_u.coeff = -term.coeff;
        minus_u.lp_value = GetLiteralLpValue(other_option_lit);
        minus_u.bound_diff = 1;
        minus_u.ReplaceExpressionByLiteral(other_option_lit);
        cut_.terms.push_back(minus_u);
        continue;
      }

      if (best_option == LinearizationOption::IMPLICATION) {
        VLOG(2) << "Implication " << factor_lp << " * " << term.lp_value
                << " >= " << GetLiteralLpValue(lb_lit) << " | " << factor
                << " x " << var << " >= " << lb_lit;
        term.lp_value = GetLiteralLpValue(lb_lit);
        term.ReplaceExpressionByLiteral(lb_lit);
        cut_.terms.push_back(term);
        continue;
      }
    }

    if (best_option == LinearizationOption::DROP) continue;

    // We just keep the complemented term.
    CHECK(best_option == LinearizationOption::MC_CORMICK);
    term.Complement(&old_rhs);
    cut_.terms.push_back(term);
  }

  // Finally we add the - factor * old_rhs term.
  // We can only do that if the old_rhs is not too big.
  //
  // TODO(user): Avoid right away large constraint coming from gomory...
  const absl::int128 limit(int64_t{1} << 50);
  if (old_rhs > limit || old_rhs < -limit) return false;

  CutTerm term;
  term.coeff = -IntegerValue(static_cast<int64_t>(old_rhs));
  term.lp_value = factor_lp;
  term.bound_diff = 1;
  term.ReplaceExpressionByLiteral(factor);
  cut_.terms.push_back(term);

  return true;
}

CutGenerator CreatePositiveMultiplicationCutGenerator(AffineExpression z,
                                                      AffineExpression x,
                                                      AffineExpression y,
                                                      int linearization_level,
                                                      Model* model) {
  CutGenerator result;
  if (z.var != kNoIntegerVariable) result.vars.push_back(z.var);
  if (x.var != kNoIntegerVariable) result.vars.push_back(x.var);
  if (y.var != kNoIntegerVariable) result.vars.push_back(y.var);

  IntegerTrail* const integer_trail = model->GetOrCreate<IntegerTrail>();
  Trail* trail = model->GetOrCreate<Trail>();

  result.generate_cuts = [z, x, y, linearization_level, model, trail,
                          integer_trail](LinearConstraintManager* manager) {
    if (trail->CurrentDecisionLevel() > 0 && linearization_level == 1) {
      return true;
    }
    const int64_t x_lb = integer_trail->LevelZeroLowerBound(x).value();
    const int64_t x_ub = integer_trail->LevelZeroUpperBound(x).value();
    const int64_t y_lb = integer_trail->LevelZeroLowerBound(y).value();
    const int64_t y_ub = integer_trail->LevelZeroUpperBound(y).value();

    // if x or y are fixed, the McCormick equations are exact.
    if (x_lb == x_ub || y_lb == y_ub) return true;

    // Check for overflow with the product of expression bounds and the
    // product of one expression bound times the constant part of the other
    // expression.
    const int64_t x_max_amp = std::max(std::abs(x_lb), std::abs(x_ub));
    const int64_t y_max_amp = std::max(std::abs(y_lb), std::abs(y_ub));
    constexpr int64_t kMaxSafeInteger = (int64_t{1} << 53) - 1;
    if (CapProd(y_max_amp, x_max_amp) > kMaxSafeInteger) return true;
    if (CapProd(y_max_amp, std::abs(x.constant.value())) > kMaxSafeInteger) {
      return true;
    }
    if (CapProd(x_max_amp, std::abs(y.constant.value())) > kMaxSafeInteger) {
      return true;
    }

    const auto& lp_values = manager->LpValues();
    const double x_lp_value = x.LpValue(lp_values);
    const double y_lp_value = y.LpValue(lp_values);
    const double z_lp_value = z.LpValue(lp_values);

    // TODO(user): As the bounds change monotonically, these cuts
    // dominate any previous one. Try to keep a reference to the cut and
    // replace it. Alternatively, add an API for a level-zero bound change
    // callback.

    // Cut -z + x_coeff * x + y_coeff* y <= rhs
    auto try_add_above_cut = [&](int64_t x_coeff, int64_t y_coeff,
                                 int64_t rhs) {
      if (-z_lp_value + x_lp_value * x_coeff + y_lp_value * y_coeff >=
          rhs + kMinCutViolation) {
        LinearConstraintBuilder cut(model, /*lb=*/kMinIntegerValue,
                                    /*ub=*/IntegerValue(rhs));
        cut.AddTerm(z, IntegerValue(-1));
        if (x_coeff != 0) cut.AddTerm(x, IntegerValue(x_coeff));
        if (y_coeff != 0) cut.AddTerm(y, IntegerValue(y_coeff));
        manager->AddCut(cut.Build(), "PositiveProduct");
      }
    };

    // Cut -z + x_coeff * x + y_coeff* y >= rhs
    auto try_add_below_cut = [&](int64_t x_coeff, int64_t y_coeff,
                                 int64_t rhs) {
      if (-z_lp_value + x_lp_value * x_coeff + y_lp_value * y_coeff <=
          rhs - kMinCutViolation) {
        LinearConstraintBuilder cut(model, /*lb=*/IntegerValue(rhs),
                                    /*ub=*/kMaxIntegerValue);
        cut.AddTerm(z, IntegerValue(-1));
        if (x_coeff != 0) cut.AddTerm(x, IntegerValue(x_coeff));
        if (y_coeff != 0) cut.AddTerm(y, IntegerValue(y_coeff));
        manager->AddCut(cut.Build(), "PositiveProduct");
      }
    };

    // McCormick relaxation of bilinear constraints. These 4 cuts are the
    // exact facets of the x * y polyhedron for a bounded x and y.
    //
    // Each cut corresponds to a plane that contains two of the lines
    // (x=x_lb), (x=x_ub), (y=y_lb), (y=y_ub). The easiest way to
    // understand them is to draw the x*y curves and see the 4
    // planes that correspond to the convex hull of the graph.
    try_add_above_cut(y_lb, x_lb, x_lb * y_lb);
    try_add_above_cut(y_ub, x_ub, x_ub * y_ub);
    try_add_below_cut(y_ub, x_lb, x_lb * y_ub);
    try_add_below_cut(y_lb, x_ub, x_ub * y_lb);
    return true;
  };

  return result;
}

LinearConstraint ComputeHyperplanAboveSquare(AffineExpression x,
                                             AffineExpression square,
                                             IntegerValue x_lb,
                                             IntegerValue x_ub) {
  const IntegerValue above_slope = x_ub + x_lb;
  LinearConstraintBuilder above_hyperplan(kMinIntegerValue, -x_lb * x_ub);
  above_hyperplan.AddTerm(square, 1);
  above_hyperplan.AddTerm(x, -above_slope);
  return above_hyperplan.Build();
}

LinearConstraint ComputeHyperplanBelowSquare(AffineExpression x,
                                             AffineExpression square,
                                             IntegerValue x_value) {
  const IntegerValue below_slope = 2 * x_value + 1;
  LinearConstraintBuilder below_hyperplan(-x_value - x_value * x_value,
                                          kMaxIntegerValue);
  below_hyperplan.AddTerm(square, 1);
  below_hyperplan.AddTerm(x, -below_slope);
  return below_hyperplan.Build();
}

CutGenerator CreateSquareCutGenerator(AffineExpression y, AffineExpression x,
                                      int linearization_level, Model* model) {
  CutGenerator result;
  if (x.var != kNoIntegerVariable) result.vars.push_back(x.var);
  if (y.var != kNoIntegerVariable) result.vars.push_back(y.var);

  Trail* trail = model->GetOrCreate<Trail>();
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  result.generate_cuts = [y, x, linearization_level, trail,
                          integer_trail](LinearConstraintManager* manager) {
    if (trail->CurrentDecisionLevel() > 0 && linearization_level == 1) {
      return true;
    }
    const IntegerValue x_ub = integer_trail->LevelZeroUpperBound(x);
    const IntegerValue x_lb = integer_trail->LevelZeroLowerBound(x);
    if (x_lb == x_ub) return true;

    // Check for potential overflows.
    if (x_ub > (int64_t{1} << 31)) return true;
    if (x_lb < -(int64_t{1} << 31)) return true;
    if (IntTypeAbs(x.coeff) > (int64_t{1} << 29) ||
        IntTypeAbs(x.constant) > (int64_t{1} << 29) ||
        IntTypeAbs(y.constant) > (int64_t{1} << 60)) {
      return true;
    }

    manager->AddCut(ComputeHyperplanAboveSquare(x, y, x_lb, x_ub),
                    "SquareUpper");

    const IntegerValue x_floor =
        static_cast<int64_t>(std::floor(x.LpValue(manager->LpValues())));
    manager->AddCut(ComputeHyperplanBelowSquare(x, y, x_floor), "SquareLower");
    return true;
  };

  return result;
}

LiteralIndex ImpliedBoundsProcessor::GetLiteralIndexForView(
    IntegerVariable literal_view) {
  if (integer_encoder_ == nullptr) return kNoLiteralIndex;
  const IntegerVariable pos_var = PositiveVariable(literal_view);
  DCHECK_EQ(integer_trail_->LevelZeroLowerBound(pos_var), IntegerValue(0));
  DCHECK_EQ(integer_trail_->LevelZeroUpperBound(pos_var), IntegerValue(1));
  const PositiveOnlyIndex index = GetPositiveOnlyIndex(literal_view);
  if (index >= var_to_literal_index_.size()) {
    var_to_literal_index_.resize(index.value() + 1, kNoLiteralIndex);
  }
  LiteralIndex li = var_to_literal_index_[index];
  if (li == kNoLiteralIndex) {
    li = integer_encoder_->GetAssociatedLiteral(
        IntegerLiteral::GreaterOrEqual(pos_var, IntegerValue(1)));
    var_to_literal_index_[index] = li;
  }
  if (li == kNoLiteralIndex) return kNoLiteralIndex;
  return VariableIsPositive(literal_view) ? li : Literal(li).NegatedIndex();
}

void ImpliedBoundsProcessor::SeparateAmoImpliedBoundCuts(
    IntegerVariable var, IntegerValue lb,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values) {
  if (lb == kMinIntegerValue) return;
  constexpr double kViolationTolerance = 1e-4;
  constexpr double kCliqueSumTolerance = 1.0 + 1e-4;
  constexpr int kMaxActiveEntries = 256;

  auto& active = tmp_active_entries_;
  // Keep only entries whose canonical literal belongs to at least one stored
  // At-Most-One constraint, then deduplicate equivalence classes keeping
  // max(diff) and the literal view with the largest bool_lp.
  int resolved = 0;
  for (ActiveIbEntry& e : active) {
    const LiteralIndex li = GetLiteralIndexForView(e.literal_view);
    if (li == kNoLiteralIndex) continue;
    const Literal rep = implications_->RepresentativeOf(Literal(li));
    if (implications_->AtMostOneIndices(rep).empty()) continue;
    e.literal = rep;
    active[resolved++] = e;
  }
  active.resize(resolved);
  if (active.size() < 2) return;

  std::sort(active.begin(), active.end(),
            [](const ActiveIbEntry& a, const ActiveIbEntry& b) {
              if (a.literal != b.literal) return a.literal < b.literal;
              if (a.literal_view != b.literal_view) {
                return a.literal_view < b.literal_view;
              }
              return a.diff > b.diff;
            });
  int new_size = 0;
  for (const ActiveIbEntry& e : active) {
    if (new_size > 0 && active[new_size - 1].literal == e.literal) {
      ActiveIbEntry& prev = active[new_size - 1];
      if (e.diff > prev.diff) prev.diff = e.diff;
      if (e.bool_lp > prev.bool_lp) {
        prev.bool_lp = e.bool_lp;
        prev.literal_view = e.literal_view;
      }
    } else {
      active[new_size++] = e;
    }
  }
  active.resize(new_size);
  if (active.size() < 2) return;

  if (active.size() > kMaxActiveEntries) {
    std::nth_element(
        active.begin(), active.begin() + kMaxActiveEntries, active.end(),
        [](const ActiveIbEntry& a, const ActiveIbEntry& b) {
          return ToDouble(a.diff) * a.bool_lp > ToDouble(b.diff) * b.bool_lp;
        });
    active.resize(kMaxActiveEntries);
  }

  // Group active entries by stored AMO constraint index and find the most
  // violated group whose AMO is respected by the current LP solution
  // (sum bool_lp <= 1 + tol).
  const int n = active.size();
  int64_t work = n;
  tmp_amo_entries_.clear();
  for (int i = 0; i < n; ++i) {
    const auto amo_indices = implications_->AtMostOneIndices(active[i].literal);
    work += amo_indices.size() + 1;
    for (const int amo_idx : amo_indices) {
      tmp_amo_entries_.push_back({amo_idx, i});
    }
  }
  amo_ib_work_in_call_ += work;
  if (time_limit_ != nullptr) {
    time_limit_->AdvanceDeterministicTime(work * 1e-8);
  }
  if (tmp_amo_entries_.size() < 2) return;

  std::sort(tmp_amo_entries_.begin(), tmp_amo_entries_.end());
  int best_start = -1;
  int best_end = -1;
  double best_rhs = 0.0;
  for (int start = 0; start < tmp_amo_entries_.size();) {
    int end = start + 1;
    while (end < tmp_amo_entries_.size() &&
           tmp_amo_entries_[end].first == tmp_amo_entries_[start].first) {
      ++end;
    }
    if (end - start >= 2) {
      double lp_sum = 0.0;
      double rhs = 0.0;
      for (int k = start; k < end; ++k) {
        const ActiveIbEntry& e = active[tmp_amo_entries_[k].second];
        lp_sum += e.bool_lp;
        rhs += ToDouble(e.diff) * e.bool_lp;
      }
      if (lp_sum <= kCliqueSumTolerance && rhs > best_rhs) {
        best_rhs = rhs;
        best_start = start;
        best_end = end;
      }
    }
    start = end;
  }

  const double var_slack_base = lp_values[var] - ToDouble(lb);
  if (best_start == -1 || var_slack_base - best_rhs >= -kViolationTolerance) {
    return;
  }

  // Emit sum_{i in best_group} diff_i * l_i - var <= -lb.
  absl::int128 ub = -absl::int128(lb.value());
  tmp_cut_terms_.clear();
  tmp_cut_terms_.push_back({PositiveVariable(var), VariableIsPositive(var)
                                                       ? IntegerValue(-1)
                                                       : IntegerValue(1)});
  for (int k = best_start; k < best_end; ++k) {
    const ActiveIbEntry& e = active[tmp_amo_entries_[k].second];
    const IntegerVariable pos_var = PositiveVariable(e.literal_view);
    if (VariableIsPositive(e.literal_view)) {
      tmp_cut_terms_.push_back({pos_var, e.diff});
    } else {
      tmp_cut_terms_.push_back({pos_var, -e.diff});
      ub -= absl::int128(e.diff.value());
    }
  }
  if (ub < absl::int128(kMinIntegerValue.value()) ||
      ub > absl::int128(kMaxIntegerValue.value())) {
    return;
  }
  LinearConstraint ib_cut;
  ib_cut.lb = kMinIntegerValue;
  ib_cut.ub = IntegerValue(static_cast<int64_t>(ub));
  if (!MergePositiveVariableTermsAndCheckForOverflow(&tmp_cut_terms_,
                                                     &ib_cut)) {
    return;
  }
  if (ib_cut.num_terms == 0) return;
  if (PossibleOverflow(*integer_trail_, ib_cut)) return;
  amo_ib_cut_pool_.AddCut(std::move(ib_cut), "IB_AMO", lp_values);
}

ImpliedBoundsProcessor::BestImpliedBoundInfo
ImpliedBoundsProcessor::GetCachedImpliedBoundInfo(IntegerVariable var) const {
  if (var >= 0 && var < is_cached_.size() && is_cached_[var]) {
    BestImpliedBoundInfo result = cache_[var];
    if (result.bool_var == kNoIntegerVariable) return BestImpliedBoundInfo();
    if (integer_trail_->IsFixed(result.bool_var)) return BestImpliedBoundInfo();
    return result;
  }
  return BestImpliedBoundInfo();
}

ImpliedBoundsProcessor::BestImpliedBoundInfo
ImpliedBoundsProcessor::ComputeBestImpliedBound(
    IntegerVariable var,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values) {
  if (var >= 0 && var < is_cached_.size() && is_cached_[var]) {
    return cache_[var];
  }
  BestImpliedBoundInfo result;
  double result_slack_lp_value = std::numeric_limits<double>::infinity();
  const IntegerValue lb = integer_trail_->LevelZeroLowerBound(var);
  const IntegerVariable lp_vars_size = lp_vars_.size();
  const auto lp_vars_view = lp_vars_.const_view();
  constexpr int64_t kMaxAmoIbWorkPerCall = 1'000'000;
  const bool collect_for_amo =
      implications_ != nullptr && implications_->HasAtMostOnes() &&
      integer_encoder_ != nullptr &&
      (trail_ == nullptr || trail_->CurrentDecisionLevel() == 0) &&
      amo_ib_work_in_call_ < kMaxAmoIbWorkPerCall;
  IntegerValue max_diff(0);
  double sum_lp = 0.0;
  double sum_diff_lp = 0.0;
  if (collect_for_amo) {
    tmp_active_entries_.clear();
  }
  for (const ImpliedBoundEntry& entry :
       implied_bounds_->GetImpliedBounds(var)) {
    // Only process entries with a Boolean variable currently part of the LP
    // we are considering for this cut.
    //
    // TODO(user): the more we use cuts, the less it makes sense to have a
    // lot of small independent LPs.
    const IntegerVariable pos_var = PositiveVariable(entry.literal_view);
    if (pos_var >= lp_vars_size || !lp_vars_view[pos_var]) {
      continue;
    }
    if (integer_trail_->IsFixedAtLevelZero(pos_var)) continue;

    // The equation is X = lb + diff * Bool + Slack where Bool is in [0, 1]
    // and slack in [0, ub - lb].
    const IntegerValue diff = entry.lower_bound - lb;
    CHECK_GE(diff, 0);
    const double bool_lp_value = VariableIsPositive(entry.literal_view)
                                     ? lp_values[entry.literal_view]
                                     : 1.0 - lp_values[pos_var];
    const double slack_lp_value =
        lp_values[var] - ToDouble(lb) - bool_lp_value * ToDouble(diff);

    if (collect_for_amo && diff > 0 && bool_lp_value > 1e-6) {
      if (diff > max_diff) max_diff = diff;
      sum_lp += bool_lp_value;
      sum_diff_lp += ToDouble(diff) * bool_lp_value;
      tmp_active_entries_.push_back(
          {Literal(kNoLiteralIndex), entry.literal_view, diff, bool_lp_value});
    }

    // If the implied bound equation is not respected, we just add it
    // to implied_bound_cuts, and skip the entry for now.
    if (slack_lp_value < -1e-4) {
      LinearConstraint ib_cut;
      ib_cut.lb = kMinIntegerValue;
      std::vector<std::pair<IntegerVariable, IntegerValue>> terms;
      if (VariableIsPositive(entry.literal_view)) {
        // X >= Indicator * (bound - lb) + lb
        terms.push_back({entry.literal_view, diff});
        terms.push_back({var, IntegerValue(-1)});
        ib_cut.ub = -lb;
      } else {
        // X >= -Indicator * (bound - lb) + bound
        terms.push_back({pos_var, -diff});
        terms.push_back({var, IntegerValue(-1)});
        ib_cut.ub = -entry.lower_bound;
      }
      CleanTermsAndFillConstraint(&terms, &ib_cut);
      ib_cut_pool_.AddCut(std::move(ib_cut), "IB", lp_values);
      continue;
    }

    // We look for tight implied bounds, and amongst the tightest ones, we
    // prefer larger coefficient in front of the Boolean.
    if (slack_lp_value + 1e-4 < result_slack_lp_value ||
        (slack_lp_value < result_slack_lp_value + 1e-4 &&
         entry.lower_bound > result.implied_bound)) {
      result_slack_lp_value = slack_lp_value;
      result.var_lp_value = lp_values[var];
      result.bool_lp_value = bool_lp_value;
      result.implied_bound = entry.lower_bound;
      result.bool_var = entry.literal_view;
    }
  }
  if (collect_for_amo && tmp_active_entries_.size() >= 2) {
    // Any AMO subset G with sum_{i in G} lp(l_i) <= 1 + 1e-4 satisfies
    // sum_{i in G} diff_i * lp(l_i) <= min(sum_diff_lp, max_diff * min(1+1e-4,
    // sum_lp)). Skip AMO lookup if even this upper bound cannot violate var >=
    // lb + rhs.
    const double upper_bound = std::min(
        sum_diff_lp, ToDouble(max_diff) * std::min(1.0 + 1e-4, sum_lp));
    if (lp_values[var] - ToDouble(lb) - upper_bound < -1e-4) {
      SeparateAmoImpliedBoundCuts(var, lb, lp_values);
    }
  }
  if (var >= cache_.size()) {
    cache_.resize(std::max<int>(var.value() + 1, 2 * cache_.size()));
  }
  if (var >= is_cached_.size()) {
    is_cached_.Resize(IntegerVariable(
        std::max<int>(var.value() + 1, 2 * is_cached_.size().value())));
  }
  cache_[var] = result;
  is_cached_.Set(var);
  return result;
}

void ImpliedBoundsProcessor::RecomputeCacheAndSeparateSomeImpliedBoundCuts(
    absl::Span<const IntegerVariable> lp_vars,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values) {
  amo_ib_work_in_call_ = 0;
  ib_cut_pool_.Clear();
  amo_ib_cut_pool_.Clear();
  if (cache_.size() < lp_values.size()) {
    cache_.resize(lp_values.size());
  }
  is_cached_.ClearAndResize(IntegerVariable(lp_values.size()));
  lp_vars_.ClearAndResize(IntegerVariable(lp_values.size()));
  for (const IntegerVariable var : lp_vars) {
    const IntegerVariable pos_var = PositiveVariable(var);
    if (pos_var >= 0 && pos_var < lp_vars_.size()) {
      lp_vars_.Set(pos_var);
    }
  }
  if (2 * lp_vars.size() <
      implied_bounds_->VariablesWithImpliedBounds().size()) {
    for (const IntegerVariable var : lp_vars) {
      const IntegerVariable pos_var = PositiveVariable(var);
      if (pos_var < 0 || pos_var >= lp_values.size()) continue;
      if (implied_bounds_->HasImpliedBounds(pos_var)) {
        ComputeBestImpliedBound(pos_var, lp_values);
      }
      const IntegerVariable neg_var = NegationOf(pos_var);
      if (neg_var < lp_values.size() &&
          implied_bounds_->HasImpliedBounds(neg_var)) {
        ComputeBestImpliedBound(neg_var, lp_values);
      }
    }
    return;
  }
  for (const IntegerVariable var :
       implied_bounds_->VariablesWithImpliedBounds()) {
    if (var >= lp_values.size() || !HasLpVariable(PositiveVariable(var))) {
      continue;
    }
    ComputeBestImpliedBound(var, lp_values);
  }
}

bool ImpliedBoundsProcessor::DecomposeWithImpliedLowerBound(
    const CutTerm& term, CutTerm& bool_term, CutTerm& slack_term) {
  // We only want to expand non-Boolean and non-slack terms!
  if (term.bound_diff <= 1) return false;
  if (!term.IsSimple()) return false;
  DCHECK_EQ(IntTypeAbs(term.expr_coeffs[0]), 1);

  // Try lower bounded direction for implied bound.
  // This kind should always be beneficial if it exists:
  //
  // Because X = bound_diff * B + S
  // We can replace coeff * X by the expression before applying f:
  //   = f(coeff * bound_diff) * B + f(coeff) * [X - bound_diff * B]
  //   = f(coeff) * X + (f(coeff * bound_diff) - f(coeff) * bound_diff] * B
  // So we can "lift" B into the cut with a non-negative coefficient.
  //
  // Note that this lifting is really the same as if we used that implied
  // bound before since in f(coeff * bound_diff) * B + f(coeff) * S, if we
  // replace S by its value [X - bound_diff * B] we get the same result.
  //
  // TODO(user): Ignore if bound_diff == 1 ? But we can still merge B with
  // another entry if it exists, so it can still be good in this case.
  //
  // TODO(user): Only do it if coeff_b > 0 ? But again we could still merge
  // B with an existing Boolean for a better cut even if coeff_b == 0.
  if (term.cached_implied_lb < 0) return false;
  if (term.expr_offset.value() == kint64min) return false;
  const BestImpliedBoundInfo info = cached_data_[term.cached_implied_lb];
  const IntegerValue lb = -term.expr_offset;
  IntegerValue bound_diff = term.expr_offset;
  if (!AddTo(info.implied_bound, &bound_diff)) return false;
  if (bound_diff <= 0) return false;

  // We have X/-X = info.diff * Boolean + slack.
  if (MulIntoOverflow(term.coeff, bound_diff, &bool_term.coeff)) {
    return false;
  }
  bool_term.expr_vars[0] = PositiveVariable(info.bool_var);
  bool_term.expr_coeffs[1] = 0;
  bool_term.bound_diff = IntegerValue(1);
  bool_term.lp_value = info.bool_lp_value;
  if (VariableIsPositive(info.bool_var)) {
    bool_term.expr_coeffs[0] = IntegerValue(1);
    bool_term.expr_offset = IntegerValue(0);
  } else {
    bool_term.expr_coeffs[0] = IntegerValue(-1);
    bool_term.expr_offset = IntegerValue(1);
  }

  // Create slack.
  // The expression is term.exp - bound_diff * bool_term
  // The variable shouldn't be the same.
  DCHECK_NE(term.expr_vars[0], bool_term.expr_vars[0]);
  slack_term.expr_vars[0] = term.expr_vars[0];
  slack_term.expr_coeffs[0] = term.expr_coeffs[0];
  slack_term.expr_vars[1] = bool_term.expr_vars[0];
  slack_term.expr_coeffs[1] = -bound_diff * bool_term.expr_coeffs[0];
  slack_term.expr_offset = term.expr_offset;
  if (!AddProductTo(-bound_diff, bool_term.expr_offset,
                    &slack_term.expr_offset)) {
    return false;
  }
  IntegerValue comp_offset = -slack_term.expr_offset;
  if (!AddTo(term.bound_diff, &comp_offset)) {
    return false;
  }

  slack_term.lp_value = info.SlackLpValue(lb);
  slack_term.coeff = term.coeff;
  slack_term.bound_diff = term.bound_diff;

  return true;
}

// We use the fact that calling DecomposeWithImpliedLowerBound() with
// term.Complement() gives us almost what we want. You have
// -complement(X) = -diff.B - slack
// - (diff - X) = -diff.(1 -(1- B)) - slack
// X = diff.(1 - B) - slack;
bool ImpliedBoundsProcessor::DecomposeWithImpliedUpperBound(
    const CutTerm& term, CutTerm& bool_term, CutTerm& slack_term) {
  absl::int128 unused = 0;
  CutTerm complement = term;
  complement.Complement(&unused);
  if (!DecomposeWithImpliedLowerBound(complement, bool_term, slack_term)) {
    return false;
  }
  // This is required not to have a constant term which might mess up our cut
  // heuristics.
  IntegerValue expected_abs_coeff;
  if (MulIntoOverflow(IntTypeAbs(term.bound_diff), IntTypeAbs(term.coeff),
                      &expected_abs_coeff) ||
      IntTypeAbs(bool_term.coeff) != expected_abs_coeff) {
    return false;
  }
  bool_term.Complement(&unused);
  CHECK_EQ(unused, absl::int128(0));
  return true;
}

std::tuple<int, int, int> ImpliedBoundsProcessor::PostprocessWithImpliedBound(
    const std::function<IntegerValue(IntegerValue)>& f, CutData* cut,
    IntegerValue max_safe_coeff) {
  int num_applied_lb = 0;
  int num_applied_ub = 0;

  CutTerm bool_term;
  CutTerm slack_term;
  CutTerm ub_bool_term;
  CutTerm ub_slack_term;

  tmp_terms_.clear();
  for (CutTerm& term : cut->terms) {
    if (term.bound_diff <= 1) continue;
    if (!term.IsSimple()) continue;
    if (term.coeff.value() == kint64min ||
        IntTypeAbs(term.coeff) > max_safe_coeff) {
      continue;
    }

    // Score is just the final lp value.
    // Higher is better since it is a <= constraint.
    double base_score;
    bool expand = false;
    if (DecomposeWithImpliedLowerBound(term, bool_term, slack_term) &&
        IntTypeAbs(bool_term.coeff) <= max_safe_coeff) {
      // This side is always good.
      //   c.X = c.d.B + c.S
      // applying f to the result we have f(c.d).B + f(c).[X - d.B]
      // which gives f(c).X + [f(c.d) - f(c).d].B
      // and the second term is always positive by super-additivity.
      expand = true;
      base_score = AsDouble(f(bool_term.coeff)) * bool_term.lp_value +
                   AsDouble(f(slack_term.coeff)) * slack_term.lp_value;
    } else {
      base_score = AsDouble(f(term.coeff)) * term.lp_value;
    }

    // Test if it is better to use this "bad" side.
    //
    // Use the implied bound on (-X) if it is beneficial to do so.
    // Like complementing, this is not always good.
    //
    // We have comp(X) = diff - X = diff * B + S
    //               X = diff * (1 - B) - S.
    // So if we apply f, we will get:
    //    f(coeff * diff) * (1 - B) + f(-coeff) * S
    // and substituting S = diff * (1 - B) - X, we get:
    //    -f(-coeff) * X + [f(coeff * diff) + f(-coeff) * diff] (1 - B).
    //
    // TODO(user): Note that while the violation might be higher, if the slack
    // becomes large this will result in a less powerful cut. Shall we do
    // that? It is a bit the same problematic with complementing.
    //
    // TODO(user): If the slack is close to zero, then this transformation
    // will always increase the violation. So we could potentially do it
    // before our divisor selection heuristic. But the norm of the final cut
    // will increase too.
    if (DecomposeWithImpliedUpperBound(term, ub_bool_term, ub_slack_term) &&
        IntTypeAbs(ub_bool_term.coeff) <= max_safe_coeff) {
      const double score =
          AsDouble(f(ub_bool_term.coeff)) * ub_bool_term.lp_value +
          AsDouble(f(ub_slack_term.coeff)) * ub_slack_term.lp_value;
      // Note that because the slack is of the opposite sign, we might
      // lose more, so we prefer to be a bit defensive.
      if (score > base_score + 1e-2) {
        ++num_applied_ub;
        term = ub_slack_term;
        tmp_terms_.push_back(ub_bool_term);
        continue;
      }
    }

    if (expand) {
      ++num_applied_lb;
      term = slack_term;
      tmp_terms_.push_back(bool_term);
    }
  }

  const int num_merges =
      cut_builder_.AddOrMergeBooleanTerms(absl::MakeSpan(tmp_terms_), cut);

  return {num_applied_lb, num_applied_ub, num_merges};
}

bool ImpliedBoundsProcessor::TryToExpandWithLowerImpliedbound(
    bool complement, CutTerm* term, absl::int128* rhs,
    std::vector<CutTerm>* new_bool_terms) {
  CutTerm bool_term;
  CutTerm slack_term;
  if (!DecomposeWithImpliedLowerBound(*term, bool_term, slack_term)) {
    return false;
  }

  // It should be good to use IB, but sometimes we have things like
  // 7.3 = 2 * bool@1 + 5.3 and the expanded Boolean is at its upper bound.
  // It is always good to complement such variable.
  //
  // Note that here we do more and just complement anything closer to UB.
  if (complement) {
    if (bool_term.lp_value > 0.5) {
      bool_term.Complement(rhs);
    }
    if (slack_term.lp_value > 0.5 * AsDouble(slack_term.bound_diff)) {
      slack_term.Complement(rhs);
    }
  }

  *term = slack_term;
  new_bool_terms->push_back(bool_term);
  return true;
}

bool ImpliedBoundsProcessor::TryToExpandWithImpliedBound(
    bool try_tight_upper_ib, bool complement, CutTerm* term, absl::int128* rhs,
    std::vector<CutTerm>* new_bool_terms) {
  CutTerm ub_bool_term;
  CutTerm ub_slack_term;
  if (try_tight_upper_ib && term->coeff > 0 && term->HasRelevantLpValue() &&
      DecomposeWithImpliedUpperBound(*term, ub_bool_term, ub_slack_term)) {
    CutTerm lb_bool_term;
    CutTerm lb_slack_term;
    const bool has_lb =
        DecomposeWithImpliedLowerBound(*term, lb_bool_term, lb_slack_term);
    if (!ub_slack_term.HasRelevantLpValue() &&
        (!has_lb || ub_slack_term.lp_value + 1e-4 < lb_slack_term.lp_value)) {
      if (complement && ub_bool_term.lp_value > 0.5) {
        ub_bool_term.Complement(rhs);
      }
      *term = ub_slack_term;
      new_bool_terms->push_back(ub_bool_term);
      return true;
    }
    if (has_lb && ub_slack_term.lp_value + 1e-2 < lb_slack_term.lp_value) {
      // Keep term simple so PostprocessWithImpliedBound() can compare upper vs
      // lower implied bounds once f() is known.
      return false;
    }
  }
  return TryToExpandWithLowerImpliedbound(complement, term, rhs,
                                          new_bool_terms);
}

bool ImpliedBoundsProcessor::CacheDataForCut(IntegerVariable first_slack,
                                             CutData* cut) {
  cached_data_.clear();

  const int size = cut->terms.size();
  for (int i = 0; i < size; ++i) {
    const CutTerm& term = cut->terms[i];
    if (!term.IsSimple()) continue;
    if (term.IsBoolean()) continue;
    if (term.expr_vars[0] >= first_slack) continue;

    // Cache the BestImpliedBoundInfo if relevant.
    const IntegerVariable ib_var = term.expr_coeffs[0] > 0
                                       ? term.expr_vars[0]
                                       : NegationOf(term.expr_vars[0]);
    BestImpliedBoundInfo lb_info = GetCachedImpliedBoundInfo(ib_var);
    if (lb_info.bool_var != kNoIntegerVariable) {
      cut->terms[i].cached_implied_lb = cached_data_.size();
      cached_data_.emplace_back(std::move(lb_info));
    }
    BestImpliedBoundInfo ub_info =
        GetCachedImpliedBoundInfo(NegationOf(ib_var));
    if (ub_info.bool_var != kNoIntegerVariable) {
      cut->terms[i].cached_implied_ub = cached_data_.size();
      cached_data_.emplace_back(std::move(ub_info));
    }
  }

  return !cached_data_.empty();
}

IntegerValue ImpliedBoundsProcessor::ImpliedRoundedUpValue(
    const CutTerm& term) const {
  double rounded = std::ceil(term.lp_value - 1e-6);
  if (term.IsSimple()) {
    if (term.cached_implied_lb >= 0) {
      const BestImpliedBoundInfo& lb_info =
          cached_data_[term.cached_implied_lb];
      const IntegerValue d_lb =
          CapAddI(lb_info.implied_bound, term.expr_offset);
      if (d_lb > 0 && lb_info.bool_lp_value > 1e-6) {
        rounded = std::max(
            rounded,
            std::ceil(term.lp_value +
                      ToDouble(d_lb) * (1.0 - lb_info.bool_lp_value) - 1e-6));
      }
    }
    if (term.cached_implied_ub >= 0) {
      const BestImpliedBoundInfo& ub_info =
          cached_data_[term.cached_implied_ub];
      const IntegerValue d_ub = CapSubI(
          ub_info.implied_bound, CapSubI(term.expr_offset, term.bound_diff));
      if (d_ub > 0 && ub_info.bool_lp_value < 1.0 - 1e-6) {
        rounded = std::max(
            rounded, std::ceil(term.lp_value +
                               ToDouble(d_ub) * ub_info.bool_lp_value - 1e-6));
      }
    }
  }
  return ClampRoundedDoubleToBound(rounded, term.bound_diff);
}

void SumOfAllDiffLowerBounder::Clear() {
  min_values_.clear();
  expr_mins_.clear();
}

void SumOfAllDiffLowerBounder::Add(const AffineExpression& expr, int num_exprs,
                                   const IntegerTrail& integer_trail) {
  expr_mins_.push_back(integer_trail.LevelZeroLowerBound(expr).value());

  if (integer_trail.IsFixed(expr)) {
    min_values_.insert(integer_trail.FixedValue(expr));
  } else {
    if (expr.coeff > 0) {
      int count = 0;
      for (const IntegerValue value :
           integer_trail.LevelZeroDomain(expr.var).Values()) {
        min_values_.insert(expr.ValueAt(value));
        if (++count >= num_exprs) break;
      }
    } else {
      int count = 0;
      for (const IntegerValue value :
           integer_trail.LevelZeroDomain(expr.var).Negation().Values()) {
        min_values_.insert(-expr.ValueAt(value));
        if (++count >= num_exprs) break;
      }
    }
  }
}

IntegerValue SumOfAllDiffLowerBounder::SumOfMinDomainValues() {
  int count = 0;
  IntegerValue sum = 0;
  for (const IntegerValue value : min_values_) {
    // Returns no bound on overflow.
    if (AddIntoOverflow(value.value(), sum.mutable_value())) {
      return kMinIntegerValue;
    }
    if (++count >= expr_mins_.size()) break;
  }
  return std::max(sum, kMinIntegerValue);
}

IntegerValue SumOfAllDiffLowerBounder::SumOfDifferentMins() {
  std::sort(expr_mins_.begin(), expr_mins_.end());
  IntegerValue tmp_value = kMinIntegerValue;
  IntegerValue result = 0;
  for (const IntegerValue value : expr_mins_) {
    // Make sure values are different.
    tmp_value = std::max(tmp_value + 1, value);
    // Returns no bound on overflow.
    if (AddIntoOverflow(tmp_value.value(), result.mutable_value())) {
      return kMinIntegerValue;
    }
  }
  return std::max(result, kMinIntegerValue);
}

IntegerValue SumOfAllDiffLowerBounder::GetBestLowerBound(std::string& suffix) {
  const IntegerValue domain_bound = SumOfMinDomainValues();
  const IntegerValue alldiff_bound = SumOfDifferentMins();
  if (domain_bound > alldiff_bound) {
    suffix = "d";
    return domain_bound;
  }
  suffix = alldiff_bound > domain_bound ? "a" : "e";
  return alldiff_bound;
}

namespace {

void TryToGenerateAllDiffCut(
    absl::Span<const std::pair<double, AffineExpression>> sorted_exprs_lp,
    const IntegerTrail& integer_trail,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    TopNCuts& top_n_cuts, Model* model) {
  const int num_exprs = sorted_exprs_lp.size();

  // TODO(user): check if it is worth to compute the best possible
  // required_min_sum/required_max_sum for small number of variables using
  // SimpleMinCostFlow to match variables with domain values.
  std::vector<AffineExpression> current_set_exprs;
  SumOfAllDiffLowerBounder diff_mins;
  SumOfAllDiffLowerBounder negated_diff_maxes;

  double sum = 0.0;

  for (const auto& [expr_lp, expr] : sorted_exprs_lp) {
    sum += expr_lp;
    diff_mins.Add(expr, num_exprs, integer_trail);
    negated_diff_maxes.Add(expr.Negated(), num_exprs, integer_trail);
    current_set_exprs.push_back(expr);
    CHECK_EQ(current_set_exprs.size(), diff_mins.size());
    CHECK_EQ(current_set_exprs.size(), negated_diff_maxes.size());
    std::string min_suffix;
    const IntegerValue required_min_sum =
        diff_mins.GetBestLowerBound(min_suffix);
    std::string max_suffix;
    const IntegerValue required_max_sum =
        -negated_diff_maxes.GetBestLowerBound(max_suffix);
    if (required_max_sum >= kMaxIntegerValue ||
        required_min_sum <= kMinIntegerValue) {
      continue;
    }
    if (required_min_sum > required_max_sum) {
      // This can happen for infeasible problems. For example, if we have three
      // boolean variables b1, b2, b3 and v with a domain [0,2][10], we will
      // have:
      // required_min_sum = max(0 + 1 + 2 + 3, 0 + 1 + 2 + 10) = 13
      // required_max_sum = min(10 + 1 + 0 - 1, 10 + 2 + 1 + 0) = 10
      continue;
    }
    if (sum < ToDouble(required_min_sum) - kMinCutViolation ||
        sum > ToDouble(required_max_sum) + kMinCutViolation) {
      LinearConstraintBuilder cut(model, required_min_sum, required_max_sum);
      for (AffineExpression expr : current_set_exprs) {
        cut.AddTerm(expr, IntegerValue(1));
      }
      LinearConstraint ct;
      if (cut.BuildIntoConstraintAndCheckOverflow(&ct)) {
        top_n_cuts.AddCut(std::move(ct),
                          absl::StrCat("AllDiff_", min_suffix, max_suffix),
                          lp_values);
      }

      // NOTE: We can extend the current set but it is more helpful to generate
      // the cut on a different set of variables so we reset the counters.
      sum = 0.0;
      current_set_exprs.clear();
      diff_mins.Clear();
      negated_diff_maxes.Clear();
    }
  }
}

}  // namespace

CutGenerator CreateAllDifferentCutGenerator(
    absl::Span<const AffineExpression> exprs, Model* model) {
  CutGenerator result;
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();

  for (const AffineExpression& expr : exprs) {
    if (!integer_trail->IsFixed(expr)) {
      result.vars.push_back(expr.var);
    }
  }
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  Trail* trail = model->GetOrCreate<Trail>();
  result.generate_cuts =
      [exprs = std::vector<AffineExpression>(exprs.begin(), exprs.end()),
       integer_trail, trail, model](LinearConstraintManager* manager) {
        // These cuts work at all levels but the generator adds too many cuts on
        // some instances and degrades performance, so we only use it at level
        // 0.
        if (trail->CurrentDecisionLevel() > 0) return true;
        const auto& lp_values = manager->LpValues();
        std::vector<std::pair<double, AffineExpression>> sorted_exprs;
        for (const AffineExpression expr : exprs) {
          if (integer_trail->LevelZeroLowerBound(expr) ==
              integer_trail->LevelZeroUpperBound(expr)) {
            continue;
          }
          sorted_exprs.push_back(std::make_pair(expr.LpValue(lp_values), expr));
        }

        std::sort(sorted_exprs.begin(), sorted_exprs.end(),
                  [](std::pair<double, AffineExpression>& a,
                     const std::pair<double, AffineExpression>& b) {
                    return a.first < b.first;
                  });

        TopNCuts top_n_cuts(5);
        TryToGenerateAllDiffCut(sorted_exprs, *integer_trail, lp_values,
                                top_n_cuts, model);
        // Other direction.
        std::reverse(sorted_exprs.begin(), sorted_exprs.end());
        TryToGenerateAllDiffCut(sorted_exprs, *integer_trail, lp_values,
                                top_n_cuts, model);
        top_n_cuts.TransferToManager(manager);
        return true;
      };
  VLOG(2) << "Created all_diff cut generator of size: " << exprs.size();
  return result;
}

namespace {
// Returns max((w2i - w1i)*Li, (w2i - w1i)*Ui).
IntegerValue MaxCornerDifference(const IntegerVariable var,
                                 const IntegerValue w1_i,
                                 const IntegerValue w2_i,
                                 const IntegerTrail& integer_trail) {
  const IntegerValue lb = integer_trail.LevelZeroLowerBound(var);
  const IntegerValue ub = integer_trail.LevelZeroUpperBound(var);
  return std::max((w2_i - w1_i) * lb, (w2_i - w1_i) * ub);
}

// This is the coefficient of zk in the cut, where k = max_index.
// MPlusCoefficient_ki = max((wki - wI(i)i) * Li,
//                           (wki - wI(i)i) * Ui)
//                     = max corner difference for variable i,
//                       target expr I(i), max expr k.
// The coefficient of zk is Sum(i=1..n)(MPlusCoefficient_ki) + bk
//
// Returns nullopt if the computation overflows.
std::optional<IntegerValue> MPlusCoefficient(
    absl::Span<const IntegerVariable> x_vars,
    absl::Span<const LinearExpression> exprs,
    const util_intops::StrongVector<IntegerVariable, int>& variable_partition,
    const int max_index, const IntegerTrail& integer_trail) {
  IntegerValue coeff = exprs[max_index].offset;
  // TODO(user): This algo is quadratic since GetCoefficientOfPositiveVar()
  // is linear. This can be optimized (better complexity) if needed.
  for (const IntegerVariable var : x_vars) {
    const int target_index = variable_partition[var];
    if (max_index != target_index) {
      const IntegerValue corner_diff = MaxCornerDifference(
          var, GetCoefficientOfPositiveVar(var, exprs[target_index]),
          GetCoefficientOfPositiveVar(var, exprs[max_index]), integer_trail);
      if (!AddTo(corner_diff, &coeff)) {
        return std::nullopt;
      }
    }
  }
  return coeff;
}

// Compute the value of
// rhs = wI(i)i * xi + Sum(k=1..d)(MPlusCoefficient_ki * zk)
// for variable xi for given target index I(i).
double ComputeContribution(
    const IntegerVariable xi_var, absl::Span<const IntegerVariable> z_vars,
    absl::Span<const LinearExpression> exprs,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    const IntegerTrail& integer_trail, const int target_index) {
  CHECK_GE(target_index, 0);
  CHECK_LT(target_index, exprs.size());
  const LinearExpression& target_expr = exprs[target_index];
  const double xi_value = lp_values[xi_var];
  const IntegerValue wt_i = GetCoefficientOfPositiveVar(xi_var, target_expr);
  double contrib = ToDouble(wt_i) * xi_value;
  for (int expr_index = 0; expr_index < exprs.size(); ++expr_index) {
    if (expr_index == target_index) continue;
    const LinearExpression& max_expr = exprs[expr_index];
    const double z_max_value = lp_values[z_vars[expr_index]];
    const IntegerValue corner_value = MaxCornerDifference(
        xi_var, wt_i, GetCoefficientOfPositiveVar(xi_var, max_expr),
        integer_trail);
    contrib += ToDouble(corner_value) * z_max_value;
  }
  return contrib;
}
}  // namespace

CutGenerator CreateLinMaxCutGenerator(const IntegerVariable target,
                                      absl::Span<const LinearExpression> exprs,
                                      absl::Span<const IntegerVariable> z_vars,
                                      Model* model) {
  CutGenerator result;
  std::vector<IntegerVariable> x_vars;
  result.vars.reserve(1 + exprs.size());
  result.vars.push_back(PositiveVariable(target));
  const int num_exprs = exprs.size();
  for (int i = 0; i < num_exprs; ++i) {
    result.vars.push_back(z_vars[i]);
    x_vars.insert(x_vars.end(), exprs[i].vars.begin(), exprs[i].vars.end());
  }
  gtl::STLSortAndRemoveDuplicates(&x_vars);
  // All expressions should only contain positive variables.
  DCHECK(std::all_of(x_vars.begin(), x_vars.end(), [](IntegerVariable var) {
    return VariableIsPositive(var);
  }));
  result.vars.insert(result.vars.end(), x_vars.begin(), x_vars.end());

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  result.generate_cuts =
      [x_vars,
       z_vars = std::vector<IntegerVariable>(z_vars.begin(), z_vars.end()),
       target, num_exprs,
       exprs = std::vector<LinearExpression>(exprs.begin(), exprs.end()),
       integer_trail, model](LinearConstraintManager* manager) {
        const auto& lp_values = manager->LpValues();
        util_intops::StrongVector<IntegerVariable, int> variable_partition(
            lp_values.size(), -1);
        util_intops::StrongVector<IntegerVariable, double>
            variable_partition_contrib(lp_values.size(),
                                       std::numeric_limits<double>::infinity());
        for (int expr_index = 0; expr_index < num_exprs; ++expr_index) {
          for (const IntegerVariable var : x_vars) {
            const double contribution = ComputeContribution(
                var, z_vars, exprs, lp_values, *integer_trail, expr_index);
            const double prev_contribution = variable_partition_contrib[var];
            if (contribution < prev_contribution) {
              variable_partition[var] = expr_index;
              variable_partition_contrib[var] = contribution;
            }
          }
        }

        LinearConstraintBuilder cut(model, /*lb=*/IntegerValue(0),
                                    /*ub=*/kMaxIntegerValue);
        double violation = lp_values[target];
        cut.AddTerm(target, IntegerValue(-1));

        for (const IntegerVariable xi_var : x_vars) {
          const int input_index = variable_partition[xi_var];
          const LinearExpression& expr = exprs[input_index];
          const IntegerValue coeff = GetCoefficientOfPositiveVar(xi_var, expr);
          if (coeff != IntegerValue(0)) {
            cut.AddTerm(xi_var, coeff);
          }
          violation -= ToDouble(coeff) * lp_values[xi_var];
        }
        for (int expr_index = 0; expr_index < num_exprs; ++expr_index) {
          const IntegerVariable z_var = z_vars[expr_index];
          const std::optional<IntegerValue> z_coeff = MPlusCoefficient(
              x_vars, exprs, variable_partition, expr_index, *integer_trail);
          if (!z_coeff.has_value()) return true;
          if (*z_coeff != IntegerValue(0)) {
            cut.AddTerm(z_var, *z_coeff);
          }
          violation -= ToDouble(*z_coeff) * lp_values[z_var];
        }
        if (violation > 1e-2) {
          LinearConstraint ct;
          if (cut.BuildIntoConstraintAndCheckOverflow(&ct)) {
            manager->AddCut(std::move(ct), "LinMax");
          }
        }
        return true;
      };
  return result;
}

namespace {

IntegerValue EvaluateMaxAffine(
    absl::Span<const std::pair<IntegerValue, IntegerValue>> affines,
    IntegerValue x) {
  IntegerValue y = kMinIntegerValue;
  for (const auto& p : affines) {
    y = std::max(y, x * p.first + p.second);
  }
  return y;
}

}  // namespace

bool BuildMaxAffineUpConstraint(
    const LinearExpression& target, IntegerVariable var,
    absl::Span<const std::pair<IntegerValue, IntegerValue>> affines,
    Model* model, LinearConstraintBuilder* builder) {
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  const IntegerValue x_min = integer_trail->LevelZeroLowerBound(var);
  const IntegerValue x_max = integer_trail->LevelZeroUpperBound(var);

  const IntegerValue y_at_min = EvaluateMaxAffine(affines, x_min);
  const IntegerValue y_at_max = EvaluateMaxAffine(affines, x_max);

  const IntegerValue delta_x = x_max - x_min;
  const IntegerValue delta_y = y_at_max - y_at_min;

  // target <= y_at_min + (delta_y / delta_x) * (var - x_min)
  // delta_x * target <= delta_x * y_at_min + delta_y * (var - x_min)
  // -delta_y * var + delta_x * target <= delta_x * y_at_min - delta_y * x_min
  //
  // Checks the rhs for overflows.
  if (ProdOverflow(delta_x, y_at_max) || ProdOverflow(delta_y, x_max)) {
    return false;
  }
  IntegerValue rhs = 0;
  if (!AddProductTo(delta_x, y_at_min, &rhs) ||
      !AddProductTo(delta_y, -x_min, &rhs)) {
    return false;
  }

  // Checks target * delta_x for overflow.
  IntegerValue abs_magnitude = IntTypeAbs(target.offset);
  for (int i = 0; i < target.vars.size(); ++i) {
    const IntegerVariable var = target.vars[i];
    const IntegerValue var_min = integer_trail->LevelZeroLowerBound(var);
    const IntegerValue var_max = integer_trail->LevelZeroUpperBound(var);
    if (!AddProductTo(std::max(IntTypeAbs(var_min), IntTypeAbs(var_max)),
                      IntTypeAbs(target.coeffs[i]), &abs_magnitude)) {
      return false;
    }
  }
  if (ProdOverflow(abs_magnitude, delta_x)) {
    return false;
  }

  builder->ResetBounds(kMinIntegerValue, rhs);
  builder->AddLinearExpression(target, delta_x);
  builder->AddTerm(var, -delta_y);

  // Prevent creating constraints that can overflow.
  LinearConstraint ct;
  if (!builder->BuildIntoConstraintAndCheckOverflow(&ct)) return false;
  if (!ValidateLinearConstraintForOverflow(ct, *integer_trail)) {
    VLOG(2) << "Linear constraint can cause overflow: " << ct;
    return false;
  }

  return true;
}

CutGenerator CreateMaxAffineCutGenerator(
    LinearExpression target, IntegerVariable var,
    std::vector<std::pair<IntegerValue, IntegerValue>> affines,
    std::string cut_name, Model* model) {
  CutGenerator result;
  result.vars = target.vars;
  result.vars.push_back(var);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  result.generate_cuts = [target = std::move(target), var,
                          affines = std::move(affines),
                          cut_name = std::move(cut_name), integer_trail,
                          model](LinearConstraintManager* manager) {
    if (integer_trail->IsFixed(var)) return true;
    LinearConstraintBuilder builder(model);
    if (BuildMaxAffineUpConstraint(target, var, affines, model, &builder)) {
      manager->AddCut(builder.Build(), cut_name);
    }
    return true;
  };
  return result;
}

CutGenerator CreateCliqueCutGenerator(
    absl::Span<const IntegerVariable> base_variables, Model* model) {
  // Filter base_variables to only keep the ones with a literal view, and
  // do the conversion.
  std::vector<IntegerVariable> variables;
  std::vector<Literal> literals;
  absl::flat_hash_map<LiteralIndex, IntegerVariable> positive_map;
  absl::flat_hash_map<LiteralIndex, IntegerVariable> negative_map;
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  TimeLimit* time_limit = model->GetOrCreate<TimeLimit>();
  {
    DeterministicTimer<{.scale = 3.7e-07}> timer(time_limit);
    uint64_t work_done = 0;
    for (const IntegerVariable var : base_variables) {
      if (integer_trail->LowerBound(var) != IntegerValue(0)) continue;
      if (integer_trail->UpperBound(var) != IntegerValue(1)) continue;
      ++work_done;
      const LiteralIndex literal_index = encoder->GetAssociatedLiteral(
          IntegerLiteral::GreaterOrEqual(var, IntegerValue(1)));
      if (literal_index != kNoLiteralIndex) {
        variables.push_back(var);
        literals.push_back(Literal(literal_index));
        positive_map[literal_index] = var;
        negative_map[Literal(literal_index).NegatedIndex()] = var;
      }
    }
    timer.Advance(work_done);
  }
  CutGenerator result;
  result.vars = variables;
  auto* implication_graph = model->GetOrCreate<BinaryImplicationGraph>();
  result.only_run_at_level_zero = true;
  result.generate_cuts = [variables, literals, implication_graph, positive_map,
                          negative_map,
                          model](LinearConstraintManager* manager) {
    std::vector<double> packed_values;
    std::vector<double> packed_reduced_costs;
    const auto& lp_values = manager->LpValues();
    const auto& reduced_costs = manager->ReducedCosts();
    for (int i = 0; i < literals.size(); ++i) {
      packed_values.push_back(lp_values[variables[i]]);
      packed_reduced_costs.push_back(reduced_costs[variables[i]]);
    }
    const std::vector<std::vector<Literal>> at_most_ones =
        implication_graph->GenerateAtMostOnesWithLargeWeight(
            literals, packed_values, packed_reduced_costs);

    for (const std::vector<Literal>& at_most_one : at_most_ones) {
      // We need to express such "at most one" in terms of the initial
      // variables, so we do not use the
      // LinearConstraintBuilder::AddLiteralTerm() here.
      LinearConstraintBuilder builder(model, IntegerValue(kint64min),
                                      IntegerValue(1));
      for (const Literal l : at_most_one) {
        if (positive_map.contains(l.Index())) {
          builder.AddTerm(positive_map.at(l.Index()), IntegerValue(1));
        } else {
          // Add 1 - X to the linear constraint.
          builder.AddTerm(negative_map.at(l.Index()), IntegerValue(-1));
          builder.AddConstant(IntegerValue(1));
        }
      }

      manager->AddCut(builder.Build(), "Clique");
    }
    return true;
  };
  return result;
}

}  // namespace sat
}  // namespace operations_research
