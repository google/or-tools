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

#include "ortools/sat/ls/residual_evaluator.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

bool LiteralIsTrue(int lit, absl::Span<const int64_t> values) {
  return RefIsPositive(lit) ? (values[lit] != 0)
                            : (values[NegatedRef(lit)] == 0);
}

bool EnforcementsHold(const ConstraintProto& ct,
                      absl::Span<const int64_t> values) {
  for (const int lit : ct.enforcement_literal()) {
    if (!LiteralIsTrue(lit, values)) return false;
  }
  return true;
}

int64_t EvalLinearExpr(const LinearExpressionProto& expr,
                       absl::Span<const int64_t> values) {
  int64_t acc = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    DCHECK(RefIsPositive(expr.vars(i)));
    acc += expr.coeffs(i) * values[expr.vars(i)];
  }
  return acc;
}

std::vector<int> CollectAllUsedVars(const CpModelProto& model,
                                    const ConstraintProto& ct) {
  std::vector<int> vars = UsedVariables(ct);
  for (const int lit : ct.enforcement_literal()) {
    vars.push_back(PositiveRef(lit));
  }
  // Constraints referencing intervals also depend on those intervals'
  // variables.
  auto add_interval = [&](int iv_ct) {
    const ConstraintProto& ict = model.constraints(iv_ct);
    for (const int lit : ict.enforcement_literal()) {
      vars.push_back(PositiveRef(lit));
    }
    for (const int v : UsedVariables(ict)) vars.push_back(v);
  };
  switch (ct.constraint_case()) {
    case ConstraintProto::kNoOverlap:
      for (const int iv : ct.no_overlap().intervals()) add_interval(iv);
      break;
    case ConstraintProto::kNoOverlap2D:
      for (const int iv : ct.no_overlap_2d().x_intervals()) add_interval(iv);
      for (const int iv : ct.no_overlap_2d().y_intervals()) add_interval(iv);
      break;
    case ConstraintProto::kCumulative:
      for (const int iv : ct.cumulative().intervals()) add_interval(iv);
      break;
    default:
      break;
  }
  absl::c_sort(vars);
  vars.erase(std::unique(vars.begin(), vars.end()), vars.end());
  return vars;
}

// Exact |target - max_j expr_j| residual evaluator for `kLinMax`.
class LinMaxGlobal final : public ResidualEvaluator::ResidualGlobal {
 public:
  LinMaxGlobal(const CpModelProto& model, int proto_index)
      : ct_(model.constraints(proto_index)),
        proto_index_(proto_index),
        used_vars_(CollectAllUsedVars(model, ct_)) {}

  int proto_index() const override { return proto_index_; }
  absl::Span<const int> UsedVars() const override { return used_vars_; }

  int64_t Evaluate(absl::Span<const int64_t> values) const override {
    if (!EnforcementsHold(ct_, values)) return 0;
    const int64_t target = EvalLinearExpr(ct_.lin_max().target(), values);
    int64_t max_val = kint64min;
    for (const LinearExpressionProto& expr : ct_.lin_max().exprs()) {
      max_val = std::max(max_val, EvalLinearExpr(expr, values));
    }
    if (max_val == kint64min) return 0;
    return std::abs(target - max_val);
  }

 private:
  const ConstraintProto& ct_;
  const int proto_index_;
  const std::vector<int> used_vars_;
};

// Exact duplicate count violation for `kAllDiff`.
class AllDiffGlobal final : public ResidualEvaluator::ResidualGlobal {
 public:
  AllDiffGlobal(const CpModelProto& model, int proto_index)
      : ct_(model.constraints(proto_index)),
        proto_index_(proto_index),
        used_vars_(CollectAllUsedVars(model, ct_)) {}

  int proto_index() const override { return proto_index_; }
  absl::Span<const int> UsedVars() const override { return used_vars_; }

