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

#include "ortools/sat/constraint_encodings/detect_no_overlap_2d.h"

#include <algorithm>
#include <array>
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
#include "ortools/sat/constraint_encodings/encoding_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

constexpr int64_t kSafeIntervalBound2D = kint64max / 8;

bool NegateLinearBounds(int64_t* lb, int64_t* ub) {
  if (*lb == kint64min && *ub == kint64max) return false;
  if (*lb == kint64max || *ub == kint64min) return false;
  const int64_t new_lb = (*ub == kint64max) ? kint64min : -(*ub);
  const int64_t new_ub = (*lb == kint64min) ? kint64max : -(*lb);
  *lb = new_lb;
  *ub = new_ub;
  return true;
}

// Positive affine interval length `offset + delta * rot_var`, where
// `rot_var == -1` indicates a constant size `offset >= 1` and otherwise
// `rot_var` is a [0, 1] variable with `min(offset, offset + delta) >= 1`.
struct AffineSize {
  int rot_var = -1;
  int64_t offset = 0;
  int64_t delta = 0;

  int64_t MinSize() const {
    return rot_var < 0 ? offset : std::min(offset, offset + delta);
  }
  int64_t MaxSize() const {
    return rot_var < 0 ? offset : std::max(offset, offset + delta);
  }
  int64_t ValueAtZero() const { return offset; }
  int64_t ValueAtOne() const { return rot_var < 0 ? offset : offset + delta; }

  bool IsValid() const {
    if (offset <= 0 || offset >= kSafeIntervalBound2D) return false;
    if (rot_var < 0) return delta == 0;
    if (delta == 0) return false;
    if (AddOverflows(offset, delta)) return false;
    const int64_t s1 = offset + delta;
    return s1 >= 1 && s1 < kSafeIntervalBound2D;
  }

  // Returns true iff every assignment `r in {0, 1}` gives `*this >= other`,
  // i.e., using `*this` as interval size guarantees `other`'s separation.
  bool Dominates(const AffineSize& other) const {
    if (other.rot_var < 0) return MinSize() >= other.offset;
    if (rot_var == other.rot_var) {
      return ValueAtZero() >= other.ValueAtZero() &&
             ValueAtOne() >= other.ValueAtOne();
    }
    return MinSize() >= other.MaxSize();
  }
};

AffineSize PointwiseMinSize(const AffineSize& a, const AffineSize& b) {
  if (a.rot_var < 0 && b.rot_var < 0) {
    return AffineSize{.rot_var = -1, .offset = std::min(a.offset, b.offset)};
  }
  if (a.rot_var == b.rot_var || a.rot_var < 0 || b.rot_var < 0) {
    const int common_rot = a.rot_var >= 0 ? a.rot_var : b.rot_var;
    const int64_t s0 = std::min(a.ValueAtZero(), b.ValueAtZero());
    const int64_t s1 = std::min(a.ValueAtOne(), b.ValueAtOne());
    if (s0 == s1) return AffineSize{.rot_var = -1, .offset = s0, .delta = 0};
    return AffineSize{.rot_var = common_rot, .offset = s0, .delta = s1 - s0};
  }
  // Incompatible rotation variables: fall back to constant minimum.
  return AffineSize{
      .rot_var = -1, .offset = std::min(a.MinSize(), b.MinSize()), .delta = 0};
}

// Guarded directional separation extracted from a canonical `kLinear` row:
//   forward == true  => (g1 && g2) => u + size <= v
//   forward == false => (g1 && g2) => v + size <= u
// Invariants: `u < v`, `g1 != kNoLiteral`, `g2 == kNoLiteral` for 1-guard or
// `PositiveRef(g1) < PositiveRef(g2)` for 2-guard.
struct PairSeparation {
  int ct_index = -1;
  int u = -1;
  int v = -1;
  int g1 = kNoLiteral;
  int g2 = kNoLiteral;
  bool forward = true;
  bool inactive_side_redundant = false;
  AffineSize size;
};

// Coupled 2D disjunction between disjoint variable pairs `P = (u1, v1)` and
// `Q = (u2, v2)`:
//   (u1 + p_fwd <= v1) || (v1 + p_bwd <= u1) ||
//   (u2 + q_fwd <= v2) || (v2 + q_bwd <= u2).
struct BoxPairDisjunction {
  int u1 = -1;
  int v1 = -1;
  int u2 = -1;
  int v2 = -1;
  AffineSize p_fwd;
  AffineSize p_bwd;
  AffineSize q_fwd;
  AffineSize q_bwd;
};

struct RawFourBoolCandidate {
  int clause_ct = -1;
  std::array<int, 4> lits = {};
  std::array<PairSeparation, 4> seps = {};
};

std::optional<std::pair<int, int>> MakeCanonicalGuardPair(
    absl::Span<const int> lits) {
  absl::InlinedVector<int, 3> active;
  for (const int lit : lits) {
    if (lit != kNoLiteral) active.push_back(lit);
  }
  gtl::STLSortAndRemoveDuplicates(&active);
  if (active.empty() || active.size() > 2) return std::nullopt;
  if (active.size() == 2 && PositiveRef(active[0]) == PositiveRef(active[1])) {
    return std::nullopt;
  }
  if (active.size() == 1) return std::make_pair(active[0], kNoLiteral);
  return PositiveRef(active[0]) < PositiveRef(active[1])
             ? std::make_pair(active[0], active[1])
             : std::make_pair(active[1], active[0]);
}

// ============================================================================
// Step 1: Collect guarded coordinate separations
//
// State entering Step 1: the canonical model in `*context`.
// State leaving Step 1: guarded separations `(u, v, g_1, g_2, S, dir)` with
// their row index and `inactive_side_redundant` flag.
// ============================================================================

struct BoolCoeffTerm {
  int var;
  int64_t coeff;
};

// Evaluates `(bound - sum) / g` rounding conservatively in the tight direction:
//   check_ub: g * (u - v) <= eff_bound  => u + (-floor(eff_bound / g)) <= v
//   !check_ub: g * (u - v) >= eff_bound => v + ceil(eff_bound / g) <= u.
std::optional<int64_t> ComputeTightLag(int64_t eff_bound, int64_t g,
                                       bool check_ub) {
  if (check_ub) {
    const int64_t rhs =
        FloorRatio(IntegerValue(eff_bound), IntegerValue(g)).value();
    if (rhs <= kint64min + 1 || rhs >= kint64max) return std::nullopt;
    return -rhs;
  }
  const int64_t lhs =
      CeilRatio(IntegerValue(eff_bound), IntegerValue(g)).value();
  if (lhs <= kint64min + 1 || lhs >= kint64max) return std::nullopt;
  return lhs;
}

// Canonical form of a separation candidate row
// `g * (u - v) + sum_k c_k * b_k ∈ [lb, ub]` (plus enforcement literals) with
// `u < v`, `g > 0`, and the row sign flipped if needed so that `u` has a
// positive coefficient.
struct LinearSeparationTerms {
  int u = -1;
  int v = -1;
  int64_t g = 0;
  int64_t lb = 0;
  int64_t ub = 0;
  // True iff the row was negated (`lb`, `ub` and `bool_terms` are negated).
  bool c_u_was_negative = false;
  absl::InlinedVector<BoolCoeffTerm, 3> bool_terms;  // At most 3 Booleans.
};

// Returns the canonical form of a `kLinear` row with 2 non-Boolean
// difference variables, at most 3 Boolean terms, at most 2 enforcement
// literals and between 1 and 4 Boolean terms + enforcement literals in
// total, or `std::nullopt` if the row has another shape.
std::optional<LinearSeparationTerms> ClassifyLinearTerms(
    const PresolveContext& context, const ConstraintProto& ct) {
  const int num_vars = ct.linear().vars().size();
  const int num_enfs = ct.enforcement_literal().size();
  if (num_vars < 2 || num_vars > 5 || num_enfs > 2) return std::nullopt;
  if (ct.linear().domain().empty()) return std::nullopt;

  LinearSeparationTerms terms;
  int64_t c_u = 0;
  int64_t c_v = 0;
  for (int i = 0; i < num_vars; ++i) {
    const int var = ct.linear().vars(i);
    DCHECK(RefIsPositive(var));
    if (context.IsFixed(var)) return std::nullopt;
    const int64_t coeff = ct.linear().coeffs(i);
    if (coeff == 0 || coeff == kint64min) return std::nullopt;
    if (context.CanBeUsedAsLiteral(var)) {
      if (terms.bool_terms.size() >= 3) return std::nullopt;
      terms.bool_terms.push_back({var, coeff});
    } else if (terms.u == -1) {
      terms.u = var;
      c_u = coeff;
    } else if (terms.v == -1) {
      terms.v = var;
      c_v = coeff;
    } else {
      return std::nullopt;
    }
  }
  if (terms.u == -1 || terms.v == -1 || terms.u == terms.v || c_v != -c_u) {
    return std::nullopt;
  }
  const int num_literals = num_enfs + terms.bool_terms.size();
  if (num_literals < 1 || num_literals > 4) return std::nullopt;

  if (terms.u > terms.v) {
    std::swap(terms.u, terms.v);
    std::swap(c_u, c_v);
  }
  const auto& domain = ct.linear().domain();
  terms.lb = domain[0];
  terms.ub = domain[domain.size() - 1];
  terms.c_u_was_negative = c_u < 0;
  if (terms.c_u_was_negative) {
    c_u = -c_u;
    for (BoolCoeffTerm& term : terms.bool_terms) term.coeff = -term.coeff;
    if (!NegateLinearBounds(&terms.lb, &terms.ub)) return std::nullopt;
  }
  terms.g = c_u;
  DCHECK_GT(terms.g, 0);
  return terms;
}

