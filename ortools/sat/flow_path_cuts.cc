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

#include "ortools/sat/flow_path_cuts.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/types/span.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/util.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {

bool FlowPathCutHelper::ProcessVariables(
    absl::Span<const double> lp_values,
    absl::Span<const IntegerValue> lower_bounds,
    absl::Span<const IntegerValue> upper_bounds) {
  const int num_cols = lp_values.size();
  DCHECK_EQ(lower_bounds.size(), num_cols);
  DCHECK_EQ(upper_bounds.size(), num_cols);

  has_interior_flow_vars_ = false;
  max_lp_row_index_ = -1;
  input_rows_.clear();
  input_cols_.clear();
  input_coeffs_.clear();
  half_rows_.clear();
  half_row_terms_.clear();
  col_to_lp_rows_builder_.Clear();
  col_to_lp_rows_.clear();
  pos_half_rows_builder_.Clear();
  pos_half_rows_.clear();

  for (int c = 0; c < num_cols; ++c) {
    const IntegerValue width_iv = upper_bounds[c] - lower_bounds[c];
    if (width_iv <= 1) continue;
    const double lb_dist = lp_values[c] - ToDouble(lower_bounds[c]);
    const double ub_dist = ToDouble(upper_bounds[c]) - lp_values[c];
    const double dist = std::max(0.0, std::min(lb_dist, ub_dist));
    if (dist > kMinBoundDistance &&
        dist / ToDouble(width_iv) > kMinRelBoundDistance) {
      has_interior_flow_vars_ = true;
      break;
    }
  }
  if (!has_interior_flow_vars_) return false;

  lp_values_.assign(lp_values.begin(), lp_values.end());
  rel_bound_distance_.resize(num_cols);
  is_flow_var_.resize(num_cols);
  is_interior_flow_var_.resize(num_cols);
  is_pivotable_flow_var_.assign(num_cols, false);

  for (int c = 0; c < num_cols; ++c) {
    const IntegerValue width_iv = upper_bounds[c] - lower_bounds[c];
    const bool is_non_binary = width_iv > 1;
    is_flow_var_[c] = is_non_binary;
    if (!is_non_binary) {
      rel_bound_distance_[c] = 0.0;
      is_interior_flow_var_[c] = false;
      continue;
    }
    const double lb_dist = lp_values[c] - ToDouble(lower_bounds[c]);
    const double ub_dist = ToDouble(upper_bounds[c]) - lp_values[c];
    const double dist = std::max(0.0, std::min(lb_dist, ub_dist));
    const double rel_dist = dist / ToDouble(width_iv);
    rel_bound_distance_[c] = rel_dist;
    is_interior_flow_var_[c] =
        dist > kMinBoundDistance && rel_dist > kMinRelBoundDistance;
  }
  return true;
}