  int64_t Evaluate(absl::Span<const int64_t> values) const override {
    if (!EnforcementsHold(ct_, values)) return 0;
    scratch_.clear();
    scratch_.reserve(ct_.all_diff().exprs_size());
    for (const LinearExpressionProto& expr : ct_.all_diff().exprs()) {
      scratch_.push_back(EvalLinearExpr(expr, values));
    }
    absl::c_sort(scratch_);
    int64_t dups = 0;
    for (size_t i = 1; i < scratch_.size(); ++i) {
      if (scratch_[i] == scratch_[i - 1]) ++dups;
    }
    return dups;
  }

 private:
  const ConstraintProto& ct_;
  const int proto_index_;
  const std::vector<int> used_vars_;
  mutable std::vector<int64_t> scratch_;
};

// Exact overlap area violation for `kNoOverlap2D`.
class NoOverlap2dGlobal final : public ResidualEvaluator::ResidualGlobal {
 public:
  NoOverlap2dGlobal(const CpModelProto& model, int proto_index)
      : model_(model),
        ct_(model.constraints(proto_index)),
        proto_index_(proto_index),
        used_vars_(CollectAllUsedVars(model, ct_)) {}

  int proto_index() const override { return proto_index_; }
  absl::Span<const int> UsedVars() const override { return used_vars_; }

  int64_t Evaluate(absl::Span<const int64_t> values) const override {
    if (!EnforcementsHold(ct_, values)) return 0;
    const auto& no2d = ct_.no_overlap_2d();
    const int n = no2d.x_intervals_size();
    struct Box {
      int64_t x0, x1, y0, y1;
    };
    boxes_.clear();
    boxes_.reserve(n);
    for (int i = 0; i < n; ++i) {
      const ConstraintProto& xct = model_.constraints(no2d.x_intervals(i));
      const ConstraintProto& yct = model_.constraints(no2d.y_intervals(i));
      if (!EnforcementsHold(xct, values) || !EnforcementsHold(yct, values)) {
        continue;
      }
      const int64_t x0 = EvalLinearExpr(xct.interval().start(), values);
      const int64_t x1 = EvalLinearExpr(xct.interval().end(), values);
      const int64_t y0 = EvalLinearExpr(yct.interval().start(), values);
      const int64_t y1 = EvalLinearExpr(yct.interval().end(), values);
      if (x1 <= x0 || y1 <= y0) continue;
      boxes_.push_back({x0, x1, y0, y1});
    }
    int64_t total_overlap = 0;
    for (size_t i = 0; i < boxes_.size(); ++i) {
      for (size_t j = i + 1; j < boxes_.size(); ++j) {
        const int64_t ox = std::min(boxes_[i].x1, boxes_[j].x1) -
                           std::max(boxes_[i].x0, boxes_[j].x0);
        if (ox <= 0) continue;
        const int64_t oy = std::min(boxes_[i].y1, boxes_[j].y1) -
                           std::max(boxes_[i].y0, boxes_[j].y0);
        if (oy <= 0) continue;
        int64_t area = 0;
        if (MulIntoOverflow(ox, oy, &area) ||
            AddIntoOverflow(area, &total_overlap)) {
          return kint64max / 4;
        }
      }
    }
    return total_overlap;
  }

 private:
  struct Box {
    int64_t x0, x1, y0, y1;
  };
  const CpModelProto& model_;
  const ConstraintProto& ct_;
  const int proto_index_;
  const std::vector<int> used_vars_;
  mutable std::vector<Box> boxes_;
};

// Sound generic fallback (0 if feasible, 1 if violated) for any remaining
// constraint type using CP-SAT's `ConstraintIsFeasible()`.
class GenericFallbackGlobal final : public ResidualEvaluator::ResidualGlobal {
 public:
  GenericFallbackGlobal(const CpModelProto& model, int proto_index)
      : model_(model),
        ct_(model.constraints(proto_index)),
        proto_index_(proto_index),
        used_vars_(CollectAllUsedVars(model, ct_)) {}

  int proto_index() const override { return proto_index_; }
  absl::Span<const int> UsedVars() const override { return used_vars_; }

