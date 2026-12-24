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

#include "ortools/sat/inferred_constraints.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/graph/connected_components.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_relaxation.h"
#include "ortools/sat/model.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_base.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/timetable.h"
#include "ortools/util/saturated_arithmetic.h"

namespace operations_research {
namespace sat {

namespace {

bool IsSimpleAffine(const LinearExpressionProto& expr) {
  return expr.vars_size() <= 1;
}

AffineExpression LiteralToAffine(Literal lit, IntegerEncoder* encoder,
                                 Model* model) {
  const IntegerVariable pos = encoder->GetLiteralView(lit);
  if (pos != kNoIntegerVariable) return AffineExpression(pos);
  const IntegerVariable neg = encoder->GetLiteralView(lit.Negated());
  if (neg != kNoIntegerVariable) {
    return AffineExpression(neg, IntegerValue(-1), IntegerValue(1));
  }
  return AffineExpression(CreateNewIntegerVariableFromLiteral(lit, model));
}

AffineExpression ProtoAffineToSolver(const AffineExpr& expr,
                                     CpModelMapping* mapping,
                                     IntegerEncoder* encoder, Model* model) {
  if (expr.var < 0 || expr.coeff == 0) {
    return AffineExpression(IntegerValue(expr.offset));
  }
  if (mapping->IsInteger(expr.var)) {
    return AffineExpression(mapping->Integer(expr.var),
                            IntegerValue(expr.coeff),
                            IntegerValue(expr.offset));
  }
  const AffineExpression lit_aff =
      LiteralToAffine(mapping->Literal(expr.var), encoder, model);
  return AffineExpression(
      lit_aff.var, lit_aff.coeff * IntegerValue(expr.coeff),
      lit_aff.constant * IntegerValue(expr.coeff) + IntegerValue(expr.offset));
}

// Finds an affine expression `scale * v + offset` (`scale != 0`,
// `offset ∈ [-kint64max / 2, kint64max / 2]`) such that
// `lits[j] => scale * v + offset == durs[j]` for every `j`.
// Prefers the first deterministic candidate appearing alongside `start_var` in
// `pair_to_linear3`, falling back to the first deterministic match.
//
// `vj - val0`, `durs[j] - durs[0]`, and `scale = dd / dv` cannot overflow
// `int64_t` because enforced equality values are filtered to
// `[-kint64max / 2, kint64max / 2]` and durations are non-negative within
// `ValidateCpModel()` bounds. `MulIntoOverflow()` / `SubIntoOverflow()` /
// `AddIntoOverflow()` guard `scale * v + offset` against overflow from
// unrelated candidate variables, and `v`'s full domain `[v_min, v_max]` is
// checked against `kint64max / 2` before accepting `v` so downstream
// `IntegerTrail` / `LinearConstraintPropagator` arithmetic cannot overflow.
std::optional<AffineExpr> MatchAffineDurationExpr(
    const CpModelProto& model_proto, int start_var, absl::Span<const int> lits,
    absl::Span<const int64_t> durs, int64_t d_min, int64_t d_max,
    const absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>>&
        lit_to_var_eq,
    const absl::flat_hash_map<int, absl::flat_hash_map<int, int64_t>>&
        var_lit_eq,
    const absl::flat_hash_map<std::pair<int, int>, std::vector<int>>&
        pair_to_linear3) {
  std::optional<AffineExpr> first_match;
  const auto has_linear3 = [&](int v) {
    if (start_var < 0) return false;
    int a = start_var;
    int b = v;
    if (a > b) std::swap(a, b);
    return pair_to_linear3.contains({a, b});
  };
  const auto record_or_return =
      [&](const AffineExpr& expr) -> std::optional<AffineExpr> {
    if (has_linear3(expr.var)) return expr;
    if (!first_match.has_value()) first_match = expr;
    return std::nullopt;
  };

  if (const auto it = lit_to_var_eq.find(lits[0]); it != lit_to_var_eq.end()) {
    for (const auto& [v, val0] : it->second) {
      const auto& vmap = var_lit_eq.at(v);
      bool found_scale = false;
      int64_t scale = 0;
      int64_t offset = 0;
      bool all_match = true;
      for (int j = 1; j < lits.size(); ++j) {
        const auto vit = vmap.find(lits[j]);
        if (vit == vmap.end()) {
          all_match = false;
          break;
        }
        const int64_t vj = vit->second;
        if (!found_scale) {
          if (vj == val0) {
            if (durs[j] != durs[0]) {
              all_match = false;
              break;
            }
            continue;
          }
          const int64_t dv = vj - val0;
          const int64_t dd = durs[j] - durs[0];
          if (dd % dv != 0) {
            all_match = false;
            break;
          }
          scale = dd / dv;
          int64_t scaled_val0 = 0;
          if (scale == 0 || MulIntoOverflow(scale, val0, &scaled_val0) ||
              SubIntoOverflow(durs[0], scaled_val0, &offset) ||
              offset < -kint64max / 2 || offset > kint64max / 2) {
            all_match = false;
            break;
          }
          found_scale = true;
        } else {
          int64_t pred = 0;
          if (MulIntoOverflow(scale, vj, &pred) ||
              AddIntoOverflow(offset, &pred) || pred != durs[j]) {
            all_match = false;
            break;
          }
        }
      }
      if (all_match && found_scale) {
        const auto& dom = model_proto.variables(v).domain();
        if (dom.empty() || scale == kint64min) continue;
        const int64_t v_min = dom[0];
        const int64_t v_max = dom[dom.size() - 1];
        int64_t lo = 0;
        int64_t hi = 0;
        int64_t span = 0;
        int64_t scaled_span = 0;
        const int64_t abs_scale = scale < 0 ? -scale : scale;
        if (MulIntoOverflow(scale, v_min, &lo) ||
            AddIntoOverflow(offset, &lo) || lo < -kint64max / 2 ||
            lo > kint64max / 2 || MulIntoOverflow(scale, v_max, &hi) ||
            AddIntoOverflow(offset, &hi) || hi < -kint64max / 2 ||
            hi > kint64max / 2 || SubIntoOverflow(v_max, v_min, &span) ||
            MulIntoOverflow(span, abs_scale, &scaled_span) ||
            scaled_span > kint64max / 2) {
          continue;
        }
        if (const auto expr = record_or_return(
                AffineExpr{.var = v, .coeff = scale, .offset = offset})) {
          return expr;
        }
      }
    }
  }

  // Deterministic 2-duration single-alternative fallback (when SAT presolve
  // substituted the duration directly with the unique alternative's literal).
  int count_min = 0;
  int count_max = 0;
  int idx_min = -1;
  int idx_max = -1;
  bool only_two_durs = true;
  for (int j = 0; j < lits.size(); ++j) {
    if (durs[j] == d_min) {
      ++count_min;
      idx_min = j;
    } else if (durs[j] == d_max) {
      ++count_max;
      idx_max = j;
    } else {
      only_two_durs = false;
      break;
    }
  }
  if (only_two_durs) {
    const auto make_single_expr = [&](int idx, int64_t d_single,
                                      int64_t d_other) {
      const int lit = lits[idx];
      return RefIsPositive(lit) ? AffineExpr{.var = PositiveRef(lit),
                                             .coeff = d_single - d_other,
                                             .offset = d_other}
                                : AffineExpr{.var = PositiveRef(lit),
                                             .coeff = d_other - d_single,
                                             .offset = d_single};
    };
    if (count_min == 1) {
      if (const auto expr =
              record_or_return(make_single_expr(idx_min, d_min, d_max))) {
        return expr;
      }
    }
    if (count_max == 1) {
      if (const auto expr =
              record_or_return(make_single_expr(idx_max, d_max, d_min))) {
        return expr;
      }
    }
  }
  return first_match;
}

// Populates `exact_end` or `end_upper_bounds` on `out` from 3-term linear
// constraints involving `start_var` (coeff 1, offset 0) and `dur_expr.var`.
void AttachLinear3EndRelations(
    const CpModelProto& model_proto, int start_var, const AffineExpr& dur_expr,
    const absl::flat_hash_map<std::pair<int, int>, std::vector<int>>&
        pair_to_linear3,
    InferredCumulative::Interval* out) {
  int a = start_var;
  int b = dur_expr.var;
  if (a > b) std::swap(a, b);
  const auto it = pair_to_linear3.find({a, b});
  if (it == pair_to_linear3.end()) return;

  for (const int lc_idx : it->second) {
    const auto& lin = model_proto.constraints(lc_idx).linear();
    int64_t cs = 0;
    int64_t cd = 0;
    int64_t ct_coeff = 0;
    int target_v = -1;
    for (int k = 0; k < 3; ++k) {
      if (lin.vars(k) == start_var) {
        cs = lin.coeffs(k);
      } else if (lin.vars(k) == dur_expr.var) {
        cd = lin.coeffs(k);
      } else {
        target_v = lin.vars(k);
        ct_coeff = lin.coeffs(k);
      }
    }
    if (target_v < 0) continue;

    // Exact equality `start + dur == target + offset`.
    if (lin.domain(0) == lin.domain(1) &&
        lin.domain(0) >= -kMaxIntegerValue.value() &&
        lin.domain(0) <= kMaxIntegerValue.value()) {
      int64_t end_off = 0;
      bool is_eq = false;
      if (cs == 1 && cd == dur_expr.coeff && ct_coeff == -1) {
        end_off = lin.domain(0);
        is_eq = true;
      } else if (cs == -1 && cd == -dur_expr.coeff && ct_coeff == 1) {
        end_off = -lin.domain(0);
        is_eq = true;
      }
      if (is_eq && !AddIntoOverflow(dur_expr.offset, &end_off) &&
          end_off >= -kint64max / 2 && end_off <= kint64max / 2) {
        out->exact_end =
            AffineExpr{.var = target_v, .coeff = 1, .offset = end_off};
        out->end_upper_bounds.clear();
        return;
      }
    }

    // Upper bound `start + dur <= target + rhs`.
    int64_t rhs = 0;
    bool is_ub = false;
    if (cs == 1 && cd == dur_expr.coeff && ct_coeff == -1 &&
        lin.domain(1) >= -kMaxIntegerValue.value() &&
        lin.domain(1) <= kMaxIntegerValue.value()) {
      rhs = lin.domain(1);
      is_ub = true;
    } else if (cs == -1 && cd == -dur_expr.coeff && ct_coeff == 1 &&
               lin.domain(0) >= -kMaxIntegerValue.value() &&
               lin.domain(0) <= kMaxIntegerValue.value()) {
      rhs = -lin.domain(0);
      is_ub = true;
    }
    if (is_ub && !AddIntoOverflow(dur_expr.offset, &rhs) &&
        rhs >= -kint64max / 2 && rhs <= kint64max / 2) {
      out->end_upper_bounds.push_back({target_v, rhs});
    }
  }
}

void DetectDisjunctiveUnionCumulatives(
    const CpModelProto& model_proto,
    std::vector<InferredCumulative>* out_constraints) {
  std::vector<int> no_overlap_cts;
  absl::flat_hash_map<int, int> interval_usage_in_no_overlap;
  for (int c = 0; c < model_proto.constraints_size(); ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (!ct.enforcement_literal().empty()) continue;
    if (ct.has_cumulative()) return;
    if (ct.has_no_overlap() && !ct.no_overlap().intervals().empty()) {
      no_overlap_cts.push_back(c);
      for (const int iv : ct.no_overlap().intervals()) {
        DCHECK_GE(iv, 0);
        DCHECK_LT(iv, model_proto.constraints_size());
        ++interval_usage_in_no_overlap[iv];
      }
    }
  }
  const int num_machines = static_cast<int>(no_overlap_cts.size());
  if (num_machines <= 1) return;

  absl::flat_hash_map<int, std::vector<int>> lit_to_opt_iv;
  std::vector<int> positive_opt_lits;
  absl::flat_hash_map<int, int> iv_to_machine;
  std::vector<int> unconditional_machine_ivs;
  for (int m = 0; m < num_machines; ++m) {
    const auto& no_ov = model_proto.constraints(no_overlap_cts[m]).no_overlap();
    for (const int iv : no_ov.intervals()) {
      const ConstraintProto& ict = model_proto.constraints(iv);
      if (!ict.has_interval() || interval_usage_in_no_overlap[iv] != 1) {
        continue;
      }
      if (ict.enforcement_literal().empty()) {
        iv_to_machine[iv] = m;
        unconditional_machine_ivs.push_back(iv);
      } else if (ict.enforcement_literal().size() == 1) {
        const int lit = ict.enforcement_literal(0);
        iv_to_machine[iv] = m;
        if (lit >= 0 && !lit_to_opt_iv.contains(lit)) {
          positive_opt_lits.push_back(lit);
        }
        lit_to_opt_iv[lit].push_back(iv);
      }
    }
  }
  if (lit_to_opt_iv.empty()) return;

  std::vector<int> unused_uncond_ivs;
  std::vector<int> linear3_cts;
  absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>> lit_to_var_eq;
  absl::flat_hash_map<int, absl::flat_hash_map<int, int64_t>> var_lit_eq;
  const auto add_lit_eq = [&](int lit, int v, int64_t val) {
    lit_to_var_eq[lit].push_back({v, val});
    var_lit_eq[v][lit] = val;
  };

  std::vector<std::vector<int>> alt_groups;
  absl::flat_hash_set<int> used_opt_ivs;
  const auto try_add_group = [&](absl::Span<const int> lits) {
    std::vector<int> group;
    group.reserve(lits.size());
    for (const int lit : lits) {
      const auto it = lit_to_opt_iv.find(lit);
      if (it == lit_to_opt_iv.end() || it->second.size() != 1) return;
      const int iv = it->second[0];
      if (used_opt_ivs.contains(iv)) return;
      group.push_back(iv);
    }
    if (group.size() < 2) return;
    for (const int iv : group) used_opt_ivs.insert(iv);
    alt_groups.push_back(std::move(group));
  };

  for (int c = 0; c < model_proto.constraints_size(); ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (ct.enforcement_literal().empty()) {
      if (ct.has_exactly_one() && ct.exactly_one().literals_size() >= 2) {
        try_add_group(ct.exactly_one().literals());
      } else if (ct.has_interval() &&
                 !interval_usage_in_no_overlap.contains(c)) {
        unused_uncond_ivs.push_back(c);
      } else if (ct.has_linear() && ct.linear().vars_size() == 3 &&
                 ct.linear().domain_size() == 2) {
        linear3_cts.push_back(c);
      }
    } else if (ct.enforcement_literal().size() == 1) {
      const int lit = ct.enforcement_literal(0);
      if (ct.has_bool_and()) {
        for (const int rhs : ct.bool_and().literals()) {
          add_lit_eq(lit, PositiveRef(rhs), RefIsPositive(rhs) ? 1 : 0);
          add_lit_eq(NegatedRef(rhs), PositiveRef(lit),
                     RefIsPositive(lit) ? 0 : 1);
        }
      } else if (ct.has_linear() && ct.linear().vars_size() == 1 &&
                 ct.linear().domain_size() == 2 &&
                 ct.linear().domain(0) == ct.linear().domain(1)) {
        const int64_t coeff = ct.linear().coeffs(0);
        const int64_t val = ct.linear().domain(0);
        if ((coeff == 1 || coeff == -1) && val >= -kint64max / 2 &&
            val <= kint64max / 2) {
          DCHECK(RefIsPositive(ct.linear().vars(0)));
          add_lit_eq(lit, ct.linear().vars(0), val * coeff);
        }
      }
    }
  }
  // Match complementary literal pairs `{b, ~b}` in deterministic order.
  for (const int lit : positive_opt_lits) {
    if (lit_to_opt_iv.at(lit).size() != 1) continue;
    const int neg = NegatedRef(lit);
    const auto it = lit_to_opt_iv.find(neg);
    if (it != lit_to_opt_iv.end() && it->second.size() == 1) {
      const int pair[2] = {lit, neg};
      try_add_group(pair);
    }
  }
  if (alt_groups.empty()) return;

  DenseConnectedComponentsFinder finder;
  finder.SetNumberOfNodes(num_machines);
  for (const std::vector<int>& group : alt_groups) {
    const int m0 = iv_to_machine.at(group[0]);
    for (int i = 1; i < group.size(); ++i) {
      finder.AddEdge(m0, iv_to_machine.at(group[i]));
    }
  }
  const std::vector<int> machine_to_comp = finder.GetComponentIds();
  const int num_comps = finder.GetNumberOfComponents();
  std::vector<int> comp_size(num_comps, 0);
  for (int m = 0; m < num_machines; ++m) ++comp_size[machine_to_comp[m]];

  std::vector<std::vector<int>> comp_uncond_ivs(num_comps);
  for (const int iv : unconditional_machine_ivs) {
    comp_uncond_ivs[machine_to_comp[iv_to_machine.at(iv)]].push_back(iv);
  }
  std::vector<std::vector<int>> comp_alt_groups(num_comps);
  for (int g = 0; g < alt_groups.size(); ++g) {
    comp_alt_groups[machine_to_comp[iv_to_machine.at(alt_groups[g][0])]]
        .push_back(g);
  }

  absl::flat_hash_map<int, std::vector<int>> start_var_to_unused_iv;
  for (const int iv : unused_uncond_ivs) {
    const auto& s = model_proto.constraints(iv).interval().start();
    if (s.vars_size() == 1) {
      start_var_to_unused_iv[s.vars(0)].push_back(iv);
    }
  }
  absl::flat_hash_map<std::pair<int, int>, std::vector<int>> pair_to_linear3;
  for (const int c : linear3_cts) {
    const auto& lin = model_proto.constraints(c).linear();
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        int a = lin.vars(i);
        int b = lin.vars(j);
        if (a > b) std::swap(a, b);
        pair_to_linear3[{a, b}].push_back(c);
      }
    }
  }

