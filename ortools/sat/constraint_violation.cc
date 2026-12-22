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

#include "ortools/sat/constraint_violation.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/bits.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/mathutil.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/graph/strongly_connected_components.h"
#include "ortools/sat/automaton.h"
#include "ortools/sat/circuit.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/dense_set.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

int64_t ExprValue(const LinearExpressionProto& expr,
                  absl::Span<const int64_t> solution) {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    result += solution[expr.vars(i)] * expr.coeffs(i);
  }
  return result;
}

int64_t AffineValue(const ViewOfAffineLinearExpressionProto& affine,
                    absl::Span<const int64_t> solution) {
  if (affine.coeff == 0) return affine.offset;
  return affine.coeff * solution[affine.var] + affine.offset;
}

LinearExpressionProto LinearExprSum(LinearExpressionProto a,
                                    LinearExpressionProto b) {
  LinearExpressionProto result;
  result.set_offset(a.offset() + b.offset());
  result.mutable_vars()->Reserve(a.vars().size() + b.vars().size());
  result.mutable_coeffs()->Reserve(a.vars().size() + b.vars().size());
  for (const LinearExpressionProto& p : {a, b}) {
    for (int i = 0; i < p.vars().size(); ++i) {
      result.add_vars(p.vars(i));
      result.add_coeffs(p.coeffs(i));
    }
  }
  return result;
}

LinearExpressionProto NegatedLinearExpression(LinearExpressionProto a) {
  LinearExpressionProto result = a;
  result.set_offset(-a.offset());
  for (int64_t& coeff : *result.mutable_coeffs()) {
    coeff = -coeff;
  }
  return result;
}

LinearExpressionProto LiteralToLinearExpression(int ref) {
  LinearExpressionProto result;
  if (RefIsPositive(ref)) {
    result.add_vars(ref);
    result.add_coeffs(1);
  } else {
    result.add_vars(PositiveRef(ref));
    result.add_coeffs(-1);
    result.set_offset(1);
  }
  return result;
}

int64_t ExprMin(const LinearExpressionProto& expr, const CpModelProto& model) {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    const IntegerVariableProto& var_proto = model.variables(expr.vars(i));
    if (expr.coeffs(i) > 0) {
      result += expr.coeffs(i) * var_proto.domain(0);
    } else {
      result += expr.coeffs(i) * var_proto.domain(var_proto.domain_size() - 1);
    }
  }
  return result;
}

int64_t ExprMax(const LinearExpressionProto& expr, const CpModelProto& model) {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    const IntegerVariableProto& var_proto = model.variables(expr.vars(i));
    if (expr.coeffs(i) > 0) {
      result += expr.coeffs(i) * var_proto.domain(var_proto.domain_size() - 1);
    } else {
      result += expr.coeffs(i) * var_proto.domain(0);
    }
  }
  return result;
}

bool LiteralValue(int lit, absl::Span<const int64_t> solution) {
  if (RefIsPositive(lit)) {
    return solution[lit] != 0;
  } else {
    return solution[PositiveRef(lit)] == 0;
  }
}

}  // namespace

// ---- LinearIncrementalEvaluator -----

int LinearIncrementalEvaluator::NewConstraint(Domain domain) {
  DCHECK(creation_phase_);
  DCHECK(!domain.IsEmpty());
  domains_.push_back(std::move(domain));
  offsets_.push_back(0);
  activities_.push_back(0);
  num_false_enforcement_.push_back(0);
  distances_.push_back(0);
  is_violated_.push_back(false);
  return num_constraints_++;
}

void LinearIncrementalEvaluator::AddEnforcementLiteral(int ct_index, int lit) {
  DCHECK(creation_phase_);
  const int var = PositiveRef(lit);
  if (literal_entries_.size() <= var) {
    literal_entries_.resize(var + 1);
  }
  literal_entries_[var].push_back(
      {.ct_index = ct_index, .positive = RefIsPositive(lit)});
}

void LinearIncrementalEvaluator::AddLiteral(int ct_index, int lit,
                                            int64_t coeff) {
  DCHECK(creation_phase_);
  if (RefIsPositive(lit)) {
    AddTerm(ct_index, lit, coeff, 0);
  } else {
    AddTerm(ct_index, PositiveRef(lit), -coeff, coeff);
  }
}

void LinearIncrementalEvaluator::AddTerm(int ct_index, int var, int64_t coeff,
                                         int64_t offset) {
  DCHECK(creation_phase_);
  DCHECK_GE(var, 0);
  if (coeff == 0) return;

  if (var_entries_.size() <= var) {
    var_entries_.resize(var + 1);
  }
  if (!var_entries_[var].empty() &&
      var_entries_[var].back().ct_index == ct_index) {
    var_entries_[var].back().coefficient += coeff;
    if (var_entries_[var].back().coefficient == 0) {
      var_entries_[var].pop_back();
    }
  } else {
    var_entries_[var].push_back({.ct_index = ct_index, .coefficient = coeff});
  }
  AddOffset(ct_index, offset);
  DCHECK(VarIsConsistent(var));
}

void LinearIncrementalEvaluator::AddOffset(int ct_index, int64_t offset) {
  DCHECK(creation_phase_);
  offsets_[ct_index] += offset;
}

void LinearIncrementalEvaluator::AddLinearExpression(
    int ct_index, const LinearExpressionProto& expr, int64_t multiplier) {
  DCHECK(creation_phase_);
  AddOffset(ct_index, expr.offset() * multiplier);
  for (int i = 0; i < expr.vars_size(); ++i) {
    if (expr.coeffs(i) * multiplier == 0) continue;
    AddTerm(ct_index, expr.vars(i), expr.coeffs(i) * multiplier);
  }
}

bool LinearIncrementalEvaluator::VarIsConsistent(int var) const {
  if (var_entries_.size() <= var) return true;

  absl::flat_hash_set<int> visited;
  for (const Entry& entry : var_entries_[var]) {
    if (!visited.insert(entry.ct_index).second) return false;
  }
  return true;
}

void LinearIncrementalEvaluator::ComputeInitialActivities(
    absl::Span<const int64_t> solution) {
  DCHECK(!creation_phase_);

  {
    DeterministicTimer<{.scale = 6.8e-09, .offset = 1.4e-08}> timer(&dtime_);
    // Resets the activity as the offset and the number of false enforcement to
    // 0.
    activities_ = offsets_;
    last_affected_variables_.ClearAndResize(columns_.size());
    num_false_enforcement_.assign(num_constraints_, 0);

    // Update these numbers for all columns.
    const int num_vars = columns_.size();
    uint64_t num_entries = 0;
    for (int var = 0; var < num_vars; ++var) {
      const SpanData& data = columns_[var];
      const int64_t value = solution[var];

      if (value == 0 && data.num_pos_literal > 0) {
        num_entries += data.num_pos_literal;
        const int* ct_indices = &ct_buffer_[data.start];
        for (int k = 0; k < data.num_pos_literal; ++k) {
          num_false_enforcement_[ct_indices[k]]++;
        }
      }

      if (value == 1 && data.num_neg_literal > 0) {
        num_entries += data.num_neg_literal;
        const int* ct_indices = &ct_buffer_[data.start + data.num_pos_literal];
        for (int k = 0; k < data.num_neg_literal; ++k) {
          num_false_enforcement_[ct_indices[k]]++;
        }
      }

      if (value != 0 && data.num_linear_entries > 0) {
        num_entries += data.num_linear_entries;
        const int* ct_indices = &ct_buffer_[data.start + data.num_pos_literal +
                                            data.num_neg_literal];
        const int64_t* coeffs = &coeff_buffer_[data.linear_start];
        for (int k = 0; k < data.num_linear_entries; ++k) {
          activities_[ct_indices[k]] += coeffs[k] * value;
        }
      }
    }
    timer.Advance(num_entries);
  }

  // Cache violations (not counting enforcement).
  {
    DeterministicTimer<{.scale = 8.8e-09, .offset = 8.6e-08}> timer(
        &dtime_, num_constraints_);
    for (int c = 0; c < num_constraints_; ++c) {
      distances_[c] = domains_[c].Distance(activities_[c]);
      is_violated_[c] = Violation(c) > 0;
    }
  }
}

void LinearIncrementalEvaluator::ClearAffectedVariables() {
  last_affected_variables_.ClearAndResize(columns_.size());
}

// Tricky: Here we reuse last_affected_variables_ to reset
// var_to_score_change. And in particular we need to list all variables whose
// scores changed here. Not just the ones for which we have a decrease.
void LinearIncrementalEvaluator::UpdateScoreOnWeightUpdate(
    int c, absl::Span<const int64_t> jump_deltas,
    absl::Span<double> var_to_score_change) {
  if (c >= rows_.size()) return;

  DCHECK_EQ(num_false_enforcement_[c], 0);
  const SpanData& data = rows_[c];
  DeterministicTimer<{.scale = 6.7e-09, .offset = 9.9e-08}> timer(&dtime_);
  uint64_t num_ops = 0;

  // Update enforcement part. Because we only update weight of currently
  // infeasible constraints, all changes are 0 -> 1 transitions and change by
  // the same amount, which is the current distance.
  const double enforcement_change = static_cast<double>(-distances_[c]);
  if (enforcement_change != 0.0) {
    int i = data.start;
    const int end = data.num_pos_literal + data.num_neg_literal;
    num_ops += end;
    for (int k = 0; k < end; ++k, ++i) {
      const int var = row_var_buffer_[i];
      if (!last_affected_variables_[var]) {
        var_to_score_change[var] = enforcement_change;
        last_affected_variables_.Set(var);
      } else {
        var_to_score_change[var] += enforcement_change;
      }
    }
  }

  // Update linear part.
  if (data.num_linear_entries > 0) {
    const int* row_vars = &row_var_buffer_[data.start + data.num_pos_literal +
                                           data.num_neg_literal];
    const int64_t* row_coeffs = &row_coeff_buffer_[data.linear_start];
    num_ops += 2 * data.num_linear_entries;

    // Computing general Domain distance is slow.
    // TODO(user): optimize even more for one-sided constraints.
    // NOTE(user): I tried to factor the two usages of this, but it is slower.
    const Domain& rhs = domains_[c];
    const int64_t rhs_min = rhs.Min();
    const int64_t rhs_max = rhs.Max();
    const bool is_simple = rhs.NumIntervals() == 1;
    const auto violation = [&rhs, rhs_min, rhs_max, is_simple](int64_t v) {
      if (v >= rhs_max) {
        return v - rhs_max;
      } else if (v <= rhs_min) {
        return rhs_min - v;
      } else {
        return is_simple ? int64_t{0} : rhs.Distance(v);
      }
    };

    const int64_t old_distance = distances_[c];
    const int64_t activity = activities_[c];
    for (int k = 0; k < data.num_linear_entries; ++k) {
      const int var = row_vars[k];
      const int64_t coeff = row_coeffs[k];
      const int64_t diff =
          violation(activity + coeff * jump_deltas[var]) - old_distance;
      if (!last_affected_variables_[var]) {
        var_to_score_change[var] = static_cast<double>(diff);
        last_affected_variables_.Set(var);
      } else {
        var_to_score_change[var] += static_cast<double>(diff);
      }
    }
  }
  timer.Advance(num_ops);
}

void LinearIncrementalEvaluator::UpdateScoreOnNewlyEnforced(
    int c, double weight, absl::Span<const int64_t> jump_deltas,
    absl::Span<double> jump_scores) {
  DeterministicTimer<{.scale = 1.3e-08, .offset = 1.0e-07}> timer(&dtime_);
  uint64_t num_ops = 0;
  const SpanData& data = rows_[c];

  // Everyone else had a zero-cost transition that now becomes enforced ->
  // unenforced. So they all have a better score.
  const double weight_time_violation =
      weight * static_cast<double>(distances_[c]);
  if (weight_time_violation > 0.0) {
    int i = data.start;
    const int end = data.num_pos_literal + data.num_neg_literal;
    num_ops += end;
    for (int k = 0; k < end; ++k, ++i) {
      const int var = row_var_buffer_[i];
      jump_scores[var] -= weight_time_violation;
      last_affected_variables_.Set(var);
    }
  }

  // Update linear part! It was zero and is now a diff.
  {
    int i = data.start + data.num_pos_literal + data.num_neg_literal;
    int j = data.linear_start;
    num_ops += 2 * data.num_linear_entries;
    const int64_t old_distance = distances_[c];
    for (int k = 0; k < data.num_linear_entries; ++k, ++i, ++j) {
      const int var = row_var_buffer_[i];
      const int64_t coeff = row_coeff_buffer_[j];
      const int64_t new_distance =
          domains_[c].Distance(activities_[c] + coeff * jump_deltas[var]);
      jump_scores[var] +=
          weight * static_cast<double>(new_distance - old_distance);
      last_affected_variables_.Set(var);
    }
  }
  timer.Advance(num_ops);
}

void LinearIncrementalEvaluator::UpdateScoreOnNewlyUnenforced(
    int c, double weight, absl::Span<const int64_t> jump_deltas,
    absl::Span<double> jump_scores) {
  const SpanData& data = rows_[c];
  DeterministicTimer<{.scale = 1.1e-08, .offset = 2.5e-08}> timer(&dtime_);
  uint64_t num_ops = 0;

  // Everyone else had an enforced -> unenforced transition that now becomes
  // zero. So they all have a worse score, and we don't need to update
  // last_affected_variables_.
  const double weight_time_violation =
      weight * static_cast<double>(distances_[c]);
  if (weight_time_violation > 0.0) {
    int i = data.start;
    const int end = data.num_pos_literal + data.num_neg_literal;
    num_ops += end;
    for (int k = 0; k < end; ++k, ++i) {
      const int var = row_var_buffer_[i];
      jump_scores[var] += weight_time_violation;
    }
  }

  // Update linear part! It had a diff and is now zero.
  {
    int i = data.start + data.num_pos_literal + data.num_neg_literal;
    int j = data.linear_start;
    num_ops += 2 * data.num_linear_entries;
    const int64_t old_distance = distances_[c];
    for (int k = 0; k < data.num_linear_entries; ++k, ++i, ++j) {
      const int var = row_var_buffer_[i];
      const int64_t coeff = row_coeff_buffer_[j];
      const int64_t new_distance =
          domains_[c].Distance(activities_[c] + coeff * jump_deltas[var]);
      jump_scores[var] -=
          weight * static_cast<double>(new_distance - old_distance);
      last_affected_variables_.Set(var);
    }
  }
  timer.Advance(num_ops);
}

// We just need to modify the old/new transition that decreases the number of
// enforcement literals at false.
void LinearIncrementalEvaluator::UpdateScoreOfEnforcementIncrease(
    int c, double score_change, absl::Span<const int64_t> jump_deltas,
    absl::Span<double> jump_scores) {
  if (score_change == 0.0) return;
  DeterministicTimer<{.scale = 3.5e-09, .offset = 7.4e-08}> timer(&dtime_);
  uint64_t num_ops = 0;

  const SpanData& data = rows_[c];
  int i = data.start;
  num_ops += data.num_pos_literal;
  for (int k = 0; k < data.num_pos_literal; ++k, ++i) {
    const int var = row_var_buffer_[i];
    if (jump_deltas[var] == 1) {
      jump_scores[var] += score_change;
      if (score_change < 0.0) {
        last_affected_variables_.Set(var);
      }
    }
  }
  num_ops += data.num_neg_literal;
  for (int k = 0; k < data.num_neg_literal; ++k, ++i) {
    const int var = row_var_buffer_[i];
    if (jump_deltas[var] == -1) {
      jump_scores[var] += score_change;
      if (score_change < 0.0) {
        last_affected_variables_.Set(var);
      }
    }
  }
  timer.Advance(num_ops);
}