  int64_t Evaluate(absl::Span<const int64_t> values) const override {
    return ConstraintIsFeasible(model_, ct_, values) ? 0 : 1;
  }

 private:
  const CpModelProto& model_;
  const ConstraintProto& ct_;
  const int proto_index_;
  const std::vector<int> used_vars_;
};

}  // namespace

int64_t ResidualEvaluator::RowViolation(int64_t activity, int num_false_enf,
                                        const Domain& rhs) {
  if (num_false_enf > 0) return 0;
  return rhs.Distance(activity);
}

void ResidualEvaluator::AddLinearRow(int proto_index, std::vector<int> vars,
                                     std::vector<int64_t> coeffs,
                                     std::vector<int> enforcements,
                                     Domain rhs) {
  LinearRow row;
  row.proto_index = proto_index;
  row.vars = std::move(vars);
  row.coeffs = std::move(coeffs);
  row.enforcement_literals = std::move(enforcements);
  row.rhs = std::move(rhs);
  linear_rows_.push_back(std::move(row));
}

void ResidualEvaluator::Build(const CpModelProto& model,
                              const std::vector<bool>& is_residual,
                              absl::Span<const int64_t> residual_obj_coeffs) {
  model_ = &model;
  num_vars_ = model.variables_size();
  const int num_cts = model.constraints_size();
  DCHECK_EQ(static_cast<int>(is_residual.size()), num_cts);

  linear_rows_.clear();
  globals_.clear();
  var_domains_.resize(num_vars_);
  for (int v = 0; v < num_vars_; ++v) {
    var_domains_[v] = ReadDomainFromProto(model.variables(v));
  }

  has_residual_obj_ = false;
  residual_obj_coeffs_.assign(num_vars_, 0);
  if (!residual_obj_coeffs.empty()) {
    DCHECK_EQ(static_cast<int>(residual_obj_coeffs.size()), num_vars_);
    for (int v = 0; v < num_vars_; ++v) {
      residual_obj_coeffs_[v] = residual_obj_coeffs[v];
      if (residual_obj_coeffs[v] != 0) has_residual_obj_ = true;
    }
  }

  auto build_bool_sum_row = [&](int c, absl::Span<const int> lits,
                                const std::vector<int>& enfs, int64_t lb,
                                int64_t ub) {
    std::vector<int> vars;
    std::vector<int64_t> coeffs;
    vars.reserve(lits.size());
    coeffs.reserve(lits.size());
    int64_t offset = 0;
    for (const int lit : lits) {
      if (RefIsPositive(lit)) {
        vars.push_back(lit);
        coeffs.push_back(1);
      } else {
        vars.push_back(NegatedRef(lit));
        coeffs.push_back(-1);
        ++offset;
      }
    }
    const int64_t adj_lb = (lb == kint64min) ? kint64min : lb - offset;
    const int64_t adj_ub = (ub == kint64max) ? kint64max : ub - offset;
    AddLinearRow(c, std::move(vars), std::move(coeffs), enfs,
                 Domain(adj_lb, adj_ub));
  };

  for (int c = 0; c < num_cts; ++c) {
    if (!is_residual[c]) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) continue;

    std::vector<int> enfs(ct.enforcement_literal().begin(),
                          ct.enforcement_literal().end());

    switch (ct.constraint_case()) {
      case ConstraintProto::kLinear: {
        const LinearConstraintProto& lin = ct.linear();
        std::vector<int> vars(lin.vars().begin(), lin.vars().end());
        std::vector<int64_t> coeffs(lin.coeffs().begin(), lin.coeffs().end());
        AddLinearRow(c, std::move(vars), std::move(coeffs), std::move(enfs),
                     ReadDomainFromProto(lin));
        break;
      }
      case ConstraintProto::kBoolOr: {
        build_bool_sum_row(c, ct.bool_or().literals(), enfs, 1, kint64max);
        break;
      }
      case ConstraintProto::kBoolAnd: {
        const auto& lits = ct.bool_and().literals();
        build_bool_sum_row(c, lits, enfs, lits.size(), kint64max);
        break;
      }
      case ConstraintProto::kAtMostOne: {
        build_bool_sum_row(c, ct.at_most_one().literals(), enfs, kint64min, 1);
        break;
      }
      case ConstraintProto::kExactlyOne: {
        build_bool_sum_row(c, ct.exactly_one().literals(), enfs, 1, 1);
        break;
      }
      case ConstraintProto::kLinMax: {
        globals_.push_back(std::make_unique<LinMaxGlobal>(model, c));
        break;
      }
      case ConstraintProto::kAllDiff: {
        globals_.push_back(std::make_unique<AllDiffGlobal>(model, c));
        break;
      }
      case ConstraintProto::kNoOverlap2D: {
        globals_.push_back(std::make_unique<NoOverlap2dGlobal>(model, c));
        break;
      }
      default: {
        globals_.push_back(std::make_unique<GenericFallbackGlobal>(model, c));
        break;
      }
    }
  }

  // Build CSC incidence tables for linear rows and globals.
  CompactVectorVectorBuilder<int, VarRowEntry> row_builder;
  for (int r = 0; r < static_cast<int>(linear_rows_.size()); ++r) {
    const LinearRow& row = linear_rows_[r];
    absl::flat_hash_map<int, VarRowEntry> merged;
    merged.reserve(row.vars.size() + row.enforcement_literals.size());
    for (size_t i = 0; i < row.vars.size(); ++i) {
      auto& e = merged[row.vars[i]];
      e.row = r;
      e.coeff += row.coeffs[i];
    }
    for (const int lit : row.enforcement_literals) {
      const int v = PositiveRef(lit);
      auto& e = merged[v];
      e.row = r;
      e.enf_sign = RefIsPositive(lit) ? 1 : -1;
    }
    for (const auto& [v, entry] : merged) {
      row_builder.Add(v, entry);
    }
  }
  var_to_rows_.ResetFromBuilder(row_builder, num_vars_);

  CompactVectorVectorBuilder<int> global_builder;
  for (int g = 0; g < static_cast<int>(globals_.size()); ++g) {
    for (const int v : globals_[g]->UsedVars()) {
      global_builder.Add(v, g);
    }
  }
  var_to_globals_.ResetFromBuilder(global_builder, num_vars_);

  num_compiled_ = static_cast<int>(linear_rows_.size() + globals_.size());
  values_.assign(num_vars_, 0);
  scratch_values_.assign(num_vars_, 0);
  violations_.assign(num_compiled_, 0);
  weights_.assign(num_compiled_, 1.0);
  violated_constraints_.clear();
  pos_in_violated_.assign(num_compiled_, -1);
  total_violation_ = 0;
  weighted_violation_ = 0.0;
  residual_objective_ = 0;

  trial_epoch_ = 0;
  var_epoch_.assign(num_vars_, 0);
  var_delta_pos_.assign(num_vars_, -1);
  row_epoch_.assign(linear_rows_.size(), 0);
  row_cand_activity_.assign(linear_rows_.size(), 0);
  row_cand_false_enf_.assign(linear_rows_.size(), 0);
  touched_rows_.reserve(linear_rows_.size());
  global_epoch_.assign(globals_.size(), 0);
  touched_globals_.reserve(globals_.size());
}