  const int total_tasks =
      static_cast<int>(unconditional_machine_ivs.size() + alt_groups.size());
  for (int comp = 0; comp < num_comps; ++comp) {
    const int cap = comp_size[comp];
    if (cap <= 1 || cap == num_machines) continue;
    const int num_comp_tasks = static_cast<int>(comp_uncond_ivs[comp].size() +
                                                comp_alt_groups[comp].size());
    if (num_comp_tasks <= cap || cap == total_tasks) continue;

    InferredCumulative entry;
    entry.source = InferredCumulative::Source::kDisjunctiveUnion;
    entry.capacity_offset = cap;
    entry.add_cuts = true;
    entry.intervals.reserve(num_comp_tasks);

    for (const int iv : comp_uncond_ivs[comp]) {
      entry.intervals.push_back({.existing_interval = iv, .demand = 1});
    }

    for (const int g : comp_alt_groups[comp]) {
      const std::vector<int>& group = alt_groups[g];
      const auto& first_start_proto =
          model_proto.constraints(group[0]).interval().start();
      if (!IsSimpleAffine(first_start_proto)) continue;
      const AffineExpr start = GetAffineExpr(first_start_proto);

      bool ok = true;
      std::vector<int64_t> durs;
      std::vector<int> lits;
      durs.reserve(group.size());
      lits.reserve(group.size());
      for (const int iv : group) {
        const ConstraintProto& ct = model_proto.constraints(iv);
        if (!IsSimpleAffine(ct.interval().start()) ||
            GetAffineExpr(ct.interval().start()) != start ||
            !ct.interval().size().vars().empty() ||
            ct.interval().size().offset() < 0) {
          ok = false;
          break;
        }
        durs.push_back(ct.interval().size().offset());
        lits.push_back(ct.enforcement_literal(0));
      }
      if (!ok) continue;

      const auto [min_it, max_it] = absl::c_minmax_element(durs);
      const int64_t d_min = *min_it;
      const int64_t d_max = *max_it;
      if (d_max == 0) continue;

      InferredCumulative::Interval spec;
      spec.demand = 1;
      spec.start = start;
      spec.min_duration = d_min;
      spec.max_duration = d_max;
      if (d_min == d_max) {
        spec.duration_expr = AffineExpr::Const(d_min);
        entry.intervals.push_back(std::move(spec));
        continue;
      }

      const std::optional<AffineExpr> matched = MatchAffineDurationExpr(
          model_proto, start.var, lits, durs, d_min, d_max, lit_to_var_eq,
          var_lit_eq, pair_to_linear3);
      if (matched.has_value()) {
        // Reuse a preserved unused unconditional main interval if one matches.
        if (start.var >= 0) {
          if (const auto it = start_var_to_unused_iv.find(start.var);
              it != start_var_to_unused_iv.end()) {
            int reused = -1;
            for (const int uiv : it->second) {
              const auto& u_iv = model_proto.constraints(uiv).interval();
              if (IsSimpleAffine(u_iv.start()) && IsSimpleAffine(u_iv.size()) &&
                  GetAffineExpr(u_iv.start()) == start &&
                  GetAffineExpr(u_iv.size()) == *matched) {
                reused = uiv;
                break;
              }
            }
            if (reused >= 0) {
              entry.intervals.push_back(
                  {.existing_interval = reused, .demand = 1});
              continue;
            }
          }
        }
        spec.duration_expr = *matched;
        if (start.var >= 0 && start.coeff == 1 && start.offset == 0) {
          AttachLinear3EndRelations(model_proto, start.var, *matched,
                                    pair_to_linear3, &spec);
        }
      } else {
        spec.alt_lit_durs.reserve(lits.size());
        for (int j = 0; j < lits.size(); ++j) {
          spec.alt_lit_durs.push_back({lits[j], durs[j]});
        }
      }
      entry.intervals.push_back(std::move(spec));
    }

    if (static_cast<int>(entry.intervals.size()) <= cap) continue;
    VLOG(1) << "Inferred partial cumulative relaxation: capacity=" << cap
            << " #intervals=" << entry.intervals.size();
    out_constraints->push_back(std::move(entry));
  }
}

}  // namespace