void FlowPathCutHelper::AddOneConstraint(glop::RowIndex row,
                                         absl::Span<const glop::ColIndex> cols,
                                         absl::Span<const IntegerValue> coeffs,
                                         IntegerValue lb, IntegerValue ub,
                                         bool lb_is_trivial,
                                         bool ub_is_trivial) {
  if (!has_interior_flow_vars_) return;
  const int num_terms = cols.size();
  DCHECK_EQ(coeffs.size(), num_terms);
  if (num_terms == 0 || num_terms > kMaxInputConstraintSize) return;

  double activity = 0.0;
  IntegerValue infinity_norm(0);
  int num_interior_flow = 0;
  for (int i = 0; i < num_terms; ++i) {
    DCHECK_NE(coeffs[i], 0);
    const int c = cols[i].value();
    DCHECK_GE(c, 0);
    DCHECK_LT(c, lp_values_.size());
    activity += ToDouble(coeffs[i]) * lp_values_[c];
    infinity_norm = std::max(infinity_norm, IntTypeAbs(coeffs[i]));
    if (is_interior_flow_var_[c]) {
      ++num_interior_flow;
    }
  }

  if (num_interior_flow == 0) return;
  DCHECK_GT(infinity_norm, 0);

  const double norm_double = std::max(1.0, ToDouble(infinity_norm));
  const double tol =
      std::max(kTightnessTolerance, kRelTightnessTolerance * norm_double);
  const bool is_equality = !lb_is_trivial && !ub_is_trivial && lb == ub;
  bool tight_ub = !ub_is_trivial && ToDouble(ub) - activity <= tol;
  bool tight_lb = !lb_is_trivial && activity - ToDouble(lb) <= tol;
  if (!tight_ub && !tight_lb) return;

  // Discard one-sided inequality half-rows that can neither start a path (no
  // negative interior flow variables) nor be pivoted onto with small extra
  // positive flow slack (e.g., multi-item capacity constraints).
  if (!is_equality) {
    auto side_is_usable = [&](IntegerValue sign) {
      int num_neg = 0;
      double total_pos_slack = 0.0;
      for (int i = 0; i < num_terms; ++i) {
        const int c = cols[i].value();
        if (!is_flow_var_[c]) continue;
        const IntegerValue sc = sign * coeffs[i];
        if (sc > 0) {
          total_pos_slack += ToDouble(sc) * rel_bound_distance_[c];
        } else if (is_interior_flow_var_[c]) {
          DCHECK_LT(sc, 0);
          ++num_neg;
        }
      }
      if (num_neg > 0) return true;
      for (int i = 0; i < num_terms; ++i) {
        const int c = cols[i].value();
        if (!is_interior_flow_var_[c]) continue;
        const IntegerValue sc = sign * coeffs[i];
        if (sc <= 0) continue;
        const double sc_double = ToDouble(sc);
        const double extra =
            (total_pos_slack - sc_double * rel_bound_distance_[c]) / sc_double;
        if (extra <= kMaxExtraHeadSlack) return true;
      }
      return false;
    };
    if (tight_ub && !side_is_usable(IntegerValue(1))) tight_ub = false;
    if (tight_lb && !side_is_usable(IntegerValue(-1))) tight_lb = false;
    if (!tight_ub && !tight_lb) return;
  }

  max_lp_row_index_ = std::max(max_lp_row_index_, row.value());
  for (int i = 0; i < num_terms; ++i) {
    const glop::ColIndex col = cols[i];
    if (is_interior_flow_var_[col.value()]) {
      col_to_lp_rows_builder_.Add(col, row);
    }
  }

  InputRow input_row;
  input_row.lp_row = row;
  input_row.is_equality = is_equality;
  input_row.tight_ub = tight_ub;
  input_row.tight_lb = tight_lb;
  input_row.ub_rel_slack =
      tight_ub ? std::max(0.0, ToDouble(ub) - activity) / norm_double : 0.0;
  input_row.lb_rel_slack =
      tight_lb ? std::max(0.0, activity - ToDouble(lb)) / norm_double : 0.0;
  input_row.infinity_norm = infinity_norm;
  input_cols_.Add(cols);
  input_coeffs_.Add(coeffs);
  input_rows_.push_back(input_row);
}

void FlowPathCutHelper::AppendHalfRow(int input_row_index, IntegerValue sign,
                                      double row_slack) {
  const InputRow& input_row = input_rows_[input_row_index];
  const absl::Span<const glop::ColIndex> cols = input_cols_[input_row_index];
  const absl::Span<const IntegerValue> coeffs = input_coeffs_[input_row_index];
  const int num_terms = cols.size();
  const int half_row_index = half_rows_.size();

  HalfRow half_row;
  half_row.lp_row = input_row.lp_row;
  half_row.sign = sign;
  half_row.is_equality = input_row.is_equality;
  half_row.infinity_norm = input_row.infinity_norm;
  half_row.row_slack = row_slack;
  half_row_terms_.Add({});

  for (int i = 0; i < num_terms; ++i) {
    DCHECK_NE(coeffs[i], 0);
    const glop::ColIndex col = cols[i];
    const int c = col.value();
    const IntegerValue signed_coeff = sign * coeffs[i];
    half_row_terms_.AppendToLastVector({col, signed_coeff});

    if (!is_flow_var_[c]) continue;
    if (signed_coeff > 0) {
      half_row.head_flow_slack +=
          ToDouble(signed_coeff) * rel_bound_distance_[c];
    } else if (is_pivotable_flow_var_[c]) {
      DCHECK_LT(signed_coeff, 0);
      ++half_row.num_neg_pivotable_flow;
    }
  }

  for (int i = 0; i < num_terms; ++i) {
    const glop::ColIndex col = cols[i];
    const int c = col.value();
    if (!is_pivotable_flow_var_[c]) continue;
    const IntegerValue signed_coeff = sign * coeffs[i];
    if (signed_coeff <= 0) continue;
    const double sc_double = ToDouble(signed_coeff);
    const double extra_head_slack =
        (half_row.head_flow_slack - sc_double * rel_bound_distance_[c]) /
        sc_double;
    if (extra_head_slack <= kMaxExtraHeadSlack) {
      pos_half_rows_builder_.Add(col,
                                 ColIncidence{half_row_index, signed_coeff,
                                              std::max(0.0, extra_head_slack)});
    }
  }

  half_rows_.push_back(half_row);
}