void ResidualEvaluator::UpdateViolatedSet(int c, int64_t old_viol,
                                          int64_t new_viol) {
  if (old_viol == 0 && new_viol > 0) {
    pos_in_violated_[c] = static_cast<int>(violated_constraints_.size());
    violated_constraints_.push_back(c);
  } else if (old_viol > 0 && new_viol == 0) {
    const int pos = pos_in_violated_[c];
    const int last = violated_constraints_.back();
    violated_constraints_[pos] = last;
    pos_in_violated_[last] = pos;
    violated_constraints_.pop_back();
    pos_in_violated_[c] = -1;
  }
}

void ResidualEvaluator::LoadAssignment(absl::Span<const int64_t> values) {
  DCHECK_EQ(static_cast<int>(values.size()), num_vars_);
  values_.assign(values.begin(), values.end());
  scratch_values_.assign(values.begin(), values.end());
  violated_constraints_.clear();
  absl::c_fill(pos_in_violated_, -1);
  total_violation_ = 0;
  weighted_violation_ = 0.0;
  residual_objective_ = 0;

  if (has_residual_obj_) {
    for (int v = 0; v < num_vars_; ++v) {
      residual_objective_ += residual_obj_coeffs_[v] * values_[v];
    }
  }

  for (int r = 0; r < static_cast<int>(linear_rows_.size()); ++r) {
    LinearRow& row = linear_rows_[r];
    int64_t act = 0;
    for (size_t i = 0; i < row.vars.size(); ++i) {
      act += row.coeffs[i] * values_[row.vars[i]];
    }
    int false_enf = 0;
    for (const int lit : row.enforcement_literals) {
      if (!LiteralIsTrue(lit, values_)) ++false_enf;
    }
    row.activity = act;
    row.num_false_enforcements = false_enf;
    const int64_t v = RowViolation(act, false_enf, row.rhs);
    violations_[r] = v;
    total_violation_ += v;
    weighted_violation_ += weights_[r] * static_cast<double>(v);
    UpdateViolatedSet(r, 0, v);
  }

  const int row_offset = static_cast<int>(linear_rows_.size());
  for (int g = 0; g < static_cast<int>(globals_.size()); ++g) {
    const int c = row_offset + g;
    const int64_t v = globals_[g]->Evaluate(values_);
    violations_[c] = v;
    total_violation_ += v;
    weighted_violation_ += weights_[c] * static_cast<double>(v);
    UpdateViolatedSet(c, 0, v);
  }
}