// Initial value of `PairSeparation::inactive_side_redundant` for the
// direction `check_ub` (before the per-Boolean flips are examined): false if
// the row has holes, or if its *other* bound is finite and not implied by the
// activity bounds `raw_act_bounds` of the row (or these are unknown).
bool OtherBoundIsRedundant(
    const ConstraintProto& ct, const LinearSeparationTerms& terms,
    const std::optional<std::pair<int64_t, int64_t>>& raw_act_bounds,
    bool check_ub) {
  const auto& domain = ct.linear().domain();
  if (domain.size() != 2) return false;
  const bool other_bound_finite =
      check_ub ? (terms.lb > kint64min) : (terms.ub < kint64max);
  if (!other_bound_finite) return true;
  if (!raw_act_bounds.has_value()) return false;
  if (terms.c_u_was_negative == check_ub) {
    return domain[1] >= raw_act_bounds->second;
  }
  return domain[0] <= raw_act_bounds->first;
}

// Extracts the separation of direction `check_ub` (`u + S(r) ≤ v` if true,
// `v + S(r) ≤ u` otherwise) from the canonical row `terms`, if any:
//   Step A: picks the Boolean assignment making the bound tightest and derives
//     the tight lag `S`;
//   Step B: classifies each Boolean as a guard (flipping it relaxes the bound
//     to a non-positive lag) or as the single rotation Boolean of an affine
//     size (flipping it keeps a positive lag, only with `g == 1`), and tracks
//     whether the deactivated row is redundant (`inactive_side_redundant`).
// Appends nothing if the guards are not a canonical pair, the size is invalid,
// or the separation is already implied by the variable domains.
void TryExtractSeparationForDirection(
    const PresolveContext& context, int ct_index, const ConstraintProto& ct,
    const LinearSeparationTerms& terms,
    const std::optional<std::pair<int64_t, int64_t>>& raw_act_bounds,
    bool check_ub, std::vector<PairSeparation>* separations) {
  const int64_t bound = check_ub ? terms.ub : terms.lb;
  if (bound <= kint64min || bound >= kint64max) return;
  const int64_t g = terms.g;
  const auto& bool_terms = terms.bool_terms;

  // Step A: Find extreme sum making the bound as tight as possible:
  //   check_ub: maximize sum(c_b * b)
  //   !check_ub: minimize sum(c_b * b)
  int64_t extreme_sum = 0;
  absl::InlinedVector<bool, 3> extreme_take_one;
  extreme_take_one.reserve(bool_terms.size());
  for (const BoolCoeffTerm& term : bool_terms) {
    const bool take_one = check_ub ? (term.coeff > 0) : (term.coeff < 0);
    extreme_take_one.push_back(take_one);
    if (take_one) {
      if (AddOverflows(extreme_sum, term.coeff)) return;
      extreme_sum += term.coeff;
    }
  }
  if (SubOverflows(bound, extreme_sum)) return;
  const int64_t eff_bound = bound - extreme_sum;
  const std::optional<int64_t> tight_lag =
      ComputeTightLag(eff_bound, g, check_ub);
  if (!tight_lag.has_value() || *tight_lag < 1 ||
      *tight_lag >= kSafeIntervalBound2D) {
    return;
  }

  // Step B: Classify each Boolean term as a big-M guard or single-bit size.
  const int64_t min_diff =
      CapSub(context.MinOf(terms.u), context.MaxOf(terms.v));
  const int64_t max_diff =
      CapSub(context.MaxOf(terms.u), context.MinOf(terms.v));
  absl::InlinedVector<int, 4> guard_lits(ct.enforcement_literal().begin(),
                                         ct.enforcement_literal().end());
  int rot_idx = -1;
  int64_t rot_other_lag = 0;
  bool inactive_redundant =
      OtherBoundIsRedundant(ct, terms, raw_act_bounds, check_ub);
  for (int bi = 0; bi < bool_terms.size(); ++bi) {
    const BoolCoeffTerm& term = bool_terms[bi];
    const int active_lit =
        extreme_take_one[bi] ? term.var : NegatedRef(term.var);
    // Toggling term away from extreme changes `(bound - sum)` by:
    //   +coeff if take_one, -coeff if !take_one.
    const int64_t relax_delta = extreme_take_one[bi] ? term.coeff : -term.coeff;
    if (AddOverflows(eff_bound, relax_delta)) {
      // Massive M guarantees deactivated state cannot bound `(u - v)`.
      guard_lits.push_back(active_lit);
      continue;
    }
    const int64_t flipped_bound = eff_bound + relax_delta;
    const std::optional<int64_t> flipped_lag =
        ComputeTightLag(flipped_bound, g, check_ub);
    if (!flipped_lag.has_value() || *flipped_lag <= 0) {
      guard_lits.push_back(active_lit);
      if (flipped_lag.has_value()) {
        // Verify whether deactivated constraint can still tighten [min, max]
        // of `u - v`.
        if (check_ub && -(*flipped_lag) < max_diff) {
          inactive_redundant = false;
        } else if (!check_ub && *flipped_lag > min_diff) {
          inactive_redundant = false;
        }
      } else {
        inactive_redundant = false;
      }
    } else {
      if (rot_idx != -1 || g != 1 || *flipped_lag >= kSafeIntervalBound2D) {
        return;
      }
      rot_idx = bi;
      rot_other_lag = *flipped_lag;
    }
  }

  const std::optional<std::pair<int, int>> canonical_guards =
      MakeCanonicalGuardPair(guard_lits);
  if (!canonical_guards.has_value()) return;

  AffineSize size;
  if (rot_idx < 0) {
    size.offset = *tight_lag;
  } else {
    size.rot_var = bool_terms[rot_idx].var;
    const int64_t s0 = extreme_take_one[rot_idx] ? rot_other_lag : *tight_lag;
    const int64_t s1 = extreme_take_one[rot_idx] ? *tight_lag : rot_other_lag;
    if (s0 == s1) {
      size.rot_var = -1;
      size.offset = s0;
    } else {
      size.offset = s0;
      size.delta = s1 - s0;
    }
  }
  if (!size.IsValid()) return;

  // Skip vacuous domain-implied separations only if single-interval trivial.
  if (check_ub && -(size.MinSize()) >= max_diff) return;
  if (!check_ub && size.MinSize() <= min_diff) return;

  separations->push_back(PairSeparation{
      .ct_index = ct_index,
      .u = terms.u,
      .v = terms.v,
      .g1 = canonical_guards->first,
      .g2 = canonical_guards->second,
      .forward = check_ub,
      .inactive_side_redundant = inactive_redundant,
      .size = size,
  });
}

// Appends the (up to two, forward then backward) guarded separations of the
// `kLinear` constraint `ct` (index `ct_index`) to `separations`.
void ExtractSeparationsFromLinear(const PresolveContext& context, int ct_index,
                                  const ConstraintProto& ct,
                                  std::vector<PairSeparation>* separations) {
  const std::optional<LinearSeparationTerms> terms =
      ClassifyLinearTerms(context, ct);
  if (!terms.has_value()) return;
  const auto& domain = ct.linear().domain();
  const std::optional<std::pair<int64_t, int64_t>> raw_act_bounds =
      domain.size() == 2 && (domain[0] > kint64min || domain[1] < kint64max)
          ? context.ComputeMinMaxActivityIfOverflowSafe(ct.linear().vars(),
                                                        ct.linear().coeffs())
          : std::nullopt;
  TryExtractSeparationForDirection(context, ct_index, ct, *terms,
                                   raw_act_bounds, /*check_ub=*/true,
                                   separations);
  TryExtractSeparationForDirection(context, ct_index, ct, *terms,
                                   raw_act_bounds, /*check_ub=*/false,
                                   separations);
}

// Step 1 driver: extracts the separations of every `kLinear` constraint (in
// `ConstraintsOfType()` order). Returns nothing if fewer than 4 `kLinear`
// constraints exist, and a partial result once the time limit is reached
// (the caller then stops).
std::vector<PairSeparation> CollectSeparations(const PresolveContext& context,
                                               TimeLimit* time_limit) {
  std::vector<PairSeparation> separations;
  const absl::Span<const int> linear_cts =
      context.ConstraintsOfType(ConstraintProto::kLinear);
  if (linear_cts.size() < 4) return separations;
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 2.0e-8}> timer(time_limit, linear_cts.size());
  for (const int c : linear_cts) {
    if (time_limit->LimitReached()) break;
    ExtractSeparationsFromLinear(context, c, context.Constraint(c),
                                 &separations);
  }
  return separations;
}