void FlowPathCutHelper::BuildHalfRows() {
  const int num_cols = lp_values_.size();
  col_to_lp_rows_.ResetFromBuilder(col_to_lp_rows_builder_, num_cols);
  for (int c = 0; c < num_cols; ++c) {
    is_pivotable_flow_var_[c] = is_interior_flow_var_[c] &&
                                col_to_lp_rows_[glop::ColIndex(c)].size() >= 2;
  }

  half_rows_.clear();
  half_row_terms_.clear();
  pos_half_rows_builder_.Clear();
  half_rows_.reserve(2 * input_rows_.size());
  half_row_terms_.reserve(2 * input_rows_.size(),
                          2 * input_cols_.num_entries());
  for (int r = 0; r < input_rows_.size(); ++r) {
    const InputRow& input_row = input_rows_[r];
    if (input_row.is_equality) {
      const double eq_slack =
          std::max(input_row.ub_rel_slack, input_row.lb_rel_slack);
      AppendHalfRow(r, IntegerValue(1), eq_slack);
      AppendHalfRow(r, IntegerValue(-1), eq_slack);
    } else {
      if (input_row.tight_ub) {
        AppendHalfRow(r, IntegerValue(1), input_row.ub_rel_slack);
      }
      if (input_row.tight_lb) {
        AppendHalfRow(r, IntegerValue(-1), input_row.lb_rel_slack);
      }
    }
  }
  pos_half_rows_.ResetFromBuilder(pos_half_rows_builder_, num_cols);
}