ResidualEvaluation ResidualEvaluator::EvaluateDeltas(
    absl::Span<const VarDelta> deltas) const {
  if (empty() || deltas.empty()) return {};

  ++trial_epoch_;
  if (trial_epoch_ == 0) {
    absl::c_fill(var_epoch_, 0);
    absl::c_fill(row_epoch_, 0);
    absl::c_fill(global_epoch_, 0);
    trial_epoch_ = 1;
  }

  // Deduplicate deltas (last-write-wins) and validate variable domains.
  clean_deltas_.clear();
  for (const VarDelta& d : deltas) {
    DCHECK_GE(d.var, 0);
    DCHECK_LT(d.var, num_vars_);
    if (!var_domains_[d.var].Contains(d.new_value)) {
      return {.domains_valid = false};
    }
    if (var_epoch_[d.var] != trial_epoch_) {
      var_epoch_[d.var] = trial_epoch_;
      var_delta_pos_[d.var] = static_cast<int>(clean_deltas_.size());
      clean_deltas_.push_back(d);
    } else {
      clean_deltas_[var_delta_pos_[d.var]].new_value = d.new_value;
    }
  }

  ResidualEvaluation res;
  touched_rows_.clear();
  touched_globals_.clear();

  for (const VarDelta& d : clean_deltas_) {
    const int64_t old_val = values_[d.var];
    const int64_t diff = d.new_value - old_val;
    if (diff == 0) continue;

    if (has_residual_obj_) {
      res.residual_obj_delta += residual_obj_coeffs_[d.var] * diff;
    }

    for (const VarRowEntry& entry : var_to_rows_[d.var]) {
      const int r = entry.row;
      if (row_epoch_[r] != trial_epoch_) {
        row_epoch_[r] = trial_epoch_;
        row_cand_activity_[r] = linear_rows_[r].activity;
        row_cand_false_enf_[r] = linear_rows_[r].num_false_enforcements;
        touched_rows_.push_back(r);
      }
      if (entry.coeff != 0) {
        row_cand_activity_[r] += entry.coeff * diff;
      }
      if (entry.enf_sign != 0) {
        const bool old_true =
            (entry.enf_sign > 0) ? (old_val != 0) : (old_val == 0);
        const bool new_true =
            (entry.enf_sign > 0) ? (d.new_value != 0) : (d.new_value == 0);
        if (old_true && !new_true) ++row_cand_false_enf_[r];
        if (!old_true && new_true) --row_cand_false_enf_[r];
      }
    }

    for (const int g : var_to_globals_[d.var]) {
      if (global_epoch_[g] != trial_epoch_) {
        global_epoch_[g] = trial_epoch_;
        touched_globals_.push_back(g);
      }
    }
  }

  for (const int r : touched_rows_) {
    const int64_t new_v = RowViolation(
        row_cand_activity_[r], row_cand_false_enf_[r], linear_rows_[r].rhs);
    const int64_t dv = new_v - violations_[r];
    res.violation_delta += dv;
    res.weighted_violation_delta += weights_[r] * static_cast<double>(dv);
  }

  if (!touched_globals_.empty()) {
    saved_old_vals_.clear();
    for (const VarDelta& d : clean_deltas_) {
      saved_old_vals_.push_back({d.var, scratch_values_[d.var]});
      scratch_values_[d.var] = d.new_value;
    }
    const int row_offset = static_cast<int>(linear_rows_.size());
    for (const int g : touched_globals_) {
      const int c = row_offset + g;
      const int64_t new_v = globals_[g]->Evaluate(scratch_values_);
      const int64_t dv = new_v - violations_[c];
      res.violation_delta += dv;
      res.weighted_violation_delta += weights_[c] * static_cast<double>(dv);
    }
    for (const auto& [v, old_val] : saved_old_vals_) {
      scratch_values_[v] = old_val;
    }
  }

  return res;
}