// ============================================================================
// Step 2: Pair 2-Boolean quadrants and 4-literal clauses (Lemma 1)
//
// State entering Step 2: the guarded separations of Step 1.
// State leaving Step 2: `BoxPairDisjunction` links (Example 1), plus the
// candidates for Step 6 removal (`RawQuadrantCandidate`,
// `RawFourBoolCandidate`).
// ============================================================================

// Corner index `c = bit(g_1) | 2 * bit(g_2)` of a 2-guard separation, where
// `bit(l)` is 1 iff `l` is a positive literal.
int QuadrantCornerBit(const PairSeparation& sep) {
  const int b0 = RefIsPositive(sep.g1) ? 1 : 0;
  const int b1 = RefIsPositive(sep.g2) ? 1 : 0;
  return b0 | (b1 << 1);
}

// A quadrant whose 4 corners each hold exactly one separation row, removable
// in Step 6 (Lemma 4).
struct RawQuadrantCandidate {
  int b1 = -1;
  int b2 = -1;
  std::array<PairSeparation, 4> seps;  // Indexed by corner `b1 | 2*b2` in 0..3.
};

// Lemma 1(1): for every pair of Boolean variables `(b_1, b_2)` (in increasing
// order) guarding at least 4 separations, finds coordinate pairs `P, Q` (at
// most `kMaxPairsPerQuadrant`) whose forward / backward separations cover the
// 4 corners, and appends one link per matched `(P, Q)`.
void ExtractQuadrantDisjunctions(
    absl::Span<const PairSeparation> separations,
    std::vector<BoxPairDisjunction>* links,
    std::vector<RawQuadrantCandidate>* quad_candidates, TimeLimit* time_limit) {
  // Ordered map: the bucket scan order fixes the link order, hence the box
  // numbering and the extracted cliques, which must be deterministic.
  absl::btree_map<std::pair<int, int>, std::vector<int>> quad_buckets;
  for (int i = 0; i < separations.size(); ++i) {
    const PairSeparation& s = separations[i];
    if (s.g2 == kNoLiteral) continue;
    quad_buckets[{PositiveRef(s.g1), PositiveRef(s.g2)}].push_back(i);
  }
  if (quad_buckets.empty()) return;

  struct PairCorners {
    int u;
    int v;
    int fwd_mask = 0;
    int bwd_mask = 0;
    std::array<AffineSize, 4> fwd_size;
    std::array<AffineSize, 4> bwd_size;
    std::array<bool, 4> has_fwd = {};
    std::array<bool, 4> has_bwd = {};
  };
  std::vector<PairCorners> pairs;

  // A quadrant complete in the sense of Lemma 1(1) uses 2 coordinate pairs;
  // buckets with more than 8 distinct pairs (two per corner on average) are
  // treated as unrelated big-M rows sharing Booleans and skipped.
  constexpr int kMaxPairsPerQuadrant = 8;
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit, quad_buckets.size());
  for (const auto& [bool_pair, sep_indices] : quad_buckets) {
    if (time_limit->LimitReached()) return;
    if (sep_indices.size() < 4) continue;
    pairs.clear();
    std::array<int, 4> corner_counts = {0, 0, 0, 0};
    std::array<int, 4> corner_sep_index = {-1, -1, -1, -1};
    for (const int si : sep_indices) {
      const PairSeparation& s = separations[si];
      const int corner = QuadrantCornerBit(s);
      corner_counts[corner]++;
      corner_sep_index[corner] = si;
      int pi = -1;
      for (int k = 0; k < pairs.size(); ++k) {
        if (pairs[k].u == s.u && pairs[k].v == s.v) {
          pi = k;
          break;
        }
      }
      if (pi == -1) {
        pi = pairs.size();
        pairs.push_back(PairCorners{.u = s.u, .v = s.v});
        // The bucket is skipped below anyway: stop the linear pair search
        // early (it would otherwise cost `O(|bucket| * #pairs)`).
        if (pairs.size() > kMaxPairsPerQuadrant) break;
      }
      PairCorners& pc = pairs[pi];
      if (s.forward) {
        pc.fwd_mask |= (1 << corner);
        pc.fwd_size[corner] =
            pc.has_fwd[corner] ? PointwiseMinSize(pc.fwd_size[corner], s.size)
                               : s.size;
        pc.has_fwd[corner] = true;
      } else {
        pc.bwd_mask |= (1 << corner);
        pc.bwd_size[corner] =
            pc.has_bwd[corner] ? PointwiseMinSize(pc.bwd_size[corner], s.size)
                               : s.size;
        pc.has_bwd[corner] = true;
      }
    }
    if (pairs.size() < 2 || pairs.size() > kMaxPairsPerQuadrant) continue;

    bool bucket_matched = false;
    for (int i = 0; i < pairs.size(); ++i) {
      const PairCorners& p = pairs[i];
      if (p.fwd_mask == 0 || p.bwd_mask == 0) continue;
      for (int j = i + 1; j < pairs.size(); ++j) {
        const PairCorners& q = pairs[j];
        if (q.fwd_mask == 0 || q.bwd_mask == 0) continue;
        if (p.u == q.u || p.u == q.v || p.v == q.u || p.v == q.v) continue;

        bool matched = false;
        AffineSize best_pf, best_pb, best_qf, best_qb;
        for (int cp_f = 0; cp_f < 4 && !matched; ++cp_f) {
          if (!p.has_fwd[cp_f]) continue;
          for (int cp_b = 0; cp_b < 4 && !matched; ++cp_b) {
            if (cp_b == cp_f || !p.has_bwd[cp_b]) continue;
            const int mask_p = (1 << cp_f) | (1 << cp_b);
            for (int cq_f = 0; cq_f < 4 && !matched; ++cq_f) {
              if ((mask_p & (1 << cq_f)) || !q.has_fwd[cq_f]) continue;
              const int cq_b = 6 - cp_f - cp_b - cq_f;
              if (cq_b < 0 || cq_b > 3 || !q.has_bwd[cq_b]) continue;
              best_pf = p.fwd_size[cp_f];
              best_pb = p.bwd_size[cp_b];
              best_qf = q.fwd_size[cq_f];
              best_qb = q.bwd_size[cq_b];
              matched = true;
            }
          }
        }
        if (matched) {
          bucket_matched = true;
          links->push_back(BoxPairDisjunction{
              .u1 = p.u,
              .v1 = p.v,
              .u2 = q.u,
              .v2 = q.v,
              .p_fwd = best_pf,
              .p_bwd = best_pb,
              .q_fwd = best_qf,
              .q_bwd = best_qb,
          });
        }
      }
    }
    if (bucket_matched && corner_counts == std::array<int, 4>{1, 1, 1, 1}) {
      quad_candidates->push_back(RawQuadrantCandidate{
          .b1 = bool_pair.first,
          .b2 = bool_pair.second,
          .seps = {separations[corner_sep_index[0]],
                   separations[corner_sep_index[1]],
                   separations[corner_sep_index[2]],
                   separations[corner_sep_index[3]]},
      });
    }
  }
}