void LinearIncrementalEvaluator::UpdateScoreOnActivityChange(
    int c, double weight, int64_t activity_delta,
    absl::Span<const int64_t> jump_deltas, absl::Span<double> jump_scores) {
  if (activity_delta == 0) return;
  const SpanData& data = rows_[c];

  // In some cases, we can know that the scores of all the involved variables
  // will not change. This is the case if whatever 1 variable changes the
  // violation delta before/after is the same.
  //
  // TODO(user): Maintain more precise bounds.
  // - We could easily compute on each ComputeInitialActivities() the
  //   maximum increase/decrease per variable, and take the max as each
  //   variable changes?
  // - Know if a constraint is only <= or >=!
  const int64_t old_activity = activities_[c];
  const int64_t new_activity = old_activity + activity_delta;
  int64_t min_range;
  int64_t max_range;
  if (new_activity > old_activity) {
    min_range = old_activity - row_max_variations_[c];
    max_range = new_activity + row_max_variations_[c];
  } else {
    min_range = new_activity - row_max_variations_[c];
    max_range = old_activity + row_max_variations_[c];
  }

  // If the violation delta was zero and will still always be zero, we can skip.
  if (Domain(min_range, max_range).IsIncludedIn(domains_[c])) return;

  DeterministicTimer<{.scale = 3.3e-09}> timer(&dtime_);
  uint64_t num_ops = 0;
  auto cleanup =
      absl::MakeCleanup([&timer, &num_ops] { timer.Advance(num_ops); });

  // Enforcement is always enforced -> un-enforced.
  // So it was -weight_time_distance and is now -weight_time_new_distance.
  const double delta =
      -weight *
      static_cast<double>(domains_[c].Distance(new_activity) - distances_[c]);
  if (delta != 0.0) {
    int i = data.start;
    const int end = data.num_pos_literal + data.num_neg_literal;
    num_ops += end;
    for (int k = 0; k < end; ++k, ++i) {
      const int var = row_var_buffer_[i];
      jump_scores[var] += delta;
      if (delta < 0.0) {
        last_affected_variables_.Set(var);
      }
    }
  }

  // If we are infeasible and no move can correct it, both old_b - old_a and
  // new_b - new_a will have the same value. We only needed to update the
  // violation of the enforced literal.
  if (min_range >= domains_[c].Max() || max_range <= domains_[c].Min()) return;

  // Update linear part.
  if (data.num_linear_entries > 0) {
    const int* row_vars = &row_var_buffer_[data.start + data.num_pos_literal +
                                           data.num_neg_literal];
    const int64_t* row_coeffs = &row_coeff_buffer_[data.linear_start];
    num_ops += 2 * data.num_linear_entries;

    const int64_t old_a_minus_new_a =
        distances_[c] - domains_[c].Distance(new_activity);

    // Computing general Domain distance is slow.
    // TODO(user): optimize even more for one-sided constraints.
    // NOTE(user): I tried to factor the two usages of this, but it is slower.
    const Domain& rhs = domains_[c];
    const int64_t rhs_min = rhs.Min();
    const int64_t rhs_max = rhs.Max();
    const bool is_simple = rhs.NumIntervals() == 1;

    // Cover the common one-sided case linear <= rhs_max.
    // This is how the objective is encoded, and it is important to handle this
    // efficiently.
    if (is_simple && min_range >= rhs_min) {
      for (int k = 0; k < data.num_linear_entries; ++k) {
        const int var = row_vars[k];
        const int64_t impact = row_coeffs[k] * jump_deltas[var];
        const int64_t old_b =
            std::max<int64_t>(old_activity + impact - rhs_max, 0);
        const int64_t new_b =
            std::max<int64_t>(new_activity + impact - rhs_max, 0);

        // The old score was:
        //   weight * static_cast<double>(old_b - old_a);
        // the new score is
        //   weight * static_cast<double>(new_b - new_a); so the diff is:
        //   weight * static_cast<double>(new_b - new_a - old_b + old_a)
        const int64_t diff = old_a_minus_new_a + new_b - old_b;
        if (diff == 0) continue;

        // TODO(user): If a variable is at its lower (resp. upper) bound, then
        // we know that the score will always move in the same direction, so we
        // might skip the last_affected_variables_ update.
        jump_scores[var] += weight * static_cast<double>(diff);
        last_affected_variables_.Set(var);
      }
      return;
    }

    const auto violation = [&rhs, rhs_min, rhs_max, is_simple](int64_t v) {
      if (v >= rhs_max) {
        return v - rhs_max;
      } else if (v <= rhs_min) {
        return rhs_min - v;
      } else {
        return is_simple ? int64_t{0} : rhs.Distance(v);
      }
    };
    for (int k = 0; k < data.num_linear_entries; ++k) {
      const int var = row_vars[k];
      const int64_t impact = row_coeffs[k] * jump_deltas[var];
      const int64_t old_b = violation(old_activity + impact);
      const int64_t new_b = violation(new_activity + impact);

      // The old score was:
      //   weight * static_cast<double>(old_b - old_a);
      // the new score is
      //   weight * static_cast<double>(new_b - new_a); so the diff is:
      //   weight * static_cast<double>(new_b - new_a - old_b + old_a)
      const int64_t diff = old_a_minus_new_a + new_b - old_b;
      if (diff == 0) continue;

      // TODO(user): If a variable is at its lower (resp. upper) bound, then
      // we know that the score will always move in the same direction, so we
      // might skip the last_affected_variables_ update.
      jump_scores[var] += weight * static_cast<double>(diff);
      last_affected_variables_.Set(var);
    }
  }
}

// Note that the code assumes that a column has no duplicate ct indices.
void LinearIncrementalEvaluator::UpdateVariableAndScores(
    int var, int64_t delta, absl::Span<const double> weights,
    absl::Span<const int64_t> jump_deltas, absl::Span<double> jump_scores,
    std::vector<int>* constraints_with_changed_violation) {
  DCHECK(!creation_phase_);
  DCHECK_NE(delta, 0);
  if (var >= columns_.size()) return;
  DeterministicTimer<{.scale = 1.3e-08, .offset = 5.2e-07}> timer(&dtime_);
  uint64_t num_ops = 0;

  const SpanData& data = columns_[var];
  int i = data.start;
  num_ops += data.num_pos_literal;
  for (int k = 0; k < data.num_pos_literal; ++k, ++i) {
    const int c = ct_buffer_[i];
    const int64_t v0 = Violation(c);
    if (delta == 1) {
      num_false_enforcement_[c]--;
      DCHECK_GE(num_false_enforcement_[c], 0);
      if (num_false_enforcement_[c] == 0) {
        UpdateScoreOnNewlyEnforced(c, weights[c], jump_deltas, jump_scores);
      } else if (num_false_enforcement_[c] == 1) {
        const double enforcement_change =
            weights[c] * static_cast<double>(distances_[c]);
        UpdateScoreOfEnforcementIncrease(c, enforcement_change, jump_deltas,
                                         jump_scores);
      }
    } else {
      num_false_enforcement_[c]++;
      if (num_false_enforcement_[c] == 1) {
        UpdateScoreOnNewlyUnenforced(c, weights[c], jump_deltas, jump_scores);
      } else if (num_false_enforcement_[c] == 2) {
        const double enforcement_change =
            weights[c] * static_cast<double>(distances_[c]);
        UpdateScoreOfEnforcementIncrease(c, -enforcement_change, jump_deltas,
                                         jump_scores);
      }
    }
    const int64_t v1 = Violation(c);
    is_violated_[c] = v1 > 0;
    if (v1 != v0) {
      constraints_with_changed_violation->push_back(c);
    }
  }
  num_ops += data.num_neg_literal;
  for (int k = 0; k < data.num_neg_literal; ++k, ++i) {
    const int c = ct_buffer_[i];
    const int64_t v0 = Violation(c);
    if (delta == -1) {
      num_false_enforcement_[c]--;
      DCHECK_GE(num_false_enforcement_[c], 0);
      if (num_false_enforcement_[c] == 0) {
        UpdateScoreOnNewlyEnforced(c, weights[c], jump_deltas, jump_scores);
      } else if (num_false_enforcement_[c] == 1) {
        const double enforcement_change =
            weights[c] * static_cast<double>(distances_[c]);
        UpdateScoreOfEnforcementIncrease(c, enforcement_change, jump_deltas,
                                         jump_scores);
      }
    } else {
      num_false_enforcement_[c]++;
      if (num_false_enforcement_[c] == 1) {
        UpdateScoreOnNewlyUnenforced(c, weights[c], jump_deltas, jump_scores);
      } else if (num_false_enforcement_[c] == 2) {
        const double enforcement_change =
            weights[c] * static_cast<double>(distances_[c]);
        UpdateScoreOfEnforcementIncrease(c, -enforcement_change, jump_deltas,
                                         jump_scores);
      }
    }
    const int64_t v1 = Violation(c);
    is_violated_[c] = v1 > 0;
    if (v1 != v0) {
      constraints_with_changed_violation->push_back(c);
    }
  }
  int j = data.linear_start;
  num_ops += 2 * data.num_linear_entries;
  for (int k = 0; k < data.num_linear_entries; ++k, ++i, ++j) {
    const int c = ct_buffer_[i];
    const int64_t v0 = Violation(c);
    const int64_t coeff = coeff_buffer_[j];

    if (num_false_enforcement_[c] == 1) {
      // Only the 1 -> 0 are impacted.
      // This is the same as the 1->2 transition, but the old 1->0 needs to
      // be changed from - weight * distance to - weight * new_distance.
      const int64_t new_distance =
          domains_[c].Distance(activities_[c] + coeff * delta);
      if (new_distance != distances_[c]) {
        UpdateScoreOfEnforcementIncrease(
            c, -weights[c] * static_cast<double>(distances_[c] - new_distance),
            jump_deltas, jump_scores);
      }
    } else if (num_false_enforcement_[c] == 0) {
      UpdateScoreOnActivityChange(c, weights[c], coeff * delta, jump_deltas,
                                  jump_scores);
    }

    activities_[c] += coeff * delta;
    distances_[c] = domains_[c].Distance(activities_[c]);
    const int64_t v1 = Violation(c);
    is_violated_[c] = v1 > 0;
    if (v1 != v0) {
      constraints_with_changed_violation->push_back(c);
    }
  }
  timer.Advance(num_ops);
}

int64_t LinearIncrementalEvaluator::Activity(int c) const {
  return activities_[c];
}

int64_t LinearIncrementalEvaluator::Violation(int c) const {
  return num_false_enforcement_[c] > 0 ? 0 : distances_[c];
}

bool LinearIncrementalEvaluator::IsViolated(int c) const {
  DCHECK_EQ(is_violated_[c], Violation(c) > 0);
  return is_violated_[c];
}

bool LinearIncrementalEvaluator::ReduceBounds(int c, int64_t lb, int64_t ub,
                                              bool& reduced) {
  DCHECK(!domains_[c].IsEmpty());
  DCHECK_EQ(rows_[c].num_neg_literal + rows_[c].num_pos_literal, 0);
  reduced = false;
  if (lb > ub) return false;
  if (domains_[c].Min() >= lb && domains_[c].Max() <= ub) return true;
  Domain new_domain = domains_[c].IntersectionWith(Domain(lb, ub));
  if (new_domain.IsEmpty()) return false;
  domains_[c] = std::move(new_domain);
  distances_[c] = domains_[c].Distance(activities_[c]);
  reduced = true;
  return true;
}

double LinearIncrementalEvaluator::WeightedViolation(
    absl::Span<const double> weights) const {
  double result = 0.0;
  DCHECK_GE(weights.size(), num_constraints_);
  for (int c = 0; c < num_constraints_; ++c) {
    if (num_false_enforcement_[c] > 0) continue;
    result += weights[c] * static_cast<double>(distances_[c]);
  }
  return result;
}

// Most of the time is spent in this function.
//
// TODO(user): We can safely abort early if we know that delta will be >= 0.
// TODO(user): Maybe we can compute an absolute value instead of removing
// old_distance.
double LinearIncrementalEvaluator::WeightedViolationDelta(
    absl::Span<const double> weights, int var, int64_t delta) const {
  DCHECK_NE(delta, 0);
  if (var >= columns_.size()) return 0.0;
  const SpanData& data = columns_[var];
  DeterministicTimer<{.scale = 3.6e-09, .offset = 1.7e-07}> timer(&dtime_);
  uint64_t num_ops = 0;

  int i = data.start;
  double result = 0.0;
  num_ops += data.num_pos_literal;
  for (int k = 0; k < data.num_pos_literal; ++k, ++i) {
    const int c = ct_buffer_[i];
    if (num_false_enforcement_[c] == 0) {
      // Since delta != 0, we are sure this is an enforced -> unenforced change.
      DCHECK_EQ(delta, -1);
      result -= weights[c] * static_cast<double>(distances_[c]);
    } else {
      if (delta == 1 && num_false_enforcement_[c] == 1) {
        result += weights[c] * static_cast<double>(distances_[c]);
      }
    }
  }

  num_ops += data.num_neg_literal;
  for (int k = 0; k < data.num_neg_literal; ++k, ++i) {
    const int c = ct_buffer_[i];
    if (num_false_enforcement_[c] == 0) {
      // Since delta != 0, we are sure this is an enforced -> unenforced change.
      DCHECK_EQ(delta, 1);
      result -= weights[c] * static_cast<double>(distances_[c]);
    } else {
      if (delta == -1 && num_false_enforcement_[c] == 1) {
        result += weights[c] * static_cast<double>(distances_[c]);
      }
    }
  }

  int j = data.linear_start;
  num_ops += 2 * data.num_linear_entries;
  for (int k = 0; k < data.num_linear_entries; ++k, ++i, ++j) {
    const int c = ct_buffer_[i];
    if (num_false_enforcement_[c] > 0) continue;
    const int64_t coeff = coeff_buffer_[j];
    const int64_t old_distance = distances_[c];
    const int64_t new_distance =
        domains_[c].Distance(activities_[c] + coeff * delta);
    result += weights[c] * static_cast<double>(new_distance - old_distance);
  }

  timer.Advance(num_ops);
  return result;
}

bool LinearIncrementalEvaluator::AppearsInViolatedConstraints(int var) const {
  if (var >= columns_.size()) return false;
  for (const int c : VarToConstraints(var)) {
    if (Violation(c) > 0) return true;
  }
  return false;
}