void ResidualEvaluator::CommitDeltas(absl::Span<const VarDelta> deltas) {
  if (empty() || deltas.empty()) return;

  ++trial_epoch_;
  if (trial_epoch_ == 0) {
    absl::c_fill(var_epoch_, 0);
    absl::c_fill(row_epoch_, 0);
    absl::c_fill(global_epoch_, 0);
    trial_epoch_ = 1;
  }

  clean_deltas_.clear();
  for (const VarDelta& d : deltas) {
    DCHECK_GE(d.var, 0);
    DCHECK_LT(d.var, num_vars_);
    if (var_epoch_[d.var] != trial_epoch_) {
      var_epoch_[d.var] = trial_epoch_;
      var_delta_pos_[d.var] = static_cast<int>(clean_deltas_.size());
      clean_deltas_.push_back(d);
    } else {
      clean_deltas_[var_delta_pos_[d.var]].new_value = d.new_value;
    }
  }

  touched_rows_.clear();
  touched_globals_.clear();

  for (const VarDelta& d : clean_deltas_) {
    const int64_t old_val = values_[d.var];
    const int64_t diff = d.new_value - old_val;
    if (diff == 0) continue;

    values_[d.var] = d.new_value;
    scratch_values_[d.var] = d.new_value;
    if (has_residual_obj_) {
      residual_objective_ += residual_obj_coeffs_[d.var] * diff;
    }

    for (const VarRowEntry& entry : var_to_rows_[d.var]) {
      const int r = entry.row;
      if (row_epoch_[r] != trial_epoch_) {
        row_epoch_[r] = trial_epoch_;
        touched_rows_.push_back(r);
      }
      if (entry.coeff != 0) {
        linear_rows_[r].activity += entry.coeff * diff;
      }
      if (entry.enf_sign != 0) {
        const bool old_true =
            (entry.enf_sign > 0) ? (old_val != 0) : (old_val == 0);
        const bool new_true =
            (entry.enf_sign > 0) ? (d.new_value != 0) : (d.new_value == 0);
        if (old_true && !new_true) ++linear_rows_[r].num_false_enforcements;
        if (!old_true && new_true) --linear_rows_[r].num_false_enforcements;
      }
    }

    for (const int g : var_to_globals_[d.var]) {
      if (global_epoch_[g] != trial_epoch_) {
        global_epoch_[g] = trial_epoch_;
        touched_globals_.push_back(g);
      }
    }
  }

  for (const int r : touched_rows_) {
    const int64_t old_v = violations_[r];
    const int64_t new_v = RowViolation(linear_rows_[r].activity,
                                       linear_rows_[r].num_false_enforcements,
                                       linear_rows_[r].rhs);
    violations_[r] = new_v;
    total_violation_ += (new_v - old_v);
    weighted_violation_ += weights_[r] * static_cast<double>(new_v - old_v);
    UpdateViolatedSet(r, old_v, new_v);
  }

  const int row_offset = static_cast<int>(linear_rows_.size());
  for (const int g : touched_globals_) {
    const int c = row_offset + g;
    const int64_t old_v = violations_[c];
    const int64_t new_v = globals_[g]->Evaluate(values_);
    violations_[c] = new_v;
    total_violation_ += (new_v - old_v);
    weighted_violation_ += weights_[c] * static_cast<double>(new_v - old_v);
    UpdateViolatedSet(c, old_v, new_v);
  }
}