// Lemma 1(2): for every un-enforced 4-literal `bool_or` / `exactly_one` whose
// literals each guard 1-guard separations (at most 16 combinations), appends a
// link for the first combination forming two disjoint coordinate pairs with
// one forward and one backward separation each. Only `bool_or` clauses also
// give a Step 6 removal candidate.
void ExtractClauseDisjunctions(
    const PresolveContext& context,
    absl::Span<const PairSeparation> separations,
    std::vector<BoxPairDisjunction>* links,
    std::vector<RawFourBoolCandidate>* four_bool_candidates,
    TimeLimit* time_limit) {
  absl::flat_hash_map<int, absl::InlinedVector<int, 2>> lit_to_seps;
  for (int i = 0; i < separations.size(); ++i) {
    if (separations[i].g2 == kNoLiteral) {
      lit_to_seps[separations[i].g1].push_back(i);
    }
  }
  if (lit_to_seps.size() < 4) return;

  const auto check_clause =
      [&](int clause_ct, const google::protobuf::RepeatedField<int32_t>& lits,
          bool is_bool_or) {
        if (lits.size() != 4) return;
        for (const int lit : lits) {
          if (!lit_to_seps.contains(lit)) return;
        }
        const auto& s0 = lit_to_seps[lits[0]];
        const auto& s1 = lit_to_seps[lits[1]];
        const auto& s2 = lit_to_seps[lits[2]];
        const auto& s3 = lit_to_seps[lits[3]];
        if (s0.size() * s1.size() * s2.size() * s3.size() > 16) return;

        for (const int i0 : s0) {
          for (const int i1 : s1) {
            for (const int i2 : s2) {
              for (const int i3 : s3) {
                std::array<const PairSeparation*, 4> arr = {
                    &separations[i0], &separations[i1], &separations[i2],
                    &separations[i3]};
                // Must partition into two disjoint coordinate pairs P=(u1, v1)
                // and Q=(u2, v2), each having one forward and one backward
                // edge.
                const std::pair<int, int> p = {arr[0]->u, arr[0]->v};
                int p_fwd = -1;
                int p_bwd = -1;
                absl::InlinedVector<int, 4> q_indices;
                for (int k = 0; k < 4; ++k) {
                  if (arr[k]->u == p.first && arr[k]->v == p.second) {
                    if (arr[k]->forward) {
                      p_fwd = k;
                    } else {
                      p_bwd = k;
                    }
                  } else {
                    q_indices.push_back(k);
                  }
                }
                if (p_fwd == -1 || p_bwd == -1 || q_indices.size() != 2)
                  continue;
                const PairSeparation* q0 = arr[q_indices[0]];
                const PairSeparation* q1 = arr[q_indices[1]];
                if (q0->u != q1->u || q0->v != q1->v ||
                    q0->forward == q1->forward) {
                  continue;
                }
                if (p.first == q0->u || p.first == q0->v || p.second == q0->u ||
                    p.second == q0->v) {
                  continue;
                }
                const PairSeparation* q_fwd = q0->forward ? q0 : q1;
                const PairSeparation* q_bwd = q0->forward ? q1 : q0;
                links->push_back(BoxPairDisjunction{
                    .u1 = p.first,
                    .v1 = p.second,
                    .u2 = q_fwd->u,
                    .v2 = q_fwd->v,
                    .p_fwd = arr[p_fwd]->size,
                    .p_bwd = arr[p_bwd]->size,
                    .q_fwd = q_fwd->size,
                    .q_bwd = q_bwd->size,
                });
                if (is_bool_or) {
                  four_bool_candidates->push_back(RawFourBoolCandidate{
                      .clause_ct = clause_ct,
                      .lits = {lits[0], lits[1], lits[2], lits[3]},
                      .seps = {*arr[0], *arr[1], *arr[2], *arr[3]},
                  });
                }
                return;
              }
            }
          }
        }
      };

  const absl::Span<const int> bool_or_cts =
      context.ConstraintsOfType(ConstraintProto::kBoolOr);
  const absl::Span<const int> exo_cts =
      context.ConstraintsOfType(ConstraintProto::kExactlyOne);
  DeterministicTimer<{.scale = 3.0e-8}> timer(
      time_limit, bool_or_cts.size() + exo_cts.size());
  for (const int c : bool_or_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal().empty()) {
      check_clause(c, ct.bool_or().literals(), /*is_bool_or=*/true);
    }
  }
  for (const int c : exo_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal().empty()) {
      check_clause(c, ct.exactly_one().literals(), /*is_bool_or=*/false);
    }
  }
}

// ============================================================================
// Step 3: Coordinate box pairing & bipartite axis 2-coloring (Lemma 2)
//
// State entering Step 3: the `BoxPairDisjunction` links of Step 2.
// State leaving Step 3: connected components of recovered boxes `(x_i, y_i)`
// with consistent axes and directed box edges carrying the X / Y separation
// sizes (Example 2: `(x_0, y_0)` is a box).
// ============================================================================

struct RecoveredBox {
  int x_var = -1;
  int y_var = -1;
};

// Directed edge `(a -> b)` inside a consistent-axis box component.
struct BoxGraphEdge {
  int other_box = -1;
  AffineSize x_out_size;  // x_this + x_out_size <= x_other
  AffineSize y_out_size;  // y_this + y_out_size <= y_other
};

struct BoxComponentData {
  std::vector<RecoveredBox> boxes;
  std::vector<std::vector<BoxGraphEdge>> adj;
};

// Lemma 2 (pairing heuristic): for every coordinate variable with at least 2
// incident links, returns its unique most frequent partner across the dual
// pairs of those links (count `≥ 2`, ties broken by a shared rotation
// Boolean), or `-1` if there is none. Indexed by variable.
std::vector<int> ComputeCoordinateMates(
    const PresolveContext& context,
    absl::Span<const BoxPairDisjunction> links) {
  absl::flat_hash_map<int, std::vector<int>> var_to_links;
  for (int ei = 0; ei < links.size(); ++ei) {
    const BoxPairDisjunction& e = links[ei];
    var_to_links[e.u1].push_back(ei);
    var_to_links[e.v1].push_back(ei);
    var_to_links[e.u2].push_back(ei);
    var_to_links[e.v2].push_back(ei);
  }

  // Record rotation var used on each coordinate variable for tie-breaking.
  absl::flat_hash_map<int, absl::flat_hash_set<int>> var_rot_vars;
  for (const BoxPairDisjunction& e : links) {
    if (e.p_fwd.rot_var >= 0) var_rot_vars[e.u1].insert(e.p_fwd.rot_var);
    if (e.p_bwd.rot_var >= 0) var_rot_vars[e.v1].insert(e.p_bwd.rot_var);
    if (e.q_fwd.rot_var >= 0) var_rot_vars[e.u2].insert(e.q_fwd.rot_var);
    if (e.q_bwd.rot_var >= 0) var_rot_vars[e.v2].insert(e.q_bwd.rot_var);
  }

  std::vector<int> mate(context.NumVariables(), -1);
  absl::flat_hash_map<int, int> partner_count;
  for (const auto& [var, inc] : var_to_links) {
    if (inc.size() < 2) continue;
    partner_count.clear();
    for (const int ei : inc) {
      const BoxPairDisjunction& e = links[ei];
      if (e.u1 == var || e.v1 == var) {
        partner_count[e.u2]++;
        partner_count[e.v2]++;
      } else {
        partner_count[e.u1]++;
        partner_count[e.v1]++;
      }
    }
    int best_partner = -1;
    int best_count = 1;
    bool unique_best = false;
    const auto var_rots_it = var_rot_vars.find(var);
    for (const auto& [cand, count] : partner_count) {
      if (count < 2) continue;
      bool shares_rot = false;
      if (var_rots_it != var_rot_vars.end()) {
        if (const auto cand_rots = var_rot_vars.find(cand);
            cand_rots != var_rot_vars.end()) {
          for (const int r : var_rots_it->second) {
            if (cand_rots->second.contains(r)) {
              shares_rot = true;
              break;
            }
          }
        }
      }
      const int score = count * 2 + (shares_rot ? 1 : 0);
      if (score > best_count) {
        best_count = score;
        best_partner = cand;
        unique_best = true;
      } else if (score == best_count) {
        unique_best = false;
      }
    }
    if (unique_best) {
      mate[var] = best_partner;
    }
  }
  return mate;
}

// A link between two recovered boxes `a ≠ b`, normalized so that `link`
// connects `(u1, u2)` of box `a` with `(v1, v2)` of box `b`. `a_p_is_c0`
// (resp. `b_p_is_c0`) is true iff `link.u1` (resp. `link.v1`) is the
// smaller coordinate `c0` of its box.
struct RawBoxEdge {
  int a;
  int b;
  bool a_p_is_c0;
  bool b_p_is_c0;
  BoxPairDisjunction link;
};

// Keeps the links whose 4 coordinates belong to exactly two distinct boxes,
// one coordinate pair per box, normalizes them (see `RawBoxEdge`), and fills
// `box_adj[box]` with the indices of the returned edges incident to `box`.
std::vector<RawBoxEdge> BuildRawBoxEdges(
    absl::Span<const BoxPairDisjunction> links,
    absl::Span<const int> var_to_box,
    absl::Span<const std::pair<int, int>> unordered_boxes,
    std::vector<std::vector<int>>* box_adj) {
  std::vector<RawBoxEdge> valid_edges;
  for (const BoxPairDisjunction& e : links) {
    const int ba = var_to_box[e.u1];
    const int bb = var_to_box[e.v1];
    if (ba < 0 || bb < 0 || ba == bb) continue;
    if (var_to_box[e.u2] != ba && var_to_box[e.u2] != bb) continue;
    if (var_to_box[e.v2] != ba && var_to_box[e.v2] != bb) continue;
    if (var_to_box[e.u2] == var_to_box[e.v2]) continue;
    // Normalize so `e` connects `(ba_axis_P, bb_axis_P)` paired with
    // `(ba_axis_Q, bb_axis_Q)` matching the same box endpoints.
    BoxPairDisjunction norm = e;
    if (var_to_box[norm.u2] == bb) {
      std::swap(norm.u2, norm.v2);
      std::swap(norm.q_fwd, norm.q_bwd);
    }
    DCHECK_EQ(var_to_box[norm.u1], ba);
    DCHECK_EQ(var_to_box[norm.u2], ba);
    DCHECK_EQ(var_to_box[norm.v1], bb);
    DCHECK_EQ(var_to_box[norm.v2], bb);
    const bool a_p_is_c0 = (norm.u1 == unordered_boxes[ba].first);
    const bool b_p_is_c0 = (norm.v1 == unordered_boxes[bb].first);
    const int ei = valid_edges.size();
    valid_edges.push_back(RawBoxEdge{
        .a = ba,
        .b = bb,
        .a_p_is_c0 = a_p_is_c0,
        .b_p_is_c0 = b_p_is_c0,
        .link = norm,
    });
    (*box_adj)[ba].push_back(ei);
    (*box_adj)[bb].push_back(ei);
  }
  return valid_edges;
}