std::vector<int64_t> LinearIncrementalEvaluator::SlopeBreakpoints(
    int var, int64_t current_value, const Domain& var_domain) const {
  std::vector<int64_t> result = var_domain.FlattenedIntervals();
  if (var_domain.Size() <= 2 || var >= columns_.size()) return result;

  const SpanData& data = columns_[var];
  int i = data.start + data.num_pos_literal + data.num_neg_literal;
  int j = data.linear_start;
  for (int k = 0; k < data.num_linear_entries; ++k, ++i, ++j) {
    const int c = ct_buffer_[i];
    if (num_false_enforcement_[c] > 0) continue;

    // We only consider min / max.
    // There is a change when we cross the slack.
    // TODO(user): Deal with holes?
    const int64_t coeff = coeff_buffer_[j];
    const int64_t activity = activities_[c] - current_value * coeff;

    const int64_t slack_min = CapSub(domains_[c].Min(), activity);
    const int64_t slack_max = CapSub(domains_[c].Max(), activity);
    if (slack_min != kint64min) {
      const int64_t ceil_bp = MathUtil::CeilOfRatio(slack_min, coeff);
      if (ceil_bp != result.back() && var_domain.Contains(ceil_bp)) {
        result.push_back(ceil_bp);
      }
      const int64_t floor_bp = MathUtil::FloorOfRatio(slack_min, coeff);
      if (floor_bp != result.back() && var_domain.Contains(floor_bp)) {
        result.push_back(floor_bp);
      }
    }
    if (slack_min != slack_max && slack_max != kint64min) {
      const int64_t ceil_bp = MathUtil::CeilOfRatio(slack_max, coeff);
      if (ceil_bp != result.back() && var_domain.Contains(ceil_bp)) {
        result.push_back(ceil_bp);
      }
      const int64_t floor_bp = MathUtil::FloorOfRatio(slack_max, coeff);
      if (floor_bp != result.back() && var_domain.Contains(floor_bp)) {
        result.push_back(floor_bp);
      }
    }
  }

  {
    const uint64_t n = result.size();
    DeterministicTimer<{.scale = 1.9e-09, .offset = 6.2e-08}> timer(
        &dtime_, n * absl::bit_width(n));
    gtl::STLSortAndRemoveDuplicates(&result);
  }
  return result;
}

void LinearIncrementalEvaluator::PrecomputeCompactView(
    absl::Span<const int64_t> var_max_variation) {
  creation_phase_ = false;
  if (num_constraints_ == 0) return;

  // Compute the total size.
  // Note that at this point the constraint indices are not "encoded" yet.
  int total_size = 0;
  int total_linear_size = 0;
  {
    DeterministicTimer2<{
        .scale1 = 1.8e-08, .scale2 = 1.2e-08, .offset = 2.2e-08}>
        timer(&dtime_);
    tmp_row_sizes_.assign(num_constraints_, 0);
    tmp_row_num_positive_literals_.assign(num_constraints_, 0);
    tmp_row_num_negative_literals_.assign(num_constraints_, 0);
    tmp_row_num_linear_entries_.assign(num_constraints_, 0);
    for (const auto& column : literal_entries_) {
      total_size += column.size();
      for (const auto [c, is_positive] : column) {
        tmp_row_sizes_[c]++;
        if (is_positive) {
          tmp_row_num_positive_literals_[c]++;
        } else {
          tmp_row_num_negative_literals_[c]++;
        }
      }
    }
    timer.Advance(literal_entries_.size(), total_size);
  }

  {
    DeterministicTimer2<{.scale1 = 5.5e-08, .scale2 = 1.3e-08}> timer(&dtime_);
    row_max_variations_.assign(num_constraints_, 0);
    for (int var = 0; var < var_entries_.size(); ++var) {
      const int64_t range = var_max_variation[var];
      const auto& column = var_entries_[var];
      total_size += column.size();
      total_linear_size += column.size();
      for (const auto [c, coeff] : column) {
        tmp_row_sizes_[c]++;
        tmp_row_num_linear_entries_[c]++;
        row_max_variations_[c] =
            std::max(row_max_variations_[c], range * std::abs(coeff));
      }
    }
    timer.Advance(var_entries_.size(), total_linear_size);
  }

  // Compactify for faster WeightedViolationDelta().
  {
    const uint64_t num_cols =
        std::max(literal_entries_.size(), var_entries_.size());
    DeterministicTimer2<{
        .scale1 = 1.8e-07, .scale2 = 4.3e-09, .offset = 1.4e-08}>
        timer(&dtime_, num_cols, 2 * total_size - total_linear_size);
    ct_buffer_.reserve(total_size);
    coeff_buffer_.reserve(total_linear_size);
    columns_.resize(num_cols);
    for (int var = 0; var < columns_.size(); ++var) {
      columns_[var].start = static_cast<int>(ct_buffer_.size());
      columns_[var].linear_start = static_cast<int>(coeff_buffer_.size());
      if (var < literal_entries_.size()) {
        for (const auto [c, is_positive] : literal_entries_[var]) {
          if (is_positive) {
            columns_[var].num_pos_literal++;
            ct_buffer_.push_back(c);
          }
        }
        for (const auto [c, is_positive] : literal_entries_[var]) {
          if (!is_positive) {
            columns_[var].num_neg_literal++;
            ct_buffer_.push_back(c);
          }
        }
      }
      if (var < var_entries_.size()) {
        for (const auto [c, coeff] : var_entries_[var]) {
          columns_[var].num_linear_entries++;
          ct_buffer_.push_back(c);
          coeff_buffer_.push_back(coeff);
        }
      }
    }

    // We do not need var_entries_ or literal_entries_ anymore.
    //
    // TODO(user): We could delete them before. But at the time of this
    // optimization, I didn't want to change the behavior of the algorithm at
    // all.
    gtl::STLClearObject(&var_entries_);
    gtl::STLClearObject(&literal_entries_);
  }

  // Initialize the SpanData.
  // Transform tmp_row_sizes_ to starts in the row_var_buffer_.
  // Transform tmp_row_num_linear_entries_ to starts in the row_coeff_buffer_.
  {
    DeterministicTimer<{.scale = 1.7e-08}> timer(&dtime_, num_constraints_);
    int offset = 0;
    int linear_offset = 0;
    rows_.resize(num_constraints_);
    for (int c = 0; c < num_constraints_; ++c) {
      rows_[c].num_pos_literal = tmp_row_num_positive_literals_[c];
      rows_[c].num_neg_literal = tmp_row_num_negative_literals_[c];
      rows_[c].num_linear_entries = tmp_row_num_linear_entries_[c];

      rows_[c].start = offset;
      offset += tmp_row_sizes_[c];
      tmp_row_sizes_[c] = rows_[c].start;

      rows_[c].linear_start = linear_offset;
      linear_offset += tmp_row_num_linear_entries_[c];
      tmp_row_num_linear_entries_[c] = rows_[c].linear_start;
    }
    DCHECK_EQ(offset, total_size);
    DCHECK_EQ(linear_offset, total_linear_size);
  }

  // Copy data.
  {
    DeterministicTimer<{.scale = 2.1e-08}> timer(&dtime_, total_size);
    row_var_buffer_.resize(total_size);
    row_coeff_buffer_.resize(total_linear_size);
    for (int var = 0; var < columns_.size(); ++var) {
      const SpanData& data = columns_[var];
      int i = data.start;
      for (int k = 0; k < data.num_pos_literal; ++i, ++k) {
        const int c = ct_buffer_[i];
        row_var_buffer_[tmp_row_sizes_[c]++] = var;
      }
    }
    for (int var = 0; var < columns_.size(); ++var) {
      const SpanData& data = columns_[var];
      int i = data.start + data.num_pos_literal;
      for (int k = 0; k < data.num_neg_literal; ++i, ++k) {
        const int c = ct_buffer_[i];
        row_var_buffer_[tmp_row_sizes_[c]++] = var;
      }
    }
    for (int var = 0; var < columns_.size(); ++var) {
      const SpanData& data = columns_[var];
      int i = data.start + data.num_pos_literal + data.num_neg_literal;
      int j = data.linear_start;
      for (int k = 0; k < data.num_linear_entries; ++i, ++j, ++k) {
        const int c = ct_buffer_[i];
        row_var_buffer_[tmp_row_sizes_[c]++] = var;
        row_coeff_buffer_[tmp_row_num_linear_entries_[c]++] = coeff_buffer_[j];
      }
    }

    last_affected_variables_.ClearAndResize(columns_.size());
  }
}

bool LinearIncrementalEvaluator::ViolationChangeIsConvex(int var) const {
  for (const int c : VarToConstraints(var)) {
    if (domains_[c].NumIntervals() > 1) return false;
  }
  return true;
}

// ----- CompiledConstraint -----

void CompiledConstraint::InitializeViolation(
    absl::Span<const int64_t> solution) {
  violation_ = ComputeViolation(solution);
}

void CompiledConstraint::PerformMove(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  violation_ += ViolationDelta(var, old_value, solution_with_new_value);
}

int64_t CompiledConstraint::ViolationDelta(int, int64_t,
                                           absl::Span<const int64_t> solution) {
  return ComputeViolation(solution) - violation_;
}

// ----- CompiledConstraintWithProto -----

CompiledConstraintWithProto::CompiledConstraintWithProto(
    const ConstraintProto& ct_proto)
    : ct_proto_(ct_proto) {}

int64_t CompiledConstraintWithProto::ComputeViolation(
    absl::Span<const int64_t> solution) {
  for (const int lit : ct_proto_.enforcement_literal()) {
    if (!LiteralValue(lit, solution)) {
      UpdateStateWhenUnenforced(solution);
      return 0;
    }
  }
  return ComputeViolationWhenEnforced(solution);
}

int64_t CompiledConstraintWithProto::ViolationDelta(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  bool becomes_enforced = false;
  bool becomes_unenforced = false;
  for (const int lit : ct_proto().enforcement_literal()) {
    if (var == PositiveRef(lit)) {
      if (LiteralValue(lit, solution_with_new_value) == 1) {
        becomes_enforced = true;
      } else {
        becomes_unenforced = true;
      }
    } else if (!LiteralValue(lit, solution_with_new_value)) {
      // If an enforcement literal stays false, the violation stays 0.
      return 0;
    }
  }
  if (becomes_enforced) {
    // New violation (ComputeViolationWhenEnforced()) minus old violation (0).
    return ComputeViolationWhenEnforced(solution_with_new_value);
  }
  if (becomes_unenforced) {
    // New violation (0) minus old violation (violation()).
    return -violation();
  }
  return ViolationDeltaWhenEnforced(var, old_value, solution_with_new_value);
}

std::vector<int> CompiledConstraintWithProto::UsedVariables(
    const CpModelProto& model_proto) const {
  std::vector<int> result = sat::UsedVariables(ct_proto_);
  for (const int i_var : UsedIntervals(ct_proto_)) {
    const ConstraintProto& interval_proto = model_proto.constraints(i_var);
    for (const int var : sat::UsedVariables(interval_proto)) {
      result.push_back(var);
    }
  }
  gtl::STLSortAndRemoveDuplicates(&result);
  result.shrink_to_fit();
  return result;
}

int64_t CompiledConstraintWithProto::ViolationDeltaWhenEnforced(
    int /*var*/, int64_t /*old_value*/,
    absl::Span<const int64_t> solution_with_new_value) {
  return ComputeViolationWhenEnforced(solution_with_new_value) - violation();
}

// ----- CompiledBoolXorConstraint -----

CompiledBoolXorConstraint::CompiledBoolXorConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {}

int64_t CompiledBoolXorConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  int64_t sum_of_literals = 0;
  for (const int lit : ct_proto().bool_xor().literals()) {
    sum_of_literals += LiteralValue(lit, solution);
  }
  return 1 - (sum_of_literals % 2);
}

int64_t CompiledBoolXorConstraint::ViolationDeltaWhenEnforced(
    int /*var*/, int64_t /*old_value*/,
    absl::Span<const int64_t> /*solution_with_new_value*/) {
  return violation() == 0 ? 1 : -1;
}

// ----- CompiledLinMaxConstraint -----

CompiledLinMaxConstraint::CompiledLinMaxConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {}

int64_t CompiledLinMaxConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  const int64_t target_value =
      ExprValue(ct_proto().lin_max().target(), solution);
  int64_t max_of_expressions = kint64min;
  for (const LinearExpressionProto& expr : ct_proto().lin_max().exprs()) {
    const int64_t expr_value = ExprValue(expr, solution);
    max_of_expressions = std::max(max_of_expressions, expr_value);
  }
  return std::max(target_value - max_of_expressions, int64_t{0});
}

// ----- CompiledIntProdConstraint -----

CompiledIntProdConstraint::CompiledIntProdConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {}

int64_t CompiledIntProdConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  const int64_t target_value =
      ExprValue(ct_proto().int_prod().target(), solution);
  int64_t prod_value = 1;
  for (const LinearExpressionProto& expr : ct_proto().int_prod().exprs()) {
    prod_value *= ExprValue(expr, solution);
  }
  return std::abs(target_value - prod_value);
}

// ----- CompiledIntDivConstraint -----

CompiledIntDivConstraint::CompiledIntDivConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {}

int64_t CompiledIntDivConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  const int64_t target_value =
      ExprValue(ct_proto().int_div().target(), solution);
  DCHECK_EQ(ct_proto().int_div().exprs_size(), 2);
  const int64_t div_value = ExprValue(ct_proto().int_div().exprs(0), solution) /
                            ExprValue(ct_proto().int_div().exprs(1), solution);
  return std::abs(target_value - div_value);
}

// ----- CompiledIntModConstraint -----

CompiledIntModConstraint::CompiledIntModConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {}

int64_t CompiledIntModConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  const int64_t target_value =
      ExprValue(ct_proto().int_mod().target(), solution);
  DCHECK_EQ(ct_proto().int_mod().exprs_size(), 2);
  // Note: The violation computation assumes the modulo is constant.
  const int64_t expr_value = ExprValue(ct_proto().int_mod().exprs(0), solution);
  const int64_t mod_value = ExprValue(ct_proto().int_mod().exprs(1), solution);
  DCHECK_NE(mod_value, 0);
  const int64_t rhs_value = expr_value % mod_value;
  if ((expr_value >= 0 && target_value >= 0) ||
      (expr_value <= 0 && target_value <= 0)) {
    const int64_t abs_mod = std::abs(mod_value);
    const int64_t abs_target = std::abs(target_value);
    const int64_t abs_rhs = std::abs(rhs_value);
    // Minimum L1 change |target' - target| + |expr0' - expr0|:
    // 1. Same period: |target - rhs_value| (valid even when |target| >= |mod|).
    // 2. Wrap expr0 to the next multiple of mod (rhs' = 0, target' = 0).
    // 3. Wrap expr0 past 0 to |rhs'| = |mod| - 1 (costs |rhs| + 1) and move
    //    target to |mod| - 1 if needed.
    return std::min({std::abs(target_value - rhs_value),
                     abs_target + (abs_mod - abs_rhs),
                     (abs_rhs + 1) + std::abs((abs_mod - 1) - abs_target)});
  } else {
    // Different signs.
    // We use the sum of the absolute value to have a better gradient.
    // We could also use the min of target_move and the expr_move.
    return std::abs(target_value) + std::abs(expr_value);
  }
}

// ----- CompiledAllDiffConstraint -----