void ResidualEvaluator::BumpViolatedWeights(double factor) {
  for (const int c : violated_constraints_) {
    const double old_w = weights_[c];
    weights_[c] = old_w * factor;
    weighted_violation_ +=
        (weights_[c] - old_w) * static_cast<double>(violations_[c]);
  }
}

void ResidualEvaluator::DecayAllWeights(double factor, double min_weight) {
  double new_weighted = 0.0;
  for (int c = 0; c < num_compiled_; ++c) {
    weights_[c] = std::max(min_weight, weights_[c] * factor);
    new_weighted += weights_[c] * static_cast<double>(violations_[c]);
  }
  weighted_violation_ = new_weighted;
}

void ResidualEvaluator::ResetWeights(double weight) {
  absl::c_fill(weights_, weight);
  weighted_violation_ = weight * static_cast<double>(total_violation_);
}

std::string ResidualEvaluator::VerifyIncrementalState() const {
  int64_t ref_total = 0;
  double ref_weighted = 0.0;
  for (int r = 0; r < static_cast<int>(linear_rows_.size()); ++r) {
    const LinearRow& row = linear_rows_[r];
    int64_t act = 0;
    for (size_t i = 0; i < row.vars.size(); ++i) {
      act += row.coeffs[i] * values_[row.vars[i]];
    }
    int false_enf = 0;
    for (const int lit : row.enforcement_literals) {
      if (!LiteralIsTrue(lit, values_)) ++false_enf;
    }
    if (act != row.activity) {
      return absl::StrCat("Row ", r, " activity mismatch: got ", row.activity,
                          " expected ", act);
    }
    if (false_enf != row.num_false_enforcements) {
      return absl::StrCat("Row ", r, " false_enf mismatch.");
    }
    const int64_t v = RowViolation(act, false_enf, row.rhs);
    if (v != violations_[r]) {
      return absl::StrCat("Row ", r, " violation mismatch.");
    }
    ref_total += v;
    ref_weighted += weights_[r] * static_cast<double>(v);
  }
  const int row_offset = static_cast<int>(linear_rows_.size());
  for (int g = 0; g < static_cast<int>(globals_.size()); ++g) {
    const int c = row_offset + g;
    const int64_t v = globals_[g]->Evaluate(values_);
    if (v != violations_[c]) {
      return absl::StrCat("Global ", g, " violation mismatch.");
    }
    ref_total += v;
    ref_weighted += weights_[c] * static_cast<double>(v);
  }
  if (ref_total != total_violation_) {
    return absl::StrCat("Total violation mismatch: got ", total_violation_,
                        " expected ", ref_total);
  }
  if (std::abs(ref_weighted - weighted_violation_) >
      1e-6 * (1.0 + ref_weighted)) {
    return "Weighted violation mismatch.";
  }
  return "";
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