// Builds the local component data of the BFS-ordered boxes `bfs` with axis
// swaps `swap_xy`: box `i` is `bfs[i]` with `(x, y)` read from its unordered
// coordinates, and every edge of `comp_edge_indices` gives two directed
// `BoxGraphEdge`s. Parallel edges between the same boxes are merged by
// pointwise-minimum sizes (each size is implied by its own link, so the
// minimum is implied by either).
BoxComponentData BuildBoxComponentData(
    absl::Span<const int> bfs, absl::Span<const int> comp_edge_indices,
    absl::Span<const RawBoxEdge> valid_edges,
    absl::Span<const std::pair<int, int>> unordered_boxes,
    const std::vector<bool>& swap_xy) {
  BoxComponentData comp;
  absl::flat_hash_map<int, int> global_to_local;
  comp.boxes.reserve(bfs.size());
  for (int i = 0; i < bfs.size(); ++i) {
    const int gb = bfs[i];
    global_to_local[gb] = i;
    const auto [c0, c1] = unordered_boxes[gb];
    comp.boxes.push_back(RecoveredBox{
        .x_var = swap_xy[gb] ? c1 : c0,
        .y_var = swap_xy[gb] ? c0 : c1,
    });
  }
  comp.adj.resize(bfs.size());
  for (const int ei : comp_edge_indices) {
    const RawBoxEdge& re = valid_edges[ei];
    const int la = global_to_local[re.a];
    const int lb = global_to_local[re.b];
    const bool p_is_x = (re.link.u1 == comp.boxes[la].x_var);
    DCHECK_EQ(p_is_x ? re.link.u1 : re.link.u2, comp.boxes[la].x_var);
    DCHECK_EQ(p_is_x ? re.link.v1 : re.link.v2, comp.boxes[lb].x_var);
    DCHECK_EQ(p_is_x ? re.link.u2 : re.link.u1, comp.boxes[la].y_var);
    DCHECK_EQ(p_is_x ? re.link.v2 : re.link.v1, comp.boxes[lb].y_var);

    const AffineSize ax = p_is_x ? re.link.p_fwd : re.link.q_fwd;
    const AffineSize bx = p_is_x ? re.link.p_bwd : re.link.q_bwd;
    const AffineSize ay = p_is_x ? re.link.q_fwd : re.link.p_fwd;
    const AffineSize by = p_is_x ? re.link.q_bwd : re.link.p_bwd;
    comp.adj[la].push_back(
        BoxGraphEdge{.other_box = lb, .x_out_size = ax, .y_out_size = ay});
    comp.adj[lb].push_back(
        BoxGraphEdge{.other_box = la, .x_out_size = bx, .y_out_size = by});
  }
  // Sort and deduplicate multi-edges between the same box pair `(la, lb)`.
  for (std::vector<BoxGraphEdge>& list : comp.adj) {
    std::sort(list.begin(), list.end(),
              [](const BoxGraphEdge& e1, const BoxGraphEdge& e2) {
                return e1.other_box < e2.other_box;
              });
    int new_size = 0;
    for (int k = 0; k < list.size(); ++k) {
      if (new_size > 0 && list[new_size - 1].other_box == list[k].other_box) {
        list[new_size - 1].x_out_size =
            PointwiseMinSize(list[new_size - 1].x_out_size, list[k].x_out_size);
        list[new_size - 1].y_out_size =
            PointwiseMinSize(list[new_size - 1].y_out_size, list[k].y_out_size);
      } else {
        list[new_size++] = list[k];
      }
    }
    list.resize(new_size);
  }
  return comp;
}

// Step 3 driver (Lemma 2): pairs `(x_i, y_i)` via `ComputeCoordinateMates()`
// (mutual mates only), keeps the links between two boxes, and BFS 2-colors
// each connected component of boxes with degree `≥ 2` at its root, assigning
// consistent X/Y axes (links inconsistent with the coloring are dropped).
// Returns the components of at least 3 boxes, in root order.
std::vector<BoxComponentData> RecoverConsistentBoxComponents(
    const PresolveContext& context, absl::Span<const BoxPairDisjunction> links,
    TimeLimit* time_limit) {
  std::vector<BoxComponentData> result;
  if (links.size() < 3) return result;

  const int num_vars = context.NumVariables();
  const std::vector<int> mate = ComputeCoordinateMates(context, links);

  // Create unordered boxes `{c0, c1}` (`c0 < c1`) for symmetric mutual mates.
  std::vector<int> var_to_box(num_vars, -1);
  std::vector<std::pair<int, int>> unordered_boxes;
  for (int v = 0; v < num_vars; ++v) {
    const int w = mate[v];
    if (w > v && mate[w] == v) {
      const int box_id = unordered_boxes.size();
      unordered_boxes.push_back({v, w});
      var_to_box[v] = box_id;
      var_to_box[w] = box_id;
    }
  }
  const int num_boxes = unordered_boxes.size();
  if (num_boxes < 3) return result;

  std::vector<std::vector<int>> box_adj(num_boxes);
  const std::vector<RawBoxEdge> valid_edges =
      BuildRawBoxEdges(links, var_to_box, unordered_boxes, &box_adj);
  if (valid_edges.size() < 3) return result;

  // BFS 2-coloring to assign `swap_xy[box]` consistently per component.
  std::vector<int> comp_id(num_boxes, -1);
  std::vector<bool> swap_xy(num_boxes, false);
  std::vector<int> bfs;
  std::vector<int> comp_edge_indices;
  int next_comp_id = 0;
  for (int root = 0; root < num_boxes; ++root) {
    if (time_limit->LimitReached()) return result;
    if (comp_id[root] != -1 || box_adj[root].size() < 2) continue;
    const int cid = next_comp_id++;
    comp_id[root] = cid;
    swap_xy[root] = false;
    bfs.clear();
    bfs.push_back(root);
    comp_edge_indices.clear();
    for (int qi = 0; qi < bfs.size(); ++qi) {
      const int cur = bfs[qi];
      for (const int ei : box_adj[cur]) {
        const RawBoxEdge& re = valid_edges[ei];
        const int nbr = (re.a == cur) ? re.b : re.a;
        const bool cur_is_c0 = (re.a == cur) ? re.a_p_is_c0 : re.b_p_is_c0;
        const bool nbr_is_c0 = (re.a == cur) ? re.b_p_is_c0 : re.a_p_is_c0;
        const bool expected_nbr_swap = swap_xy[cur] ^ (cur_is_c0 != nbr_is_c0);
        if (comp_id[nbr] == -1) {
          comp_id[nbr] = cid;
          swap_xy[nbr] = expected_nbr_swap;
          bfs.push_back(nbr);
        } else if (comp_id[nbr] == cid && swap_xy[nbr] != expected_nbr_swap) {
          continue;  // Inconsistent axis coloring: drop this link.
        }
        if (re.a == cur && comp_id[nbr] == cid) {
          comp_edge_indices.push_back(ei);
        }
      }
    }
    if (bfs.size() < 3) continue;
    result.push_back(BuildBoxComponentData(bfs, comp_edge_indices, valid_edges,
                                           unordered_boxes, swap_xy));
  }
  return result;
}

// ============================================================================
// Step 4 & Step 5: 2-core peeling, clique extraction & emission (Lemma 3)
//
// State entering Steps 4–5: the box components of Step 3.
// State leaving Steps 4–5: `kInterval` (+ `end_var` and its linear equality
// for rotated sizes) and `kNoOverlap2D` constraints for every maximal clique
// of `m ≥ 3` boxes not already covered, recorded in the coverage index.
// ============================================================================

// Reads the size of an existing interval as an `AffineSize` (constant, or
// affine in one `[0, 1]` variable), or `std::nullopt` if it has another form
// or is not a valid positive size.
std::optional<AffineSize> ExtractIntervalAffineSize(
    const PresolveContext& context, const IntervalConstraintProto& itv) {
  const LinearExpressionProto& sz = itv.size();
  AffineSize size;
  if (sz.vars().empty()) {
    size.offset = sz.offset();
  } else if (sz.vars().size() == 1 &&
             context.DomainOf(sz.vars(0)) == Domain(0, 1)) {
    size.rot_var = sz.vars(0);
    size.delta = sz.coeffs(0);
    size.offset = sz.offset();
  } else {
    return std::nullopt;
  }
  if (!size.IsValid()) return std::nullopt;
  return size;
}

// A box of an emitted or existing un-enforced `no_overlap_2d`: starts
// `(x_var, y_var)` (unit coefficient, zero offset) and sizes.
struct EmittedBox {
  int x_var = -1;
  int y_var = -1;
  AffineSize x_size;
  AffineSize y_size;
};