InferredConstraints DetectInferredConstraints(const CpModelProto& model_proto) {
  InferredConstraints result;
  result.num_proto_variables = model_proto.variables_size();
  result.num_proto_constraints = model_proto.constraints_size();
  DetectDisjunctiveUnionCumulatives(model_proto, &result.cumulatives);
  return result;
}

void LoadInferredConstraintsForWorker(const CpModelProto& model_proto,
                                      Model* model) {
  const auto* inferred = model->Get<InferredConstraints>();
  if (inferred == nullptr || inferred->empty()) return;
  const SatParameters& params = *model->GetOrCreate<SatParameters>();
  if (params.check_lrat_proof() || params.output_lrat_proof()) return;
  DCHECK_EQ(inferred->num_proto_variables, model_proto.variables_size());
  DCHECK_EQ(inferred->num_proto_constraints, model_proto.constraints_size());

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* intervals_repo = model->GetOrCreate<IntervalsRepository>();
  auto* root_level_lin2_bounds = model->GetOrCreate<RootLevelLinear2Bounds>();
  auto* watcher = model->GetOrCreate<GenericLiteralWatcher>();

  InferredConstraintsCache* cache = nullptr;
  bool added_new_end_precedence = false;

  // --- Cumulative constraints ---
  for (const InferredCumulative& ct : inferred->cumulatives) {
    const bool want_prop = ct.add_basic_propagator;
    const bool want_lp =
        ct.add_lp_relaxation && params.linearization_level() > 0;
    const bool want_cuts = ct.add_cuts && params.linearization_level() > 1 &&
                           params.cut_level() > 0;
    if (!want_prop && !want_lp && !want_cuts) continue;
    if ((want_lp || want_cuts) && cache == nullptr) {
      cache = model->GetOrCreate<InferredConstraintsCache>();
    }

    const auto try_load_linear = [&](LinearConstraintBuilder* builder,
                                     bool add_to_cache) -> bool {
      LinearConstraint lin_ct;
      if (!builder->BuildIntoConstraintAndCheckOverflow(&lin_ct) ||
          PossibleOverflow(*integer_trail, lin_ct)) {
        return false;
      }
      LoadLinearConstraint(std::move(lin_ct), model);
      if (add_to_cache && cache != nullptr && (want_lp || want_cuts)) {
        cache->extra_linear_constraints.push_back(builder->Build());
      }
      return true;
    };

    // Materialize capacity expression.
    AffineExpression capacity;
    if (ct.capacity_literals.empty()) {
      capacity = AffineExpression(IntegerValue(ct.capacity_offset));
    } else if (ct.capacity_literals.size() == 1) {
      const auto [lit, coeff] = ct.capacity_literals[0];
      DCHECK_GT(coeff, 0);
      const AffineExpression lit_aff =
          LiteralToAffine(mapping->Literal(lit), encoder, model);
      capacity =
          AffineExpression(lit_aff.var, lit_aff.coeff * IntegerValue(coeff),
                           lit_aff.constant * IntegerValue(coeff) +
                               IntegerValue(ct.capacity_offset));
    } else {
      int64_t cap_ub = ct.capacity_offset;
      bool cap_overflow = false;
      for (const auto& [lit, coeff] : ct.capacity_literals) {
        DCHECK_GT(coeff, 0);
        if (AddIntoOverflow(coeff, &cap_ub) ||
            cap_ub > kMaxIntegerValue.value()) {
          cap_overflow = true;
          break;
        }
      }
      if (cap_overflow) continue;
      const IntegerVariable cap_var = integer_trail->AddIntegerVariable(
          IntegerValue(ct.capacity_offset), IntegerValue(cap_ub));
      LinearConstraintBuilder builder(model, IntegerValue(ct.capacity_offset),
                                      IntegerValue(ct.capacity_offset));
      builder.AddTerm(cap_var, IntegerValue(1));
      for (const auto& [lit, coeff] : ct.capacity_literals) {
        builder.AddTerm(LiteralToAffine(mapping->Literal(lit), encoder, model),
                        IntegerValue(-coeff));
      }
      if (!try_load_linear(&builder, /*add_to_cache=*/true)) continue;
      capacity = AffineExpression(cap_var);
    }

    std::vector<IntervalVariable> solver_ivs;
    std::vector<AffineExpression> solver_demands;
    solver_ivs.reserve(ct.intervals.size());
    solver_demands.reserve(ct.intervals.size());

    for (const InferredCumulative::Interval& spec : ct.intervals) {
      DCHECK_GE(spec.demand, 0);
      if (spec.existing_interval >= 0) {
        solver_ivs.push_back(mapping->Interval(spec.existing_interval));
        solver_demands.push_back(AffineExpression(IntegerValue(spec.demand)));
        continue;
      }
      DCHECK_GE(spec.min_duration, 0);
      DCHECK_LE(spec.min_duration, spec.max_duration);

      const AffineExpression start =
          ProtoAffineToSolver(spec.start, mapping, encoder, model);
      if (spec.min_duration == spec.max_duration) {
        const AffineExpression size{IntegerValue(spec.min_duration)};
        const AffineExpression end(
            start.var, start.coeff,
            start.constant + IntegerValue(spec.min_duration));
        solver_ivs.push_back(intervals_repo->CreateInterval(
            start, end, size, kNoLiteralIndex, /*add_linear_relation=*/false));
        solver_demands.push_back(AffineExpression(IntegerValue(spec.demand)));
        continue;
      }

      AffineExpression size;
      if (spec.duration_expr.has_value()) {
        size =
            ProtoAffineToSolver(*spec.duration_expr, mapping, encoder, model);
      } else if (spec.alt_lit_durs.size() == 2 &&
                 spec.alt_lit_durs[1].first ==
                     NegatedRef(spec.alt_lit_durs[0].first)) {
        const int64_t d0 = spec.alt_lit_durs[0].second;
        const int64_t d1 = spec.alt_lit_durs[1].second;
        const AffineExpression b = LiteralToAffine(
            mapping->Literal(spec.alt_lit_durs[0].first), encoder, model);
        size = AffineExpression(
            b.var, b.coeff * IntegerValue(d0 - d1),
            b.constant * IntegerValue(d0 - d1) + IntegerValue(d1));
      } else {
        const IntegerVariable dur_var = integer_trail->AddIntegerVariable(
            IntegerValue(spec.min_duration), IntegerValue(spec.max_duration));
        LinearConstraintBuilder builder(model, IntegerValue(spec.min_duration),
                                        IntegerValue(spec.min_duration));
        builder.AddTerm(dur_var, IntegerValue(1));
        for (const auto& [lit, dur] : spec.alt_lit_durs) {
          if (dur == spec.min_duration) continue;
          builder.AddTerm(
              LiteralToAffine(mapping->Literal(lit), encoder, model),
              IntegerValue(-(dur - spec.min_duration)));
        }
        if (!try_load_linear(&builder, /*add_to_cache=*/true)) continue;
        size = AffineExpression(dur_var);
      }

      AffineExpression end;
      if (spec.exact_end.has_value()) {
        end = ProtoAffineToSolver(*spec.exact_end, mapping, encoder, model);
      } else {
        int64_t end_lb = integer_trail->LowerBound(start).value();
        int64_t end_ub = integer_trail->UpperBound(start).value();
        if (AddIntoOverflow(spec.min_duration, &end_lb) ||
            end_lb < kMinIntegerValue.value() ||
            AddIntoOverflow(spec.max_duration, &end_ub) ||
            end_ub > kMaxIntegerValue.value()) {
          continue;
        }
        const IntegerVariable end_var = integer_trail->AddIntegerVariable(
            IntegerValue(end_lb), IntegerValue(end_ub));
        end = AffineExpression(end_var);
        LinearConstraintBuilder builder(model, IntegerValue(0),
                                        IntegerValue(0));
        builder.AddTerm(end_var, IntegerValue(1));
        builder.AddTerm(start, IntegerValue(-1));
        builder.AddTerm(size, IntegerValue(-1));
        if (!try_load_linear(&builder, /*add_to_cache=*/true)) continue;
        if (start.var != kNoIntegerVariable) {
          const auto [lb_changed, ub_changed] = root_level_lin2_bounds->Add(
              LinearExpression2(start.var, end_var, start.coeff,
                                IntegerValue(-1)),
              IntegerValue(-spec.max_duration) - start.constant,
              IntegerValue(-spec.min_duration) - start.constant);
          if (lb_changed || ub_changed) added_new_end_precedence = true;
        }
        for (const auto& [target_v, rhs] : spec.end_upper_bounds) {
          if (!mapping->IsInteger(target_v)) continue;
          const IntegerVariable target_iv = mapping->Integer(target_v);
          LinearConstraintBuilder pb(model, kMinIntegerValue,
                                     IntegerValue(rhs));
          pb.AddTerm(end_var, IntegerValue(1));
          pb.AddTerm(target_iv, IntegerValue(-1));
          if (!try_load_linear(&pb, /*add_to_cache=*/false)) continue;
          if (root_level_lin2_bounds->AddUpperBound(
                  LinearExpression2(end_var, target_iv, IntegerValue(1),
                                    IntegerValue(-1)),
                  IntegerValue(rhs))) {
            added_new_end_precedence = true;
          }
        }
      }
      solver_ivs.push_back(intervals_repo->CreateInterval(
          start, end, size, kNoLiteralIndex, /*add_linear_relation=*/false));
      solver_demands.push_back(AffineExpression(IntegerValue(spec.demand)));
    }

    if (solver_ivs.empty()) continue;
    if (want_prop) {
      SchedulingConstraintHelper* helper = intervals_repo->GetOrCreateHelper(
          /*enforcement_literals=*/{}, solver_ivs);
      SchedulingDemandHelper* demands_helper =
          intervals_repo->GetOrCreateDemandHelper(helper, solver_demands);
      auto* time_tabling =
          new TimeTablingPerTask(capacity, helper, demands_helper, model);
      time_tabling->RegisterWith(watcher);
      model->TakeOwnership(time_tabling);
    }
    if (want_lp || want_cuts) {
      cache->cumulatives.push_back({.capacity = capacity,
                                    .intervals = std::move(solver_ivs),
                                    .demands = std::move(solver_demands),
                                    .add_lp_relaxation = want_lp,
                                    .add_cuts = want_cuts});
    }
  }

  if (added_new_end_precedence) {
    model->GetOrCreate<TransitivePrecedencesEvaluator>()->Build();
  }
}

}  // namespace sat
}  // namespace operations_research
