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

#include "ortools/sat/ls/functional_dag.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

bool EvalLinearExprChecked(const FunctionalDef& def, int expr_idx,
                           absl::Span<const int64_t> values, int64_t* out_val) {
  int64_t acc = def.expr_consts[expr_idx];
  const int begin = def.expr_offsets[expr_idx];
  const int end = def.expr_offsets[expr_idx + 1];
  for (int i = begin; i < end; ++i) {
    int64_t prod = 0;
    if (MulIntoOverflow(def.coeffs[i], values[def.vars[i]], &prod)) {
      return false;
    }
    if (AddIntoOverflow(prod, &acc)) return false;
  }
  *out_val = acc;
  return true;
}

void FinalizeInputVars(FunctionalDef* def) {
  def->input_vars = def->vars;
  absl::c_sort(def->input_vars);
  def->input_vars.erase(
      std::unique(def->input_vars.begin(), def->input_vars.end()),
      def->input_vars.end());
}

// Appends a LinearExpressionProto into `def`'s flat expression arrays.
void AppendLinearExpr(const LinearExpressionProto& expr, FunctionalDef* def) {
  if (def->expr_offsets.empty()) def->expr_offsets.push_back(0);
  def->expr_consts.push_back(expr.offset());
  for (int i = 0; i < expr.vars_size(); ++i) {
    DCHECK(RefIsPositive(expr.vars(i)));
    def->vars.push_back(expr.vars(i));
    def->coeffs.push_back(expr.coeffs(i));
  }
  def->expr_offsets.push_back(static_cast<int>(def->vars.size()));
}

// Extracts single-variable target `var` when `expr == coeff * var + offset`
// with `|coeff| == 1` and `offset == 0`.
int SimpleTargetVar(const LinearExpressionProto& expr) {
  if (expr.vars_size() != 1) return -1;
  if (expr.coeffs(0) != 1 || expr.offset() != 0) return -1;
  DCHECK(RefIsPositive(expr.vars(0)));
  return expr.vars(0);
}

// Checks whether two LinearConstraintProtos have identical `(vars, coeffs)`
// terms up to order (canonical CP-SAT linear rows are already sorted by var,
// but we handle arbitrary order defensively without sorting).
bool SameLinearTerms(const LinearConstraintProto& a,
                     const LinearConstraintProto& b) {
  if (a.vars_size() != b.vars_size()) return false;
  for (int i = 0; i < a.vars_size(); ++i) {
    if (a.vars(i) != b.vars(i) || a.coeffs(i) != b.coeffs(i)) return false;
  }
  return true;
}

bool NegatedLinearTerms(const LinearConstraintProto& a,
                        const LinearConstraintProto& b) {
  if (a.vars_size() != b.vars_size()) return false;
  for (int i = 0; i < a.vars_size(); ++i) {
    if (a.vars(i) != b.vars(i) || a.coeffs(i) != -b.coeffs(i)) return false;
  }
  return true;
}

bool ComputeLinearActivityBounds(const LinearConstraintProto& lin,
                                 absl::Span<const Domain> var_domains,
                                 int64_t* min_act, int64_t* max_act) {
  int64_t lo_sum = 0;
  int64_t hi_sum = 0;
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int v = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    int64_t lo = 0;
    int64_t hi = 0;
    if (coeff > 0) {
      if (MulIntoOverflow(coeff, var_domains[v].Min(), &lo) ||
          MulIntoOverflow(coeff, var_domains[v].Max(), &hi)) {
        return false;
      }
    } else {
      if (MulIntoOverflow(coeff, var_domains[v].Max(), &lo) ||
          MulIntoOverflow(coeff, var_domains[v].Min(), &hi)) {
        return false;
      }
    }
    if (AddIntoOverflow(lo, &lo_sum) || AddIntoOverflow(hi, &hi_sum)) {
      return false;
    }
  }
  *min_act = lo_sum;
  *max_act = hi_sum;
  return true;
}

}  // namespace