// Index of the existing un-enforced and emitted `no_overlap_2d` groups:
//   - `box_to_groups[(x, y)]`: increasing ids of the groups containing a box
//     with starts `(x, y)` (used by `IsCovered()` to skip emission);
//   - `coord_to_boxes[var]`: `(group id, box)` for every box with a valid
//     affine size on both axes having `var` as a start (used by Step 6).
struct NoOverlap2DCoverageIndex {
  absl::flat_hash_map<std::pair<int, int>, std::vector<int>> box_to_groups;
  absl::flat_hash_map<int, absl::InlinedVector<std::pair<int, EmittedBox>, 2>>
      coord_to_boxes;
  int next_group_id = 0;

  void Build(const PresolveContext& context) {
    for (const int c :
         context.ConstraintsOfType(ConstraintProto::kNoOverlap2D)) {
      const ConstraintProto& ct = context.Constraint(c);
      if (!ct.enforcement_literal().empty()) continue;
      const int gid = next_group_id++;
      const auto& no2d = ct.no_overlap_2d();
      for (int i = 0; i < no2d.x_intervals_size(); ++i) {
        const ConstraintProto& x_ct = context.Constraint(no2d.x_intervals(i));
        const ConstraintProto& y_ct = context.Constraint(no2d.y_intervals(i));
        if (x_ct.constraint_case() != ConstraintProto::kInterval ||
            y_ct.constraint_case() != ConstraintProto::kInterval ||
            !x_ct.enforcement_literal().empty() ||
            !y_ct.enforcement_literal().empty()) {
          continue;
        }
        const auto& xs = x_ct.interval().start();
        const auto& ys = y_ct.interval().start();
        if (xs.vars().size() != 1 || xs.coeffs(0) != 1 || xs.offset() != 0 ||
            ys.vars().size() != 1 || ys.coeffs(0) != 1 || ys.offset() != 0) {
          continue;
        }
        const int xv = xs.vars(0);
        const int yv = ys.vars(0);
        std::vector<int>& groups = box_to_groups[{xv, yv}];
        if (groups.empty() || groups.back() != gid) groups.push_back(gid);
        const std::optional<AffineSize> sx =
            ExtractIntervalAffineSize(context, x_ct.interval());
        const std::optional<AffineSize> sy =
            ExtractIntervalAffineSize(context, y_ct.interval());
        if (sx.has_value() && sy.has_value()) {
          const EmittedBox box{
              .x_var = xv, .y_var = yv, .x_size = *sx, .y_size = *sy};
          coord_to_boxes[xv].push_back({gid, box});
          coord_to_boxes[yv].push_back({gid, box});
        }
      }
    }
  }

  // Returns true iff one group contains a box with the same starts as every
  // box of `clique`. Sizes are ignored: a weaker existing `no_overlap_2d`
  // suppresses the emission of a stronger one (missed strengthening, never
  // unsound since `IsCovered()` is only used to skip emission).
  bool IsCovered(absl::Span<const RecoveredBox> boxes,
                 absl::Span<const int> clique) const {
    if (clique.size() < 2) return false;
    const auto it0 =
        box_to_groups.find({boxes[clique[0]].x_var, boxes[clique[0]].y_var});
    if (it0 == box_to_groups.end()) return false;
    for (const int gid : it0->second) {
      bool all_in = true;
      for (int i = 1; i < clique.size(); ++i) {
        const auto it = box_to_groups.find(
            {boxes[clique[i]].x_var, boxes[clique[i]].y_var});
        if (it == box_to_groups.end() ||
            !std::binary_search(it->second.begin(), it->second.end(), gid)) {
          all_in = false;
          break;
        }
      }
      if (all_in) return true;
    }
    return false;
  }

  void AddGroup(absl::Span<const EmittedBox> boxes) {
    const int gid = next_group_id++;
    for (const EmittedBox& b : boxes) {
      std::vector<int>& groups = box_to_groups[{b.x_var, b.y_var}];
      if (groups.empty() || groups.back() != gid) groups.push_back(gid);
      coord_to_boxes[b.x_var].push_back({gid, b});
      coord_to_boxes[b.y_var].push_back({gid, b});
    }
  }
};

// Peels the 2-core of `comp` (boxes with `< 2` incident box edges cannot be in
// a clique of `m ≥ 3` boxes) and returns the maximal cliques of the remaining
// boxes via `FindCliquesInComponent()`.
std::vector<std::vector<int>> PeelAndExtractBoxCliques(
    const BoxComponentData& comp, double work_limit, TimeLimit* time_limit) {
  const int n = comp.boxes.size();
  std::vector<bool> alive(n, true);
  std::vector<int> deg(n, 0);
  std::deque<int> peel;
  for (int i = 0; i < n; ++i) {
    deg[i] = comp.adj[i].size();
    if (deg[i] < 2) {
      alive[i] = false;
      peel.push_back(i);
    }
  }
  while (!peel.empty()) {
    const int u = peel.front();
    peel.pop_front();
    for (const BoxGraphEdge& e : comp.adj[u]) {
      if (!alive[e.other_box]) continue;
      if (--deg[e.other_box] < 2) {
        alive[e.other_box] = false;
        peel.push_back(e.other_box);
      }
    }
  }

  // Maximal cliques of the 2-core, shared with the 1D passes.
  std::vector<int> remaining;
  std::vector<std::vector<std::pair<int, int>>> adj(n);
  for (int i = 0; i < n; ++i) {
    if (!alive[i]) continue;
    remaining.push_back(i);
    for (const BoxGraphEdge& e : comp.adj[i])
      adj[i].push_back({e.other_box, 0});
  }
  return FindCliquesInComponent(remaining, adj, alive, work_limit, time_limit);
}

// Returns true iff the interval `[coord_var, coord_var + size)` (and its
// `end_var` domain) stays within `(-kSafeIntervalBound2D,
// kSafeIntervalBound2D)` for every value of `coord_var` and of the rotation.
bool CanSafelyEmitBoxAxisInterval(const PresolveContext& context, int coord_var,
                                  const AffineSize& size) {
  if (!size.IsValid()) return false;
  const int64_t min_start = context.MinOf(coord_var);
  const int64_t max_start = context.MaxOf(coord_var);
  if (min_start <= -kSafeIntervalBound2D || max_start >= kSafeIntervalBound2D) {
    return false;
  }
  const int64_t min_size = size.MinSize();
  const int64_t max_size = size.MaxSize();
  if (AddOverflows(min_start, min_size) || AddOverflows(max_start, max_size)) {
    return false;
  }
  const int64_t min_end = min_start + min_size;
  const int64_t max_end = max_start + max_size;
  return min_end <= max_end && max_end < kSafeIntervalBound2D &&
         min_end > -kSafeIntervalBound2D;
}

// Emits an interval `[coord_var, coord_var + size)` creating an auxiliary
// `end_var` with equality constraint only when `size.rot_var >= 0`, and
// returns its constraint index. Requires `CanSafelyEmitBoxAxisInterval()`.
int EmitBoxAxisInterval(int coord_var, const AffineSize& size,
                        PresolveContext* context) {
  DCHECK(CanSafelyEmitBoxAxisInterval(*context, coord_var, size));
  if (size.rot_var < 0) {
    return context->AddConstraint([&](ConstraintProto* new_ct) {
      IntervalConstraintProto* itv = new_ct->mutable_interval();
      itv->mutable_start()->add_vars(coord_var);
      itv->mutable_start()->add_coeffs(1);
      itv->mutable_size()->set_offset(size.offset);
      itv->mutable_end()->add_vars(coord_var);
      itv->mutable_end()->add_coeffs(1);
      itv->mutable_end()->set_offset(size.offset);
    });
  }

  const int64_t min_end = context->MinOf(coord_var) + size.MinSize();
  const int64_t max_end = context->MaxOf(coord_var) + size.MaxSize();
  const int end_var = context->NewIntVar(Domain(min_end, max_end));
  context->AddConstraint([&](ConstraintProto* new_ct) {
    LinearConstraintProto* lin = new_ct->mutable_linear();
    lin->add_vars(coord_var);
    lin->add_coeffs(1);
    lin->add_vars(size.rot_var);
    lin->add_coeffs(size.delta);
    lin->add_vars(end_var);
    lin->add_coeffs(-1);
    lin->add_domain(-size.offset);
    lin->add_domain(-size.offset);
  });
  return context->AddConstraint([&](ConstraintProto* new_ct) {
    IntervalConstraintProto* itv = new_ct->mutable_interval();
    itv->mutable_start()->add_vars(coord_var);
    itv->mutable_start()->add_coeffs(1);
    itv->mutable_size()->add_vars(size.rot_var);
    itv->mutable_size()->add_coeffs(size.delta);
    itv->mutable_size()->set_offset(size.offset);
    itv->mutable_end()->add_vars(end_var);
    itv->mutable_end()->add_coeffs(1);
  });
}