CompiledAllDiffConstraint::CompiledAllDiffConstraint(
    const ConstraintProto& ct_proto, TimeLimit* time_limit)
    : CompiledConstraintWithProto(ct_proto), time_limit_(time_limit) {}

int64_t CompiledAllDiffConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  values_.clear();
  for (const LinearExpressionProto& expr : ct_proto().all_diff().exprs()) {
    values_.push_back(ExprValue(expr, solution));
  }
  if (values_.empty()) return 0;
  {
    const uint64_t n = values_.size();
    DeterministicTimer<{.scale = 2.6e-10}> timer(time_limit_,
                                                 n * absl::bit_width(n));
    std::sort(values_.begin(), values_.end());
  }

  int64_t value = values_[0];
  int counter = 1;
  int64_t violation = 0;
  for (int i = 1; i < values_.size(); ++i) {
    const int64_t new_value = values_[i];
    if (new_value == value) {
      counter++;
    } else {
      violation += counter * (counter - 1) / 2;
      counter = 1;
      value = new_value;
    }
  }
  violation += counter * (counter - 1) / 2;
  return violation;
}

// ----- CompiledNoOverlapWithTwoIntervals -----

template <bool has_enforcement>
int64_t CompiledNoOverlapWithTwoIntervals<has_enforcement>::ViolationDelta(
    int /*var*/, int64_t /*old_value*/, absl::Span<const int64_t> solution) {
  if (has_enforcement) {
    for (const int lit : enforcements_) {
      if (!LiteralValue(lit, solution)) return -violation_;
    }
  }

  const int64_t s1 = AffineValue(interval1_.start, solution);
  const int64_t e1 = AffineValue(interval1_.end, solution);
  const int64_t s2 = AffineValue(interval2_.start, solution);
  const int64_t e2 = AffineValue(interval2_.end, solution);
  const int64_t repair = std::min(e2 - s1, e1 - s2);
  if (repair <= 0) return -violation_;  // disjoint
  return repair - violation_;
}

template <bool has_enforcement>
std::vector<int>
CompiledNoOverlapWithTwoIntervals<has_enforcement>::UsedVariables(
    const CpModelProto& /*model_proto*/) const {
  std::vector<int> result;
  result.reserve(enforcements_.size() + 4);
  if (has_enforcement) {
    for (const int ref : enforcements_) result.push_back(PositiveRef(ref));
  }
  interval1_.start.AppendVarTo(result);
  interval1_.end.AppendVarTo(result);
  interval2_.start.AppendVarTo(result);
  interval2_.end.AppendVarTo(result);
  gtl::STLSortAndRemoveDuplicates(&result);
  result.shrink_to_fit();
  return result;
}

// ----- CompiledNoOverlap2dConstraint -----

namespace {
// This assumes the intervals overlap.
int64_t OverlapOfTwoIntervals(const IntegerValue start1,
                              const IntegerValue end1,
                              const IntegerValue start2,
                              const IntegerValue end2) {
  DCHECK((start1 < end2) && (start2 < end1));

  // We force a min cost of 1 to cover the case where an interval of size 0 is
  // in the middle of another interval.
  return std::max(std::min(std::min(end2 - start2, end1 - start1),
                           std::min(end2 - start1, end1 - start2)),
                  IntegerValue{1})
      .value();
}

int64_t NoOverlapMinRepairDistance(const IntegerValue start1,
                                   const IntegerValue end1,
                                   const IntegerValue start2,
                                   const IntegerValue end2) {
  return std::max(std::min(end2 - start1, end1 - start2), IntegerValue{0})
      .value();
}

int64_t NoOverlap2dViolation(const Rectangle& r1, const Rectangle& r2) {
  // Fast track if one dimension does not overlap.
  if (r1.x_min >= r2.x_max || r2.x_min >= r1.x_max) return 0;
  if (r1.y_min >= r2.y_max || r2.y_min >= r1.y_max) return 0;

  // TODO(user): Experiment with
  // violation +=
  //     std::max(std::min(
  //                NoOverlapMinRepairDistance(rect_i.x_min, rect_i.x_max,
  //                                           rect_j.x_min, rect_j.x_max),
  //                NoOverlapMinRepairDistance(rect_i.y_min, rect_i.y_max,
  //                                           rect_j.y_min, rect_j.y_max)),
  //              int64_t{0});
  // Currently, the effect is unclear on 2d packing problems.

  return std::max(
      std::min(
          NoOverlapMinRepairDistance(r1.x_min, r1.x_max, r2.x_min, r2.x_max) *
              OverlapOfTwoIntervals(r1.y_min, r1.y_max, r2.y_min, r2.y_max),
          NoOverlapMinRepairDistance(r1.y_min, r1.y_max, r2.y_min, r2.y_max) *
              OverlapOfTwoIntervals(r1.x_min, r1.x_max, r2.x_min, r2.x_max)),
      int64_t{0});
}
}  // namespace

CompiledNoOverlap2dConstraint::CompiledNoOverlap2dConstraint(
    const ConstraintProto& ct_proto, const CpModelProto& cp_model)
    : CompiledConstraintWithProto(ct_proto), cp_model_(cp_model) {
  std::vector<std::pair<int, int>> var_to_boxes_pairs;
  for (int i = 0; i < ct_proto.no_overlap_2d().x_intervals_size(); ++i) {
    for (const int interval_idx : {ct_proto.no_overlap_2d().x_intervals(i),
                                   ct_proto.no_overlap_2d().y_intervals(i)}) {
      const ConstraintProto& interval = cp_model_.constraints(interval_idx);
      for (const int lit : interval.enforcement_literal()) {
        var_to_boxes_pairs.push_back({PositiveRef(lit), i});
      }
      for (const LinearExpressionProto& expr :
           {interval.interval().start(), interval.interval().end(),
            interval.interval().size()}) {
        for (const int var : expr.vars()) {
          var_to_boxes_pairs.push_back({var, i});
        }
      }
    }
  }
  gtl::STLSortAndRemoveDuplicates(&var_to_boxes_pairs);
  var_to_boxes_.ResetFromPairs(var_to_boxes_pairs, cp_model_.variables_size());
  rectangles_.resize(ct_proto.no_overlap_2d().x_intervals_size());
  box_is_active_.assign(ct_proto.no_overlap_2d().x_intervals_size(), false);
}

Rectangle CompiledNoOverlap2dConstraint::ComputeRectangle(
    int box_index, absl::Span<const int64_t> solution) const {
  const ConstraintProto& x_i =
      cp_model_.constraints(ct_proto().no_overlap_2d().x_intervals(box_index));
  const ConstraintProto& y_i =
      cp_model_.constraints(ct_proto().no_overlap_2d().y_intervals(box_index));
  return Rectangle{.x_min = ExprValue(x_i.interval().start(), solution),
                   .x_max = ExprValue(x_i.interval().end(), solution),
                   .y_min = ExprValue(y_i.interval().start(), solution),
                   .y_max = ExprValue(y_i.interval().end(), solution)};
}

bool CompiledNoOverlap2dConstraint::IsRectangleActive(
    int box_index, absl::Span<const int64_t> solution) const {
  const ConstraintProto& x_i =
      cp_model_.constraints(ct_proto().no_overlap_2d().x_intervals(box_index));
  const ConstraintProto& y_i =
      cp_model_.constraints(ct_proto().no_overlap_2d().y_intervals(box_index));

  for (const auto& enf :
       {x_i.enforcement_literal(), y_i.enforcement_literal()}) {
    for (const int lit : enf) {
      if (!LiteralValue(lit, solution)) return false;
    }
  }
  return true;
}

int64_t CompiledNoOverlap2dConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  DCHECK_GE(ct_proto().no_overlap_2d().x_intervals_size(), 2);
  const int size = ct_proto().no_overlap_2d().x_intervals_size();

  // Recompute our "cache" first.
  std::vector<Rectangle> rectangles;
  std::vector<int> rectangles_indices;
  rectangles.reserve(size);
  for (int i = 0; i < size; ++i) {
    if (!IsRectangleActive(i, solution)) {
      box_is_active_[i] = false;
      continue;
    }
    box_is_active_[i] = true;
    rectangles_[i] = ComputeRectangle(i, solution);
    if (rectangles_[i].SizeX() < 0 || rectangles_[i].SizeY() < 0) {
      continue;
    }

    rectangles.push_back(rectangles_[i]);
    rectangles_indices.push_back(i);
  }
  RecomputeActiveBoxes();

  // Since computing the violation is O(N^2), we will first compute in O(N log
  // N) the set of rectangles that overlap with at least one other rectangle.
  absl::flat_hash_set<int> overlapping_set;
  for (const auto& [i, j] : FindPartialRectangleIntersections(rectangles)) {
    overlapping_set.insert(i);
    overlapping_set.insert(j);
  }

  int new_size = 0;
  for (int i = 0; i < rectangles.size(); ++i) {
    if (overlapping_set.contains(i)) {
      rectangles_indices[new_size] = rectangles_indices[i];
      rectangles[new_size] = rectangles[i];
      new_size++;
    }
  }
  rectangles.resize(new_size);
  rectangles_indices.resize(new_size);

  int64_t violation = 0;
  for (int i = 0; i < rectangles.size(); ++i) {
    const Rectangle& rect_i = rectangles[i];
    for (int j = i + 1; j < rectangles.size(); ++j) {
      const Rectangle& rect_j = rectangles[j];
      violation += NoOverlap2dViolation(rect_i, rect_j);
    }
  }
  return violation;
}

int64_t CompiledNoOverlap2dConstraint::ViolationDeltaWhenEnforced(
    int var, int64_t /*old_value*/,
    absl::Span<const int64_t> solution_with_new_value) {
  // Note that changing a variable can change more than one rectangle.
  absl::Span<const int> changed_boxes = var_to_boxes_[var];
  int64_t delta = 0;

  // Fast track if a single box changed.
  if (changed_boxes.size() == 1) {
    const int box_index = changed_boxes[0];
    const Rectangle& old_rect = rectangles_[box_index];
    const bool old_box_is_active = box_is_active_[box_index];
    const bool new_box_is_active =
        IsRectangleActive(box_index, solution_with_new_value);
    const Rectangle new_rect =
        ComputeRectangle(box_index, solution_with_new_value);

    for (const int j : active_boxes_) {
      if (j == box_index) continue;

      // The box j is active and not changed.
      const Rectangle& rect_j = rectangles_[j];

      // Remove the old contribution.
      if (old_box_is_active) {
        delta -= NoOverlap2dViolation(old_rect, rect_j);
      }

      // Add new contribution.
      if (new_box_is_active) {
        delta += NoOverlap2dViolation(new_rect, rect_j);
      }
    }
    return delta;
  }

  // Update all the pairs for which at least one of the boxes is
  // changed.
  const absl::flat_hash_set<int> changed_boxes_set(changed_boxes.begin(),
                                                   changed_boxes.end());
  for (const int box_index : changed_boxes) {
    const Rectangle& old_rect = rectangles_[box_index];
    const bool old_box_is_active = box_is_active_[box_index];

    const bool new_box_is_active =
        IsRectangleActive(box_index, solution_with_new_value);
    const Rectangle new_rect =
        ComputeRectangle(box_index, solution_with_new_value);

    Rectangle new_rect_j_storage;
    for (int j = 0; j < rectangles_.size(); ++j) {
      if (j == box_index) continue;

      // Avoid double-counting two boxes that are both changed.
      const bool changed = changed_boxes_set.contains(j);
      if (changed && j < box_index) continue;

      const Rectangle* new_rect_j = nullptr;
      bool new_rect_j_is_active = false;
      const bool old_rect_j_is_active = box_is_active_[j];
      const Rectangle& old_rect_j = rectangles_[j];
      if (changed) {
        // The box j is also changed, we need to update it.
        new_rect_j_storage = ComputeRectangle(j, solution_with_new_value);
        new_rect_j = &new_rect_j_storage;
        new_rect_j_is_active = IsRectangleActive(j, solution_with_new_value);
      } else {
        // The box j is not changed, so new and old are the same.
        new_rect_j_is_active = box_is_active_[j];
        new_rect_j = &old_rect_j;
      }
      // The pair was contributing to the violation before only if both
      // boxes were active. Remove the old contribution.
      if (old_box_is_active && old_rect_j_is_active) {
        delta -= NoOverlap2dViolation(old_rect, old_rect_j);
      }
      // The new pair contributes to the violation if both boxes are active.
      if (new_box_is_active && new_rect_j_is_active) {
        delta += NoOverlap2dViolation(new_rect, *new_rect_j);
      }
    }
  }
  return delta;
}

void CompiledNoOverlap2dConstraint::PerformMove(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  violation_ += ViolationDelta(var, old_value, solution_with_new_value);
  for (const int box_index : var_to_boxes_[var]) {
    box_is_active_[box_index] =
        IsRectangleActive(box_index, solution_with_new_value);
    rectangles_[box_index] =
        ComputeRectangle(box_index, solution_with_new_value);
  }
  RecomputeActiveBoxes();
}

template <bool has_enforcement>
int64_t CompiledNoOverlap2dWithTwoBoxes<has_enforcement>::ViolationDelta(
    int /*var*/, int64_t /*old_value*/, absl::Span<const int64_t> solution) {
  if (has_enforcement) {
    for (const int lit : enforcements_) {
      if (!LiteralValue(lit, solution)) return -violation_;
    }
  }

  const int64_t x1 = AffineValue(box1_.x_min, solution);
  const int64_t X1 = AffineValue(box1_.x_max, solution);
  const int64_t x2 = AffineValue(box2_.x_min, solution);
  const int64_t X2 = AffineValue(box2_.x_max, solution);
  const int64_t repair_x = std::min(X2 - x1, X1 - x2);
  if (repair_x <= 0) return -violation_;  // disjoint

  const int64_t y1 = AffineValue(box1_.y_min, solution);
  const int64_t Y1 = AffineValue(box1_.y_max, solution);
  const int64_t y2 = AffineValue(box2_.y_min, solution);
  const int64_t Y2 = AffineValue(box2_.y_max, solution);
  const int64_t repair_y = std::min(Y2 - y1, Y1 - y2);
  if (repair_y <= 0) return -violation_;  // disjoint

  const int64_t overlap_x =
      std::min(std::max(std::min(X2 - x2, X1 - x1), int64_t{1}), repair_x);
  const int64_t overlap_y =
      std::min(std::max(std::min(Y2 - y2, Y1 - y1), int64_t{1}), repair_y);
  return std::min(repair_x * overlap_y, repair_y * overlap_x) - violation_;
}

template <bool has_enforcement>
std::vector<int>
CompiledNoOverlap2dWithTwoBoxes<has_enforcement>::UsedVariables(
    const CpModelProto& /*model_proto*/) const {
  std::vector<int> result;
  if (has_enforcement) {
    for (const int ref : enforcements_) result.push_back(PositiveRef(ref));
  }
  box1_.x_min.AppendVarTo(result);
  box1_.x_max.AppendVarTo(result);
  box1_.y_min.AppendVarTo(result);
  box1_.y_max.AppendVarTo(result);
  box2_.x_min.AppendVarTo(result);
  box2_.x_max.AppendVarTo(result);
  box2_.y_min.AppendVarTo(result);
  box2_.y_max.AppendVarTo(result);
  gtl::STLSortAndRemoveDuplicates(&result);
  result.shrink_to_fit();
  return result;
}