void FunctionalDag::Build(const CpModelProto& model,
                          const std::vector<bool>& forbidden_targets,
                          const std::vector<bool>& skip_constraints,
                          bool allow_gap_reified_bools) {
  num_vars_ = model.variables_size();
  const int num_cts = model.constraints_size();
  DCHECK_EQ(static_cast<int>(forbidden_targets.size()), num_vars_);
  DCHECK_EQ(static_cast<int>(skip_constraints.size()), num_cts);

  defs_.clear();
  var_to_def_.assign(num_vars_, -1);
  consumed_constraints_.assign(num_cts, false);
  var_domains_.resize(num_vars_);
  std::vector<bool> is_fixed(num_vars_, false);
  std::vector<bool> is_bool(num_vars_, false);
  for (int v = 0; v < num_vars_; ++v) {
    var_domains_[v] = ReadDomainFromProto(model.variables(v));
    is_fixed[v] = var_domains_[v].IsFixed();
    is_bool[v] = var_domains_[v].Min() >= 0 && var_domains_[v].Max() <= 1;
  }

  std::vector<int64_t> obj_coeffs(num_vars_, 0);
  if (model.has_objective()) {
    for (int i = 0; i < model.objective().vars_size(); ++i) {
      const int v = model.objective().vars(i);
      DCHECK(RefIsPositive(v));
      obj_coeffs[v] += model.objective().coeffs(i);
    }
  }

  // Count how many non-skipped constraints reference each variable (for
  // degree-2 reified booleans and lower-bounded objective aux variables).
  std::vector<int> var_ct_count(num_vars_, 0);
  std::vector<int> var_first_ct(num_vars_, -1);
  std::vector<int> var_second_ct(num_vars_, -1);
  auto record_var_ct = [&](int v, int c) {
    if (var_ct_count[v] == 0) {
      var_first_ct[v] = c;
    } else if (var_ct_count[v] == 1 && var_first_ct[v] != c) {
      var_second_ct[v] = c;
    } else if (var_first_ct[v] == c || var_second_ct[v] == c) {
      return;
    }
    ++var_ct_count[v];
  };
  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) continue;
    for (const int lit : ct.enforcement_literal()) {
      record_var_ct(PositiveRef(lit), c);
    }
    for (const int v : UsedVariables(ct)) {
      DCHECK(RefIsPositive(v));
      record_var_ct(v, c);
    }
  }

  auto can_target = [&](int v) -> bool {
    return v >= 0 && v < num_vars_ && !is_fixed[v] && !forbidden_targets[v];
  };

  // Candidate functional definitions collected in priority order (explicit
  // globals & reified booleans first, then lower-bounded objective aux vars,
  // then unit-coeff linear equalities).
  std::vector<FunctionalDef> candidates;

  // 1. Explicit functional globals: kLinMax, kIntProd, kIntDiv, kIntMod.
  for (int c = 0; c < num_cts; ++c) {
    if (skip_constraints[c]) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (HasEnforcementLiteral(ct)) continue;

    switch (ct.constraint_case()) {
      case ConstraintProto::kLinMax: {
        const LinearExpressionProto& tgt = ct.lin_max().target();
        if (tgt.vars_size() != 1 || std::abs(tgt.coeffs(0)) != 1) break;
        const int target = tgt.vars(0);
        DCHECK(RefIsPositive(target));
        if (!can_target(target)) break;
        FunctionalDef def;
        def.target_var = target;
        def.constraint_index = c;
        def.kind = FunctionalDef::Kind::kLinMax;
        def.target_coeff = tgt.coeffs(0);
        def.const_rhs = tgt.offset();
        bool self_ref = false;
        for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
          AppendLinearExpr(expr, &def);
          for (const int v : expr.vars()) {
            if (v == target) self_ref = true;
          }
        }
        if (self_ref || def.expr_consts.empty()) break;
        FinalizeInputVars(&def);
        candidates.push_back(std::move(def));
        break;
      }
      case ConstraintProto::kIntProd: {
        const int target = SimpleTargetVar(ct.int_prod().target());
        if (!can_target(target)) break;
        FunctionalDef def;
        def.target_var = target;
        def.constraint_index = c;
        def.kind = FunctionalDef::Kind::kIntProd;
        bool self_ref = false;
        for (const LinearExpressionProto& expr : ct.int_prod().exprs()) {
          AppendLinearExpr(expr, &def);
          for (const int v : expr.vars()) {
            if (v == target) self_ref = true;
          }
        }
        if (self_ref || def.expr_consts.empty()) break;
        FinalizeInputVars(&def);
        candidates.push_back(std::move(def));
        break;
      }
      case ConstraintProto::kIntDiv: {
        const int target = SimpleTargetVar(ct.int_div().target());
        if (!can_target(target) || ct.int_div().exprs_size() != 2) break;
        FunctionalDef def;
        def.target_var = target;
        def.constraint_index = c;
        def.kind = FunctionalDef::Kind::kIntDiv;
        bool self_ref = false;
        for (const LinearExpressionProto& expr : ct.int_div().exprs()) {
          AppendLinearExpr(expr, &def);
          for (const int v : expr.vars()) {
            if (v == target) self_ref = true;
          }
        }
        if (self_ref) break;
        FinalizeInputVars(&def);
        candidates.push_back(std::move(def));
        break;
      }
      case ConstraintProto::kIntMod: {
        const int target = SimpleTargetVar(ct.int_mod().target());
        if (!can_target(target) || ct.int_mod().exprs_size() != 2) break;
        FunctionalDef def;
        def.target_var = target;
        def.constraint_index = c;
        def.kind = FunctionalDef::Kind::kIntMod;
        bool self_ref = false;
        for (const LinearExpressionProto& expr : ct.int_mod().exprs()) {
          AppendLinearExpr(expr, &def);
          for (const int v : expr.vars()) {
            if (v == target) self_ref = true;
          }
        }
        if (self_ref) break;
        FinalizeInputVars(&def);
        candidates.push_back(std::move(def));
        break;
      }
      default:
        break;
    }
  }

  // 2. Full / disjunctive-partitioned reified linear booleans:
  //    degree-2, zero-objective boolean `b` appearing ONLY as the sole
  //    enforcement literal of two linear constraints `{+b => lin in D1,
  //    ~b => lin in D2}`.
  for (int b = 0; b < num_vars_; ++b) {
    if (!is_bool[b] || !can_target(b) || obj_coeffs[b] != 0) continue;
    if (var_ct_count[b] != 2) continue;
    const int c1 = var_first_ct[b];
    const int c2 = var_second_ct[b];
    if (c1 < 0 || c2 < 0 || skip_constraints[c1] || skip_constraints[c2]) {
      continue;
    }
    const ConstraintProto& ct1 = model.constraints(c1);
    const ConstraintProto& ct2 = model.constraints(c2);
    if (ct1.constraint_case() != ConstraintProto::kLinear ||
        ct2.constraint_case() != ConstraintProto::kLinear) {
      continue;
    }
    if (ct1.enforcement_literal_size() != 1 ||
        ct2.enforcement_literal_size() != 1) {
      continue;
    }
    const int lit1 = ct1.enforcement_literal(0);
    const int lit2 = ct2.enforcement_literal(0);
    if (lit1 != NegatedRef(lit2)) continue;

    // Ensure `b` does not appear inside the linear terms themselves.
    bool self_ref = false;
    for (const int v : ct1.linear().vars()) {
      if (v == b) self_ref = true;
    }
    for (const int v : ct2.linear().vars()) {
      if (v == b) self_ref = true;
    }
    if (self_ref) continue;

    const int pos_ct = RefIsPositive(lit1) ? c1 : c2;
    const int neg_ct = RefIsPositive(lit1) ? c2 : c1;
    const LinearConstraintProto& pos_lin = model.constraints(pos_ct).linear();
    const LinearConstraintProto& neg_lin = model.constraints(neg_ct).linear();
    Domain d_pos = ReadDomainFromProto(pos_lin);
    Domain d_neg = ReadDomainFromProto(neg_lin);

    if (SameLinearTerms(pos_lin, neg_lin)) {
      // Both rows use the same linear expression.
    } else if (NegatedLinearTerms(pos_lin, neg_lin)) {
      d_neg = d_neg.Negation();
    } else {
      continue;
    }

    // Check disjointness and coverage (or gap allowance).
    const Domain inter = d_pos.IntersectionWith(d_neg);
    if (!inter.IsEmpty()) continue;
    if (!allow_gap_reified_bools) {
      // Verify `d_pos U d_neg` covers all reachable activities `[min_a,
      // max_a]`.
      int64_t min_a = 0;
      int64_t max_a = 0;
      bool overflow = false;
      for (int i = 0; i < pos_lin.vars_size(); ++i) {
        const int v = pos_lin.vars(i);
        const int64_t coeff = pos_lin.coeffs(i);
        int64_t lo = 0;
        int64_t hi = 0;
        if (coeff > 0) {
          if (MulIntoOverflow(coeff, var_domains_[v].Min(), &lo) ||
              MulIntoOverflow(coeff, var_domains_[v].Max(), &hi)) {
            overflow = true;
            break;
          }
        } else {
          if (MulIntoOverflow(coeff, var_domains_[v].Max(), &lo) ||
              MulIntoOverflow(coeff, var_domains_[v].Min(), &hi)) {
            overflow = true;
            break;
          }
        }
        if (AddIntoOverflow(lo, &min_a) || AddIntoOverflow(hi, &max_a)) {
          overflow = true;
          break;
        }
      }
      if (overflow) continue;
      const Domain covered = d_pos.UnionWith(d_neg);
      if (!Domain(min_a, max_a).IsIncludedIn(covered)) continue;
    }

    FunctionalDef def;
    def.target_var = b;
    def.constraint_index = pos_ct;
    def.extra_constraint_indices.push_back(neg_ct);
    def.kind = FunctionalDef::Kind::kReifiedLinear;
    def.target_coeff = 1;
    def.target_domain = std::move(d_pos);
    def.expr_offsets = {0, pos_lin.vars_size()};
    def.expr_consts = {0};
    for (int i = 0; i < pos_lin.vars_size(); ++i) {
      def.vars.push_back(pos_lin.vars(i));
      def.coeffs.push_back(pos_lin.coeffs(i));
    }
    FinalizeInputVars(&def);
    candidates.push_back(std::move(def));
  }

  // 3. Lower-bounded piecewise-max objective auxiliary variables:
  //    `t` has `obj_coeffs[t] > 0`, `var_domains_[t]` is a single interval
  //    `[min_val, max_val]`, and EVERY constraint referencing `t` is an
  //    unenforced linear inequality lower-bounding `t`:
  //      c_t * t + sum c_i x_i >= lb (with c_t == 1)  or
  //      -t + sum c_i x_i <= ub (equivalent to t >= sum c_i x_i - ub).
  std::vector<std::vector<int>> obj_var_cts(num_vars_);
  std::vector<bool> obj_var_eligible(num_vars_, false);
  for (int v = 0; v < num_vars_; ++v) {
    if (can_target(v) && obj_coeffs[v] > 0 && var_ct_count[v] > 0 &&
        var_domains_[v].NumIntervals() == 1) {
      obj_var_eligible[v] = true;
    }
  }
  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) continue;
    for (const int lit : ct.enforcement_literal()) {
      obj_var_eligible[PositiveRef(lit)] = false;
    }
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        HasEnforcementLiteral(ct) || skip_constraints[c]) {
      for (const int v : UsedVariables(ct)) {
        obj_var_eligible[v] = false;
      }
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    const Domain rhs = ReadDomainFromProto(lin);
    int64_t min_act = 0;
    int64_t max_act = 0;
    if (rhs.NumIntervals() != 1 ||
        !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
      for (const int v : lin.vars()) obj_var_eligible[v] = false;
      continue;
    }
    const bool has_lb = rhs.Min() > min_act;
    const bool has_ub = rhs.Max() < max_act;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = lin.vars(i);
      if (!obj_var_eligible[v]) continue;
      const int64_t coeff = lin.coeffs(i);
      const bool pure_lower_bound_on_v = (coeff == 1 && has_lb && !has_ub) ||
                                         (coeff == -1 && !has_lb && has_ub);
      if (!pure_lower_bound_on_v) {
        obj_var_eligible[v] = false;
      } else {
        obj_var_cts[v].push_back(c);
      }
    }
  }
  for (int v = 0; v < num_vars_; ++v) {
    if (!obj_var_eligible[v] || obj_var_cts[v].empty()) continue;
    FunctionalDef def;
    def.target_var = v;
    def.constraint_index = obj_var_cts[v][0];
    for (size_t k = 1; k < obj_var_cts[v].size(); ++k) {
      def.extra_constraint_indices.push_back(obj_var_cts[v][k]);
    }
    def.kind = FunctionalDef::Kind::kPiecewiseMinObj;
    def.min_val = var_domains_[v].Min();
    def.expr_offsets.push_back(0);
    for (const int c : obj_var_cts[v]) {
      const LinearConstraintProto& lin = model.constraints(c).linear();
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t c_v = 0;
      for (int i = 0; i < lin.vars_size(); ++i) {
        if (lin.vars(i) == v) {
          c_v = lin.coeffs(i);
          break;
        }
      }
      // If c_v == 1: v + sum c_i x_i >= lb  =>  v >= lb + sum (-c_i) x_i.
      // If c_v == -1: -v + sum c_i x_i <= ub => v >= -ub + sum c_i x_i.
      if (c_v == 1) {
        def.expr_consts.push_back(rhs.Min());
        for (int i = 0; i < lin.vars_size(); ++i) {
          if (lin.vars(i) == v) continue;
          def.vars.push_back(lin.vars(i));
          def.coeffs.push_back(-lin.coeffs(i));
        }
      } else {
        def.expr_consts.push_back(-rhs.Max());
        for (int i = 0; i < lin.vars_size(); ++i) {
          if (lin.vars(i) == v) continue;
          def.vars.push_back(lin.vars(i));
          def.coeffs.push_back(lin.coeffs(i));
        }
      }
      def.expr_offsets.push_back(static_cast<int>(def.vars.size()));
    }
    FinalizeInputVars(&def);
    candidates.push_back(std::move(def));
  }

  // 4. Unit-coefficient unenforced linear equalities:
  //    target_coeff * target + sum c_i x_i == rhs (|target_coeff| == 1).
  for (int c = 0; c < num_cts; ++c) {
    if (skip_constraints[c]) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        HasEnforcementLiteral(ct)) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() < 2) continue;
    const Domain rhs = ReadDomainFromProto(lin);
    if (!rhs.IsFixed()) continue;

    // Pick the lowest-degree eligible unit-coefficient variable in the row.
    int best_idx = -1;
    int best_deg = kint32max;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = lin.vars(i);
      const int64_t coeff = lin.coeffs(i);
      if (coeff != 1 && coeff != -1) continue;
      if (!can_target(v)) continue;
      if (var_ct_count[v] < best_deg) {
        best_deg = var_ct_count[v];
        best_idx = i;
      }
    }
    if (best_idx < 0) continue;

    FunctionalDef def;
    def.target_var = lin.vars(best_idx);
    def.constraint_index = c;
    def.kind = FunctionalDef::Kind::kLinearEq;
    def.const_rhs = rhs.FixedValue();
    def.target_coeff = lin.coeffs(best_idx);
    def.expr_offsets = {0, lin.vars_size() - 1};
    def.expr_consts = {0};
    for (int i = 0; i < lin.vars_size(); ++i) {
      if (i == best_idx) continue;
      def.vars.push_back(lin.vars(i));
      def.coeffs.push_back(lin.coeffs(i));
    }
    FinalizeInputVars(&def);
    candidates.push_back(std::move(def));
  }

  // Select at most one candidate per target variable and verify acyclicity via
  // incremental DFS (since candidate count is bounded by `num_vars_`).
  std::vector<int> cand_for_var(num_vars_, -1);
  std::vector<int> selected_cands;
  std::vector<bool> ct_taken(num_cts, false);
  std::vector<int> visit_stamp(num_vars_, 0);
  int cur_stamp = 0;
  std::vector<int> stack;

  auto creates_cycle = [&](int target, absl::Span<const int> inputs) -> bool {
    ++cur_stamp;
    stack.clear();
    for (const int u : inputs) {
      if (u == target) return true;
      if (cand_for_var[u] >= 0 && visit_stamp[u] != cur_stamp) {
        visit_stamp[u] = cur_stamp;
        stack.push_back(u);
      }
    }
    while (!stack.empty()) {
      const int u = stack.back();
      stack.pop_back();
      const FunctionalDef& d = candidates[cand_for_var[u]];
      for (const int in_v : d.input_vars) {
        if (in_v == target) return true;
        if (cand_for_var[in_v] >= 0 && visit_stamp[in_v] != cur_stamp) {
          visit_stamp[in_v] = cur_stamp;
          stack.push_back(in_v);
        }
      }
    }
    return false;
  };

  for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
    const FunctionalDef& c = candidates[i];
    if (cand_for_var[c.target_var] >= 0) continue;
    if (ct_taken[c.constraint_index]) continue;
    bool extra_conflict = false;
    for (const int ec : c.extra_constraint_indices) {
      if (ct_taken[ec]) {
        extra_conflict = true;
        break;
      }
    }
    if (extra_conflict) continue;
    if (creates_cycle(c.target_var, c.input_vars)) continue;

    cand_for_var[c.target_var] = i;
    ct_taken[c.constraint_index] = true;
    for (const int ec : c.extra_constraint_indices) ct_taken[ec] = true;
    selected_cands.push_back(i);
  }

  // Kahn topological sort over selected definitions.
  const int num_sel = static_cast<int>(selected_cands.size());
  std::vector<int> var_to_sel(num_vars_, -1);
  for (int s = 0; s < num_sel; ++s) {
    var_to_sel[candidates[selected_cands[s]].target_var] = s;
  }
  std::vector<int> in_deg(num_sel, 0);
  std::vector<std::vector<int>> sel_adj(num_sel);
  for (int s = 0; s < num_sel; ++s) {
    for (const int in_v : candidates[selected_cands[s]].input_vars) {
      const int dep_s = var_to_sel[in_v];
      if (dep_s >= 0) {
        sel_adj[dep_s].push_back(s);
        ++in_deg[s];
      }
    }
  }
  std::vector<int> order;
  order.reserve(num_sel);
  for (int s = 0; s < num_sel; ++s) {
    if (in_deg[s] == 0) order.push_back(s);
  }
  for (size_t head = 0; head < order.size(); ++head) {
    const int s = order[head];
    for (const int nxt : sel_adj[s]) {
      if (--in_deg[nxt] == 0) order.push_back(nxt);
    }
  }
  DCHECK_EQ(static_cast<int>(order.size()), num_sel);

  defs_.reserve(num_sel);
  CompactVectorVectorBuilder<int> dep_builder;
  for (const int s : order) {
    const int def_idx = static_cast<int>(defs_.size());
    defs_.push_back(std::move(candidates[selected_cands[s]]));
    const FunctionalDef& def = defs_.back();
    var_to_def_[def.target_var] = def_idx;
    consumed_constraints_[def.constraint_index] = true;
    for (const int ec : def.extra_constraint_indices) {
      consumed_constraints_[ec] = true;
    }
    for (const int in_v : def.input_vars) {
      dep_builder.Add(in_v, def_idx);
    }
  }
  var_to_dependents_.ResetFromBuilder(dep_builder, num_vars_);

  prop_epoch_ = 0;
  var_stamp_.assign(num_vars_, 0);
  var_scratch_.assign(num_vars_, 0);
  def_stamp_.assign(defs_.size(), 0);
  dirty_defs_.reserve(defs_.size());
}