// Lemma 3: emits `no_overlap_2d` over the boxes of `clique` (unless already
// covered), each box using on each axis the pointwise minimum of its outgoing
// separation sizes towards the other clique members. All overflow checks run
// before anything is emitted, so a rejected clique leaves no orphan interval,
// `end_var` or linear equality behind.
void EmitNoOverlap2DClique(const BoxComponentData& comp,
                           absl::Span<const int> clique,
                           NoOverlap2DCoverageIndex* coverage,
                           PresolveContext* context) {
  // Skips emission only: `IsCovered()` ignores sizes (see its comment).
  if (coverage->IsCovered(comp.boxes, clique)) return;

  absl::flat_hash_set<int> in_clique(clique.begin(), clique.end());
  std::vector<EmittedBox> clique_boxes;
  clique_boxes.reserve(clique.size());
  for (const int b : clique) {
    std::optional<AffineSize> sx;
    std::optional<AffineSize> sy;
    int num_clique_neighbors = 0;
    for (const BoxGraphEdge& e : comp.adj[b]) {
      if (!in_clique.contains(e.other_box)) continue;
      ++num_clique_neighbors;
      sx = sx.has_value() ? PointwiseMinSize(*sx, e.x_out_size) : e.x_out_size;
      sy = sy.has_value() ? PointwiseMinSize(*sy, e.y_out_size) : e.y_out_size;
    }
    // Every pair of `clique` must be backed by a link (`comp.adj` has no
    // parallel edges), otherwise an unimplied disjunction would be emitted.
    DCHECK_EQ(num_clique_neighbors, static_cast<int>(clique.size()) - 1);
    if (!sx.has_value() || !sy.has_value() ||
        !CanSafelyEmitBoxAxisInterval(*context, comp.boxes[b].x_var, *sx) ||
        !CanSafelyEmitBoxAxisInterval(*context, comp.boxes[b].y_var, *sy)) {
      return;
    }
    clique_boxes.push_back(EmittedBox{
        .x_var = comp.boxes[b].x_var,
        .y_var = comp.boxes[b].y_var,
        .x_size = *sx,
        .y_size = *sy,
    });
  }

  std::vector<int> x_intervals;
  std::vector<int> y_intervals;
  x_intervals.reserve(clique_boxes.size());
  y_intervals.reserve(clique_boxes.size());
  for (const EmittedBox& box : clique_boxes) {
    x_intervals.push_back(EmitBoxAxisInterval(box.x_var, box.x_size, context));
    y_intervals.push_back(EmitBoxAxisInterval(box.y_var, box.y_size, context));
  }

  context->AddConstraint([&](ConstraintProto* new_ct) {
    NoOverlap2DConstraintProto* no2d = new_ct->mutable_no_overlap_2d();
    for (int i = 0; i < x_intervals.size(); ++i) {
      no2d->add_x_intervals(x_intervals[i]);
      no2d->add_y_intervals(y_intervals[i]);
    }
  });
  coverage->AddGroup(clique_boxes);
  context->UpdateRuleStats("no_overlap_2d: detected from linear constraints");
}

// ============================================================================
// Step 6: Covered 4-Boolean clause elimination (Lemma 4)
//
// State entering Step 6: the removal candidates of Step 2 and the coverage
// index of Steps 4–5.
// State leaving Step 6 (Example 3): covered candidates are removed with their
// separation rows (and clause); postsolve rebuilds their Booleans from the
// mapping rows.
// ============================================================================

// Adds the postsolve row `[enfs] => small + S(r) ≤ large` of `sep` to the
// mapping model, written as `small - large + delta * r ∈ [lo, -offset]`
// where `lo` is at most the minimal activity (so only the separation side
// is constraining).
void AddMappingEnforcedBoxSep(absl::Span<const int> enfs,
                              const PairSeparation& sep,
                              PresolveContext* context) {
  ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
  for (const int enf_lit : enfs) {
    map_ct->add_enforcement_literal(enf_lit);
  }
  LinearConstraintProto* lin = map_ct->mutable_linear();
  const int small_var = sep.forward ? sep.u : sep.v;
  const int large_var = sep.forward ? sep.v : sep.u;
  lin->add_vars(small_var);
  lin->add_coeffs(1);
  lin->add_vars(large_var);
  lin->add_coeffs(-1);
  int64_t min_act =
      CapSub(context->MinOf(small_var), context->MaxOf(large_var));
  if (sep.size.rot_var >= 0) {
    lin->add_vars(sep.size.rot_var);
    lin->add_coeffs(sep.size.delta);
    if (sep.size.delta < 0) {
      min_act = CapAdd(min_act, sep.size.delta);
    }
  }
  const int64_t ub = -sep.size.offset;
  lin->add_domain(std::min(min_act, ub));
  lin->add_domain(ub);
}

// Returns true iff the 4 separations `seps` (on pairs `P`, `Q`) are the 4
// sides of a pair of boxes `(a, b)` of one indexed `no_overlap_2d` group whose
// sizes dominate the separation sizes (`AffineSize::Dominates()`), i.e. the
// group implies the disjunction `sep_0 ∨ sep_1 ∨ sep_2 ∨ sep_3`.
bool AreBoxSeparationsCovered(const NoOverlap2DCoverageIndex& coverage,
                              absl::Span<const PairSeparation> seps) {
  if (seps.size() != 4) return false;
  const auto it_u0 = coverage.coord_to_boxes.find(seps[0].u);
  const auto it_v0 = coverage.coord_to_boxes.find(seps[0].v);
  if (it_u0 == coverage.coord_to_boxes.end() ||
      it_v0 == coverage.coord_to_boxes.end()) {
    return false;
  }
  for (const auto& [gid, box_a] : it_u0->second) {
    for (const auto& [gid_b, box_b] : it_v0->second) {
      if (gid_b != gid) continue;
      if (box_a.x_var == box_b.x_var || box_a.y_var == box_b.y_var) continue;
      int side_mask = 0;
      for (const PairSeparation& sep : seps) {
        const int small_var = sep.forward ? sep.u : sep.v;
        const int large_var = sep.forward ? sep.v : sep.u;
        if (small_var == box_a.x_var && large_var == box_b.x_var &&
            box_a.x_size.Dominates(sep.size)) {
          side_mask |= 1;
        } else if (small_var == box_b.x_var && large_var == box_a.x_var &&
                   box_b.x_size.Dominates(sep.size)) {
          side_mask |= 2;
        } else if (small_var == box_a.y_var && large_var == box_b.y_var &&
                   box_a.y_size.Dominates(sep.size)) {
          side_mask |= 4;
        } else if (small_var == box_b.y_var && large_var == box_a.y_var &&
                   box_b.y_size.Dominates(sep.size)) {
          side_mask |= 8;
        } else {
          side_mask = 0;
          break;
        }
      }
      if (side_mask == 15) return true;
    }
  }
  return false;
}

// Lemma 4(1): removes each covered 4-Boolean `bool_or` candidate whose 4
// literals are distinct free Booleans used only by the clause and their own
// separation row (`inactive_side_redundant`, not in `search_strategy`), with
// postsolve rows `bool_or(l_k)` then `[l_k] => sep_k`. Distinct rows are not
// re-checked here: two 1-guard separations from one row cannot both be
// `inactive_side_redundant`, since the opposite side would then be vacuous
// and skipped in Step 1.
void RemoveCoveredFourBoolClauses(
    absl::Span<const RawFourBoolCandidate> candidates,
    const NoOverlap2DCoverageIndex& coverage,
    const std::vector<bool>& in_strategy, PresolveContext* context,
    TimeLimit* time_limit) {
  if (candidates.empty() || coverage.coord_to_boxes.empty()) return;

  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit, candidates.size());
  for (const RawFourBoolCandidate& cand : candidates) {
    if (time_limit->LimitReached()) break;
    if (context->Constraint(cand.clause_ct).constraint_case() !=
        ConstraintProto::kBoolOr) {
      continue;
    }

    // Verify all 4 literals are distinct free Booleans appearing ONLY in
    // `cand.clause_ct` and their respective `cand.seps[k].ct_index`.
    std::array<int, 4> vars;
    bool ok = true;
    for (int k = 0; k < 4; ++k) {
      const int var = PositiveRef(cand.lits[k]);
      vars[k] = var;
      if (context->VariableIsNotUsedAnymore(var) || context->IsFixed(var) ||
          context->DomainOf(var) != Domain(0, 1) || in_strategy[var] ||
          !cand.seps[k].inactive_side_redundant) {
        ok = false;
        break;
      }
      const absl::flat_hash_set<int>& used = context->VarToConstraints(var);
      if (used.size() != 2 || !used.contains(cand.clause_ct) ||
          !used.contains(cand.seps[k].ct_index)) {
        ok = false;
        break;
      }
    }
    if (!ok) continue;
    for (int i = 0; i < 4 && ok; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        if (vars[i] == vars[j]) {
          ok = false;
          break;
        }
      }
    }
    if (!ok) continue;
    if (!AreBoxSeparationsCovered(coverage, cand.seps)) continue;

    // Push `bool_or(lits)` FIRST into mapping_model_ so during reverse
    // postsolve each 1-literal `[l_k] => sep_k` assigns `l_k` before the
    // clause check runs LAST.
    ConstraintProto* map_clause =
        context->NewMappingConstraint(__FILE__, __LINE__);
    for (const int lit : cand.lits) {
      map_clause->mutable_bool_or()->add_literals(lit);
    }
    for (int k = 0; k < 4; ++k) {
      AddMappingEnforcedBoxSep({cand.lits[k]}, cand.seps[k], context);
    }

    context->ClearConstraint(cand.clause_ct);
    for (int k = 0; k < 4; ++k) {
      context->ClearConstraint(cand.seps[k].ct_index);
    }
    for (const int var : vars) {
      DCHECK(context->VariableIsNotUsedAnymore(var));
      context->MarkVariableAsRemoved(var);
    }
    context->UpdateRuleStats(
        "no_overlap_2d: removed redundant 4-bool clause disjunction");
  }
}