// ----- CompiledAutomatonConstraint -----

CompiledAutomatonConstraint::CompiledAutomatonConstraint(
    const ConstraintProto& ct_proto, std::shared_ptr<AutomatonLsGraph> graph,
    int64_t* cost_memory_budget)
    : CompiledConstraintWithProto(ct_proto),
      graph_(std::move(graph)),
      automaton_(*graph_->automaton),
      layer_value_indices_(automaton_.num_layers) {
  for (int layer = 0; layer < ct_proto.automaton().exprs_size(); ++layer) {
    exprs_.emplace_back(ct_proto.automaton().exprs(layer));
    if (exprs_.back().coeff != 0) {
      var_layers_.push_back({exprs_.back().var, layer});
    }
  }
  absl::c_sort(var_layers_);
  if (!automaton_.is_empty && automaton_.num_layers > 0 &&
      *cost_memory_budget >= 2 * automaton_.total_nodes) {
    *cost_memory_budget -= 2 * automaton_.total_nodes;
    forward_costs_.resize(automaton_.total_nodes);
    backward_costs_.resize(automaton_.total_nodes);
  }
}

int32_t CompiledAutomatonConstraint::ValueIndex(int layer,
                                                int64_t value) const {
  const std::vector<int64_t>& values = automaton_.layers[layer].values;
  const auto it = absl::c_lower_bound(values, value);
  if (it == values.end() || *it != value) return -1;
  return it - values.begin();
}

void CompiledAutomatonConstraint::ComputeLayerValueIndices(
    absl::Span<const int64_t> solution, int var, int64_t old_value) {
  for (int layer = 0; layer < automaton_.num_layers; ++layer) {
    const ViewOfAffineLinearExpressionProto& expr = exprs_[layer];
    const int64_t var_value =
        expr.coeff == 0 ? 0
                        : (expr.var == var ? old_value : solution[expr.var]);
    layer_value_indices_[layer] =
        ValueIndex(layer, expr.coeff * var_value + expr.offset);
  }
}

int64_t CompiledAutomatonConstraint::ComputeForwardCosts(
    absl::Span<int32_t> forward) const {
  absl::c_fill(forward, std::numeric_limits<int32_t>::max());
  forward[0] = 0;
  for (int layer = 0; layer < automaton_.num_layers; ++layer) {
    const int32_t tail_offset = automaton_.layer_node_offset[layer];
    const int32_t head_offset = automaton_.layer_node_offset[layer + 1];
    const int32_t value_index = layer_value_indices_[layer];
    for (const CompiledAutomaton::Edge& edge : automaton_.layers[layer].edges) {
      int32_t& head_cost = forward[head_offset + edge.head];
      head_cost = std::min(head_cost, forward[tail_offset + edge.tail] +
                                          (edge.val_idx != value_index));
    }
  }
  return forward[automaton_.layer_node_offset[automaton_.num_layers]];
}

int64_t CompiledAutomatonConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  costs_are_valid_ = false;
  // An empty automaton accepts nothing: all the expressions plus one must
  // change, which is more than for any accepted tuple.
  if (automaton_.is_empty) return automaton_.num_layers + 1;
  if (automaton_.num_layers == 0) return 0;
  ComputeLayerValueIndices(solution, /*var=*/-1, /*old_value=*/0);
  return ComputeForwardCosts(absl::MakeSpan(graph_->tmp_forward_costs));
}

void CompiledAutomatonConstraint::PerformMove(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  CompiledConstraintWithProto::PerformMove(var, old_value,
                                           solution_with_new_value);
  // Note that PerformMove() computes the delta, which may have cached the
  // costs of the solution before the move.
  costs_are_valid_ = false;
}

int64_t CompiledAutomatonConstraint::ViolationDeltaWhenEnforced(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  const auto it = absl::c_lower_bound(var_layers_, std::make_pair(var, 0));
  const bool single_layer =
      it != var_layers_.end() && it->first == var &&
      (it + 1 == var_layers_.end() || (it + 1)->first != var);
  if (forward_costs_.empty() || !single_layer) {
    return ComputeViolationWhenEnforced(solution_with_new_value) - violation();
  }

  // Compute the costs of the current solution (with `old_value` for `var`).
  if (!costs_are_valid_) {
    ComputeLayerValueIndices(solution_with_new_value, var, old_value);
    ComputeForwardCosts(absl::MakeSpan(forward_costs_));
    absl::c_fill(backward_costs_, std::numeric_limits<int32_t>::max());
    backward_costs_[automaton_.layer_node_offset[automaton_.num_layers]] = 0;
    for (int layer = automaton_.num_layers - 1; layer >= 0; --layer) {
      const int32_t tail_offset = automaton_.layer_node_offset[layer];
      const int32_t head_offset = automaton_.layer_node_offset[layer + 1];
      const int32_t value_index = layer_value_indices_[layer];
      for (const CompiledAutomaton::Edge& edge :
           automaton_.layers[layer].edges) {
        int32_t& tail_cost = backward_costs_[tail_offset + edge.tail];
        tail_cost =
            std::min(tail_cost, backward_costs_[head_offset + edge.head] +
                                    (edge.val_idx != value_index));
      }
    }
    costs_are_valid_ = true;
  }

  // Since `var` only appears at `layer`, the forward costs of the nodes up to
  // `layer` and the backward costs of the nodes after it do not depend on its
  // value. So the new violation is the minimum over the paths through an edge
  // leaving `layer`.
  const int layer = it->second;
  const ViewOfAffineLinearExpressionProto& expr = exprs_[layer];
  const int32_t new_value_index = ValueIndex(
      layer, expr.coeff * solution_with_new_value[var] + expr.offset);
  const int32_t tail_offset = automaton_.layer_node_offset[layer];
  const int32_t head_offset = automaton_.layer_node_offset[layer + 1];
  int32_t new_violation = std::numeric_limits<int32_t>::max();
  for (const CompiledAutomaton::Edge& edge : automaton_.layers[layer].edges) {
    new_violation =
        std::min(new_violation, forward_costs_[tail_offset + edge.tail] +
                                    (edge.val_idx != new_value_index) +
                                    backward_costs_[head_offset + edge.head]);
  }
  return new_violation - violation();
}

// ----- CompiledCircuitConstraint -----

// The violation of a circuit has three parts:
//   1. Flow imbalance, maintained by the linear part.
//   2. The number of non-skipped SCCs in the graph minus 1.
//   3. The number of non-skipped SCCs that cannot be reached from any other
//      component minus 1.
//
// #3 is not necessary for correctness, but makes the function much smoother.
//
// The only difference between single and multi circuit is flow balance at the
// depot, so we use the same compiled constraint for both.
class CompiledCircuitConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledCircuitConstraint(const ConstraintProto& ct_proto);
  ~CompiledCircuitConstraint() override = default;

  void UpdateStateWhenUnenforced(absl::Span<const int64_t> solution) override;
  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
  void PerformMove(int var, int64_t old_value,
                   absl::Span<const int64_t> new_solution) override;
  int64_t ViolationDeltaWhenEnforced(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value) override;

 private:
  struct SccOutput {
    void emplace_back(const int* start, const int* end);
    void reset(int num_nodes);

    int num_components = 0;
    std::vector<bool> skipped;
    std::vector<int> root;
  };
  void InitGraph(absl::Span<const int64_t> solution);
  bool UpdateGraph(int var, int64_t value);
  int64_t ViolationForCurrentGraph();

  absl::flat_hash_map<int, std::vector<int>> arcs_by_lit_;
  absl::Span<const int> literals_;
  std::vector<int> tails_;
  std::vector<int> heads_;
  // Stores the currently active arcs per tail node.
  std::vector<DenseSet<int>> graph_;
  SccOutput sccs_;
  SccOutput committed_sccs_;
  std::vector<bool> has_in_arc_;
  StronglyConnectedComponentsFinder<int, std::vector<DenseSet<int>>, SccOutput>
      scc_finder_;
};

void CompiledCircuitConstraint::SccOutput::emplace_back(int const* start,
                                                        int const* end) {
  const int root_node = *start;
  const int size = end - start;
  if (size > 1) {
    ++num_components;
  }
  for (; start != end; ++start) {
    root[*start] = root_node;
    skipped[*start] = (size == 1);
  }
}
void CompiledCircuitConstraint::SccOutput::reset(int num_nodes) {
  num_components = 0;
  root.clear();
  root.resize(num_nodes);
  skipped.clear();
  skipped.resize(num_nodes);
}

namespace {
int ExtractAndReindexArcs(const ConstraintProto& ct_proto,
                          std::vector<int>& tails, std::vector<int>& heads) {
  const bool routes = ct_proto.has_routes();
  absl::Span<const int> original_heads =
      routes ? ct_proto.routes().heads() : ct_proto.circuit().heads();
  absl::Span<const int> original_tails =
      routes ? ct_proto.routes().tails() : ct_proto.circuit().tails();
  tails.assign(original_tails.begin(), original_tails.end());
  heads.assign(original_heads.begin(), original_heads.end());
  return ReindexArcs(&tails, &heads);
}
}  // namespace

CompiledCircuitConstraint::CompiledCircuitConstraint(
    const ConstraintProto& ct_proto)
    : CompiledConstraintWithProto(ct_proto) {
  const int num_nodes = ExtractAndReindexArcs(ct_proto, tails_, heads_);
  const bool routes = ct_proto.has_routes();
  literals_ = absl::MakeConstSpan(routes ? ct_proto.routes().literals()
                                         : ct_proto.circuit().literals());

  graph_.resize(num_nodes);
  for (int i = 0; i < literals_.size(); ++i) {
    arcs_by_lit_[literals_[i]].push_back(i);
  }
}

void CompiledCircuitConstraint::InitGraph(absl::Span<const int64_t> solution) {
  for (DenseSet<int>& edges : graph_) {
    edges.clear();
  }
  for (int i = 0; i < tails_.size(); ++i) {
    if (!LiteralValue(literals_[i], solution)) continue;
    graph_[tails_[i]].insert(heads_[i]);
  }
}

bool CompiledCircuitConstraint::UpdateGraph(int var, int64_t value) {
  bool needs_update = false;
  const int enabled_lit =
      value != 0 ? PositiveRef(var) : NegatedRef(PositiveRef(var));
  const int disabled_lit = NegatedRef(enabled_lit);
  for (const int arc : arcs_by_lit_[disabled_lit]) {
    const int tail = tails_[arc];
    const int head = heads_[arc];
    // Removing a self arc cannot change violation.
    needs_update = needs_update || tail != head;
    graph_[tails_[arc]].erase(heads_[arc]);
  }
  for (const int arc : arcs_by_lit_[enabled_lit]) {
    const int tail = tails_[arc];
    const int head = heads_[arc];
    // Adding an arc can only change violation if it connects new SCCs.
    needs_update = needs_update ||
                   committed_sccs_.root[tail] != committed_sccs_.root[head];
    graph_[tails_[arc]].insert(heads_[arc]);
  }
  return needs_update;
}

void CompiledCircuitConstraint::PerformMove(
    int var, int64_t, absl::Span<const int64_t> new_solution) {
  UpdateGraph(var, new_solution[var]);
  violation_ = ViolationForCurrentGraph();
  std::swap(committed_sccs_, sccs_);
}

void CompiledCircuitConstraint::UpdateStateWhenUnenforced(
    absl::Span<const int64_t> solution) {
  InitGraph(solution);
  const int num_nodes = graph_.size();
  committed_sccs_.reset(num_nodes);
  scc_finder_.FindStronglyConnectedComponents(num_nodes, graph_,
                                              &committed_sccs_);
}

int64_t CompiledCircuitConstraint::ComputeViolationWhenEnforced(
    absl::Span<const int64_t> solution) {
  InitGraph(solution);
  int64_t result = ViolationForCurrentGraph();
  std::swap(committed_sccs_, sccs_);
  return result;
}

int64_t CompiledCircuitConstraint::ViolationDeltaWhenEnforced(
    int var, int64_t old_value,
    absl::Span<const int64_t> solution_with_new_value) {
  int64_t result = 0;
  if (UpdateGraph(var, solution_with_new_value[var])) {
    result = ViolationForCurrentGraph() - violation_;
  }
  UpdateGraph(var, old_value);
  return result;
}

int64_t CompiledCircuitConstraint::ViolationForCurrentGraph() {
  const int num_nodes = graph_.size();
  sccs_.reset(num_nodes);
  scc_finder_.FindStronglyConnectedComponents(num_nodes, graph_, &sccs_);
  // Skipping all nodes causes off-by-one errors below, so it's simpler to
  // handle explicitly.
  if (sccs_.num_components == 0) return 0;
  // Count the number of SCCs that have inbound cross-component arcs
  // as a smoother measure of progress towards strong connectivity.
  int num_half_connected_components = 0;
  has_in_arc_.clear();
  has_in_arc_.resize(num_nodes, false);
  for (int tail = 0; tail < graph_.size(); ++tail) {
    if (sccs_.skipped[tail]) continue;
    for (const int head : graph_[tail]) {
      const int head_root = sccs_.root[head];
      if (sccs_.root[tail] == head_root) continue;
      if (has_in_arc_[head_root]) continue;
      if (sccs_.skipped[head_root]) continue;
      has_in_arc_[head_root] = true;
      ++num_half_connected_components;
    }
  }
  const int64_t violation = sccs_.num_components - 1 + sccs_.num_components -
                            num_half_connected_components - 1 +
                            (ct_proto().has_routes() ? sccs_.skipped[0] : 0);
  VLOG(2) << "#SCCs=" << sccs_.num_components << " #nodes=" << num_nodes
          << " #half_connected_components=" << num_half_connected_components
          << " violation=" << violation;
  return violation;
}

namespace {
void AddCircuitFlowConstraints(LinearIncrementalEvaluator& linear_evaluator,
                               const ConstraintProto& ct_proto) {
  const bool routes = ct_proto.has_routes();
  absl::Span<const int> literals =
      routes ? ct_proto.routes().literals() : ct_proto.circuit().literals();

  std::vector<int> heads;
  std::vector<int> tails;
  const int num_nodes = ExtractAndReindexArcs(ct_proto, tails, heads);

  if (heads.empty()) return;

  std::vector<std::vector<int>> inflow_lits(num_nodes);
  std::vector<std::vector<int>> outflow_lits(num_nodes);
  for (int i = 0; i < heads.size(); ++i) {
    inflow_lits[heads[i]].push_back(literals[i]);
    outflow_lits[tails[i]].push_back(literals[i]);
  }
  auto enforcement_literals = ct_proto.enforcement_literal();
  if (routes) {
    const int depot_net_flow = linear_evaluator.NewConstraint({0, 0});
    for (const int lit : enforcement_literals) {
      linear_evaluator.AddEnforcementLiteral(depot_net_flow, lit);
    }
    for (const int lit : inflow_lits[0]) {
      linear_evaluator.AddLiteral(depot_net_flow, lit, 1);
    }
    for (const int lit : outflow_lits[0]) {
      linear_evaluator.AddLiteral(depot_net_flow, lit, -1);
    }
  }
  for (int i = routes ? 1 : 0; i < inflow_lits.size(); ++i) {
    const int inflow_ct = linear_evaluator.NewConstraint({1, 1});
    for (const int lit : enforcement_literals) {
      linear_evaluator.AddEnforcementLiteral(inflow_ct, lit);
    }
    for (const int lit : inflow_lits[i]) {
      linear_evaluator.AddLiteral(inflow_ct, lit);
    }
  }
  for (int i = routes ? 1 : 0; i < outflow_lits.size(); ++i) {
    const int outflow_ct = linear_evaluator.NewConstraint({1, 1});
    for (const int lit : enforcement_literals) {
      linear_evaluator.AddEnforcementLiteral(outflow_ct, lit);
    }
    for (const int lit : outflow_lits[i]) {
      linear_evaluator.AddLiteral(outflow_ct, lit);
    }
  }
}
}  // namespace