bool FunctionalDag::EvaluateDef(int def_idx, absl::Span<const int64_t> values,
                                int64_t* out_value) const {
  const FunctionalDef& def = defs_[def_idx];
  switch (def.kind) {
    case FunctionalDef::Kind::kLinearEq: {
      int64_t sum = 0;
      if (!EvalLinearExprChecked(def, 0, values, &sum)) return false;
      int64_t diff = 0;
      if (SubIntoOverflow(def.const_rhs, sum, &diff)) return false;
      if (def.target_coeff == 1) {
        *out_value = diff;
      } else if (def.target_coeff == -1) {
        if (diff == kint64min) return false;
        *out_value = -diff;
      } else {
        if (diff % def.target_coeff != 0) return false;
        *out_value = diff / def.target_coeff;
      }
      return true;
    }
    case FunctionalDef::Kind::kLinMax: {
      const int num_exprs = static_cast<int>(def.expr_consts.size());
      int64_t best = kint64min;
      for (int j = 0; j < num_exprs; ++j) {
        int64_t v = 0;
        if (!EvalLinearExprChecked(def, j, values, &v)) return false;
        if (v > best) best = v;
      }
      int64_t shifted = 0;
      if (SubIntoOverflow(best, def.const_rhs, &shifted)) return false;
      if (def.target_coeff == -1) {
        if (shifted == kint64min) return false;
        *out_value = -shifted;
      } else {
        *out_value = shifted;
      }
      return true;
    }
    case FunctionalDef::Kind::kPiecewiseMinObj: {
      const int num_exprs = static_cast<int>(def.expr_consts.size());
      int64_t best = def.min_val;
      for (int j = 0; j < num_exprs; ++j) {
        int64_t v = 0;
        if (!EvalLinearExprChecked(def, j, values, &v)) return false;
        if (v > best) best = v;
      }
      *out_value = best;
      return true;
    }
    case FunctionalDef::Kind::kReifiedLinear: {
      int64_t act = 0;
      if (!EvalLinearExprChecked(def, 0, values, &act)) return false;
      const bool in_dom = def.target_domain.Contains(act);
      *out_value = (def.target_coeff > 0) ? (in_dom ? 1 : 0) : (in_dom ? 0 : 1);
      return true;
    }
    case FunctionalDef::Kind::kIntProd: {
      const int num_exprs = static_cast<int>(def.expr_consts.size());
      int64_t prod = 1;
      for (int j = 0; j < num_exprs; ++j) {
        int64_t v = 0;
        if (!EvalLinearExprChecked(def, j, values, &v)) return false;
        if (MulIntoOverflow(prod, v, &prod)) return false;
      }
      *out_value = prod;
      return true;
    }
    case FunctionalDef::Kind::kIntDiv: {
      int64_t num = 0;
      int64_t den = 0;
      if (!EvalLinearExprChecked(def, 0, values, &num) ||
          !EvalLinearExprChecked(def, 1, values, &den)) {
        return false;
      }
      if (den == 0 || (num == kint64min && den == -1)) return false;
      *out_value = num / den;
      return true;
    }
    case FunctionalDef::Kind::kIntMod: {
      int64_t num = 0;
      int64_t den = 0;
      if (!EvalLinearExprChecked(def, 0, values, &num) ||
          !EvalLinearExprChecked(def, 1, values, &den)) {
        return false;
      }
      if (den == 0 || (num == kint64min && den == -1)) return false;
      *out_value = num % den;
      return true;
    }
  }
  return false;
}