const CompactVectorVector<int, std::pair<glop::RowIndex, IntegerValue>>&
FlowPathCutHelper::InterestingCandidates(absl::BitGenRef random) {
  constexpr double kRowSlackWeight = 10.0;
  constexpr double kTieBreakerNoise = 1e-6;
  constexpr double kNonUnitMultiplierPenalty = 10.0;
  constexpr double kNegPivotableFlowWeight = 0.5;
  constexpr int kMaxValleysPerWalk = 2;
  constexpr double kMaxValleyTailSlack = 0.10;
  constexpr double kMinValleyRebound = 0.05;
  constexpr double kMinSlackImprovement = 1e-3;

  candidates_.clear();
  if (input_rows_.empty() || max_lp_row_index_ < 0) return candidates_;

  BuildHalfRows();
  if (half_rows_.empty()) return candidates_;

  const int num_cols = lp_values_.size();
  dense_cut_.assign(num_cols, IntegerValue(0));
  non_zeros_.ClearAndResize(glop::ColIndex(num_cols));
  used_lp_rows_.ClearAndResize(glop::RowIndex(max_lp_row_index_ + 1));

  // Start walks from half-rows that have at least one negative-coefficient
  // pivotable flow variable to project out, prioritizing rows whose fixed
  // positive-coefficient flow head is already at or near its bound.
  struct StartCandidate {
    double score = 0.0;
    double tie_breaker = 0.0;
    int half_row_index = 0;
  };
  std::vector<StartCandidate> start_order;
  start_order.reserve(half_rows_.size());
  for (int h_idx = 0; h_idx < half_rows_.size(); ++h_idx) {
    const HalfRow& h = half_rows_[h_idx];
    if (h.num_neg_pivotable_flow == 0) continue;
    start_order.push_back({h.head_flow_slack + kRowSlackWeight * h.row_slack,
                           absl::Uniform(random, 0.0, kTieBreakerNoise),
                           h_idx});
  }
  if (start_order.empty()) return candidates_;
  absl::c_sort(start_order, [](const StartCandidate& a,
                               const StartCandidate& b) {
    return std::tie(a.score, a.tie_breaker) < std::tie(b.score, b.tie_breaker);
  });

  absl::flat_hash_set<std::vector<std::pair<glop::RowIndex, IntegerValue>>>
      seen_candidates;
  std::vector<std::pair<glop::RowIndex, IntegerValue>> canonical;
  auto maybe_emit =
      [&](absl::Span<const std::pair<glop::RowIndex, IntegerValue>> multipliers,
          bool all_equalities) {
        if (multipliers.size() <= 1 || candidates_.size() >= kMaxCandidates) {
          return;
        }

        canonical.clear();
        canonical.reserve(multipliers.size());
        for (const auto& [r, m] : multipliers) {
          if (m != 0) canonical.push_back({r, m});
        }
        if (canonical.size() <= 1) return;
        absl::c_sort(canonical);

        if (all_equalities) {
          if (canonical[0].second < 0) {
            for (auto& [_, m] : canonical) m = -m;
          }
          if (!seen_candidates.insert(canonical).second) return;
          candidates_.Add(canonical);
          if (candidates_.size() < kMaxCandidates) {
            for (auto& [_, m] : canonical) m = -m;
            candidates_.Add(canonical);
          }
        } else {
          if (!seen_candidates.insert(canonical).second) return;
          candidates_.Add(canonical);
        }
      };

  int64_t work_ops = 0;
  std::vector<std::pair<glop::RowIndex, IntegerValue>> multipliers;
  std::vector<std::pair<glop::RowIndex, IntegerValue>> valley_multipliers;
  std::vector<std::pair<double, glop::ColIndex>> neg_flow_candidates;

  for (const StartCandidate& start : start_order) {
    if (work_ops > kMaxWorkOps || candidates_.size() >= kMaxCandidates) break;

    for (const glop::ColIndex col : non_zeros_.PositionsSetAtLeastOnce()) {
      dense_cut_[col] = IntegerValue(0);
    }
    non_zeros_.ResetAllToFalse();
    used_lp_rows_.ResetAllToFalse();

    const HalfRow& start_row = half_rows_[start.half_row_index];
    const absl::Span<const Term> start_terms =
        half_row_terms_[start.half_row_index];
    for (const Term& term : start_terms) {
      dense_cut_[term.col] += term.coeff;
      non_zeros_.Set(term.col);
    }
    work_ops += start_terms.size();

    used_lp_rows_.Set(start_row.lp_row);
    multipliers.assign({{start_row.lp_row, start_row.sign}});
    bool all_equalities = start_row.is_equality;

    double initial_tail_slack = -1.0;
    double prev_tail_slack = std::numeric_limits<double>::infinity();
    bool prev_all_equalities = all_equalities;
    valley_multipliers.clear();
    int valleys_emitted = 0;

    for (int step = 0; step < kMaxPathLength; ++step) {
      if (work_ops > kMaxWorkOps) break;

      neg_flow_candidates.clear();
      double tail_flow_slack = 0.0;
      IntegerValue max_magnitude(0);
      int num_active_nonzeros = 0;
      for (const glop::ColIndex col : non_zeros_.PositionsSetAtLeastOnce()) {
        const IntegerValue coeff = dense_cut_[col];
        if (coeff == 0) continue;
        ++num_active_nonzeros;
        max_magnitude = std::max(max_magnitude, IntTypeAbs(coeff));
        const int c = col.value();
        if (coeff < 0 && is_pivotable_flow_var_[c]) {
          const double slack = ToDouble(-coeff) * rel_bound_distance_[c];
          tail_flow_slack += slack;
          neg_flow_candidates.push_back({slack, col});
        }
      }
      work_ops += num_active_nonzeros;

      if (step == 0) {
        initial_tail_slack = tail_flow_slack;
      } else if (valleys_emitted < kMaxValleysPerWalk &&
                 !valley_multipliers.empty() &&
                 prev_tail_slack < kMaxValleyTailSlack &&
                 tail_flow_slack > prev_tail_slack + kMinValleyRebound) {
        maybe_emit(valley_multipliers, prev_all_equalities);
        valley_multipliers.clear();
        ++valleys_emitted;
      }

      if (neg_flow_candidates.empty()) {
        if (step >= 1) {
          maybe_emit(multipliers, all_equalities);
        }
        break;
      }

      if (num_active_nonzeros > kMaxAggregatedNonZeros) break;

      if (step >= 1 && tail_flow_slack < kMaxValleyTailSlack &&
          tail_flow_slack < prev_tail_slack - kMinSlackImprovement) {
        valley_multipliers = multipliers;
        prev_all_equalities = all_equalities;
      }
      prev_tail_slack = tail_flow_slack;

      for (const auto& [_, m] : multipliers) {
        max_magnitude = std::max(max_magnitude, IntTypeAbs(m));
      }

      absl::c_sort(neg_flow_candidates, [](const auto& a, const auto& b) {
        return a.first > b.first;
      });

      int chosen_half_row = -1;
      glop::ColIndex chosen_col(-1);
      IntegerValue chosen_mult1(0);
      IntegerValue chosen_mult2(0);

      for (const auto& [_, cand_col] : neg_flow_candidates) {
        const IntegerValue cur_coeff = dense_cut_[cand_col];
        DCHECK_LT(cur_coeff, 0);

        double best_row_score = std::numeric_limits<double>::infinity();
        const absl::Span<const ColIncidence> incidences =
            pos_half_rows_[cand_col];
        work_ops += incidences.size();
        for (const ColIncidence& inc : incidences) {
          const HalfRow& h = half_rows_[inc.half_row_index];
          if (used_lp_rows_[h.lp_row]) continue;

          IntegerValue mult1 = inc.coeff;
          IntegerValue mult2 = -cur_coeff;
          const IntegerValue gcd =
              IntegerValue(std::gcd(mult1.value(), mult2.value()));
          mult1 /= gcd;
          mult2 /= gcd;

          IntegerValue bound(0);
          if (!AddProductTo(max_magnitude, mult1, &bound) ||
              !AddProductTo(h.infinity_norm, mult2, &bound)) {
            continue;
          }

          const double mult_penalty =
              (mult1 == 1 && mult2 == 1)
                  ? 0.0
                  : kNonUnitMultiplierPenalty * ToDouble(mult1 + mult2);
          const double score =
              mult_penalty +
              kNegPivotableFlowWeight * h.num_neg_pivotable_flow +
              inc.extra_head_slack + kRowSlackWeight * h.row_slack +
              absl::Uniform(random, 0.0, kTieBreakerNoise);
          if (score < best_row_score) {
            best_row_score = score;
            chosen_half_row = inc.half_row_index;
            chosen_col = cand_col;
            chosen_mult1 = mult1;
            chosen_mult2 = mult2;
          }
        }
        if (chosen_half_row != -1) break;
      }

      if (chosen_half_row == -1) {
        if (step >= 1 &&
            tail_flow_slack < initial_tail_slack - kMinSlackImprovement) {
          maybe_emit(multipliers, all_equalities);
        }
        break;
      }

      // Enforce triangularity on eliminated flow variables so previously
      // eliminated variables cannot re-enter later along the path.
      for (const glop::RowIndex lp_r : col_to_lp_rows_[chosen_col]) {
        used_lp_rows_.Set(lp_r);
      }

      const HalfRow& combine_row = half_rows_[chosen_half_row];
      used_lp_rows_.Set(combine_row.lp_row);
      all_equalities = all_equalities && combine_row.is_equality;

      for (auto& [_, m] : multipliers) {
        m *= chosen_mult1;
      }
      multipliers.push_back(
          {combine_row.lp_row, combine_row.sign * chosen_mult2});

      if (chosen_mult1 != 1) {
        for (const glop::ColIndex col : non_zeros_.PositionsSetAtLeastOnce()) {
          dense_cut_[col] *= chosen_mult1;
        }
      }
      const absl::Span<const Term> combine_terms =
          half_row_terms_[chosen_half_row];
      for (const Term& term : combine_terms) {
        dense_cut_[term.col] += term.coeff * chosen_mult2;
        non_zeros_.Set(term.col);
      }
      work_ops += combine_terms.size();
    }
  }

  return candidates_;
}

}  // namespace sat
}  // namespace operations_research