// ----- LsEvaluator -----

LsEvaluator::LsEvaluator(const CpModelProto& cp_model,
                         const SatParameters& params, TimeLimit* time_limit)
    : cp_model_(cp_model),
      params_(params),
      owned_automaton_cache_(std::make_unique<SharedAutomatonCache>()),
      automaton_cache_(owned_automaton_cache_.get()),
      time_limit_(time_limit) {
  var_to_violation_delta_work_estimate_.resize(cp_model_.variables_size());
  jump_value_optimal_.resize(cp_model_.variables_size(), true);
  num_violated_constraint_per_var_ignoring_objective_.assign(
      cp_model_.variables_size(), 0);

  std::vector<bool> ignored_constraints(cp_model_.constraints_size(), false);
  std::vector<ConstraintProto> additional_constraints;
  CompileConstraintsAndObjective(ignored_constraints, additional_constraints);
  BuildVarConstraintGraph();
  violated_constraints_.reserve(NumEvaluatorConstraints());
}

LsEvaluator::LsEvaluator(
    const CpModelProto& cp_model, const SatParameters& params,
    const std::vector<bool>& ignored_constraints,
    absl::Span<const ConstraintProto> additional_constraints,
    TimeLimit* time_limit, SharedAutomatonCache* automaton_cache)
    : cp_model_(cp_model),
      params_(params),
      owned_automaton_cache_(automaton_cache == nullptr
                                 ? std::make_unique<SharedAutomatonCache>()
                                 : nullptr),
      automaton_cache_(automaton_cache == nullptr ? owned_automaton_cache_.get()
                                                  : automaton_cache),
      time_limit_(time_limit) {
  var_to_violation_delta_work_estimate_.resize(cp_model_.variables_size());
  jump_value_optimal_.resize(cp_model_.variables_size(), true);
  num_violated_constraint_per_var_ignoring_objective_.assign(
      cp_model_.variables_size(), 0);
  CompileConstraintsAndObjective(ignored_constraints, additional_constraints);
  BuildVarConstraintGraph();
  violated_constraints_.reserve(NumEvaluatorConstraints());
}

void LsEvaluator::BuildVarConstraintGraph() {
  constraint_to_vars_.clear();

  // Build the var <-> constraint graph.
  CompactVectorVectorBuilder<int> var_to_constraints_builder;
  for (int ct_index = 0; ct_index < constraints_.size(); ++ct_index) {
    constraint_to_vars_.Add(constraints_[ct_index]->UsedVariables(cp_model_));

    const int constraint_size = constraint_to_vars_[ct_index].size();
    for (const int var : constraint_to_vars_[ct_index]) {
      var_to_constraints_builder.Add(var, ct_index);
      var_to_violation_delta_work_estimate_[var] += constraint_size;
    }
  }
  var_to_constraints_.ResetFromBuilder(var_to_constraints_builder,
                                       cp_model_.variables_size());

  for (int i = 0; i < var_to_constraints_.size(); ++i) {
    var_to_constraints_.SortAndRemoveDuplicateValues(i);
  }
  for (int i = 0; i < constraint_to_vars_.size(); ++i) {
    constraint_to_vars_.SortAndRemoveDuplicateValues(i);
  }

  // Scan the model to decide if a variable is linked to a convex evaluation.
  jump_value_optimal_.resize(cp_model_.variables_size());
  DeterministicTimer<{.scale = 2.2e-08, .offset = 4.9e-08}> timer(
      &dtime_, cp_model_.variables_size());
  for (int i = 0; i < cp_model_.variables_size(); ++i) {
    if (!var_to_constraints_[i].empty()) {
      jump_value_optimal_[i] = false;
      continue;
    }

    const IntegerVariableProto& var_proto = cp_model_.variables(i);
    if (var_proto.domain_size() == 2 && var_proto.domain(0) == 0 &&
        var_proto.domain(1) == 1) {
      // Boolean variables violation change is always convex.
      jump_value_optimal_[i] = true;
      continue;
    }

    jump_value_optimal_[i] = linear_evaluator_.ViolationChangeIsConvex(i);
  }
}