bool FunctionalDag::PropagateAll(absl::Span<int64_t> values) const {
  DCHECK_EQ(static_cast<int>(values.size()), num_vars_);
  for (int i = 0; i < static_cast<int>(defs_.size()); ++i) {
    int64_t val = 0;
    if (!EvaluateDef(i, values, &val)) return false;
    const int tv = defs_[i].target_var;
    if (!var_domains_[tv].Contains(val)) return false;
    values[tv] = val;
  }
  return true;
}

bool FunctionalDag::PropagateDeltas(absl::Span<const int64_t> base_values,
                                    absl::Span<const VarDelta> primary_deltas,
                                    std::vector<VarDelta>* out_deltas) const {
  out_deltas->clear();
  if (primary_deltas.empty()) return true;

  ++prop_epoch_;
  if (prop_epoch_ == 0) {
    absl::c_fill(var_stamp_, 0);
    absl::c_fill(def_stamp_, 0);
    prop_epoch_ = 1;
  }
  dirty_defs_.clear();

  for (const VarDelta& d : primary_deltas) {
    DCHECK_GE(d.var, 0);
    DCHECK_LT(d.var, num_vars_);
    var_stamp_[d.var] = prop_epoch_;
    var_scratch_[d.var] = d.new_value;
    out_deltas->push_back(d);
    for (const int def_idx : var_to_dependents_[d.var]) {
      if (def_stamp_[def_idx] != prop_epoch_) {
        def_stamp_[def_idx] = prop_epoch_;
        dirty_defs_.push_back(def_idx);
      }
    }
  }
  if (dirty_defs_.empty()) return true;

  // BFS transitive closure over dirty definitions, then sort by topological
  // index (since `defs_` is already stored in topological order).
  for (size_t head = 0; head < dirty_defs_.size(); ++head) {
    const int tv = defs_[dirty_defs_[head]].target_var;
    for (const int dep_idx : var_to_dependents_[tv]) {
      if (def_stamp_[dep_idx] != prop_epoch_) {
        def_stamp_[dep_idx] = prop_epoch_;
        dirty_defs_.push_back(dep_idx);
      }
    }
  }
  absl::c_sort(dirty_defs_);

  auto eval_expr_with_scratch = [&](const FunctionalDef& def, int expr_idx,
                                    int64_t* out_val) -> bool {
    int64_t acc = def.expr_consts[expr_idx];
    const int begin = def.expr_offsets[expr_idx];
    const int end = def.expr_offsets[expr_idx + 1];
    for (int i = begin; i < end; ++i) {
      const int v = def.vars[i];
      const int64_t val =
          (var_stamp_[v] == prop_epoch_) ? var_scratch_[v] : base_values[v];
      int64_t prod = 0;
      if (MulIntoOverflow(def.coeffs[i], val, &prod)) return false;
      if (AddIntoOverflow(prod, &acc)) return false;
    }
    *out_val = acc;
    return true;
  };

  for (const int def_idx : dirty_defs_) {
    const FunctionalDef& def = defs_[def_idx];
    int64_t new_val = 0;
    switch (def.kind) {
      case FunctionalDef::Kind::kLinearEq: {
        int64_t sum = 0;
        if (!eval_expr_with_scratch(def, 0, &sum)) return false;
        int64_t diff = 0;
        if (SubIntoOverflow(def.const_rhs, sum, &diff)) return false;
        if (def.target_coeff == 1) {
          new_val = diff;
        } else if (def.target_coeff == -1) {
          if (diff == kint64min) return false;
          new_val = -diff;
        } else {
          if (diff % def.target_coeff != 0) return false;
          new_val = diff / def.target_coeff;
        }
        break;
      }
      case FunctionalDef::Kind::kLinMax: {
        int64_t best = kint64min;
        for (int j = 0; j < static_cast<int>(def.expr_consts.size()); ++j) {
          int64_t v = 0;
          if (!eval_expr_with_scratch(def, j, &v)) return false;
          if (v > best) best = v;
        }
        int64_t shifted = 0;
        if (SubIntoOverflow(best, def.const_rhs, &shifted)) return false;
        if (def.target_coeff == -1) {
          if (shifted == kint64min) return false;
          new_val = -shifted;
        } else {
          new_val = shifted;
        }
        break;
      }
      case FunctionalDef::Kind::kPiecewiseMinObj: {
        new_val = def.min_val;
        for (int j = 0; j < static_cast<int>(def.expr_consts.size()); ++j) {
          int64_t v = 0;
          if (!eval_expr_with_scratch(def, j, &v)) return false;
          if (v > new_val) new_val = v;
        }
        break;
      }
      case FunctionalDef::Kind::kReifiedLinear: {
        int64_t act = 0;
        if (!eval_expr_with_scratch(def, 0, &act)) return false;
        const bool in_dom = def.target_domain.Contains(act);
        new_val = (def.target_coeff > 0) ? (in_dom ? 1 : 0) : (in_dom ? 0 : 1);
        break;
      }
      case FunctionalDef::Kind::kIntProd: {
        new_val = 1;
        for (int j = 0; j < static_cast<int>(def.expr_consts.size()); ++j) {
          int64_t v = 0;
          if (!eval_expr_with_scratch(def, j, &v)) return false;
          if (MulIntoOverflow(new_val, v, &new_val)) return false;
        }
        break;
      }
      case FunctionalDef::Kind::kIntDiv: {
        int64_t num = 0;
        int64_t den = 0;
        if (!eval_expr_with_scratch(def, 0, &num) ||
            !eval_expr_with_scratch(def, 1, &den)) {
          return false;
        }
        if (den == 0 || (num == kint64min && den == -1)) return false;
        new_val = num / den;
        break;
      }
      case FunctionalDef::Kind::kIntMod: {
        int64_t num = 0;
        int64_t den = 0;
        if (!eval_expr_with_scratch(def, 0, &num) ||
            !eval_expr_with_scratch(def, 1, &den)) {
          return false;
        }
        if (den == 0 || (num == kint64min && den == -1)) return false;
        new_val = num % den;
        break;
      }
    }

    const int tv = def.target_var;
    if (!var_domains_[tv].Contains(new_val)) return false;
    if (var_stamp_[tv] != prop_epoch_ && new_val == base_values[tv]) continue;
    var_stamp_[tv] = prop_epoch_;
    var_scratch_[tv] = new_val;
    out_deltas->push_back({.var = tv, .new_value = new_val});
  }
  return true;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