// Lemma 4(2): removes each covered quadrant candidate `(b_1, b_2)` whose 4
// distinct separation rows are the only uses of both Booleans, introducing 4
// removed postsolve corner literals `a_0..a_3` (see the cascade below).
void RemoveCoveredQuadrantBigMs(
    absl::Span<const RawQuadrantCandidate> candidates,
    const NoOverlap2DCoverageIndex& coverage,
    const std::vector<bool>& in_strategy, PresolveContext* context,
    TimeLimit* time_limit) {
  if (candidates.empty() || coverage.coord_to_boxes.empty()) return;

  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit, candidates.size());
  for (const RawQuadrantCandidate& cand : candidates) {
    if (time_limit->LimitReached()) break;
    DCHECK_NE(cand.b1, cand.b2);
    if (context->VariableIsNotUsedAnymore(cand.b1) ||
        context->VariableIsNotUsedAnymore(cand.b2) ||
        context->IsFixed(cand.b1) || context->IsFixed(cand.b2) ||
        context->DomainOf(cand.b1) != Domain(0, 1) ||
        context->DomainOf(cand.b2) != Domain(0, 1) || in_strategy[cand.b1] ||
        in_strategy[cand.b2]) {
      continue;
    }

    const absl::flat_hash_set<int>& used1 = context->VarToConstraints(cand.b1);
    const absl::flat_hash_set<int>& used2 = context->VarToConstraints(cand.b2);
    if (used1.size() != 4 || used2.size() != 4) continue;

    bool ok = true;
    for (int c = 0; c < 4; ++c) {
      const PairSeparation& sep = cand.seps[c];
      if (!sep.inactive_side_redundant ||
          context->Constraint(sep.ct_index).constraint_case() !=
              ConstraintProto::kLinear ||
          !used1.contains(sep.ct_index) || !used2.contains(sep.ct_index)) {
        ok = false;
        break;
      }
      for (int prev = 0; prev < c; ++prev) {
        if (cand.seps[prev].ct_index == sep.ct_index) {
          ok = false;
          break;
        }
      }
      if (!ok) break;
    }
    if (!ok) continue;
    if (!AreBoxSeparationsCovered(coverage, cand.seps)) continue;

    // Push into `mapping_model_` in reverse execution order:
    //   1) `exactly_one(a_0..a_3)` (runs last as invariant sanity check),
    //   2) `b1 - a_1 - a_3 == 0` and `b2 - a_2 - a_3 == 0` (fixes `(b1, b2)`),
    //   3) Priority cascade for `c = 0..3`: `[a_c, ~a_{c+1}, ..., ~a_3] =>
    //      sep_c` (runs first for `c = 3` down to `c = 0`, selecting exactly
    //      one satisfied corner `a_c = 1` and setting all remaining `a_j = 0`).
    std::array<int, 4> aux;
    for (int c = 0; c < 4; ++c) {
      aux[c] = context->NewBoolVar("quadrant postsolve");
      context->MarkVariableAsRemoved(aux[c]);
    }
    ConstraintProto* map_exo =
        context->NewMappingConstraint(__FILE__, __LINE__);
    for (const int a : aux) {
      map_exo->mutable_exactly_one()->add_literals(a);
    }

    const auto add_bit_eq = [&](int bit_var, int c_a, int c_b) {
      ConstraintProto* eq = context->NewMappingConstraint(__FILE__, __LINE__);
      LinearConstraintProto* lin = eq->mutable_linear();
      lin->add_vars(bit_var);
      lin->add_coeffs(1);
      lin->add_vars(aux[c_a]);
      lin->add_coeffs(-1);
      lin->add_vars(aux[c_b]);
      lin->add_coeffs(-1);
      lin->add_domain(0);
      lin->add_domain(0);
    };
    add_bit_eq(cand.b1, 1, 3);
    add_bit_eq(cand.b2, 2, 3);

    for (int c = 0; c < 4; ++c) {
      absl::InlinedVector<int, 4> enfs = {aux[c]};
      for (int higher = c + 1; higher < 4; ++higher) {
        enfs.push_back(NegatedRef(aux[higher]));
      }
      AddMappingEnforcedBoxSep(enfs, cand.seps[c], context);
    }

    for (int c = 0; c < 4; ++c) {
      context->ClearConstraint(cand.seps[c].ct_index);
    }
    DCHECK(context->VariableIsNotUsedAnymore(cand.b1));
    DCHECK(context->VariableIsNotUsedAnymore(cand.b2));
    context->MarkVariableAsRemoved(cand.b1);
    context->MarkVariableAsRemoved(cand.b2);
    context->UpdateRuleStats(
        "no_overlap_2d: removed redundant quadrant disjunction");
  }
}

}  // namespace

FeasibilityStatus DetectNoOverlap2DConstraints(PresolveContext* context,
                                               SolverLogger* logger,
                                               TimeLimit* time_limit) {
  if (!context->params().infer_all_diffs()) return kOk;
  if (time_limit->LimitReached()) return kOk;
  if (context->ConstraintsOfType(ConstraintProto::kLinear).size() < 4) {
    return kOk;
  }
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger scoped_logger(__FUNCTION__, logger, time_limit);

  // Step 1: Collect guarded directional coordinate separations.
  const std::vector<PairSeparation> separations =
      CollectSeparations(*context, time_limit);
  if (separations.size() < 4 || time_limit->LimitReached()) return kOk;

  // Step 2: Pair 2-Boolean quadrants and 4-literal clauses (Lemma 1).
  std::vector<BoxPairDisjunction> links;
  std::vector<RawQuadrantCandidate> quad_candidates;
  std::vector<RawFourBoolCandidate> four_bool_candidates;
  ExtractQuadrantDisjunctions(separations, &links, &quad_candidates,
                              time_limit);
  if (!time_limit->LimitReached()) {
    ExtractClauseDisjunctions(*context, separations, &links,
                              &four_bool_candidates, time_limit);
  }
  if (links.size() < 3 || time_limit->LimitReached()) return kOk;

  // Step 3: Recover coordinate boxes `(x_i, y_i)` and assign consistent X/Y
  // coordinate axes per component (Lemma 2).
  const std::vector<BoxComponentData> components =
      RecoverConsistentBoxComponents(*context, links, time_limit);
  if (components.empty() || time_limit->LimitReached()) return kOk;

  // Steps 4–5: Peel 2-core, find maximal cliques >= 3, and emit
  // `kInterval` + `kNoOverlap2D` (Lemma 3).
  NoOverlap2DCoverageIndex coverage;
  coverage.Build(*context);
  for (const BoxComponentData& comp : components) {
    if (time_limit->LimitReached()) return kOk;
    const std::vector<std::vector<int>> cliques = PeelAndExtractBoxCliques(
        comp, context->params().merge_no_overlap_work_limit(), time_limit);
    for (const std::vector<int>& clique : cliques) {
      if (time_limit->LimitReached()) return kOk;
      EmitNoOverlap2DClique(comp, clique, &coverage, context);
    }
  }

  // Step 6: Remove covered non-mutex 4-Boolean clause and 2-Boolean quadrant
  // disjunctions when multiplicity, symmetry, and fixed-search modes permit.
  if ((!four_bool_candidates.empty() || !quad_candidates.empty()) &&
      !coverage.coord_to_boxes.empty() && !time_limit->LimitReached() &&
      !context->params().keep_all_feasible_solutions_in_presolve() &&
      !context->params().keep_symmetry_in_presolve() &&
      context->params().search_branching() != SatParameters::FIXED_SEARCH) {
    if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
    const std::vector<bool> in_strategy = MarkSearchStrategyVariables(*context);
    RemoveCoveredFourBoolClauses(four_bool_candidates, coverage, in_strategy,
                                 context, time_limit);
    if (!time_limit->LimitReached()) {
      RemoveCoveredQuadrantBigMs(quad_candidates, coverage, in_strategy,
                                 context, time_limit);
    }
  }
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