void LsEvaluator::CompileOneConstraint(const ConstraintProto& ct) {
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr: {
      // Encoding using enforcement literal is slightly more efficient.
      DeterministicTimer<{.scale = 9.5e-08}> timer(
          &dtime_,
          ct.enforcement_literal_size() + ct.bool_or().literals_size());
      const int ct_index = linear_evaluator_.NewConstraint(Domain(1, 1));
      for (const int lit : ct.enforcement_literal()) {
        linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
      }
      for (const int lit : ct.bool_or().literals()) {
        linear_evaluator_.AddEnforcementLiteral(ct_index, NegatedRef(lit));
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kBoolAnd: {
      const int num_literals = ct.bool_and().literals_size();
      DeterministicTimer<{.scale = 1.1e-07, .offset = 1.2e-08}> timer(
          &dtime_, ct.enforcement_literal_size() + num_literals);
      const int ct_index =
          linear_evaluator_.NewConstraint(Domain(num_literals));
      for (const int lit : ct.enforcement_literal()) {
        linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
      }
      for (const int lit : ct.bool_and().literals()) {
        linear_evaluator_.AddLiteral(ct_index, lit);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAtMostOne: {
      DCHECK(ct.enforcement_literal().empty());
      DeterministicTimer<{.scale = 2.0e-07}> timer(
          &dtime_, ct.at_most_one().literals_size());
      const int ct_index = linear_evaluator_.NewConstraint({0, 1});
      for (const int lit : ct.at_most_one().literals()) {
        linear_evaluator_.AddLiteral(ct_index, lit);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kExactlyOne: {
      DCHECK(ct.enforcement_literal().empty());
      DeterministicTimer<{.scale = 8.2e-08, .offset = 2.8e-07}> timer(
          &dtime_, ct.exactly_one().literals_size());
      const int ct_index = linear_evaluator_.NewConstraint({1, 1});
      for (const int lit : ct.exactly_one().literals()) {
        linear_evaluator_.AddLiteral(ct_index, lit);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kBoolXor: {
      constraints_.emplace_back(new CompiledBoolXorConstraint(ct));
      break;
    }
    case ConstraintProto::ConstraintCase::kAllDiff: {
      constraints_.emplace_back(new CompiledAllDiffConstraint(ct, &dtime_));
      break;
    }
    case ConstraintProto::ConstraintCase::kLinMax: {
      // This constraint is split into linear precedences and its max
      // maintenance.
      const LinearExpressionProto& target = ct.lin_max().target();
      const int64_t target_max = ExprMax(target, cp_model_);
      for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
        const int64_t expr_min = ExprMin(expr, cp_model_);
        int64_t max_value = target_max;
        if (expr_min == kint64min || AddIntoOverflow(-expr_min, &max_value)) {
          continue;
        }
        // Clamp to 0 when target_max < expr_min so the domain stays non-empty
        // while still penalizing target < expr.
        const int precedence_index = linear_evaluator_.NewConstraint(
            {0, std::max<int64_t>(0, max_value)});
        linear_evaluator_.AddLinearExpression(precedence_index, target, 1);
        linear_evaluator_.AddLinearExpression(precedence_index, expr, -1);
      }

      // Penalty when target > all expressions.
      constraints_.emplace_back(new CompiledLinMaxConstraint(ct));
      break;
    }
    case ConstraintProto::ConstraintCase::kIntProd: {
      constraints_.emplace_back(new CompiledIntProdConstraint(ct));
      break;
    }
    case ConstraintProto::ConstraintCase::kIntDiv: {
      constraints_.emplace_back(new CompiledIntDivConstraint(ct));
      break;
    }
    case ConstraintProto::ConstraintCase::kIntMod: {
      DCHECK_EQ(ExprMin(ct.int_mod().exprs(1), cp_model_),
                ExprMax(ct.int_mod().exprs(1), cp_model_));
      constraints_.emplace_back(new CompiledIntModConstraint(ct));
      break;
    }
    case ConstraintProto::ConstraintCase::kLinear: {
      DeterministicTimer<{.scale = 8.3e-08, .offset = 4.3e-07}> timer(
          &dtime_, ct.enforcement_literal_size() + ct.linear().vars_size());
      const Domain domain = ReadDomainFromProto(ct.linear());
      if (domain.IsEmpty()) {
        const int ct_index = linear_evaluator_.NewConstraint(Domain(1, 1));
        for (const int lit : ct.enforcement_literal()) {
          linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
        }
        break;
      }
      const int ct_index = linear_evaluator_.NewConstraint(domain);
      for (const int lit : ct.enforcement_literal()) {
        linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
      }
      for (int i = 0; i < ct.linear().vars_size(); ++i) {
        const int var = ct.linear().vars(i);
        const int64_t coeff = ct.linear().coeffs(i);
        linear_evaluator_.AddTerm(ct_index, var, coeff);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kNoOverlap: {
      const int size = ct.no_overlap().intervals_size();
      if (size <= 1) break;
      if (size > params_.feasibility_jump_max_expanded_constraint_size()) {
        // Similar code to the kCumulative constraint.
        // The violation will be the area above the capacity.
        LinearExpressionProto one;
        one.set_offset(1);
        std::vector<int> enforcement_literals;
        for (const int lit : ct.enforcement_literal()) {
          enforcement_literals.push_back(lit);
        }
        std::vector<std::optional<int>> is_active;
        std::vector<LinearExpressionProto> times;
        std::vector<LinearExpressionProto> demands;
        const int num_intervals = ct.no_overlap().intervals().size();
        for (int i = 0; i < num_intervals; ++i) {
          const ConstraintProto& interval_ct =
              cp_model_.constraints(ct.no_overlap().intervals(i));
          if (interval_ct.enforcement_literal().empty()) {
            is_active.push_back(std::nullopt);
            is_active.push_back(std::nullopt);
          } else {
            CHECK_EQ(interval_ct.enforcement_literal().size(), 1);
            is_active.push_back(interval_ct.enforcement_literal(0));
            is_active.push_back(interval_ct.enforcement_literal(0));
          }

          times.push_back(interval_ct.interval().start());
          times.push_back(LinearExprSum(interval_ct.interval().start(),
                                        interval_ct.interval().size()));
          demands.push_back(one);
          demands.push_back(NegatedLinearExpression(one));
        }
        constraints_.emplace_back(new CompiledReservoirConstraint(
            std::move(enforcement_literals), std::move(one),
            std::move(is_active), std::move(times), std::move(demands),
            &dtime_));
      } else {
        // We expand the no_overlap constraints into a quadratic number of
        // disjunctions.
        for (int i = 0; i + 1 < size; ++i) {
          const ConstraintProto& proto_i =
              cp_model_.constraints(ct.no_overlap().intervals(i));
          const IntervalConstraintProto& interval_i = proto_i.interval();
          const int64_t min_start_i = ExprMin(interval_i.start(), cp_model_);
          const int64_t max_end_i = ExprMax(interval_i.end(), cp_model_);
          for (int j = i + 1; j < size; ++j) {
            const ConstraintProto& proto_j =
                cp_model_.constraints(ct.no_overlap().intervals(j));
            const IntervalConstraintProto& interval_j = proto_j.interval();
            const int64_t min_start_j = ExprMin(interval_j.start(), cp_model_);
            const int64_t max_end_j = ExprMax(interval_j.end(), cp_model_);
            if (min_start_i >= max_end_j || min_start_j >= max_end_i) continue;

            const bool has_enforcement =
                !ct.enforcement_literal().empty() ||
                !proto_i.enforcement_literal().empty() ||
                !proto_j.enforcement_literal().empty();
            if (has_enforcement) {
              constraints_.emplace_back(
                  new CompiledNoOverlapWithTwoIntervals<true>(
                      ct.enforcement_literal(), proto_i, proto_j));
            } else {
              constraints_.emplace_back(
                  new CompiledNoOverlapWithTwoIntervals<false>(
                      /*enforcement_literals=*/{}, proto_i, proto_j));
            }
          }
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kCumulative: {
      LinearExpressionProto capacity = ct.cumulative().capacity();
      if (ExprMin(capacity, cp_model_) < 0) {
        const int ct_index =
            linear_evaluator_.NewConstraint(Domain(0, kint64max));
        for (const int lit : ct.enforcement_literal()) {
          linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
        }
        linear_evaluator_.AddLinearExpression(ct_index, capacity, 1);
      }
      const int num_intervals = ct.cumulative().intervals().size();
      if (num_intervals == 0) break;
      std::vector<int> enforcement_literals;
      for (const int lit : ct.enforcement_literal()) {
        enforcement_literals.push_back(lit);
      }
      std::vector<std::optional<int>> is_active;
      std::vector<LinearExpressionProto> times;
      std::vector<LinearExpressionProto> demands;
      for (int i = 0; i < num_intervals; ++i) {
        const ConstraintProto& interval_ct =
            cp_model_.constraints(ct.cumulative().intervals(i));
        if (interval_ct.enforcement_literal().empty()) {
          is_active.push_back(std::nullopt);
          is_active.push_back(std::nullopt);
        } else {
          CHECK_EQ(interval_ct.enforcement_literal().size(), 1);
          is_active.push_back(interval_ct.enforcement_literal(0));
          is_active.push_back(interval_ct.enforcement_literal(0));
        }

        // Start.
        times.push_back(interval_ct.interval().start());
        demands.push_back(ct.cumulative().demands(i));

        // End.
        // I tried 3 alternatives: end, max(end, start+size) and just start +
        // size. The most performing one was "start + size" on the multi-mode
        // RCPSP.
        //
        // Note that for fixed size, this does not matter. It is easy enough to
        // try any expression by creating a small wrapper class to use instead
        // of a LinearExpressionProto for time.
        times.push_back(LinearExprSum(interval_ct.interval().start(),
                                      interval_ct.interval().size()));
        demands.push_back(NegatedLinearExpression(ct.cumulative().demands(i)));
      }

      constraints_.emplace_back(new CompiledReservoirConstraint(
          std::move(enforcement_literals), std::move(capacity),
          std::move(is_active), std::move(times), std::move(demands), &dtime_));
      break;
    }
    case ConstraintProto::ConstraintCase::kReservoir: {
      const ReservoirConstraintProto& reservoir = ct.reservoir();
      std::vector<int> enforcement_literals;
      for (const int lit : ct.enforcement_literal()) {
        enforcement_literals.push_back(lit);
      }
      std::vector<LinearExpressionProto> times;
      for (const LinearExpressionProto& time : reservoir.time_exprs()) {
        times.push_back(time);
      }
      const bool all_events_are_active = std::all_of(
          reservoir.active_literals().begin(),
          reservoir.active_literals().end(), [this](int lit) {
            return ExprMin(LiteralToLinearExpression(lit), cp_model_) == 1;
          });
      std::vector<std::optional<int>> is_active;
      if (reservoir.active_literals().empty() || all_events_are_active) {
        is_active.resize(reservoir.time_exprs_size(), std::nullopt);
      } else {
        for (const int lit : reservoir.active_literals()) {
          is_active.push_back(lit);
        }
      }

      // Upper bound capacity side: level <= max_level
      if (reservoir.max_level() < kint64max) {
        LinearExpressionProto max_capacity;
        CHECK_GE(reservoir.max_level(), 0);
        max_capacity.set_offset(reservoir.max_level());
        std::vector<LinearExpressionProto> demands;
        for (const LinearExpressionProto& demand : reservoir.level_changes()) {
          demands.push_back(demand);
        }
        constraints_.emplace_back(new CompiledReservoirConstraint(
            enforcement_literals, max_capacity, is_active, times,
            std::move(demands), &dtime_));
      }

      // Lower bound capacity side: -level <= -min_level
      if (reservoir.min_level() > kint64min) {
        LinearExpressionProto min_capacity;
        CHECK_LE(reservoir.min_level(), 0);
        min_capacity.set_offset(-reservoir.min_level());
        std::vector<LinearExpressionProto> demands;
        for (const LinearExpressionProto& demand : reservoir.level_changes()) {
          demands.push_back(NegatedLinearExpression(demand));
        }
        constraints_.emplace_back(new CompiledReservoirConstraint(
            enforcement_literals, min_capacity, is_active, times,
            std::move(demands), &dtime_));
      }

      // Final level constraint: min_level <= final_level <= max_level.
      //
      // CompiledReservoirConstraint only looks at the profile until the last
      // event. Doing this captures all infeasibilities of cumulative and
      // no-overlap constraints, because the final level is always 0.
      // A reservoir constraint is allowed to have its final level be any value
      // between min and max level, so we need to show some penalty when the
      // final level is out of range.
      // Adding a fake 0-change event at time kint64max would force
      // CompiledReservoirConstraint to consider the final level, but the
      // resulting penalty would almost always overflow, and capping it to
      // kint64max would still leave the local search without any direction of
      // improvement.
      // Constraining the final level separately avoids these problems.
      //
      // In the following encoding, mind that AddLinearExpression() absorbs
      // fixed variables, no need to remove fixed active*demand terms.
      // TODO(user): share more code between the special cases.
      if (reservoir.active_literals().empty() || all_events_are_active) {
        // All active_literals are 1, use a linear expression.
        const Domain domain(reservoir.min_level(), reservoir.max_level());
        const int ct_index = linear_evaluator_.NewConstraint(domain);
        for (const int lit : ct.enforcement_literal()) {
          linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
        }
        for (const LinearExpressionProto& expr : reservoir.level_changes()) {
          linear_evaluator_.AddLinearExpression(ct_index, expr, 1);
        }
      } else if (std::all_of(reservoir.level_changes().begin(),
                             reservoir.level_changes().end(),
                             [](const LinearExpressionProto& level_change) {
                               return level_change.vars().empty();
                             })) {
        // All levels changes are fixed, use a linear expression.
        const Domain domain(reservoir.min_level(), reservoir.max_level());
        const int ct_index = linear_evaluator_.NewConstraint(domain);
        for (const int lit : ct.enforcement_literal()) {
          linear_evaluator_.AddEnforcementLiteral(ct_index, lit);
        }
        const size_t num_events = reservoir.time_exprs_size();
        for (size_t e = 0; e < num_events; ++e) {
          LinearExpressionProto active_literal =
              LiteralToLinearExpression(reservoir.active_literals(e));
          linear_evaluator_.AddLinearExpression(
              ct_index, active_literal, reservoir.level_changes(e).offset());
        }
      } else {
        std::vector<LinearExpressionProto> demands;
        std::vector<LinearExpressionProto> actives;
        const int num_events = reservoir.time_exprs_size();
        for (int e = 0; e < num_events; ++e) {
          demands.push_back(reservoir.level_changes(e));
          actives.push_back(
              LiteralToLinearExpression(reservoir.active_literals(e)));
        }
        constraints_.emplace_back(new CompiledScalarProductConstraint(
            enforcement_literals, std::move(actives), std::move(demands),
            reservoir.min_level(), reservoir.max_level()));
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kNoOverlap2D: {
      const auto& x_intervals = ct.no_overlap_2d().x_intervals();
      const auto& y_intervals = ct.no_overlap_2d().y_intervals();
      const int size = x_intervals.size();
      if (size <= 1) break;
      if (size == 2 ||
          size > params_.feasibility_jump_max_expanded_constraint_size()) {
        CompiledNoOverlap2dConstraint* no_overlap_2d =
            new CompiledNoOverlap2dConstraint(ct, cp_model_);
        constraints_.emplace_back(no_overlap_2d);
        break;
      }

      for (int i = 0; i + 1 < size; ++i) {
        const ConstraintProto& x_proto_i =
            cp_model_.constraints(x_intervals[i]);
        const IntervalConstraintProto& x_interval_i = x_proto_i.interval();
        const int64_t x_min_start_i = ExprMin(x_interval_i.start(), cp_model_);
        const int64_t x_max_end_i = ExprMax(x_interval_i.end(), cp_model_);
        const ConstraintProto& y_proto_i =
            cp_model_.constraints(y_intervals[i]);
        const IntervalConstraintProto& y_interval_i = y_proto_i.interval();
        const int64_t y_min_start_i = ExprMin(y_interval_i.start(), cp_model_);
        const int64_t y_max_end_i = ExprMax(y_interval_i.end(), cp_model_);
        for (int j = i + 1; j < size; ++j) {
          const ConstraintProto& x_proto_j =
              cp_model_.constraints(x_intervals[j]);
          const IntervalConstraintProto& x_interval_j = x_proto_j.interval();
          const int64_t x_min_start_j =
              ExprMin(x_interval_j.start(), cp_model_);
          const int64_t x_max_end_j = ExprMax(x_interval_j.end(), cp_model_);
          const ConstraintProto& y_proto_j =
              cp_model_.constraints(y_intervals[j]);
          const IntervalConstraintProto& y_interval_j = y_proto_j.interval();
          const int64_t y_min_start_j =
              ExprMin(y_interval_j.start(), cp_model_);
          const int64_t y_max_end_j = ExprMax(y_interval_j.end(), cp_model_);
          if (x_min_start_i >= x_max_end_j || x_min_start_j >= x_max_end_i ||
              y_min_start_i >= y_max_end_j || y_min_start_j >= y_max_end_i) {
            continue;
          }

          const bool has_enforcement =
              !ct.enforcement_literal().empty() ||
              !x_proto_i.enforcement_literal().empty() ||
              !x_proto_j.enforcement_literal().empty() ||
              !y_proto_i.enforcement_literal().empty() ||
              !y_proto_j.enforcement_literal().empty();
          if (has_enforcement) {
            constraints_.emplace_back(new CompiledNoOverlap2dWithTwoBoxes<true>(
                ct.enforcement_literal(), x_proto_i, y_proto_i, x_proto_j,
                y_proto_j));
          } else {
            constraints_.emplace_back(
                new CompiledNoOverlap2dWithTwoBoxes<false>(
                    /*enforcement_literals=*/{}, x_proto_i, y_proto_i,
                    x_proto_j, y_proto_j));
          }
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAutomaton: {
      const std::shared_ptr<const CompiledAutomaton> automaton =
          automaton_memo_.GetOrCompile(cp_model_, ct.automaton(),
                                       automaton_cache_);
      std::shared_ptr<AutomatonLsGraph>& graph =
          automaton_graphs_[automaton.get()];
      if (graph == nullptr) {
        DeterministicTimer<{.scale = 2.0e-08}> timer(&dtime_,
                                                     automaton->total_edges);
        graph = std::make_shared<AutomatonLsGraph>(automaton);
      }
      constraints_.emplace_back(new CompiledAutomatonConstraint(
          ct, graph, &automaton_cost_memory_budget_));
      break;
    }
    case ConstraintProto::ConstraintCase::kCircuit:
    case ConstraintProto::ConstraintCase::kRoutes:
      constraints_.emplace_back(new CompiledCircuitConstraint(ct));
      AddCircuitFlowConstraints(linear_evaluator_, ct);
      break;
    default:
      VLOG(1) << "Not implemented: " << ct.constraint_case();
      break;
  }
}

void LsEvaluator::CompileConstraintsAndObjective(
    const std::vector<bool>& ignored_constraints,
    absl::Span<const ConstraintProto> additional_constraints) {
  constraints_.clear();
  automaton_graphs_.clear();
  automaton_cost_memory_budget_ = 0;
  for (const Int64ArrayProto& array : cp_model_.int64_arrays()) {
    automaton_cost_memory_budget_ += array.values_size();
  }
  for (const ConstraintProto& ct : cp_model_.constraints()) {
    if (ct.has_automaton()) {
      automaton_cost_memory_budget_ += ct.automaton().transition_tail_size() +
                                       ct.automaton().transition_head_size() +
                                       ct.automaton().transition_label_size();
    }
  }

  // The first compiled constraint is always the objective if present.
  if (cp_model_.has_objective()) {
    DeterministicTimer<{.scale = 8.1e-08, .offset = 1.9e-07}> timer(
        &dtime_, cp_model_.objective().vars_size());
    const int ct_index = linear_evaluator_.NewConstraint(
        cp_model_.objective().domain().empty()
            ? Domain::AllValues()
            : ReadDomainFromProto(cp_model_.objective()));
    DCHECK_EQ(0, ct_index);
    for (int i = 0; i < cp_model_.objective().vars_size(); ++i) {
      const int var = cp_model_.objective().vars(i);
      const int64_t coeff = cp_model_.objective().coeffs(i);
      linear_evaluator_.AddTerm(ct_index, var, coeff);
    }
  }

  {
    DeterministicTimer<{.scale = 3.0e-08, .offset = 1.7e-07}> timer(
        &dtime_, cp_model_.constraints_size() + additional_constraints.size());
    TimeLimitCheckEveryNCalls checker(1000, time_limit_);
    for (int c = 0; c < cp_model_.constraints_size(); ++c) {
      if (ignored_constraints[c]) continue;
      CompileOneConstraint(cp_model_.constraints(c));
      if (checker.LimitReached()) break;
    }

    for (const ConstraintProto& ct : additional_constraints) {
      CompileOneConstraint(ct);
    }
  }

  // Make sure we have access to the data in an efficient way.
  std::vector<int64_t> var_max_variations(cp_model_.variables().size());
  for (int var = 0; var < cp_model_.variables().size(); ++var) {
    const auto& domain = cp_model_.variables(var).domain();
    var_max_variations[var] = domain[domain.size() - 1] - domain[0];
  }
  linear_evaluator_.PrecomputeCompactView(var_max_variations);
}

bool LsEvaluator::ReduceObjectiveBounds(int64_t lb, int64_t ub, bool& reduced) {
  reduced = false;
  if (!cp_model_.has_objective()) return true;
  if (!linear_evaluator_.ReduceBounds(/*c=*/0, lb, ub, reduced)) {
    return false;
  }
  if (reduced) {
    UpdateViolatedList(0);
  }
  return true;
}

void LsEvaluator::ComputeAllViolations(absl::Span<const int64_t> solution) {
  // Linear constraints.
  linear_evaluator_.ComputeInitialActivities(solution);

  // Generic constraints.
  for (const auto& ct : constraints_) {
    ct->InitializeViolation(solution);
  }

  RecomputeViolatedList(/*linear_only=*/false);
}

void LsEvaluator::ComputeAllNonLinearViolations(
    absl::Span<const int64_t> solution) {
  // Generic constraints.
  for (const auto& ct : constraints_) {
    ct->InitializeViolation(solution);
  }
}

void LsEvaluator::UpdateNonLinearViolations(
    int var, int64_t old_value, absl::Span<const int64_t> new_solution) {
  DeterministicTimer<{.scale = 1.9e-07, .offset = 5.2e-09}> timer(
      &dtime_, var_to_constraints_[var].size());
  for (const int general_ct_index : var_to_constraints_[var]) {
    const int c = general_ct_index + linear_evaluator_.num_constraints();
    const int64_t v0 = constraints_[general_ct_index]->violation();
    constraints_[general_ct_index]->PerformMove(var, old_value, new_solution);
    const int64_t violation_delta =
        constraints_[general_ct_index]->violation() - v0;
    if (violation_delta != 0) {
      last_update_violation_changes_.push_back(c);
    }
  }
}

void LsEvaluator::UpdateLinearScores(int var, int64_t old_value,
                                     int64_t new_value,
                                     absl::Span<const double> weights,
                                     absl::Span<const int64_t> jump_deltas,
                                     absl::Span<double> jump_scores) {
  DCHECK(RefIsPositive(var));
  if (old_value == new_value) return;
  last_update_violation_changes_.clear();
  linear_evaluator_.ClearAffectedVariables();
  linear_evaluator_.UpdateVariableAndScores(var, new_value - old_value, weights,
                                            jump_deltas, jump_scores,
                                            &last_update_violation_changes_);
}

void LsEvaluator::UpdateViolatedList() {
  // Maintain the list of violated constraints.
  DeterministicTimer<{.scale = 3.2e-08, .offset = 3.3e-08}> timer(
      &dtime_, last_update_violation_changes_.size());
  for (const int c : last_update_violation_changes_) {
    UpdateViolatedList(c);
  }
}

int64_t LsEvaluator::SumOfViolations() {
  int64_t evaluation = 0;

  // Process the linear part.
  for (int i = 0; i < linear_evaluator_.num_constraints(); ++i) {
    evaluation += linear_evaluator_.Violation(i);
    DCHECK_GE(linear_evaluator_.Violation(i), 0);
  }

  // Process the generic constraint part.
  for (const auto& ct : constraints_) {
    evaluation += ct->violation();
    DCHECK_GE(ct->violation(), 0);
  }
  return evaluation;
}

int64_t LsEvaluator::ObjectiveActivity() const {
  DCHECK(cp_model_.has_objective());
  return linear_evaluator_.Activity(/*c=*/0);
}

int LsEvaluator::NumLinearConstraints() const {
  return linear_evaluator_.num_constraints();
}

int LsEvaluator::NumNonLinearConstraints() const {
  return static_cast<int>(constraints_.size());
}

int LsEvaluator::NumEvaluatorConstraints() const {
  return linear_evaluator_.num_constraints() +
         static_cast<int>(constraints_.size());
}

int LsEvaluator::NumInfeasibleConstraints() const {
  int result = 0;
  for (int c = 0; c < linear_evaluator_.num_constraints(); ++c) {
    if (linear_evaluator_.Violation(c) > 0) {
      ++result;
    }
  }
  for (const auto& constraint : constraints_) {
    if (constraint->violation() > 0) {
      ++result;
    }
  }
  return result;
}

int64_t LsEvaluator::Violation(int c) const {
  if (c < linear_evaluator_.num_constraints()) {
    return linear_evaluator_.Violation(c);
  } else {
    return constraints_[c - linear_evaluator_.num_constraints()]->violation();
  }
}

bool LsEvaluator::IsViolated(int c) const {
  if (c < linear_evaluator_.num_constraints()) {
    return linear_evaluator_.IsViolated(c);
  } else {
    return constraints_[c - linear_evaluator_.num_constraints()]->violation() >
           0;
  }
}

std::string LsEvaluator::ConstraintDebugString(int c) const {
  if (c < linear_evaluator_.num_constraints()) {
    return absl::StrCat("Linear constraint ", c);
  } else {
    return constraints_[c - linear_evaluator_.num_constraints()]->DebugString();
  }
}

double LsEvaluator::WeightedViolation(absl::Span<const double> weights) const {
  DCHECK_EQ(weights.size(), NumEvaluatorConstraints());
  double result = linear_evaluator_.WeightedViolation(weights);

  const int num_linear_constraints = linear_evaluator_.num_constraints();
  for (int c = 0; c < constraints_.size(); ++c) {
    result += static_cast<double>(constraints_[c]->violation()) *
              weights[num_linear_constraints + c];
  }
  return result;
}

double LsEvaluator::WeightedViolationDelta(
    bool linear_only, absl::Span<const double> weights, int var, int64_t delta,
    absl::Span<int64_t> mutable_solution) const {
  double result = linear_evaluator_.WeightedViolationDelta(weights, var, delta);
  if (linear_only) return result;

  // We change the mutable solution here, and restore it after the evaluation.
  const int64_t old_value = mutable_solution[var];
  mutable_solution[var] += delta;

  // We assume linear time delta computation in number of variables.
  // TODO(user): refine on a per constraint basis.
  DeterministicTimer<{.scale = 4.3e-09}> timer(
      &dtime_, var_to_violation_delta_work_estimate_[var]);

  const int num_linear_constraints = linear_evaluator_.num_constraints();
  const std::unique_ptr<CompiledConstraint>* data = constraints_.data();
  const auto non_linear_weights = weights.subspan(num_linear_constraints);
  for (const int ct_index : var_to_constraints_[var]) {
    DCHECK_LT(ct_index, constraints_.size());
    const int64_t ct_delta =
        data[ct_index]->ViolationDelta(var, old_value, mutable_solution);
    result += static_cast<double>(ct_delta) * non_linear_weights[ct_index];
  }

  // Restore.
  mutable_solution[var] = old_value;
  return result;
}

bool LsEvaluator::VariableOnlyInLinearConstraintWithConvexViolationChange(
    int var) const {
  return jump_value_optimal_[var];
}

void LsEvaluator::RecomputeViolatedList(bool linear_only) {
  num_violated_constraint_per_var_ignoring_objective_.assign(
      cp_model_.variables_size(), 0);
  violated_constraints_.clear();
  const int num_constraints =
      linear_only ? NumLinearConstraints() : NumEvaluatorConstraints();
  DeterministicTimer<{.scale = 5.6e-09}> timer(
      &dtime_, cp_model_.variables_size() + num_constraints);
  for (int c = 0; c < num_constraints; ++c) {
    UpdateViolatedList(c);
  }
}

void LsEvaluator::UpdateViolatedList(const int c) {
  if (Violation(c) > 0) {
    auto [it, inserted] = violated_constraints_.insert(c);
    // The constraint is violated. Add if needed.
    if (!inserted) return;
    if (IsObjectiveConstraint(c)) return;
    DeterministicTimer<{.scale = 2.5e-09, .offset = 2.0e-08}> timer(
        &dtime_, ConstraintToVars(c).size());
    for (const int v : ConstraintToVars(c)) {
      num_violated_constraint_per_var_ignoring_objective_[v] += 1;
    }
    return;
  }
  if (violated_constraints_.erase(c) == 1) {
    if (IsObjectiveConstraint(c)) return;
    DeterministicTimer<{.scale = 2.5e-09, .offset = 2.0e-08}> timer(
        &dtime_, ConstraintToVars(c).size());
    for (const int v : ConstraintToVars(c)) {
      num_violated_constraint_per_var_ignoring_objective_[v] -= 1;
    }
  }
}

// Note that since we have our own ViolationDelta() implementation this is
// only used for initialization and our PerformMove(). This is why we set
// violation_ here.
int64_t CompiledReservoirConstraint::ComputeViolation(
    absl::Span<const int64_t> solution) {
  for (const int lit : enforcement_literals_) {
    if (!LiteralValue(lit, solution)) {
      is_enforced_ = false;
      violation_ = 0;
      return 0;
    }
  }
  is_enforced_ = true;
  violation_ = BuildProfileAndReturnViolation(solution);
  return violation_;
}

int64_t CompiledReservoirConstraint::BuildProfileAndReturnViolation(
    absl::Span<const int64_t> solution) {
  // Start by filling the cache and profile_.
  capacity_value_ = ExprValue(capacity_, solution);
  const int num_events = time_values_.size();
  profile_.clear();
  for (int i = 0; i < num_events; ++i) {
    time_values_[i] = ExprValue(times_[i], solution);
    if (is_active_[i] != std::nullopt &&
        LiteralValue(*is_active_[i], solution) == 0) {
      demand_values_[i] = 0;
    } else {
      demand_values_[i] = ExprValue(demands_[i], solution);
      if (demand_values_[i] != 0) {
        profile_.push_back({time_values_[i], demand_values_[i]});
      }
    }
  }

  if (profile_.empty()) return 0;
  absl::c_sort(profile_);

  // Compress the profile for faster incremental evaluation.
  {
    int p = 0;
    for (int i = 1; i < profile_.size(); ++i) {
      if (profile_[i].time == profile_[p].time) {
        profile_[p].demand += profile_[i].demand;
      } else {
        profile_[++p] = profile_[i];
      }
    }
    profile_.resize(p + 1);
  }

  int64_t overload = 0;
  int64_t current_load = 0;
  int64_t previous_time = kint64min;
  for (int i = 0; i < profile_.size(); ++i) {
    // At this point, current_load is the load at previous_time.
    const int64_t time = profile_[i].time;
    if (current_load > capacity_value_) {
      overload = CapAdd(overload, CapProd(current_load - capacity_value_,
                                          time - previous_time));
    }

    current_load += profile_[i].demand;
    previous_time = time;
  }
  return overload;
}

int64_t CompiledReservoirConstraint::IncrementalViolation(
    int var, absl::Span<const int64_t> solution) {
  for (const int lit : enforcement_literals_) {
    if (!LiteralValue(lit, solution)) {
      return 0;
    }
  }
  if (!is_enforced_) {
    // The profile was not populated when previously unenforced.
    return BuildProfileAndReturnViolation(solution);
  }
  const int64_t capacity = ExprValue(capacity_, solution);
  profile_delta_.clear();
  CHECK(RefIsPositive(var));
  for (const int i : dense_index_to_events_[var_to_dense_index_.at(var)]) {
    const int64_t time = ExprValue(times_[i], solution);
    int64_t demand = 0;
    if (is_active_[i] == std::nullopt ||
        LiteralValue(*is_active_[i], solution) == 1) {
      demand = ExprValue(demands_[i], solution);
    }

    if (time == time_values_[i]) {
      if (demand != demand_values_[i]) {
        // Update the demand at time.
        profile_delta_.push_back({time, demand - demand_values_[i]});
      }
    } else {
      // Remove previous.
      if (demand_values_[i] != 0) {
        profile_delta_.push_back({time_values_[i], -demand_values_[i]});
      }
      // Add new.
      if (demand != 0) {
        profile_delta_.push_back({time, demand});
      }
    }
  }

  // Abort early if there is no change.
  // This might happen because we use max(start + size, end) for the time and
  // even if some variable changed there, the time might not have.
  if (capacity == capacity_value_ && profile_delta_.empty()) {
    return violation_;
  }
  absl::c_sort(profile_delta_);

  DeterministicTimer<{.scale = 6.6e-09, .offset = 1.6e-07}> scan_timer(
      time_limit_, profile_.size() + profile_delta_.size());
  // Similar algo, but we scan the two vectors at once.
  int64_t overload = 0;
  int64_t current_load = 0;
  int64_t previous_time = kint64min;

  // TODO(user): This code is the hotspot for our local search on cumulative.
  // It can probably be slightly improved. We might also be able to abort early
  // if we know that capacity is high enough compared to the highest point of
  // the profile.
  int i = 0;
  int j = 0;
  const absl::Span<const Event> i_profile(profile_);
  const absl::Span<const Event> j_profile(profile_delta_);
  while (true) {
    int64_t time;
    if (i < i_profile.size() && j < j_profile.size()) {
      time = std::min(i_profile[i].time, j_profile[j].time);
    } else if (i < i_profile.size()) {
      time = i_profile[i].time;
    } else if (j < j_profile.size()) {
      time = j_profile[j].time;
    } else {
      // End of loop.
      break;
    }

    // Update overload if needed.
    // At this point, current_load is the load at previous_time.
    if (current_load > capacity) {
      overload = CapAdd(overload,
                        CapProd(current_load - capacity, time - previous_time));
    }

    // Update i and current load.
    while (i < i_profile.size() && i_profile[i].time == time) {
      current_load += i_profile[i].demand;
      i++;
    }

    // Update j and current load.
    while (j < j_profile.size() && j_profile[j].time == time) {
      current_load += j_profile[j].demand;
      j++;
    }

    previous_time = time;
  }
  return overload;
}

void CompiledReservoirConstraint::AppendVariablesForEvent(
    int i, std::vector<int>* result) const {
  if (is_active_[i] != std::nullopt) {
    result->push_back(PositiveRef(*is_active_[i]));
  }
  for (const int var : times_[i].vars()) {
    result->push_back(PositiveRef(var));
  }
  for (const int var : demands_[i].vars()) {
    result->push_back(PositiveRef(var));
  }
}

void CompiledReservoirConstraint::InitializeDenseIndexToEvents() {
  // We scan the constraint a few times, but this is called once, so we don't
  // care too much.
  CpModelProto unused;
  int num_dense_indices = 0;
  for (const int var : UsedVariables(unused)) {
    var_to_dense_index_[var] = num_dense_indices++;
  }
  if (var_to_dense_index_.empty()) {
    return;
  }

  CompactVectorVector<int, int> event_to_dense_indices;
  event_to_dense_indices.reserve(times_.size());
  const int num_events = times_.size();
  std::vector<int> result;
  for (int i = 0; i < num_events; ++i) {
    result.clear();
    AppendVariablesForEvent(i, &result);

    // Remap and add.
    for (int& var : result) {
      var = var_to_dense_index_.at(var);
    }
    gtl::STLSortAndRemoveDuplicates(&result);
    event_to_dense_indices.Add(result);
  }

  // Note that because of the capacity (which might be variable) it is important
  // to resize this to num_dense_indices.
  dense_index_to_events_.ResetFromTranspose(event_to_dense_indices,
                                            num_dense_indices);
}

std::vector<int> CompiledReservoirConstraint::UsedVariables(
    const CpModelProto& /*model_proto*/) const {
  std::vector<int> result;
  const int num_events = times_.size();
  for (int i = 0; i < num_events; ++i) {
    AppendVariablesForEvent(i, &result);
  }
  for (const int var : capacity_.vars()) {
    result.push_back(PositiveRef(var));
  }
  for (const int lit : enforcement_literals_) {
    result.push_back(PositiveRef(lit));
  }
  gtl::STLSortAndRemoveDuplicates(&result);
  result.shrink_to_fit();
  return result;
}

int64_t CompiledScalarProductConstraint::ComputeViolation(
    absl::Span<const int64_t> solution) {
  for (const int lit : enforcement_literals_) {
    if (!LiteralValue(lit, solution)) {
      violation_ = 0;
      return 0;
    }
  }

  current_sum_ = 0;
  const int num_positions = x_.size();
  for (int p = 0; p < num_positions; ++p) {
    value_products_[p] =
        ExprValue(x_[p], solution) * ExprValue(y_[p], solution);
    current_sum_ += value_products_[p];
  }
  violation_ = 0;
  if (current_sum_ > max_value_) {
    violation_ = current_sum_ - max_value_;
  } else if (current_sum_ < min_value_) {
    violation_ = min_value_ - current_sum_;
  }
  return violation_;
}

int64_t CompiledScalarProductConstraint::IncrementalViolation(
    int var, absl::Span<const int64_t> solution) {
  for (const int lit : enforcement_literals_) {
    if (!LiteralValue(lit, solution)) return 0;
  }

  int64_t new_sum = current_sum_;
  CHECK(RefIsPositive(var));
  for (const int p : dense_index_to_positions_[var_to_dense_index_.at(var)]) {
    const int64_t new_prod =
        ExprValue(x_[p], solution) * ExprValue(y_[p], solution);
    // Remove old product and add new product separately to avoid overflows.
    new_sum -= value_products_[p];
    new_sum += new_prod;
  }

  int64_t violation = 0;
  if (new_sum > max_value_) {
    violation = new_sum - max_value_;
  } else if (new_sum < min_value_) {
    violation = min_value_ - new_sum;
  }
  return violation;
}

void CompiledScalarProductConstraint::AppendVariablesForPosition(
    int p, std::vector<int>* result) const {
  for (const int var : x_[p].vars()) {
    result->push_back(PositiveRef(var));
  }
  for (const int var : y_[p].vars()) {
    result->push_back(PositiveRef(var));
  }
}

void CompiledScalarProductConstraint::InitializeDenseIndexToPositions() {
  CpModelProto unused;
  int num_dense_indices = 0;
  for (const int var : UsedVariables(unused)) {
    var_to_dense_index_[var] = num_dense_indices++;
  }
  if (var_to_dense_index_.empty()) return;

  CompactVectorVector<int, int> position_to_dense_indices;
  position_to_dense_indices.reserve(x_.size());
  const int num_positions = x_.size();
  std::vector<int> result;
  for (int p = 0; p < num_positions; ++p) {
    result.clear();
    AppendVariablesForPosition(p, &result);

    // Remap and add.
    for (int& var : result) {
      var = var_to_dense_index_.at(var);
    }
    gtl::STLSortAndRemoveDuplicates(&result);
    position_to_dense_indices.Add(result);
  }

  dense_index_to_positions_.ResetFromTranspose(position_to_dense_indices,
                                               num_dense_indices);
}

std::vector<int> CompiledScalarProductConstraint::UsedVariables(
    const CpModelProto& /*model_proto*/) const {
  std::vector<int> result;
  const int num_positions = x_.size();
  for (int p = 0; p < num_positions; ++p) {
    AppendVariablesForPosition(p, &result);
  }
  for (const int lit : enforcement_literals_) {
    result.push_back(PositiveRef(lit));
  }
  gtl::STLSortAndRemoveDuplicates(&result);
  result.shrink_to_fit();
  return result;
}

}  // namespace sat
}  // namespace operations_research
