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

#include "ortools/sat/ls/scheduling_index.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

bool IsSimpleAffine(const LinearExpressionProto& expr) {
  return expr.vars_size() <= 1;
}

bool LiteralIsTrue(int lit, absl::Span<const int64_t> values) {
  return RefIsPositive(lit) ? (values[lit] != 0)
                            : (values[NegatedRef(lit)] == 0);
}

void SetLiteralValue(int lit, bool value, std::vector<int64_t>* values) {
  if (lit == kNoLiteral || lit == kImplicitAllFalseLit) return;
  if (RefIsPositive(lit)) {
    (*values)[lit] = value ? 1 : 0;
  } else {
    (*values)[NegatedRef(lit)] = value ? 0 : 1;
  }
}

bool IsBooleanVar(const Domain& d) {
  return d.Min() == 0 && d.Max() == 1 && d.NumIntervals() == 1;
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

bool AssignAffineValue(const AffineExpr& expr, int64_t target_val,
                       absl::Span<const Domain> var_domains,
                       std::vector<int64_t>* values) {
  if (expr.is_constant()) return expr.offset == target_val;
  const int64_t num = target_val - expr.offset;
  if (num % expr.coeff != 0) return false;
  const int64_t v = num / expr.coeff;
  if (!var_domains[expr.var].Contains(v)) return false;
  (*values)[expr.var] = v;
  return true;
}

bool ExprRefersToIntervalTime(const IntervalPrimitive& iv, int var,
                              bool* is_end, int64_t* coeff, int64_t* offset) {
  if (!iv.start.is_constant() && iv.start.var == var) {
    *is_end = false;
    *coeff = iv.start.coeff;
    *offset = iv.start.offset;
    return true;
  }
  if (!iv.end.is_constant() && iv.end.var == var) {
    *is_end = true;
    *coeff = iv.end.coeff;
    *offset = iv.end.offset;
    return true;
  }
  return false;
}

}  // namespace

void SchedulingIndex::Build(const CpModelProto& model) {
  model_ = &model;
  num_vars_ = model.variables_size();
  const int num_cts = model.constraints_size();

  var_domains_.resize(num_vars_);
  for (int v = 0; v < num_vars_; ++v) {
    var_domains_[v] = ReadDomainFromProto(model.variables(v));
  }

  obj_coeffs_.assign(num_vars_, 0);
  if (model.has_objective()) {
    for (int i = 0; i < model.objective().vars_size(); ++i) {
      const int v = model.objective().vars(i);
      DCHECK(RefIsPositive(v));
      obj_coeffs_[v] += model.objective().coeffs(i);
    }
  }

  intervals_.clear();
  proto_ct_to_interval_.clear();
  interval_to_task_.clear();
  machines_.clear();
  cumulatives_.clear();
  num_active_cumulatives_ = 0;
  tasks_.clear();
  precedences_.clear();
  mode_conflicts_.clear();
  non_renewables_.clear();
  objective_ = {};
  constraint_roles_.assign(num_cts, ConstraintRole::kResidual);
  has_max_lag_ = false;
  has_setup_circuits_ = false;
  has_multi_mode_ = false;
  has_optional_tasks_ = false;
  has_holey_start_domains_ = false;

  for (int c = 0; c < num_cts; ++c) {
    if (model.constraints(c).constraint_case() ==
        ConstraintProto::CONSTRAINT_NOT_SET) {
      constraint_roles_[c] = ConstraintRole::kEmpty;
    }
  }

  // --- Step 1: Extract atomic `IntervalPrimitive`s ---
  absl::flat_hash_map<int, std::vector<int>> start_var_to_intervals;
  absl::flat_hash_map<int, std::vector<int>> end_var_to_intervals;
  absl::flat_hash_map<int, std::vector<int>> pres_lit_to_intervals;

  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kInterval) continue;
    if (ct.enforcement_literal_size() > 1) continue;
    const IntervalConstraintProto& ip = ct.interval();
    if (!IsSimpleAffine(ip.start()) || !IsSimpleAffine(ip.size()) ||
        !IsSimpleAffine(ip.end())) {
      continue;
    }

    IntervalPrimitive iv;
    iv.proto_ct = c;
    iv.start = GetAffineExpr(ip.start());
    iv.size = GetAffineExpr(ip.size());
    iv.end = GetAffineExpr(ip.end());
    if (ct.enforcement_literal_size() == 1) {
      iv.presence_lit = ct.enforcement_literal(0);
      iv.is_optional = true;
    }
    iv.est = GetAffineExprMin(iv.start, model);
    iv.lst = GetAffineExprMax(iv.start, model);
    iv.min_dur = GetAffineExprMin(iv.size, model);
    iv.max_dur = GetAffineExprMax(iv.size, model);
    const int64_t end_min = GetAffineExprMin(iv.end, model);
    const int64_t end_max = GetAffineExprMax(iv.end, model);

    // Horizon barrier interval: fixed end (or fixed start at 0) with variable
    // size whose start (or end) defines the horizon/makespan.
    const bool fixed_start = (iv.est == iv.lst);
    const bool fixed_end = (end_min == end_max);
    if (!iv.is_optional && iv.min_dur < iv.max_dur &&
        (fixed_end || (fixed_start && iv.est == 0 && !iv.end.is_constant()))) {
      iv.is_barrier = true;
    }

    const int iv_idx = static_cast<int>(intervals_.size());
    intervals_.push_back(iv);
    proto_ct_to_interval_[c] = iv_idx;
    constraint_roles_[c] = ConstraintRole::kOwned;

    if (!iv.is_barrier) {
      if (!iv.start.is_constant()) {
        start_var_to_intervals[iv.start.var].push_back(iv_idx);
      }
      if (!iv.end.is_constant()) {
        end_var_to_intervals[iv.end.var].push_back(iv_idx);
      }
      if (iv.is_optional) {
        pres_lit_to_intervals[iv.presence_lit].push_back(iv_idx);
      }
    }
  }

  if (intervals_.empty()) {
    // No scheduling intervals in model.
    is_residual_constraint_.assign(num_cts, false);
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] == ConstraintRole::kResidual) {
        is_residual_constraint_[c] = true;
        ++num_residual_constraints_;
      }
    }
    return;
  }

  // --- Step 2: Extract `NoOverlapPrimitive`s ---
  std::vector<std::vector<int>> interval_to_machines(intervals_.size());
  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kNoOverlap ||
        HasEnforcementLiteral(ct)) {
      continue;
    }
    NoOverlapPrimitive mach;
    mach.proto_ct = c;
    bool all_ok = true;
    for (const int iv_ct : ct.no_overlap().intervals()) {
      auto it = proto_ct_to_interval_.find(iv_ct);
      if (it == proto_ct_to_interval_.end()) {
        all_ok = false;
        break;
      }
      const int iv_idx = it->second;
      if (intervals_[iv_idx].is_barrier) continue;
      mach.intervals.push_back(iv_idx);
    }
    if (!all_ok) continue;
    const int m_idx = static_cast<int>(machines_.size());
    for (const int iv_idx : mach.intervals) {
      interval_to_machines[iv_idx].push_back(m_idx);
    }
    machines_.push_back(std::move(mach));
    constraint_roles_[c] = ConstraintRole::kOwned;
  }

  // --- Step 2b: Link SDST `kCircuit` setup constraints to `NoOverlap`s ---
  {
    struct CircuitArcRef {
      int circuit_ct = -1;
      int tail = -1;
      int head = -1;
      int lit = kNoLiteral;
    };
    absl::flat_hash_map<int, std::vector<CircuitArcRef>> lit_to_circuit_arcs;
    std::vector<int> circuit_cts;
    for (int c = 0; c < num_cts; ++c) {
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kCircuit ||
          HasEnforcementLiteral(ct)) {
        continue;
      }
      circuit_cts.push_back(c);
      const CircuitConstraintProto& cir = ct.circuit();
      for (int a = 0; a < cir.tails_size(); ++a) {
        if (cir.tails(a) == cir.heads(a)) continue;
        lit_to_circuit_arcs[cir.literals(a)].push_back(
            {c, cir.tails(a), cir.heads(a), cir.literals(a)});
      }
    }

    if (!circuit_cts.empty() && !machines_.empty()) {
      // Collect setup-precedence edges enforced by circuit arc literals.
      struct SetupEdge {
        int ct_idx;
        int from_iv;  // -1 for init_setup_est (1-var bound).
        int to_iv;
        int64_t setup;  // Extra setup beyond dur[from_iv] (or init_est).
      };
      // Key: (circuit_ct, tail, head) -> list of SetupEdges.
      absl::flat_hash_map<int, std::vector<std::tuple<int, int, SetupEdge>>>
          circuit_edges;

      for (int c = 0; c < num_cts; ++c) {
        const ConstraintProto& ct = model.constraints(c);
        if (ct.constraint_case() != ConstraintProto::kLinear ||
            ct.enforcement_literal_size() != 1) {
          continue;
        }
        const int enf = ct.enforcement_literal(0);
        auto arc_it = lit_to_circuit_arcs.find(enf);
        if (arc_it == lit_to_circuit_arcs.end()) continue;

        const LinearConstraintProto& lin = ct.linear();
        const Domain rhs = ReadDomainFromProto(lin);
        int64_t min_act = 0;
        int64_t max_act = 0;
        if (rhs.NumIntervals() != 1 ||
            !ComputeLinearActivityBounds(lin, var_domains_, &min_act,
                                         &max_act)) {
          continue;
        }
        const bool has_real_lb = rhs.Min() > min_act;
        const bool has_real_ub = rhs.Max() < max_act;

        // Pattern A: 1-var lower bound `arc => start[iv] >= init_est`.
        if (lin.vars_size() == 1) {
          const int v = lin.vars(0);
          const int64_t coeff = lin.coeffs(0);
          int64_t lb_v = kint64min;
          if (coeff == 1 && has_real_lb && !has_real_ub) {
            lb_v = rhs.Min();
          } else if (coeff == -1 && !has_real_lb && has_real_ub) {
            lb_v = -rhs.Max();
          } else {
            continue;
          }
          auto sit = start_var_to_intervals.find(v);
          if (sit == start_var_to_intervals.end()) continue;
          for (const int iv_idx : sit->second) {
            if (intervals_[iv_idx].start.coeff != 1) continue;
            const int64_t init_est = lb_v + intervals_[iv_idx].start.offset;
            for (const CircuitArcRef& ar : arc_it->second) {
              circuit_edges[ar.circuit_ct].push_back(
                  {ar.tail, ar.head, {c, -1, iv_idx, init_est}});
            }
          }
        } else if (lin.vars_size() == 2) {
          // Pattern B: 2-var precedence `arc => start[b] - start/end[a] >= d`.
          const int v0 = lin.vars(0);
          const int v1 = lin.vars(1);
          const int64_t c0 = lin.coeffs(0);
          const int64_t c1 = lin.coeffs(1);
          if (std::abs(c0) != 1 || std::abs(c1) != 1 || c0 != -c1) continue;
          int pos_v = -1;
          int neg_v = -1;
          int64_t min_diff = kint64min;
          if (has_real_lb && !has_real_ub) {
            pos_v = (c0 == 1) ? v0 : v1;
            neg_v = (c0 == 1) ? v1 : v0;
            min_diff = rhs.Min();
          } else if (has_real_ub && !has_real_lb) {
            pos_v = (c0 == -1) ? v0 : v1;
            neg_v = (c0 == -1) ? v1 : v0;
            min_diff = -rhs.Max();
          } else {
            continue;
          }
          auto b_it = start_var_to_intervals.find(pos_v);
          if (b_it == start_var_to_intervals.end()) continue;
          auto a_end_it = end_var_to_intervals.find(neg_v);
          auto a_start_it = start_var_to_intervals.find(neg_v);
          for (const int iv_b : b_it->second) {
            if (intervals_[iv_b].start.coeff != 1) continue;
            if (a_end_it != end_var_to_intervals.end()) {
              for (const int iv_a : a_end_it->second) {
                if (iv_a == iv_b || intervals_[iv_a].end.coeff != 1) continue;
                const int64_t setup = min_diff + intervals_[iv_b].start.offset -
                                      intervals_[iv_a].end.offset;
                if (setup < 0) continue;
                for (const CircuitArcRef& ar : arc_it->second) {
                  circuit_edges[ar.circuit_ct].push_back(
                      {ar.tail, ar.head, {c, iv_a, iv_b, setup}});
                }
              }
            }
            if (a_start_it != start_var_to_intervals.end()) {
              for (const int iv_a : a_start_it->second) {
                if (iv_a == iv_b || intervals_[iv_a].start.coeff != 1) continue;
                // In SDST models, `iv_a.size` may be variable (`dur + setup`),
                // with `min_dur` equal to the base processing duration.
                const int64_t setup = min_diff + intervals_[iv_b].start.offset -
                                      intervals_[iv_a].start.offset -
                                      intervals_[iv_a].min_dur;
                if (setup < 0) continue;
                for (const CircuitArcRef& ar : arc_it->second) {
                  circuit_edges[ar.circuit_ct].push_back(
                      {ar.tail, ar.head, {c, iv_a, iv_b, setup}});
                }
              }
            }
          }
        }
      }

      // Match each circuit to a unique `NoOverlapPrimitive`.
      for (const int cir_ct : circuit_cts) {
        auto ce_it = circuit_edges.find(cir_ct);
        if (ce_it == circuit_edges.end()) continue;
        // Infer node -> interval mapping from edges.
        absl::flat_hash_map<int, int> node_to_iv;
        bool consistent = true;
        for (const auto& [tail, head, se] : ce_it->second) {
          if (se.from_iv >= 0) {
            auto [it1, ins1] = node_to_iv.emplace(tail, se.from_iv);
            if (!ins1 && it1->second != se.from_iv) consistent = false;
          }
          auto [it2, ins2] = node_to_iv.emplace(head, se.to_iv);
          if (!ins2 && it2->second != se.to_iv) consistent = false;
        }
        if (!consistent || node_to_iv.empty()) continue;

        // Find the machine containing all mapped intervals.
        int matched_m = -1;
        for (int m = 0; m < static_cast<int>(machines_.size()); ++m) {
          if (machines_[m].setup.valid()) continue;
          if (machines_[m].intervals.size() != node_to_iv.size()) continue;
          absl::flat_hash_set<int> m_ivs(machines_[m].intervals.begin(),
                                         machines_[m].intervals.end());
          bool all_in = true;
          for (const auto& [node, iv] : node_to_iv) {
            if (!m_ivs.contains(iv)) {
              all_in = false;
              break;
            }
          }
          if (all_in) {
            matched_m = m;
            break;
          }
        }
        if (matched_m < 0) continue;

        NoOverlapPrimitive& mach = machines_[matched_m];
        const int sz = static_cast<int>(mach.intervals.size());
        absl::flat_hash_map<int, int> iv_to_local;
        for (int i = 0; i < sz; ++i) iv_to_local[mach.intervals[i]] = i;

        MachineSetupPrimitive setup;
        setup.circuit_proto_ct = cir_ct;
        setup.local_to_node.assign(sz, -1);
        absl::flat_hash_map<int, int> node_to_local;
        for (const auto& [node, iv] : node_to_iv) {
          const int loc = iv_to_local[iv];
          setup.local_to_node[loc] = node;
          node_to_local[node] = loc;
        }

        // Identify the dummy depot node (only node in circuit not in
        // `node_to_local`).
        const CircuitConstraintProto& cir = model.constraints(cir_ct).circuit();
        int depot = -1;
        for (int a = 0; a < cir.tails_size(); ++a) {
          for (const int n : {cir.tails(a), cir.heads(a)}) {
            if (!node_to_local.contains(n)) {
              if (depot == -1) {
                depot = n;
              } else if (depot != n) {
                depot = -2;
              }
            }
          }
        }
        if (depot < 0) continue;
        setup.depot_node = depot;
        setup.init_setup_est.assign(sz, 0);
        setup.setup_time.assign(sz, std::vector<int64_t>(sz, 0));
        setup.arc_lit.assign(sz, std::vector<int>(sz, kNoLiteral));
        setup.depot_out_lit.assign(sz, kNoLiteral);
        setup.depot_in_lit.assign(sz, kNoLiteral);

        for (int a = 0; a < cir.tails_size(); ++a) {
          const int t = cir.tails(a);
          const int h = cir.heads(a);
          const int lit = cir.literals(a);
          if (t == depot && node_to_local.contains(h)) {
            setup.depot_out_lit[node_to_local[h]] = lit;
          } else if (h == depot && node_to_local.contains(t)) {
            setup.depot_in_lit[node_to_local[t]] = lit;
          } else if (node_to_local.contains(t) && node_to_local.contains(h)) {
            setup.arc_lit[node_to_local[t]][node_to_local[h]] = lit;
          }
        }

        for (const auto& [tail, head, se] : ce_it->second) {
          if (tail == depot && se.from_iv < 0 && node_to_local.contains(head)) {
            const int lb = node_to_local[head];
            setup.init_setup_est[lb] =
                std::max(setup.init_setup_est[lb], se.setup);
            constraint_roles_[se.ct_idx] = ConstraintRole::kOwned;
          } else if (se.from_iv >= 0 && node_to_local.contains(tail) &&
                     node_to_local.contains(head)) {
            const int la = node_to_local[tail];
            const int lb = node_to_local[head];
            setup.setup_time[la][lb] =
                std::max(setup.setup_time[la][lb], se.setup);
            constraint_roles_[se.ct_idx] = ConstraintRole::kOwned;
          }
        }
        mach.setup = std::move(setup);
        constraint_roles_[cir_ct] = ConstraintRole::kOwned;
        has_setup_circuits_ = true;

        // Also own arc-enforced interval-size equality rows:
        //   `arc(a -> b) => size[iv_a] == dur_a + setup(a, b)`
        // (and `arc(a -> depot) => size[iv_a] == dur_a`).
        absl::flat_hash_map<int, int> size_var_to_local;
        for (int loc = 0; loc < sz; ++loc) {
          const IntervalPrimitive& iv = intervals_[mach.intervals[loc]];
          if (!iv.size.is_constant() && iv.size.coeff == 1) {
            size_var_to_local[iv.size.var] = loc;
          }
        }
        if (!size_var_to_local.empty()) {
          absl::flat_hash_set<int> mach_arc_lits;
          for (const int l : mach.setup.depot_out_lit) {
            if (l != kNoLiteral) mach_arc_lits.insert(l);
          }
          for (const int l : mach.setup.depot_in_lit) {
            if (l != kNoLiteral) mach_arc_lits.insert(l);
          }
          for (const auto& row : mach.setup.arc_lit) {
            for (const int l : row) {
              if (l != kNoLiteral) mach_arc_lits.insert(l);
            }
          }
          for (int c = 0; c < num_cts; ++c) {
            if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
            const ConstraintProto& ct = model.constraints(c);
            if (ct.constraint_case() != ConstraintProto::kLinear ||
                ct.enforcement_literal_size() != 1 ||
                ct.linear().vars_size() != 1) {
              continue;
            }
            if (!mach_arc_lits.contains(ct.enforcement_literal(0))) continue;
            if (size_var_to_local.contains(ct.linear().vars(0))) {
              constraint_roles_[c] = ConstraintRole::kOwned;
            }
          }
        }
      }

      // Mark presolve 2-cycle / conflicting-arc `enf_bool_and` constraints
      // whose literals all belong to owned setup circuits as redundant.
      if (has_setup_circuits_) {
        absl::flat_hash_map<int, int> owned_arc_to_circuit;
        for (int m = 0; m < static_cast<int>(machines_.size()); ++m) {
          if (!machines_[m].setup.valid()) continue;
          const auto& s = machines_[m].setup;
          for (const int l : s.depot_out_lit) {
            if (l != kNoLiteral) owned_arc_to_circuit[l] = m;
          }
          for (const int l : s.depot_in_lit) {
            if (l != kNoLiteral) owned_arc_to_circuit[l] = m;
          }
          for (const auto& row : s.arc_lit) {
            for (const int l : row) {
              if (l != kNoLiteral) owned_arc_to_circuit[l] = m;
            }
          }
        }
        for (int c = 0; c < num_cts; ++c) {
          if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
          const ConstraintProto& ct = model.constraints(c);
          if (ct.constraint_case() != ConstraintProto::kBoolAnd ||
              ct.enforcement_literal_size() != 1) {
            continue;
          }
          auto it = owned_arc_to_circuit.find(ct.enforcement_literal(0));
          if (it == owned_arc_to_circuit.end()) continue;
          const int m = it->second;
          bool all_neg_same_cir = !ct.bool_and().literals().empty();
          for (const int lit : ct.bool_and().literals()) {
            auto nit = owned_arc_to_circuit.find(NegatedRef(lit));
            if (nit == owned_arc_to_circuit.end() || nit->second != m) {
              all_neg_same_cir = false;
              break;
            }
          }
          if (all_neg_same_cir) {
            constraint_roles_[c] = ConstraintRole::kRedundant;
          }
        }
      }
    }
  }

  // --- Step 3: Extract `CumulativePrimitive`s ---
  std::vector<std::vector<std::pair<int, int>>> interval_to_cums(
      intervals_.size());
  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kCumulative ||
        HasEnforcementLiteral(ct)) {
      continue;
    }
    const CumulativeConstraintProto& cp = ct.cumulative();
    if (!IsSimpleAffine(cp.capacity())) continue;
    CumulativePrimitive cum;
    cum.proto_ct = c;
    cum.capacity = GetAffineExpr(cp.capacity());
    cum.min_capacity = GetAffineExprMin(cum.capacity, model);
    cum.max_capacity = GetAffineExprMax(cum.capacity, model);
    bool all_ok = true;
    for (int i = 0; i < cp.intervals_size(); ++i) {
      auto it = proto_ct_to_interval_.find(cp.intervals(i));
      if (it == proto_ct_to_interval_.end() || !IsSimpleAffine(cp.demands(i))) {
        all_ok = false;
        break;
      }
      const int iv_idx = it->second;
      if (intervals_[iv_idx].is_barrier) continue;
      cum.intervals.push_back(iv_idx);
      cum.demands.push_back(GetAffineExpr(cp.demands(i)));
    }
    if (!all_ok) continue;
    const int cum_idx = static_cast<int>(cumulatives_.size());
    for (int i = 0; i < static_cast<int>(cum.intervals.size()); ++i) {
      interval_to_cums[cum.intervals[i]].push_back({cum_idx, i});
    }
    cumulatives_.push_back(std::move(cum));
    constraint_roles_[c] = ConstraintRole::kOwned;
  }

  // --- Step 4: Build Unified `TaskPrimitive`s (Single, FJSP Alt, ModeTask) ---
  // Index 1-enforced 1-var equalities `lit => var == val` and unenforced
  // linear equalities defining size/demand from booleans.
  struct LitVarVal {
    int ct_idx;
    int var;
    int64_t val;
  };
  absl::flat_hash_map<int, std::vector<LitVarVal>> lit_implied_vals;
  // Interval size and cumulative demand variables: presolve may relax
  // `lit => var == v` into `lit => var in [lo, hi]` (e.g. merged modes with
  // different durations); the smallest value is then implied (it satisfies
  // the constraint and uses the least time / capacity).
  absl::flat_hash_set<int> size_or_demand_vars;
  for (const IntervalPrimitive& iv : intervals_) {
    if (!iv.size.is_constant()) size_or_demand_vars.insert(iv.size.var);
  }
  for (const CumulativePrimitive& cum : cumulatives_) {
    for (const AffineExpr& dem : cum.demands) {
      if (!dem.is_constant()) size_or_demand_vars.insert(dem.var);
    }
  }
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.enforcement_literal_size() != 1) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() != 1) continue;
    const Domain rhs = ReadDomainFromProto(lin);
    const int64_t coeff = lin.coeffs(0);
    if (!rhs.IsFixed()) {
      const Domain values = rhs.IntersectionWith(var_domains_[lin.vars(0)]);
      if (coeff == 1 && !values.IsEmpty() &&
          size_or_demand_vars.contains(lin.vars(0))) {
        lit_implied_vals[ct.enforcement_literal(0)].push_back(
            {c, lin.vars(0), values.Min()});
      }
      continue;
    }
    if (coeff == 0 || rhs.FixedValue() % coeff != 0) continue;
    lit_implied_vals[ct.enforcement_literal(0)].push_back(
        {c, lin.vars(0), rhs.FixedValue() / coeff});
  }

  // Mode-class Booleans: presolve may encode a 0/1 demand (or resource term)
  // `x` of a task whose modes are chosen by `exactly_one(A ∪ B)` (A, B
  // disjoint and non-empty) as the pair `at_most_one({~x} ∪ A)` and
  // `at_most_one({x} ∪ B)`. Then `x` is a function of the mode (1 in the modes
  // of A, 0 in those of B): it becomes an implied value of each mode literal
  // and both `at_most_one`s are owned with the modes.
  {
    absl::flat_hash_map<int, int> lit_to_exo;
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kExactlyOne ||
          HasEnforcementLiteral(ct)) {
        continue;
      }
      for (const int lit : ct.exactly_one().literals()) lit_to_exo[lit] = c;
    }
    // For each `x` literal (`x` or `~x`), the `at_most_one`s with `x` and the
    // other literals all in one `exactly_one`.
    struct ModeClassAmo {
      int ct_idx;
      int exo_ct;
      std::vector<int> others;
    };
    absl::flat_hash_map<int, std::vector<ModeClassAmo>> lit_to_amos;
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kAtMostOne ||
          HasEnforcementLiteral(ct)) {
        continue;
      }
      // Exactly one literal (`x` or `~x`) must be outside the `exactly_one`s,
      // all the others in the same one.
      int x_lit = kNoLiteral;
      ModeClassAmo amo{.ct_idx = c, .exo_ct = -1, .others = {}};
      bool ok = true;
      for (const int lit : ct.at_most_one().literals()) {
        const auto it = lit_to_exo.find(lit);
        if (it == lit_to_exo.end()) {
          if (x_lit != kNoLiteral || lit_to_exo.contains(NegatedRef(lit))) {
            ok = false;
            break;
          }
          x_lit = lit;
          continue;
        }
        if (amo.exo_ct >= 0 && amo.exo_ct != it->second) {
          ok = false;
          break;
        }
        amo.exo_ct = it->second;
        amo.others.push_back(lit);
      }
      if (ok && x_lit != kNoLiteral && amo.exo_ct >= 0) {
        lit_to_amos[x_lit].push_back(std::move(amo));
      }
    }
    // Sorted for a deterministic order of `lit_implied_vals`.
    std::vector<int> x_vars;
    for (const auto& [x_lit, unused] : lit_to_amos) {
      x_vars.push_back(PositiveRef(x_lit));
    }
    gtl::STLSortAndRemoveDuplicates(&x_vars);
    // Start variables of the intervals whose size or demand is driven by
    // each variable.
    absl::flat_hash_map<int, std::vector<int>> var_to_driven_starts;
    for (const IntervalPrimitive& iv : intervals_) {
      if (!iv.size.is_constant() && iv.start.var >= 0) {
        var_to_driven_starts[iv.size.var].push_back(iv.start.var);
      }
    }
    for (const CumulativePrimitive& cum : cumulatives_) {
      for (int i = 0; i < static_cast<int>(cum.intervals.size()); ++i) {
        const AffineExpr& dem = cum.demands[i];
        const int sv = intervals_[cum.intervals[i]].start.var;
        if (!dem.is_constant() && sv >= 0) {
          var_to_driven_starts[dem.var].push_back(sv);
        }
      }
    }
    // A one-sided `x` must only drive intervals of the task chosen by the
    // `exactly_one` (otherwise it is another task's mode literal and the
    // `at_most_one` a mode-compatibility constraint).
    auto drives_only_exo_task = [&](int x, int exo_ct) {
      const auto x_it = var_to_driven_starts.find(x);
      if (x_it == var_to_driven_starts.end()) return false;
      absl::flat_hash_set<int> exo_starts;
      for (const int lit : model.constraints(exo_ct).exactly_one().literals()) {
        std::vector<int> vars = {PositiveRef(lit)};
        if (const auto it = lit_implied_vals.find(lit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) vars.push_back(lvv.var);
        }
        for (const int v : vars) {
          if (const auto it = var_to_driven_starts.find(v);
              it != var_to_driven_starts.end()) {
            exo_starts.insert(it->second.begin(), it->second.end());
          }
        }
      }
      // When the `exactly_one` drives nothing itself (all its modes only
      // differ through `x`), `x` must drive a single task.
      if (exo_starts.empty()) {
        return absl::c_all_of(
            x_it->second, [&](int sv) { return sv == x_it->second.front(); });
      }
      return absl::c_all_of(x_it->second,
                            [&](int sv) { return exo_starts.contains(sv); });
    };
    // `x` is 1 in the modes of A and 0 in those of B. When only one side
    // exists, `x` is free in the other modes; Step 5b then splits those modes
    // on `x`.
    for (const int x_lit : x_vars) {
      const auto zero_it = lit_to_amos.find(x_lit);             // {x} ∪ B.
      const auto one_it = lit_to_amos.find(NegatedRef(x_lit));  // {~x} ∪ A.
      const ModeClassAmo* zero_amo = nullptr;
      const ModeClassAmo* one_amo = nullptr;
      if (zero_it != lit_to_amos.end()) {
        if (zero_it->second.size() != 1) continue;
        zero_amo = &zero_it->second[0];
      }
      if (one_it != lit_to_amos.end()) {
        if (one_it->second.size() != 1) continue;
        one_amo = &one_it->second[0];
      }
      if (zero_amo == nullptr || one_amo == nullptr) {
        const int exo_ct =
            zero_amo != nullptr ? zero_amo->exo_ct : one_amo->exo_ct;
        if (!drives_only_exo_task(x_lit, exo_ct)) continue;
      }
      if (zero_amo != nullptr && one_amo != nullptr) {
        if (zero_amo->exo_ct != one_amo->exo_ct) continue;
        // A literal in both A and B would make its mode infeasible.
        if (absl::c_any_of(one_amo->others, [&](int lit) {
              return absl::c_linear_search(zero_amo->others, lit);
            })) {
          continue;
        }
      }
      if (one_amo != nullptr) {
        for (const int lit : one_amo->others) {
          lit_implied_vals[lit].push_back({one_amo->ct_idx, x_lit, 1});
        }
      }
      if (zero_amo != nullptr) {
        for (const int lit : zero_amo->others) {
          lit_implied_vals[lit].push_back({zero_amo->ct_idx, x_lit, 0});
        }
      }
    }
  }

  // Also index unenforced linear equalities `target_var == sum c_i * b_i + off`
  // where all `b_i` are boolean variables.
  struct LinearBoolDef {
    int ct_idx = -1;
    int target_var = -1;
    int64_t offset = 0;
    absl::flat_hash_map<int, int64_t> bool_var_coeffs;
  };
  absl::flat_hash_map<int, LinearBoolDef> var_to_linear_bool_def;
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        HasEnforcementLiteral(ct)) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() < 2) continue;
    const Domain rhs = ReadDomainFromProto(lin);
    if (!rhs.IsFixed()) continue;

    int non_bool_idx = -1;
    int num_non_bool = 0;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = lin.vars(i);
      const bool is_b =
          var_domains_[v].Min() >= 0 && var_domains_[v].Max() <= 1;
      if (!is_b) {
        non_bool_idx = i;
        ++num_non_bool;
      }
    }
    if (num_non_bool != 1) continue;
    const int64_t tc = lin.coeffs(non_bool_idx);
    if (tc != 1 && tc != -1) continue;

    LinearBoolDef def;
    def.ct_idx = c;
    def.target_var = lin.vars(non_bool_idx);
    // tc * target + sum c_i b_i == rhs => target = (rhs - sum c_i b_i) / tc.
    def.offset = (tc == 1) ? rhs.FixedValue() : -rhs.FixedValue();
    for (int i = 0; i < lin.vars_size(); ++i) {
      if (i == non_bool_idx) continue;
      def.bool_var_coeffs[lin.vars(i)] =
          (tc == 1) ? -lin.coeffs(i) : lin.coeffs(i);
    }
    var_to_linear_bool_def.emplace(def.target_var, std::move(def));
  }

  std::vector<bool> interval_claimed(intervals_.size(), false);
  interval_to_task_.assign(intervals_.size(), -1);

  // Helper: populates `TaskMode` machines/cum_demands/est/lst/duration/cost for
  // a set of active intervals and optional implied var map.
  auto populate_mode = [&](int mode_lit, absl::Span<const int> active_ivs,
                           const absl::flat_hash_map<int, int64_t>& implied,
                           TaskMode* mode) {
    mode->mode_lit = mode_lit;
    mode->active_intervals.assign(active_ivs.begin(), active_ivs.end());
    mode->est = kint64min;
    mode->lst = kint64max;
    mode->duration = 0;
    if (mode_lit != kNoLiteral && mode_lit != kImplicitAllFalseLit) {
      const int v = PositiveRef(mode_lit);
      mode->fixed_cost =
          RefIsPositive(mode_lit) ? obj_coeffs_[v] : -obj_coeffs_[v];
    }

    auto eval_affine_with_implied = [&](const AffineExpr& expr,
                                        int64_t fallback) -> int64_t {
      if (expr.is_constant()) return expr.offset;
      auto it = implied.find(expr.var);
      if (it != implied.end()) return it->second * expr.coeff + expr.offset;
      return fallback;
    };

    for (const int iv_idx : active_ivs) {
      const IntervalPrimitive& iv = intervals_[iv_idx];
      mode->est = std::max(mode->est, iv.est);
      mode->lst = std::min(mode->lst, iv.lst);
      const int64_t dur = eval_affine_with_implied(iv.size, iv.min_dur);
      mode->duration = std::max(mode->duration, dur);
      for (const int m : interval_to_machines[iv_idx]) {
        mode->machines.push_back(m);
      }
      for (const auto& [cum_idx, pos] : interval_to_cums[iv_idx]) {
        const AffineExpr& dem_expr = cumulatives_[cum_idx].demands[pos];
        const int64_t dem = eval_affine_with_implied(
            dem_expr, GetAffineExprMin(dem_expr, model));
        if (dem > 0) {
          mode->cum_demands.push_back({cum_idx, dem});
        }
      }
    }
    if (mode->est == kint64min) mode->est = 0;
    absl::c_sort(mode->machines);
    mode->machines.erase(
        std::unique(mode->machines.begin(), mode->machines.end()),
        mode->machines.end());
    for (const auto& [v, val] : implied) {
      mode->implied_var_vals.push_back({v, val});
    }
    absl::c_sort(mode->implied_var_vals);
  };

  // Helper: attach any unclaimed mandatory main interval sharing `start_var`.
  auto find_shared_main_intervals = [&](int start_var,
                                        std::vector<int>* main_ivs) {
    if (start_var < 0) return;
    auto it = start_var_to_intervals.find(start_var);
    if (it == start_var_to_intervals.end()) return;
    for (const int iv_idx : it->second) {
      if (!interval_claimed[iv_idx] && !intervals_[iv_idx].is_optional &&
          !intervals_[iv_idx].is_barrier) {
        main_ivs->push_back(iv_idx);
      }
    }
  };

  // Collect EXO / AMO candidate groups (both FJSP alternatives and MRCPSP
  // ModeTasks).
  struct BoolGroupCand {
    int ct_idx;
    std::vector<int> lits;
    bool is_exo;
  };
  std::vector<BoolGroupCand> bool_groups;
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (HasEnforcementLiteral(ct)) continue;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      bool_groups.push_back(
          {c,
           std::vector<int>(ct.exactly_one().literals().begin(),
                            ct.exactly_one().literals().end()),
           /*is_exo=*/true});
    } else if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      bool_groups.push_back(
          {c,
           std::vector<int>(ct.at_most_one().literals().begin(),
                            ct.at_most_one().literals().end()),
           /*is_exo=*/false});
    }
  }
  // Also recognize canonical size-2 `at_most_one {a, b}` encoded by CP-SAT
  // presolve as `enforcement_literal: a, bool_and { literals: NegatedRef(b) }`
  // when both `a` and `b` control optional intervals sharing a `start` var.
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() == ConstraintProto::kBoolAnd &&
        ct.enforcement_literal_size() == 1 &&
        ct.bool_and().literals_size() == 1) {
      const int a = ct.enforcement_literal(0);
      const int b = NegatedRef(ct.bool_and().literals(0));
      if (a != b && a != NegatedRef(b) && pres_lit_to_intervals.contains(a) &&
          pres_lit_to_intervals.contains(b)) {
        bool_groups.push_back({c, {a, b}, /*is_exo=*/false});
      }
    }
  }

  // Track which variables are defined by a mode group for NonRenewable lookup.
  absl::flat_hash_map<int, std::pair<int, int>> mode_lit_to_task_mode;
  absl::flat_hash_map<int, int> mode_var_to_task;

  // Step 4a: Process EXO/AMO groups matching optional intervals (FJSP / split
  // MRCPSP) OR linearly driving an interval's size/demand (`rcpsp_mm`).
  for (const BoolGroupCand& bg : bool_groups) {
    if (bg.lits.size() < 2) continue;
    // An `at_most_one` reusing a literal that already selects a mode of
    // another task is a mode-compatibility constraint (e.g. `at_most_one {~b,
    // m1, m2}` after presolve), not the mode choice of a new task: it stays
    // residual.
    if (!bg.is_exo && absl::c_any_of(bg.lits, [&](int lit) {
          return mode_lit_to_task_mode.contains(lit) ||
                 mode_lit_to_task_mode.contains(NegatedRef(lit));
        })) {
      continue;
    }

    // Check if literals (or their negations, e.g. `~m2` when modes m0 and m1
    // share identical demand in 3-mode `rcpsp_mm`) correspond to unclaimed
    // optional intervals.
    int num_lits_with_opt_iv = 0;
    int shared_start = -2;
    for (const int lit : bg.lits) {
      bool has_unclaimed = false;
      for (const int check_lit : {lit, NegatedRef(lit)}) {
        auto it = pres_lit_to_intervals.find(check_lit);
        if (it == pres_lit_to_intervals.end()) continue;
        for (const int iv_idx : it->second) {
          if (!interval_claimed[iv_idx]) {
            has_unclaimed = true;
            const int sv = intervals_[iv_idx].start.var;
            if (shared_start == -2) {
              shared_start = sv;
            } else if (shared_start != sv) {
              shared_start = -1;
            }
          }
        }
      }
      if (has_unclaimed) ++num_lits_with_opt_iv;
    }

    // Case 1: FJSP / split-optional alternative group.
    // Also supports presolved MRCPSP tasks where `shared_start >= 0` and
    // `num_lits_with_opt_iv >= 1` (some modes may have 0 demand on a resource
    // and therefore no optional interval, only `lit => var == val`).
    const bool is_full_opt_exo =
        bg.is_exo && num_lits_with_opt_iv == static_cast<int>(bg.lits.size());
    const bool is_shared_start_opt_group =
        shared_start >= 0 && num_lits_with_opt_iv >= 1 &&
        (bg.is_exo || num_lits_with_opt_iv == static_cast<int>(bg.lits.size()));
    if (is_full_opt_exo || is_shared_start_opt_group) {
      std::vector<int> main_ivs;
      if (shared_start >= 0)
        find_shared_main_intervals(shared_start, &main_ivs);

      TaskPrimitive task;
      const int task_idx = static_cast<int>(tasks_.size());
      for (const int m_iv : main_ivs) {
        interval_claimed[m_iv] = true;
        interval_to_task_[m_iv] = task_idx;
        task.intervals.push_back(m_iv);
      }

      // Also collect any linear-bool definitions driven purely by `bg.lits`.
      absl::flat_hash_set<int> g_bvars;
      for (const int lit : bg.lits) g_bvars.insert(PositiveRef(lit));
      std::vector<int> g_lin_defs;
      for (const auto& [var, def] : var_to_linear_bool_def) {
        bool subset = true;
        for (const auto& [bv, coeff] : def.bool_var_coeffs) {
          if (!g_bvars.contains(bv)) {
            subset = false;
            break;
          }
        }
        if (subset) {
          g_lin_defs.push_back(var);
          constraint_roles_[def.ct_idx] = ConstraintRole::kOwned;
          mode_var_to_task[var] = task_idx;
        }
      }

      // Claim all optional intervals controlled by `gl` or `NegatedRef(gl)`
      // (sharing `shared_start` when negated) up front so every mode knows
      // which negated-presence intervals are active in that mode.
      std::vector<std::pair<int, int>> neg_lit_opt_ivs;  // (gl, iv_idx)
      for (const int gl : bg.lits) {
        if (auto it = pres_lit_to_intervals.find(gl);
            it != pres_lit_to_intervals.end()) {
          for (const int iv_idx : it->second) {
            if (!interval_claimed[iv_idx]) {
              interval_claimed[iv_idx] = true;
              interval_to_task_[iv_idx] = task_idx;
              task.intervals.push_back(iv_idx);
            }
          }
        }
        if (shared_start >= 0) {
          if (auto nit = pres_lit_to_intervals.find(NegatedRef(gl));
              nit != pres_lit_to_intervals.end()) {
            for (const int iv_idx : nit->second) {
              if (!interval_claimed[iv_idx] &&
                  intervals_[iv_idx].start.var == shared_start) {
                interval_claimed[iv_idx] = true;
                interval_to_task_[iv_idx] = task_idx;
                task.intervals.push_back(iv_idx);
                neg_lit_opt_ivs.push_back({gl, iv_idx});
              }
            }
          }
        }
      }

      std::vector<int> mode_lits = bg.lits;
      if (!bg.is_exo) mode_lits.push_back(kImplicitAllFalseLit);

      for (int m_idx = 0; m_idx < static_cast<int>(mode_lits.size()); ++m_idx) {
        const int lit = mode_lits[m_idx];
        std::vector<int> active_ivs = main_ivs;
        if (lit != kImplicitAllFalseLit) {
          if (auto it = pres_lit_to_intervals.find(lit);
              it != pres_lit_to_intervals.end()) {
            for (const int iv_idx : it->second) {
              if (interval_to_task_[iv_idx] == task_idx) {
                active_ivs.push_back(iv_idx);
              }
            }
          }
        }
        // Any interval with `presence_lit == NegatedRef(gl)` is active iff
        // `lit != gl` (since `gl` is false in all other modes of the EXO/AMO).
        for (const auto& [gl, iv_idx] : neg_lit_opt_ivs) {
          if (lit != gl) active_ivs.push_back(iv_idx);
        }
        absl::flat_hash_map<int, int64_t> implied;
        for (const int gl : bg.lits) {
          const bool gl_true = (gl == lit);
          implied[PositiveRef(gl)] =
              RefIsPositive(gl) ? (gl_true ? 1 : 0) : (gl_true ? 0 : 1);
        }
        for (const int dv : g_lin_defs) {
          const LinearBoolDef& def = var_to_linear_bool_def[dv];
          int64_t val = def.offset;
          for (const int gl : bg.lits) {
            const bool gl_true = (gl == lit);
            const int bv = PositiveRef(gl);
            const int64_t bval =
                RefIsPositive(gl) ? (gl_true ? 1 : 0) : (gl_true ? 0 : 1);
            auto cit = def.bool_var_coeffs.find(bv);
            if (cit != def.bool_var_coeffs.end()) val += cit->second * bval;
          }
          implied[dv] = val;
        }
        if (lit != kImplicitAllFalseLit) {
          if (auto it = lit_implied_vals.find(lit);
              it != lit_implied_vals.end()) {
            for (const LitVarVal& lvv : it->second) {
              implied[lvv.var] = lvv.val;
              constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
              mode_var_to_task[lvv.var] = task_idx;
            }
          }
        }
        TaskMode mode;
        populate_mode(lit, active_ivs, implied, &mode);
        task.modes.push_back(std::move(mode));
        if (lit != kImplicitAllFalseLit) {
          mode_lit_to_task_mode[lit] = {task_idx, m_idx};
        }
      }
      task.start = intervals_[task.intervals[0]].start;
      task.shared_start_var = (shared_start >= 0);
      tasks_.push_back(std::move(task));
      constraint_roles_[bg.ct_idx] = ConstraintRole::kOwned;
      has_multi_mode_ = true;
      continue;
    }

    // Case 2: Clustered `ModeTask` (`rcpsp_mm` / `fzn_mrcpsp`) where mode lits
    // drive size/demand of an unclaimed mandatory interval via linear-bool def
    // or `lit => var == val` (with optional implicit all-false mode for AMO).
    absl::flat_hash_set<int> group_bool_vars;
    for (const int lit : bg.lits) group_bool_vars.insert(PositiveRef(lit));

    // Find all variables defined purely by `bg.lits` via linear equalities.
    std::vector<int> linear_def_vars;
    for (const auto& [var, def] : var_to_linear_bool_def) {
      bool subset = true;
      for (const auto& [bv, coeff] : def.bool_var_coeffs) {
        if (!group_bool_vars.contains(bv)) {
          subset = false;
          break;
        }
      }
      if (subset) linear_def_vars.push_back(var);
    }

    // Find all variables implied by `lit_implied_vals` across `bg.lits`, plus
    // the mode Boolean variables themselves (presolve frequently folds a 2- or
    // 3-mode duration/demand directly into `AffineExpr(mode_var, k, base)`).
    absl::flat_hash_set<int> driven_vars(linear_def_vars.begin(),
                                         linear_def_vars.end());
    for (const int lit : bg.lits) {
      driven_vars.insert(PositiveRef(lit));
      if (auto it = lit_implied_vals.find(lit); it != lit_implied_vals.end()) {
        for (const LitVarVal& lvv : it->second) driven_vars.insert(lvv.var);
      }
    }

    // Find unclaimed intervals whose size, demand, or presence is driven by
    // this mode group.
    std::vector<int> matched_mandatory_ivs;
    for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size());
         ++iv_idx) {
      if (interval_claimed[iv_idx] || intervals_[iv_idx].is_barrier ||
          intervals_[iv_idx].is_optional) {
        continue;
      }
      const IntervalPrimitive& iv = intervals_[iv_idx];
      bool driven =
          (!iv.size.is_constant() && driven_vars.contains(iv.size.var));
      if (!driven) {
        for (const auto& [cum_idx, pos] : interval_to_cums[iv_idx]) {
          const AffineExpr& dem = cumulatives_[cum_idx].demands[pos];
          if (!dem.is_constant() && driven_vars.contains(dem.var)) {
            driven = true;
            break;
          }
        }
      }
      if (driven) matched_mandatory_ivs.push_back(iv_idx);
    }

    if (matched_mandatory_ivs.empty()) {
      // Pure non-renewable / side-variable mode choice group (`rcpsp_mm` when
      // renewable demands and durations are identical across modes so presolve
      // collapsed the task's intervals).
      if (!bg.is_exo || driven_vars.size() <= bg.lits.size()) continue;
      bool any_lit_used = false;
      for (const int lit : bg.lits) {
        if (mode_lit_to_task_mode.contains(lit)) {
          any_lit_used = true;
          break;
        }
      }
      if (any_lit_used) continue;

      TaskPrimitive task;
      const int task_idx = static_cast<int>(tasks_.size());
      for (const int dv : linear_def_vars) {
        const LinearBoolDef& def = var_to_linear_bool_def[dv];
        constraint_roles_[def.ct_idx] = ConstraintRole::kOwned;
        mode_var_to_task[dv] = task_idx;
      }
      for (int m_idx = 0; m_idx < static_cast<int>(bg.lits.size()); ++m_idx) {
        const int lit = bg.lits[m_idx];
        absl::flat_hash_map<int, int64_t> implied;
        for (const int dv : linear_def_vars) {
          const LinearBoolDef& def = var_to_linear_bool_def[dv];
          int64_t val = def.offset;
          for (const int gl : bg.lits) {
            const bool gl_true = (gl == lit);
            const int bv = PositiveRef(gl);
            const int64_t bval =
                RefIsPositive(gl) ? (gl_true ? 1 : 0) : (gl_true ? 0 : 1);
            auto cit = def.bool_var_coeffs.find(bv);
            if (cit != def.bool_var_coeffs.end()) val += cit->second * bval;
          }
          implied[dv] = val;
        }
        if (auto it = lit_implied_vals.find(lit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) {
            implied[lvv.var] = lvv.val;
            constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
            mode_var_to_task[lvv.var] = task_idx;
          }
        }
        TaskMode mode;
        mode.mode_lit = lit;
        mode.duration = 0;
        mode.est = 0;
        mode.lst = 0;
        for (const auto& [v, val] : implied) {
          mode.implied_var_vals.push_back({v, val});
        }
        absl::c_sort(mode.implied_var_vals);
        task.modes.push_back(std::move(mode));
        mode_lit_to_task_mode[lit] = {task_idx, m_idx};
      }
      task.start = AffineExpr();
      task.shared_start_var = true;
      tasks_.push_back(std::move(task));
      constraint_roles_[bg.ct_idx] = ConstraintRole::kOwned;
      has_multi_mode_ = true;
      continue;
    }

    // Presolve may merge a 0/1 demand variable of another task with one of
    // the group literals. When the matched intervals do not share a start
    // var, keep only those sharing the start var of the intervals whose size
    // is driven by the group (if that start var is unique).
    {
      int size_sv = -2;
      for (const int iv_idx : matched_mandatory_ivs) {
        const IntervalPrimitive& iv = intervals_[iv_idx];
        if (iv.size.is_constant() || !driven_vars.contains(iv.size.var)) {
          continue;
        }
        size_sv =
            (size_sv == -2 || size_sv == iv.start.var) ? iv.start.var : -1;
      }
      if (size_sv >= 0) {
        std::erase_if(matched_mandatory_ivs, [&](int iv_idx) {
          return intervals_[iv_idx].start.var != size_sv;
        });
      }
    }
    // Presolve may also merge a literal of the group with a mode literal of
    // another task (`exactly_one {a, b, c}` and `exactly_one {b, d, e}`): the
    // other task's intervals are then driven by a single group literal. Keep
    // the intervals driven by the most group literals.
    if (absl::c_any_of(matched_mandatory_ivs, [&](int iv_idx) {
          return intervals_[iv_idx].start.var !=
                 intervals_[matched_mandatory_ivs[0]].start.var;
        })) {
      std::vector<absl::flat_hash_set<int>> lit_vars(bg.lits.size());
      for (int k = 0; k < static_cast<int>(bg.lits.size()); ++k) {
        const int lit = bg.lits[k];
        lit_vars[k].insert(PositiveRef(lit));
        if (const auto it = lit_implied_vals.find(lit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) lit_vars[k].insert(lvv.var);
        }
        for (const int dv : linear_def_vars) {
          if (var_to_linear_bool_def[dv].bool_var_coeffs.contains(
                  PositiveRef(lit))) {
            lit_vars[k].insert(dv);
          }
        }
      }
      auto num_driving_lits = [&](int iv_idx) {
        std::vector<int> vars;
        const IntervalPrimitive& iv = intervals_[iv_idx];
        if (!iv.size.is_constant()) vars.push_back(iv.size.var);
        for (const auto& [cum_idx, pos] : interval_to_cums[iv_idx]) {
          const AffineExpr& dem = cumulatives_[cum_idx].demands[pos];
          if (!dem.is_constant()) vars.push_back(dem.var);
        }
        int count = 0;
        for (const absl::flat_hash_set<int>& lv : lit_vars) {
          if (absl::c_any_of(vars, [&](int v) { return lv.contains(v); })) {
            ++count;
          }
        }
        return count;
      };
      int best_count = 0;
      for (const int iv_idx : matched_mandatory_ivs) {
        best_count = std::max(best_count, num_driving_lits(iv_idx));
      }
      std::erase_if(matched_mandatory_ivs, [&](int iv_idx) {
        return num_driving_lits(iv_idx) < best_count;
      });
    }
    // Require all matched mandatory intervals to share one start var.
    const int sv = intervals_[matched_mandatory_ivs[0]].start.var;
    bool same_sv = (sv >= 0);
    for (const int iv_idx : matched_mandatory_ivs) {
      if (intervals_[iv_idx].start.var != sv) same_sv = false;
    }
    if (!same_sv) continue;

    // Build the multi-mode TaskPrimitive.
    TaskPrimitive task;
    const int task_idx = static_cast<int>(tasks_.size());
    for (const int iv_idx : matched_mandatory_ivs) {
      interval_claimed[iv_idx] = true;
      interval_to_task_[iv_idx] = task_idx;
      task.intervals.push_back(iv_idx);
    }
    // Also claim any optional intervals controlled by `gl` or `NegatedRef(gl)`
    // sharing `sv`.
    std::vector<std::pair<int, int>> neg_lit_opt_ivs;
    for (const int lit : bg.lits) {
      if (auto it = pres_lit_to_intervals.find(lit);
          it != pres_lit_to_intervals.end()) {
        for (const int iv_idx : it->second) {
          if (!interval_claimed[iv_idx] && intervals_[iv_idx].start.var == sv) {
            interval_claimed[iv_idx] = true;
            interval_to_task_[iv_idx] = task_idx;
            task.intervals.push_back(iv_idx);
          }
        }
      }
      if (auto nit = pres_lit_to_intervals.find(NegatedRef(lit));
          nit != pres_lit_to_intervals.end()) {
        for (const int iv_idx : nit->second) {
          if (!interval_claimed[iv_idx] && intervals_[iv_idx].start.var == sv) {
            interval_claimed[iv_idx] = true;
            interval_to_task_[iv_idx] = task_idx;
            task.intervals.push_back(iv_idx);
            neg_lit_opt_ivs.push_back({lit, iv_idx});
          }
        }
      }
    }
    // And optional intervals sharing `sv` whose presence is a Boolean implied
    // by the modes (e.g. a mode-class Boolean: demand interval present in a
    // subset of the modes).
    std::vector<std::pair<int, int>> implied_presence_ivs;  // (lit, iv).
    for (const int lit : bg.lits) {
      const auto it = lit_implied_vals.find(lit);
      if (it == lit_implied_vals.end()) continue;
      for (const LitVarVal& lvv : it->second) {
        if (!IsBooleanVar(var_domains_[lvv.var])) continue;
        for (const int pres : {lvv.var, NegatedRef(lvv.var)}) {
          const auto pit = pres_lit_to_intervals.find(pres);
          if (pit == pres_lit_to_intervals.end()) continue;
          for (const int iv_idx : pit->second) {
            if (interval_claimed[iv_idx] ||
                intervals_[iv_idx].start.var != sv) {
              continue;
            }
            interval_claimed[iv_idx] = true;
            interval_to_task_[iv_idx] = task_idx;
            task.intervals.push_back(iv_idx);
            implied_presence_ivs.push_back({pres, iv_idx});
          }
        }
      }
    }

    // Mark linear_def constraints as owned.
    for (const int dv : linear_def_vars) {
      const LinearBoolDef& def = var_to_linear_bool_def[dv];
      constraint_roles_[def.ct_idx] = ConstraintRole::kOwned;
      mode_var_to_task[dv] = task_idx;
    }

    std::vector<std::pair<int, int>> shared_lits;  // (lit, mode index).
    std::vector<int> mode_lits = bg.lits;
    if (!bg.is_exo) mode_lits.push_back(kImplicitAllFalseLit);

    for (int m_idx = 0; m_idx < static_cast<int>(mode_lits.size()); ++m_idx) {
      const int lit = mode_lits[m_idx];
      std::vector<int> active_ivs = matched_mandatory_ivs;
      if (lit != kImplicitAllFalseLit) {
        if (auto it = pres_lit_to_intervals.find(lit);
            it != pres_lit_to_intervals.end()) {
          for (const int iv_idx : it->second) {
            if (interval_to_task_[iv_idx] == task_idx) {
              active_ivs.push_back(iv_idx);
            }
          }
        }
      }
      for (const auto& [gl, iv_idx] : neg_lit_opt_ivs) {
        if (lit != gl) active_ivs.push_back(iv_idx);
      }
      absl::flat_hash_map<int, int64_t> implied;
      for (const int gl : bg.lits) {
        const bool gl_true = (gl == lit);
        implied[PositiveRef(gl)] =
            RefIsPositive(gl) ? (gl_true ? 1 : 0) : (gl_true ? 0 : 1);
      }
      // Evaluate linear-bool defs for this mode (only `lit` is true, all other
      // group literals are false).
      for (const int dv : linear_def_vars) {
        const LinearBoolDef& def = var_to_linear_bool_def[dv];
        int64_t val = def.offset;
        for (const int gl : bg.lits) {
          const bool gl_true = (gl == lit);
          const int bv = PositiveRef(gl);
          const int64_t bval =
              RefIsPositive(gl) ? (gl_true ? 1 : 0) : (gl_true ? 0 : 1);
          auto cit = def.bool_var_coeffs.find(bv);
          if (cit != def.bool_var_coeffs.end()) val += cit->second * bval;
        }
        implied[dv] = val;
      }
      if (lit != kImplicitAllFalseLit) {
        if (auto it = lit_implied_vals.find(lit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) {
            implied[lvv.var] = lvv.val;
            constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
            mode_var_to_task[lvv.var] = task_idx;
          }
        }
      }
      TaskMode mode;
      for (const auto& [pres, iv_idx] : implied_presence_ivs) {
        const auto vit = implied.find(PositiveRef(pres));
        if (vit != implied.end() &&
            vit->second == (RefIsPositive(pres) ? 1 : 0)) {
          active_ivs.push_back(iv_idx);
        }
      }
      populate_mode(lit, active_ivs, implied, &mode);
      task.modes.push_back(std::move(mode));
      if (lit == kImplicitAllFalseLit) {
        // The sentinel is not a literal: never shared, never indexed.
      } else if (const auto it = mode_lit_to_task_mode.find(lit);
                 it != mode_lit_to_task_mode.end() &&
                 it->second.first != task_idx) {
        // `lit` also selects a mode of an earlier task (merged equivalent
        // modes): both tasks must agree, see the conflicts added below.
        shared_lits.push_back({lit, m_idx});
      } else {
        mode_lit_to_task_mode[lit] = {task_idx, m_idx};
      }
    }
    task.start = intervals_[matched_mandatory_ivs[0]].start;
    task.shared_start_var = true;
    const int num_task_modes = static_cast<int>(task.modes.size());
    tasks_.push_back(std::move(task));
    constraint_roles_[bg.ct_idx] = ConstraintRole::kOwned;
    has_multi_mode_ = true;
    // A literal shared with an earlier task: forbid the pairs where only one
    // of the two tasks selects its mode.
    for (const auto& [lit, m_idx] : shared_lits) {
      const auto [other_task, other_mode] = mode_lit_to_task_mode.at(lit);
      const int num_other_modes =
          static_cast<int>(tasks_[other_task].modes.size());
      for (int m = 0; m < num_task_modes; ++m) {
        if (m == m_idx) continue;
        mode_conflicts_.push_back({.task1 = other_task,
                                   .mode1 = other_mode,
                                   .task2 = task_idx,
                                   .mode2 = m});
      }
      for (int m = 0; m < num_other_modes; ++m) {
        if (m == other_mode) continue;
        mode_conflicts_.push_back({.task1 = other_task,
                                   .mode1 = m,
                                   .task2 = task_idx,
                                   .mode2 = m_idx});
      }
    }
  }

  // Step 4b: Complementary `{p, ~p}` optional interval pairs (presolved 2-mode
  // FJSP without an explicit `exactly_one`, OR presolved 2-mode MRCPSP where
  // one mode has optional demand interval(s) sharing `start_var` with a
  // mandatory interval and the complementary mode has 0 demand).
  for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size()); ++iv_idx) {
    if (interval_claimed[iv_idx] || intervals_[iv_idx].is_barrier ||
        !intervals_[iv_idx].is_optional) {
      continue;
    }
    const int lit = intervals_[iv_idx].presence_lit;
    const int neg = NegatedRef(lit);

    std::vector<int> pos_ivs;
    for (const int i : pres_lit_to_intervals[lit]) {
      if (!interval_claimed[i]) pos_ivs.push_back(i);
    }
    std::vector<int> neg_ivs;
    if (auto neg_it = pres_lit_to_intervals.find(neg);
        neg_it != pres_lit_to_intervals.end()) {
      for (const int i : neg_it->second) {
        if (!interval_claimed[i]) neg_ivs.push_back(i);
      }
    }
    if (pos_ivs.empty()) continue;

    // Require a common start var if linking main intervals.
    const int sv = intervals_[pos_ivs[0]].start.var;
    bool same_sv = (sv >= 0);
    for (const int i : pos_ivs) {
      if (intervals_[i].start.var != sv) same_sv = false;
    }
    for (const int i : neg_ivs) {
      if (intervals_[i].start.var != sv) same_sv = false;
    }
    std::vector<int> main_ivs;
    if (same_sv) find_shared_main_intervals(sv, &main_ivs);
    // If `neg_ivs` is empty, only form a 2-mode task when sharing a mandatory
    // main interval (otherwise it is a genuinely optional task for Step 4c).
    if (neg_ivs.empty() && main_ivs.empty()) continue;

    TaskPrimitive task;
    const int task_idx = static_cast<int>(tasks_.size());
    for (const int m_iv : main_ivs) {
      interval_claimed[m_iv] = true;
      interval_to_task_[m_iv] = task_idx;
      task.intervals.push_back(m_iv);
    }
    for (const int i : pos_ivs) {
      interval_claimed[i] = true;
      interval_to_task_[i] = task_idx;
      task.intervals.push_back(i);
    }
    for (const int i : neg_ivs) {
      interval_claimed[i] = true;
      interval_to_task_[i] = task_idx;
      task.intervals.push_back(i);
    }

    // Collect any linear-bool defs driven purely by `PositiveRef(lit)`.
    const int bvar = PositiveRef(lit);
    std::vector<int> g_lin_defs;
    for (const auto& [var, def] : var_to_linear_bool_def) {
      if (def.bool_var_coeffs.size() == 1 &&
          def.bool_var_coeffs.contains(bvar)) {
        g_lin_defs.push_back(var);
        constraint_roles_[def.ct_idx] = ConstraintRole::kOwned;
        mode_var_to_task[var] = task_idx;
      }
    }

    const std::array<std::pair<int, std::vector<int>>, 2> branches = {
        std::make_pair(lit, pos_ivs), std::make_pair(neg, neg_ivs)};
    for (int m_idx = 0; m_idx < 2; ++m_idx) {
      const int mlit = branches[m_idx].first;
      std::vector<int> act = main_ivs;
      act.insert(act.end(), branches[m_idx].second.begin(),
                 branches[m_idx].second.end());
      absl::flat_hash_map<int, int64_t> implied;
      const int64_t bval = RefIsPositive(mlit) ? 1 : 0;
      implied[bvar] = bval;
      for (const int dv : g_lin_defs) {
        const LinearBoolDef& def = var_to_linear_bool_def[dv];
        implied[dv] = def.offset + def.bool_var_coeffs.at(bvar) * bval;
      }
      if (auto it = lit_implied_vals.find(mlit); it != lit_implied_vals.end()) {
        for (const LitVarVal& lvv : it->second) {
          implied[lvv.var] = lvv.val;
          constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
          mode_var_to_task[lvv.var] = task_idx;
        }
      }
      TaskMode mode;
      populate_mode(mlit, act, implied, &mode);
      task.modes.push_back(std::move(mode));
      mode_lit_to_task_mode[mlit] = {task_idx, m_idx};
    }
    task.start = intervals_[task.intervals[0]].start;
    task.shared_start_var = same_sv;
    tasks_.push_back(std::move(task));
    has_multi_mode_ = true;
  }

  // Step 4b2: Presolve-eliminated 2-mode tasks (`exactly_one {p, q}` reduced to
  // a single Boolean `b` with `q = ~b`), where `b` linearly drives a mandatory
  // interval's `size` or `demand` (common in `rcpsp_mm` and `fzn_mrcpsp`).
  for (int bvar = 0; bvar < num_vars_; ++bvar) {
    if (!IsBooleanVar(var_domains_[bvar])) continue;
    if (mode_lit_to_task_mode.contains(bvar) ||
        mode_lit_to_task_mode.contains(NegatedRef(bvar))) {
      continue;
    }
    std::vector<int> linear_def_vars;
    for (const auto& [var, def] : var_to_linear_bool_def) {
      if (def.bool_var_coeffs.size() == 1 &&
          def.bool_var_coeffs.contains(bvar)) {
        linear_def_vars.push_back(var);
      }
    }
    absl::flat_hash_set<int> driven_vars(linear_def_vars.begin(),
                                         linear_def_vars.end());
    for (const int mlit : {bvar, NegatedRef(bvar)}) {
      if (auto it = lit_implied_vals.find(mlit); it != lit_implied_vals.end()) {
        for (const LitVarVal& lvv : it->second) driven_vars.insert(lvv.var);
      }
    }
    // Also include `bvar` itself as a driven variable if an interval uses
    // `size = base + k*bvar` or `demand = base + k*bvar`.
    driven_vars.insert(bvar);

    std::vector<int> matched_mandatory_ivs;
    for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size());
         ++iv_idx) {
      if (interval_claimed[iv_idx] || intervals_[iv_idx].is_barrier ||
          intervals_[iv_idx].is_optional) {
        continue;
      }
      const IntervalPrimitive& iv = intervals_[iv_idx];
      bool driven =
          (!iv.size.is_constant() && driven_vars.contains(iv.size.var));
      if (!driven) {
        for (const auto& [cum_idx, pos] : interval_to_cums[iv_idx]) {
          const AffineExpr& dem = cumulatives_[cum_idx].demands[pos];
          if (!dem.is_constant() && driven_vars.contains(dem.var)) {
            driven = true;
            break;
          }
        }
      }
      if (driven) matched_mandatory_ivs.push_back(iv_idx);
    }

    if (matched_mandatory_ivs.empty()) {
      // Check if `bvar` drives pure NR auxiliary vars (excluding `bvar`
      // itself).
      if (driven_vars.size() <= 1) continue;
      // Avoid hijacking setup arcs or task start/end/optional presence bools.
      if (pres_lit_to_intervals.contains(bvar) ||
          pres_lit_to_intervals.contains(NegatedRef(bvar))) {
        continue;
      }
      TaskPrimitive task;
      const int task_idx = static_cast<int>(tasks_.size());
      for (const int dv : linear_def_vars) {
        constraint_roles_[var_to_linear_bool_def[dv].ct_idx] =
            ConstraintRole::kOwned;
        mode_var_to_task[dv] = task_idx;
      }
      const std::array<int, 2> mlits = {bvar, NegatedRef(bvar)};
      for (int m_idx = 0; m_idx < 2; ++m_idx) {
        const int mlit = mlits[m_idx];
        const int64_t bval = (m_idx == 0) ? 1 : 0;
        absl::flat_hash_map<int, int64_t> implied;
        for (const int dv : linear_def_vars) {
          const LinearBoolDef& def = var_to_linear_bool_def[dv];
          implied[dv] = def.offset + def.bool_var_coeffs.at(bvar) * bval;
        }
        if (auto it = lit_implied_vals.find(mlit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) {
            implied[lvv.var] = lvv.val;
            constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
            mode_var_to_task[lvv.var] = task_idx;
          }
        }
        TaskMode mode;
        mode.mode_lit = mlit;
        mode.duration = 0;
        mode.est = 0;
        mode.lst = 0;
        for (const auto& [v, val] : implied) {
          mode.implied_var_vals.push_back({v, val});
        }
        absl::c_sort(mode.implied_var_vals);
        task.modes.push_back(std::move(mode));
        mode_lit_to_task_mode[mlit] = {task_idx, m_idx};
      }
      task.start = AffineExpr();
      task.shared_start_var = true;
      tasks_.push_back(std::move(task));
      has_multi_mode_ = true;
      continue;
    }

    // Presolve may merge the equivalent mode literals of several tasks into
    // `bvar`: one 2-mode task per start variable, all sharing the literal and
    // forced to agree by mode conflicts.
    std::vector<int> group_svs;
    bool valid_svs = true;
    for (const int iv_idx : matched_mandatory_ivs) {
      const int iv_sv = intervals_[iv_idx].start.var;
      if (iv_sv < 0) valid_svs = false;
      if (!absl::c_linear_search(group_svs, iv_sv)) group_svs.push_back(iv_sv);
    }
    if (!valid_svs) continue;
    const std::vector<int> all_matched_ivs = std::move(matched_mandatory_ivs);
    int first_task = -1;
    for (const int sv : group_svs) {
      matched_mandatory_ivs.clear();
      for (const int iv_idx : all_matched_ivs) {
        if (intervals_[iv_idx].start.var == sv) {
          matched_mandatory_ivs.push_back(iv_idx);
        }
      }
      TaskPrimitive task;
      const int task_idx = static_cast<int>(tasks_.size());
      for (const int iv_idx : matched_mandatory_ivs) {
        interval_claimed[iv_idx] = true;
        interval_to_task_[iv_idx] = task_idx;
        task.intervals.push_back(iv_idx);
      }
      for (const int mlit : {bvar, NegatedRef(bvar)}) {
        if (auto it = pres_lit_to_intervals.find(mlit);
            it != pres_lit_to_intervals.end()) {
          for (const int iv_idx : it->second) {
            if (!interval_claimed[iv_idx] &&
                intervals_[iv_idx].start.var == sv) {
              interval_claimed[iv_idx] = true;
              interval_to_task_[iv_idx] = task_idx;
              task.intervals.push_back(iv_idx);
            }
          }
        }
      }
      for (const int dv : linear_def_vars) {
        constraint_roles_[var_to_linear_bool_def[dv].ct_idx] =
            ConstraintRole::kOwned;
        if (first_task < 0) mode_var_to_task[dv] = task_idx;
      }
      const std::array<int, 2> mlits = {bvar, NegatedRef(bvar)};
      for (int m_idx = 0; m_idx < 2; ++m_idx) {
        const int mlit = mlits[m_idx];
        const int64_t bval = (m_idx == 0) ? 1 : 0;
        std::vector<int> active_ivs = matched_mandatory_ivs;
        if (auto it = pres_lit_to_intervals.find(mlit);
            it != pres_lit_to_intervals.end()) {
          for (const int iv_idx : it->second) {
            if (interval_to_task_[iv_idx] == task_idx) {
              active_ivs.push_back(iv_idx);
            }
          }
        }
        absl::flat_hash_map<int, int64_t> implied;
        implied[bvar] = bval;
        for (const int dv : linear_def_vars) {
          const LinearBoolDef& def = var_to_linear_bool_def[dv];
          implied[dv] = def.offset + def.bool_var_coeffs.at(bvar) * bval;
        }
        if (auto it = lit_implied_vals.find(mlit);
            it != lit_implied_vals.end()) {
          for (const LitVarVal& lvv : it->second) {
            implied[lvv.var] = lvv.val;
            constraint_roles_[lvv.ct_idx] = ConstraintRole::kOwned;
            if (first_task < 0) mode_var_to_task[lvv.var] = task_idx;
          }
        }
        TaskMode mode;
        populate_mode(mlit, active_ivs, implied, &mode);
        task.modes.push_back(std::move(mode));
        if (first_task < 0) mode_lit_to_task_mode[mlit] = {task_idx, m_idx};
      }
      task.start = intervals_[matched_mandatory_ivs[0]].start;
      task.shared_start_var = true;
      tasks_.push_back(std::move(task));
      has_multi_mode_ = true;
      if (first_task < 0) {
        first_task = task_idx;
      } else {
        // Same literal value in both tasks: forbid the mixed mode pairs.
        mode_conflicts_.push_back(
            {.task1 = first_task, .mode1 = 0, .task2 = task_idx, .mode2 = 1});
        mode_conflicts_.push_back(
            {.task1 = first_task, .mode1 = 1, .task2 = task_idx, .mode2 = 0});
      }
    }
  }

  // Step 4c: Remaining standalone non-barrier intervals -> 1-mode tasks.
  for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size()); ++iv_idx) {
    if (interval_claimed[iv_idx] || intervals_[iv_idx].is_barrier) continue;
    TaskPrimitive task;
    const int task_idx = static_cast<int>(tasks_.size());
    interval_claimed[iv_idx] = true;
    interval_to_task_[iv_idx] = task_idx;
    task.start = intervals_[iv_idx].start;
    task.intervals.push_back(iv_idx);
    task.is_optional = intervals_[iv_idx].is_optional;
    task.optional_presence_lit = intervals_[iv_idx].presence_lit;
    if (task.is_optional) has_optional_tasks_ = true;

    absl::flat_hash_map<int, int64_t> empty_implied;
    TaskMode mode;
    populate_mode(kNoLiteral, {iv_idx}, empty_implied, &mode);
    task.modes.push_back(std::move(mode));
    tasks_.push_back(std::move(task));
  }

  for (const TaskPrimitive& task : tasks_) {
    if (!task.start.is_constant() &&
        var_domains_[task.start.var].NumIntervals() > 1) {
      has_holey_start_domains_ = true;
    }
  }

  // --- Step 5: Strip redundant FJSP clique-cumulative relaxations ---
  // Presolve adds a global `cumulative(cap = num_machines, demands = 1)` on
  // 47/50 `jssp_fjssp` instances. Detect and mark it redundant so pure
  // disjunctive engines run without cumulative overhead.
  if (!machines_.empty()) {
    for (int c_idx = 0; c_idx < static_cast<int>(cumulatives_.size());
         ++c_idx) {
      CumulativePrimitive& cum = cumulatives_[c_idx];
      if (!cum.capacity.is_constant()) continue;
      const int64_t cap = cum.capacity.constant_value();
      bool all_unit = true;
      absl::flat_hash_set<int> covered_machines;
      bool all_disjunctive = true;
      for (size_t i = 0; i < cum.intervals.size(); ++i) {
        if (!cum.demands[i].is_constant() ||
            cum.demands[i].constant_value() != 1) {
          all_unit = false;
          break;
        }
        const int iv_idx = cum.intervals[i];
        const int t_idx = interval_to_task_[iv_idx];
        if (t_idx < 0) {
          all_disjunctive = false;
          break;
        }
        // Every mode of `t_idx` must occupy >= 1 disjunctive machine.
        for (const TaskMode& mode : tasks_[t_idx].modes) {
          if (mode.machines.empty()) {
            all_disjunctive = false;
            break;
          }
          for (const int m : mode.machines) covered_machines.insert(m);
        }
        if (!all_disjunctive) break;
      }
      if (all_unit && all_disjunctive && !covered_machines.empty() &&
          static_cast<int64_t>(covered_machines.size()) <= cap) {
        cum.is_redundant = true;
        constraint_roles_[cum.proto_ct] = ConstraintRole::kRedundant;
      }
    }
  }

  // Purge redundant cumulatives from `TaskMode::cum_demands` and count active
  // cumulatives.
  for (const CumulativePrimitive& cum : cumulatives_) {
    if (!cum.is_redundant) ++num_active_cumulatives_;
  }
  if (num_active_cumulatives_ < static_cast<int>(cumulatives_.size())) {
    for (TaskPrimitive& task : tasks_) {
      for (TaskMode& mode : task.modes) {
        int new_size = 0;
        for (int i = 0; i < static_cast<int>(mode.cum_demands.size()); ++i) {
          if (!cumulatives_[mode.cum_demands[i].first].is_redundant) {
            mode.cum_demands[new_size++] = mode.cum_demands[i];
          }
        }
        mode.cum_demands.resize(new_size);
      }
    }
  }

  // --- Step 5b: Split modes on free Booleans in sizes and demands ---
  // A size or demand driven by a Boolean `b` that is neither a mode literal
  // nor implied by the mode is a hidden mode choice (e.g. presolve merged a
  // third mode into `size = 5 + b`, `b` also appearing in non-renewable
  // budgets). Such a mode is split into `b = 0` and `b = 1` (both with the
  // same mode literal), keeping only the value forced by a residual
  // `mode_lit => b` or `mode_lit => ~b`. Otherwise the mode would use the
  // smallest size while `b` is written by another (spurious) task.
  if (has_multi_mode_) {
    // `(literal, var) -> (value forced when the literal holds, constraint)`.
    absl::flat_hash_map<std::pair<int, int>, std::pair<int64_t, int>> forced;
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kBoolAnd ||
          ct.enforcement_literal_size() != 1 ||
          ct.bool_and().literals_size() != 1) {
        continue;
      }
      // `e => l` and its contrapositive `~l => ~e`.
      const int e = ct.enforcement_literal(0);
      const int l = ct.bool_and().literals(0);
      forced[{e, PositiveRef(l)}] = {RefIsPositive(l) ? 1 : 0, c};
      forced[{NegatedRef(l), PositiveRef(e)}] = {RefIsPositive(e) ? 0 : 1, c};
    }
    // Booleans in the sizes / demands of the intervals of each task. Only a
    // Boolean used by a single task is split (otherwise two tasks would write
    // it).
    auto bools_of_task = [&](const TaskPrimitive& task) {
      std::vector<int> vars;
      for (const int iv_idx : task.intervals) {
        const AffineExpr& size = intervals_[iv_idx].size;
        if (!size.is_constant() && IsBooleanVar(var_domains_[size.var])) {
          vars.push_back(size.var);
        }
        for (const auto& [cum_idx, pos] : interval_to_cums[iv_idx]) {
          const AffineExpr& dem = cumulatives_[cum_idx].demands[pos];
          if (!dem.is_constant() && IsBooleanVar(var_domains_[dem.var])) {
            vars.push_back(dem.var);
          }
        }
      }
      gtl::STLSortAndRemoveDuplicates(&vars);
      return vars;
    };
    absl::flat_hash_map<int, int> bool_var_num_tasks;
    for (const TaskPrimitive& task : tasks_) {
      for (const int v : bools_of_task(task)) ++bool_var_num_tasks[v];
    }
    auto is_free_bool = [&](int v, int t) {
      const TaskPrimitive& task = tasks_[t];
      const auto owner_it = mode_var_to_task.find(v);
      if (bool_var_num_tasks[v] != 1 || mode_lit_to_task_mode.contains(v) ||
          mode_lit_to_task_mode.contains(NegatedRef(v)) ||
          (owner_it != mode_var_to_task.end() && owner_it->second != t) ||
          pres_lit_to_intervals.contains(v) ||
          pres_lit_to_intervals.contains(NegatedRef(v))) {
        return false;
      }
      // Free in at least one mode (it may be implied in the others).
      return absl::c_any_of(task.modes, [v](const TaskMode& mode) {
        return !absl::c_any_of(mode.implied_var_vals,
                               [v](const auto& vv) { return vv.first == v; });
      });
    };
    // `task -> (old mode -> new modes)` for the split tasks.
    absl::flat_hash_map<int, std::vector<std::vector<int>>> split_old_to_new;
    for (int t = 0; t < static_cast<int>(tasks_.size()); ++t) {
      TaskPrimitive& task = tasks_[t];
      if (task.modes.size() < 2) continue;
      // TODO(user): split on several free Booleans (only the first is used).
      int b = -1;
      for (const int v : bools_of_task(task)) {
        if (is_free_bool(v, t)) {
          b = v;
          break;
        }
      }
      if (b < 0) continue;
      // Every mode not implying `b` is split, so that `b` is written in all
      // modes.
      std::vector<TaskMode> new_modes;
      // `old_to_new[m]`: the new modes split from old mode `m`.
      std::vector<std::vector<int>> old_to_new(task.modes.size());
      for (int old_m = 0; old_m < static_cast<int>(task.modes.size());
           ++old_m) {
        const TaskMode& mode = task.modes[old_m];
        if (absl::c_any_of(mode.implied_var_vals,
                           [b](const auto& vv) { return vv.first == b; })) {
          old_to_new[old_m].push_back(static_cast<int>(new_modes.size()));
          new_modes.push_back(mode);
          continue;
        }
        absl::flat_hash_map<int, int64_t> implied(mode.implied_var_vals.begin(),
                                                  mode.implied_var_vals.end());
        const auto f_it = forced.find({mode.mode_lit, b});
        for (const int64_t val : {0, 1}) {
          if (f_it != forced.end() && f_it->second.first != val) continue;
          implied[b] = val;
          TaskMode sub;
          populate_mode(mode.mode_lit, mode.active_intervals, implied, &sub);
          old_to_new[old_m].push_back(static_cast<int>(new_modes.size()));
          new_modes.push_back(std::move(sub));
        }
        if (f_it != forced.end()) {
          constraint_roles_[f_it->second.second] = ConstraintRole::kOwned;
        }
      }
      task.modes = std::move(new_modes);
      mode_var_to_task[b] = t;
      split_old_to_new[t] = std::move(old_to_new);
      // Mode literals now map to the first of their modes.
      for (int m = static_cast<int>(task.modes.size()) - 1; m >= 0; --m) {
        const int lit = task.modes[m].mode_lit;
        if (lit != kNoLiteral && lit != kImplicitAllFalseLit) {
          mode_lit_to_task_mode[lit] = {t, m};
        }
      }
    }
    // Mode conflicts refer to the old mode indices: expand each one to all the
    // modes split from it.
    if (!split_old_to_new.empty()) {
      auto new_modes_of = [&](int t, int m) -> std::vector<int> {
        const auto it = split_old_to_new.find(t);
        return it == split_old_to_new.end() ? std::vector<int>{m}
                                            : it->second[m];
      };
      std::vector<ModeConflict> new_conflicts;
      new_conflicts.reserve(mode_conflicts_.size());
      for (const ModeConflict& mc : mode_conflicts_) {
        for (const int m1 : new_modes_of(mc.task1, mc.mode1)) {
          for (const int m2 : new_modes_of(mc.task2, mc.mode2)) {
            new_conflicts.push_back({.task1 = mc.task1,
                                     .mode1 = m1,
                                     .task2 = mc.task2,
                                     .mode2 = m2});
          }
        }
      }
      mode_conflicts_ = std::move(new_conflicts);
    }
  }

  // --- Step 6: Extract `NonRenewablePrimitive`s over multi-mode tasks ---
  if (has_multi_mode_) {
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kLinear ||
          HasEnforcementLiteral(ct)) {
        continue;
      }
      const LinearConstraintProto& lin = ct.linear();
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() != 1 ||
          !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        continue;
      }
      const bool upper = (rhs.Min() <= min_act && rhs.Max() < max_act);
      const bool lower = (rhs.Max() >= max_act && rhs.Min() > min_act);
      if (!upper && !lower) continue;

      const int64_t sign = upper ? 1 : -1;
      int64_t cap = upper ? rhs.Max() : -rhs.Min();
      int64_t fixed_dem = 0;
      absl::flat_hash_map<int, std::vector<int64_t>> task_demands;
      std::vector<std::pair<int, int64_t>> free_bool_terms;
      bool all_mode_terms = true;

      for (int i = 0; i < lin.vars_size(); ++i) {
        const int v = lin.vars(i);
        const int64_t coeff = sign * lin.coeffs(i);
        if (var_domains_[v].IsFixed()) {
          fixed_dem += coeff * var_domains_[v].FixedValue();
          continue;
        }
        // Check if `v` is a mode literal or a mode-implied variable.
        auto pos_it = mode_lit_to_task_mode.find(v);
        auto neg_it = mode_lit_to_task_mode.find(NegatedRef(v));
        if (pos_it != mode_lit_to_task_mode.end()) {
          const int t = pos_it->second.first;
          auto& vec = task_demands[t];
          if (vec.empty()) vec.assign(tasks_[t].modes.size(), 0);
          // Several modes may share `v` (see Step 5b).
          for (size_t k = 0; k < vec.size(); ++k) {
            if (tasks_[t].modes[k].mode_lit == v) vec[k] += coeff;
          }
        } else if (neg_it != mode_lit_to_task_mode.end()) {
          const int t = neg_it->second.first;
          auto& vec = task_demands[t];
          if (vec.empty()) vec.assign(tasks_[t].modes.size(), 0);
          // 1 - lit: contributes `coeff` to all modes not selected by `~v`.
          for (size_t k = 0; k < vec.size(); ++k) {
            if (tasks_[t].modes[k].mode_lit != NegatedRef(v)) vec[k] += coeff;
          }
        } else if (auto mv_it = mode_var_to_task.find(v);
                   mv_it != mode_var_to_task.end()) {
          const int t = mv_it->second;
          auto& vec = task_demands[t];
          if (vec.empty()) vec.assign(tasks_[t].modes.size(), 0);
          bool found_all = true;
          for (size_t m = 0; m < tasks_[t].modes.size(); ++m) {
            bool found = false;
            for (const auto& [iv, val] : tasks_[t].modes[m].implied_var_vals) {
              if (iv == v) {
                vec[m] += coeff * val;
                found = true;
                break;
              }
            }
            if (!found) {
              found_all = false;
              break;
            }
          }
          if (!found_all) {
            all_mode_terms = false;
            break;
          }
        } else if (IsBooleanVar(var_domains_[v]) &&
                   !pres_lit_to_intervals.contains(v) &&
                   !pres_lit_to_intervals.contains(NegatedRef(v))) {
          // Presolve-reduced 2-mode NR-only Boolean (its `exactly_one` was
          // eliminated and renewable modes were identical).
          free_bool_terms.push_back({v, coeff});
        } else {
          all_mode_terms = false;
          break;
        }
      }

      if (!all_mode_terms || task_demands.empty()) continue;
      // Promote any free 2-mode NR Booleans into 0-interval 2-mode tasks so
      // `SelectFeasibleModes` and `WriteSolution` manage them natively.
      for (const auto& [bv, coeff] : free_bool_terms) {
        int t = -1;
        auto it = mode_lit_to_task_mode.find(bv);
        if (it != mode_lit_to_task_mode.end()) {
          t = it->second.first;
        } else {
          TaskPrimitive task;
          t = static_cast<int>(tasks_.size());
          TaskMode m0;
          m0.mode_lit = bv;
          TaskMode m1;
          m1.mode_lit = NegatedRef(bv);
          task.modes.push_back(std::move(m0));
          task.modes.push_back(std::move(m1));
          task.start = AffineExpr();
          task.shared_start_var = true;
          tasks_.push_back(std::move(task));
          mode_lit_to_task_mode[bv] = {t, 0};
          mode_lit_to_task_mode[NegatedRef(bv)] = {t, 1};
        }
        auto& vec = task_demands[t];
        if (vec.empty()) vec.assign(tasks_[t].modes.size(), 0);
        vec[0] += coeff;
      }
      NonRenewablePrimitive nr;
      nr.proto_ct = c;
      nr.capacity = cap;
      nr.fixed_demand = fixed_dem;
      for (auto& [t, vec] : task_demands) {
        nr.task_mode_demands.push_back({t, std::move(vec)});
      }
      absl::c_sort(nr.task_mode_demands);
      non_renewables_.push_back(std::move(nr));
      constraint_roles_[c] = ConstraintRole::kOwned;
    }
  }

  // Value of variable `v` in mode `m` of task `t`, when it is a function of
  // the mode: a mode literal of `t` (1 in its modes, 0 otherwise), a value
  // implied by the mode, or a linear definition over the mode literals of `t`.
  auto var_value_in_mode = [&](int t, int m, int v, int64_t* value) -> bool {
    const TaskPrimitive& task = tasks_[t];
    const int lit = task.modes[m].mode_lit;
    for (const TaskMode& tm : task.modes) {
      if (tm.mode_lit == v) {
        *value = lit == v ? 1 : 0;
        return true;
      }
      if (tm.mode_lit == NegatedRef(v)) {
        *value = lit == NegatedRef(v) ? 0 : 1;
        return true;
      }
    }
    for (const auto& [iv, val] : task.modes[m].implied_var_vals) {
      if (iv == v) {
        *value = val;
        return true;
      }
    }
    const auto dit = var_to_linear_bool_def.find(v);
    if (dit == var_to_linear_bool_def.end()) return false;
    int64_t val = dit->second.offset;
    for (const auto& [bv, c_bv] : dit->second.bool_var_coeffs) {
      bool in_task = false;
      for (const TaskMode& tm : task.modes) {
        if (tm.mode_lit != kNoLiteral && tm.mode_lit != kImplicitAllFalseLit &&
            PositiveRef(tm.mode_lit) == bv) {
          in_task = true;
          const bool is_this = (tm.mode_lit == lit);
          val += c_bv * (RefIsPositive(tm.mode_lit) == is_this ? 1 : 0);
          break;
        }
      }
      if (!in_task) return false;
    }
    *value = val;
    return true;
  };

  // --- Step 7: Extract `TaskPrecedence`s (0 / positive / max-lag) ---
  // Map start & end vars (with |coeff| == 1, handling presolve-negated start
  // vars such as `start = -v + H` in `fzn_rcpsp-wet`) to `(task, coeff, off)`.
  struct TaskTimeBinding {
    int task = -1;
    bool is_end = false;
    int64_t coeff = 1;  // +1 or -1: time = coeff * var + offset.
    int64_t offset = 0;
  };
  absl::flat_hash_map<int, TaskTimeBinding> var_to_task_time;
  for (int t = 0; t < static_cast<int>(tasks_.size()); ++t) {
    if (!tasks_[t].start.is_constant() &&
        std::abs(tasks_[t].start.coeff) == 1) {
      var_to_task_time.emplace(tasks_[t].start.var,
                               TaskTimeBinding{t, false, tasks_[t].start.coeff,
                                               tasks_[t].start.offset});
    }
    for (const int iv_idx : tasks_[t].intervals) {
      const IntervalPrimitive& iv = intervals_[iv_idx];
      if (!iv.start.is_constant() && std::abs(iv.start.coeff) == 1) {
        var_to_task_time.emplace(
            iv.start.var,
            TaskTimeBinding{t, false, iv.start.coeff, iv.start.offset});
      }
      if (!iv.end.is_constant() && std::abs(iv.end.coeff) == 1) {
        var_to_task_time.emplace(
            iv.end.var, TaskTimeBinding{t, true, iv.end.coeff, iv.end.offset});
      }
    }
  }

  // --- Step 6b: Extract duration-0 milestone tasks for uncapacitated steps ---
  // Industrial scheduling models (e.g., laboratory protocols) often have
  // incubation/waiting/transfer steps with no `no_overlap`/`cumulative`
  // resource; CP-SAT presolve deletes their unused `IntervalProto` and leaves
  // chains of 2-var precedences `x - y <= -d` connecting them to real tasks.
  // Promote non-boolean variables participating in outgoing difference chains
  // connected to at least one interval task into duration-0 milestone tasks
  // (excluding sink-only `makespan` / `tardiness` objective variables).
  {
    struct DiffEdge {
      int from_v;
      int to_v;
      int64_t min_delay;
    };
    std::vector<DiffEdge> diff_edges;
    std::vector<std::vector<int>> adj(num_vars_);
    std::vector<int> out_deg(num_vars_, 0);
    std::vector<bool> is_real_task_var(num_vars_, false);
    for (const auto& [v, _] : var_to_task_time) {
      is_real_task_var[v] = true;
    }
    // Exclude barrier interval variables so milestone promotion never collides
    // with makespan barrier writing.
    std::vector<bool> is_barrier_var(num_vars_, false);
    for (const IntervalPrimitive& iv : intervals_) {
      if (!iv.is_barrier) continue;
      if (!iv.start.is_constant()) is_barrier_var[iv.start.var] = true;
      if (!iv.end.is_constant()) is_barrier_var[iv.end.var] = true;
      if (!iv.size.is_constant()) is_barrier_var[iv.size.var] = true;
    }
    // Exclude variables functionally defined as explicit targets of `lin_max`,
    // `int_prod`, `int_div`, or `int_mod` (they belong in `FunctionalDag`, not
    // as free milestone decision variables).
    std::vector<bool> is_func_target_var(num_vars_, false);
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (HasEnforcementLiteral(ct)) continue;
      const LinearExpressionProto* tgt = nullptr;
      switch (ct.constraint_case()) {
        case ConstraintProto::kLinMax:
          tgt = &ct.lin_max().target();
          break;
        case ConstraintProto::kIntProd:
          tgt = &ct.int_prod().target();
          break;
        case ConstraintProto::kIntDiv:
          tgt = &ct.int_div().target();
          break;
        case ConstraintProto::kIntMod:
          tgt = &ct.int_mod().target();
          break;
        default:
          break;
      }
      if (tgt != nullptr && tgt->vars_size() == 1 &&
          std::abs(tgt->coeffs(0)) == 1) {
        is_func_target_var[tgt->vars(0)] = true;
      }
    }
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kLinear ||
          !ct.enforcement_literal().empty()) {
        continue;
      }
      const LinearConstraintProto& lin = ct.linear();
      if (lin.vars_size() != 2 || lin.domain_size() != 2) continue;
      const int64_t c0 = lin.coeffs(0);
      const int64_t c1 = lin.coeffs(1);
      if (std::abs(c0) != 1 || c1 != -c0) continue;
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() != 1 ||
          !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        continue;
      }
      const int pos_v = (c0 == 1) ? lin.vars(0) : lin.vars(1);
      const int neg_v = (c0 == 1) ? lin.vars(1) : lin.vars(0);
      auto is_non_bool = [&](int v) {
        return !var_domains_[v].IsFixed() &&
               (var_domains_[v].Min() < 0 || var_domains_[v].Max() > 1);
      };
      if (!is_non_bool(pos_v) || !is_non_bool(neg_v)) continue;
      if (rhs.Min() > min_act) {
        diff_edges.push_back({neg_v, pos_v, rhs.Min()});
        ++out_deg[neg_v];
        adj[neg_v].push_back(pos_v);
        adj[pos_v].push_back(neg_v);
      }
      if (rhs.Max() < max_act) {
        diff_edges.push_back({pos_v, neg_v, -rhs.Max()});
        ++out_deg[pos_v];
        adj[pos_v].push_back(neg_v);
        adj[neg_v].push_back(pos_v);
      }
    }
    if (!diff_edges.empty()) {
      std::vector<uint8_t> reachable(num_vars_, 0);
      std::vector<int> q;
      for (int v = 0; v < num_vars_; ++v) {
        if (is_real_task_var[v] && !adj[v].empty()) {
          reachable[v] = 1;
          q.push_back(v);
        }
      }
      for (size_t head = 0; head < q.size(); ++head) {
        const int u = q[head];
        for (const int w : adj[u]) {
          if (!reachable[w]) {
            reachable[w] = 1;
            q.push_back(w);
          }
        }
      }
      std::vector<uint8_t> promote(num_vars_, 0);
      for (int v = 0; v < num_vars_; ++v) {
        if (reachable[v] && !is_real_task_var[v] && !is_func_target_var[v] &&
            !is_barrier_var[v] && out_deg[v] > 0) {
          promote[v] = 1;
        }
      }
      for (const DiffEdge& e : diff_edges) {
        if (promote[e.from_v] && !is_real_task_var[e.to_v] &&
            !is_func_target_var[e.to_v] && !is_barrier_var[e.to_v] &&
            !(out_deg[e.to_v] == 0 && obj_coeffs_[e.to_v] != 0) &&
            e.min_delay > 0) {
          promote[e.to_v] = 1;
        }
      }
      for (int v = 0; v < num_vars_; ++v) {
        if (!promote[v]) continue;
        const int t = static_cast<int>(tasks_.size());
        TaskPrimitive task;
        task.start = AffineExpr{.var = v, .coeff = 1, .offset = 0};
        task.shared_start_var = true;
        if (var_domains_[v].NumIntervals() > 1) has_holey_start_domains_ = true;
        TaskMode mode;
        mode.duration = 0;
        mode.est = var_domains_[v].Min();
        mode.lst = var_domains_[v].Max();
        task.modes.push_back(std::move(mode));
        tasks_.push_back(std::move(task));
        var_to_task_time.emplace(v, TaskTimeBinding{t, false, 1, 0});
      }
    }
  }

  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.enforcement_literal_size() > 2) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() == 3 && ct.enforcement_literal_size() == 0) {
      // Check 3-var variable-size precedence:
      //   start[a] + size[a] - start[b] <= -delay  (or negated)
      // covering `jssp_fjssp` (`s_a + size_var_a - s_b <= 0`) and `fzn_mrcpsp`
      // (`s_a + k*mode_lit - s_b <= rhs` where `size_a = base + k*mode_lit`).
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() == 1 &&
          ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        const bool has_real_lb = rhs.Min() > min_act;
        const bool has_real_ub = rhs.Max() < max_act;
        if (has_real_lb != has_real_ub) {
          const int64_t sign = has_real_ub ? 1 : -1;
          const int64_t ub = has_real_ub ? rhs.Max() : -rhs.Min();
          // Try all 3 choices for which variable is the size term (index `k`).
          bool matched_3var = false;
          for (int k = 0; k < 3 && !matched_3var; ++k) {
            const int i0 = (k + 1) % 3;
            const int i1 = (k + 2) % 3;
            const int64_t c0 = sign * lin.coeffs(i0);
            const int64_t c1 = sign * lin.coeffs(i1);
            if (std::abs(c0) != 1 || std::abs(c1) != 1) continue;
            auto it0 = var_to_task_time.find(lin.vars(i0));
            auto it1 = var_to_task_time.find(lin.vars(i1));
            if (it0 == var_to_task_time.end() ||
                it1 == var_to_task_time.end()) {
              continue;
            }
            const TaskTimeBinding& b0 = it0->second;
            const TaskTimeBinding& b1 = it1->second;
            if (b0.task == b1.task || b0.is_end || b1.is_end) continue;
            const int64_t s0 = c0 * b0.coeff;
            const int64_t s1 = c1 * b1.coeff;
            if (s0 != -s1) continue;
            // Standardized: `start[from] - start[to] + ck * vk <= ub_adj`.
            const TaskTimeBinding& from_b = (s0 == 1) ? b0 : b1;
            const TaskTimeBinding& to_b = (s0 == 1) ? b1 : b0;
            const int vk = lin.vars(k);
            const int64_t ck = sign * lin.coeffs(k);
            // Match `ck * vk` against `size` expression of `from_b.task`, OR
            // against a mode-defined duration variable (`jssp_fjssp_Behnke_24`,
            // where `vk` is defined in `FunctionalDag` / `implied_var_vals` to
            // equal `mode.duration` across every mode of `from_b.task`).
            bool size_matches = false;
            int64_t size_offset = 0;
            for (const int iv_idx : tasks_[from_b.task].intervals) {
              const AffineExpr& sz = intervals_[iv_idx].size;
              if (!sz.is_constant() && sz.var == vk && sz.coeff == ck) {
                size_matches = true;
                size_offset = sz.offset;
                break;
              }
            }
            if (!size_matches) {
              // Check the mode literals, `implied_var_vals` or
              // `var_to_linear_bool_def` of `from_b.task`: `ck * vk` must
              // equal `mode.duration + const_off` in every mode (e.g. a
              // presolved FJSSP task without main interval:
              // `s_a + 2 * mode_lit - s_b <= -7` for durations 9 / 7).
              const TaskPrimitive& ft = tasks_[from_b.task];
              if (!ft.modes.empty()) {
                bool all_m = true;
                int64_t common_off = 0;
                for (size_t m = 0; m < ft.modes.size(); ++m) {
                  int64_t vval = 0;
                  const bool found_v = var_value_in_mode(
                      from_b.task, static_cast<int>(m), vk, &vval);
                  if (!found_v) {
                    all_m = false;
                    break;
                  }
                  const int64_t off_m = ft.modes[m].duration - ck * vval;
                  if (m == 0) {
                    common_off = off_m;
                  } else if (off_m != common_off) {
                    all_m = false;
                    break;
                  }
                }
                if (all_m) {
                  size_matches = true;
                  size_offset = common_off;
                }
              }
            }
            if (!size_matches) continue;
            // start[from] + (size[from] - size_offset) - start[to] <=
            //   ub + (from_b.offset - to_b.offset)
            // <=> start[to] >= start[from] + size[from] - (ub + off +
            // size_offset).
            const int64_t delay =
                -(ub + (from_b.offset - to_b.offset) + size_offset);
            TaskPrecedence edge;
            edge.proto_ct = c;
            edge.from_task = from_b.task;
            edge.to_task = to_b.task;
            edge.min_delay = delay;
            edge.from_start = false;
            edge.enforcement_lit = kNoLiteral;
            if (delay < 0) has_max_lag_ = true;
            precedences_.push_back(edge);
            constraint_roles_[c] = ConstraintRole::kOwned;
            matched_3var = true;
          }
        }
      }
      continue;
    }
    if (lin.vars_size() != 2) continue;
    const int64_t c0 = lin.coeffs(0);
    const int64_t c1 = lin.coeffs(1);
    if (std::abs(c0) != 1 || std::abs(c1) != 1) continue;
    const Domain rhs = ReadDomainFromProto(lin);
    int64_t min_act = 0;
    int64_t max_act = 0;
    if (rhs.NumIntervals() != 1 ||
        !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
      continue;
    }
    const bool has_real_lb = rhs.Min() > min_act;
    const bool has_real_ub = rhs.Max() < max_act;
    if (!has_real_lb && !has_real_ub) {
      constraint_roles_[c] = ConstraintRole::kRedundant;
      continue;
    }

    auto it0 = var_to_task_time.find(lin.vars(0));
    auto it1 = var_to_task_time.find(lin.vars(1));
    if (it0 == var_to_task_time.end() || it1 == var_to_task_time.end()) {
      continue;
    }
    const TaskTimeBinding& b0 = it0->second;
    const TaskTimeBinding& b1 = it1->second;
    if (b0.task == b1.task) continue;

    // Since `time_k = coeff_k * v_k + offset_k` with |coeff_k| == 1:
    //   v_k = coeff_k * (time_k - offset_k).
    // Thus `c0*v0 + c1*v1 = s0*time0 + s1*time1 - (s0*off0 + s1*off1)`
    // where `s_k = c_k * coeff_k` in {+1, -1}. A difference constraint requires
    // `s0 == -s1`.
    const int64_t s0 = c0 * b0.coeff;
    const int64_t s1 = c1 * b1.coeff;
    if (s0 != -s1) continue;

    // Only accept enforced precedences when every enforcement literal is a mode
    // or optional presence literal of one of the two tasks (leave general
    // disjunctive reified ordering bools for `FunctionalDag`).
    int enf_lit = kNoLiteral;
    int enf_lit2 = kNoLiteral;
    if (ct.enforcement_literal_size() > 0) {
      auto lit_matches_endpoints = [&](int lit) {
        if (tasks_[b0.task].optional_presence_lit == lit ||
            tasks_[b1.task].optional_presence_lit == lit) {
          return true;
        }
        // A mode literal may be shared by several tasks (Step 4b2): look at
        // the modes of both endpoints.
        for (const int t : {b0.task, b1.task}) {
          for (const TaskMode& m : tasks_[t].modes) {
            if (m.mode_lit == lit || m.mode_lit == NegatedRef(lit)) return true;
          }
        }
        return false;
      };
      // Hidden 2-mode task: when two modes of a task have the same duration
      // and demands, presolve drops the mode literal from its interval, and
      // the literal survives only as the enforcement of mode-dependent lags.
      // A free Boolean enforcing a precedence of exactly one single-mode
      // endpoint (the other enforcement literal, if any, belonging to the
      // other endpoint) becomes that task's mode literal: mode 0 = literal
      // true, mode 1 = false (same duration and demands).
      // Returns the task whose hidden mode `lit` selects, or -1.
      auto hidden_mode_owner = [&](int lit) {
        const int bv = PositiveRef(lit);
        // `bv` may already select a mode of a task that is not an endpoint
        // (merged equivalent modes): the promoted modes are then linked to
        // it by mode conflicts.
        if (!IsBooleanVar(var_domains_[bv]) ||
            pres_lit_to_intervals.contains(bv) ||
            pres_lit_to_intervals.contains(NegatedRef(bv)) ||
            mode_var_to_task.contains(bv)) {
          return -1;
        }
        for (const int ref : {bv, NegatedRef(bv)}) {
          const auto it = mode_lit_to_task_mode.find(ref);
          if (it != mode_lit_to_task_mode.end() &&
              (it->second.first == b0.task || it->second.first == b1.task)) {
            return -1;
          }
        }
        int owner = -1;
        for (const int other : ct.enforcement_literal()) {
          if (other == lit) continue;
          // The owner is the endpoint that does not own the other literal.
          for (const int t : {b0.task, b1.task}) {
            for (const TaskMode& m : tasks_[t].modes) {
              if (m.mode_lit == other || m.mode_lit == NegatedRef(other)) {
                owner = (t == b0.task) ? b1.task : b0.task;
              }
            }
          }
        }
        if (owner < 0) return -1;
        const TaskPrimitive& task = tasks_[owner];
        if (task.modes.size() != 1 || task.modes[0].mode_lit != kNoLiteral ||
            task.optional_presence_lit != kNoLiteral) {
          return -1;
        }
        return owner;
      };
      // Promotions are applied only once every literal is known to match.
      std::vector<std::pair<int, int>> promotions;  // (owner, Boolean var).
      bool all_match = true;
      for (const int lit : ct.enforcement_literal()) {
        if (lit_matches_endpoints(lit)) continue;
        const int owner = hidden_mode_owner(lit);
        if (owner < 0) {
          all_match = false;
          break;
        }
        promotions.push_back({owner, PositiveRef(lit)});
      }
      if (all_match) {
        for (const auto& [owner, bv] : promotions) {
          TaskPrimitive& task = tasks_[owner];
          // Already promoted by a previous literal of this constraint.
          if (task.modes.size() != 1) continue;
          task.modes[0].mode_lit = bv;
          TaskMode other_mode = task.modes[0];
          other_mode.mode_lit = NegatedRef(bv);
          task.modes.push_back(std::move(other_mode));
          has_multi_mode_ = true;
          // Modes of the task already selected by `bv` (if any), where `bv`
          // holds: forbid disagreeing pairs with the promoted modes.
          int linked = -1;
          std::vector<bool> holds;
          for (const int ref : {bv, NegatedRef(bv)}) {
            const auto it = mode_lit_to_task_mode.find(ref);
            if (it == mode_lit_to_task_mode.end()) continue;
            linked = it->second.first;
            const auto& lmodes = tasks_[linked].modes;
            holds.assign(lmodes.size(), false);
            for (int m = 0; m < static_cast<int>(lmodes.size()); ++m) {
              holds[m] = (ref == bv) ? lmodes[m].mode_lit == bv
                                     : lmodes[m].mode_lit != NegatedRef(bv);
            }
            break;
          }
          if (linked < 0) {
            mode_lit_to_task_mode[bv] = {owner, 0};
            mode_lit_to_task_mode[NegatedRef(bv)] = {owner, 1};
            continue;
          }
          for (int m = 0; m < static_cast<int>(holds.size()); ++m) {
            mode_conflicts_.push_back({.task1 = linked,
                                       .mode1 = m,
                                       .task2 = owner,
                                       .mode2 = holds[m] ? 1 : 0});
          }
        }
        for (const int lit : ct.enforcement_literal()) {
          if (!lit_matches_endpoints(lit)) all_match = false;
        }
      }
      if (!all_match) continue;
      enf_lit = ct.enforcement_literal(0);
      if (ct.enforcement_literal_size() == 2) {
        enf_lit2 = ct.enforcement_literal(1);
      }
    }

    // Standardize to `pos_time - neg_time in [lb_t, ub_t]`:
    //   s0*time0 + s1*time1 = (c0*v0 + c1*v1) + (s0*off0 + s1*off1).
    const TaskTimeBinding& pos_b = (s0 == 1) ? b0 : b1;
    const TaskTimeBinding& neg_b = (s0 == 1) ? b1 : b0;
    const int64_t off_shift = pos_b.offset - neg_b.offset;

    auto emit_dir = [&](const TaskTimeBinding& from_b,
                        const TaskTimeBinding& to_b,
                        int64_t min_time_diff) -> bool {
      int64_t delay = min_time_diff;
      if (to_b.is_end) {
        if (tasks_[to_b.task].modes.size() != 1) return false;
        delay -= tasks_[to_b.task].modes[0].duration;
      }
      // Canonicalize `start[to] >= start[from] + delay` into an end-to-start
      // precedence when `from` has the same duration `d <= delay` in every
      // mode (presolve rewrites `end[a] <= start[b]` as `s_b - s_a >= d` once
      // the main interval is gone, e.g. on regenerated FJSSP models).
      bool from_start = !from_b.is_end;
      if (from_start) {
        const std::vector<TaskMode>& from_modes = tasks_[from_b.task].modes;
        const int64_t d = from_modes.empty() ? 0 : from_modes[0].duration;
        if (!from_modes.empty() && d <= delay &&
            absl::c_all_of(from_modes, [d](const TaskMode& tm) {
              return tm.duration == d;
            })) {
          from_start = false;
          delay -= d;
        }
      }
      TaskPrecedence edge;
      edge.proto_ct = c;
      edge.from_task = from_b.task;
      edge.to_task = to_b.task;
      edge.min_delay = delay;
      edge.from_start = from_start;
      edge.enforcement_lit = enf_lit;
      edge.enforcement_lit2 = enf_lit2;
      if (delay < 0) has_max_lag_ = true;
      precedences_.push_back(edge);
      return true;
    };

    bool emitted_any = false;
    bool all_emitted = true;
    if (has_real_lb) {
      if (emit_dir(neg_b, pos_b, rhs.Min() + off_shift)) {
        emitted_any = true;
      } else {
        all_emitted = false;
      }
    }
    if (has_real_ub) {
      // pos_time - neg_time <= rhs.Max() + off_shift
      // <=> neg_time - pos_time >= -(rhs.Max() + off_shift).
      if (emit_dir(pos_b, neg_b, -(rhs.Max() + off_shift))) {
        emitted_any = true;
        if (has_real_lb) has_max_lag_ = true;
      } else {
        all_emitted = false;
      }
    }
    if (emitted_any && all_emitted) {
      constraint_roles_[c] = ConstraintRole::kOwned;
    }
  }

  // --- Step 7c: Merge mode-enforced precedences ---
  // `lit_m => start[b] >= time_m[a] + delay_m` for every mode `m` of `a` (with
  // mode literal `lit_m`, `time_m` its start or end) and a constant
  // end-to-start gap `c = delay_m + (from_start ? 0 : duration_m(a)) -
  // duration_m(a) >= 0` is exactly `start[b] >= end[a] + c` (e.g. FJSSP encoded
  // with one Boolean per machine option). Unconditional edges are simpler for
  // every engine and keep MAE eligible.
  {
    // `(from, to) -> indices of mode-enforced edges`.
    absl::flat_hash_map<std::pair<int, int>, std::vector<int>> groups;
    for (int i = 0; i < static_cast<int>(precedences_.size()); ++i) {
      const TaskPrecedence& p = precedences_[i];
      if (p.enforcement_lit == kNoLiteral || p.enforcement_lit2 != kNoLiteral) {
        continue;
      }
      groups[{p.from_task, p.to_task}].push_back(i);
    }
    std::vector<bool> removed(precedences_.size(), false);
    for (const auto& [key, edges] : groups) {
      const std::vector<TaskMode>& modes = tasks_[key.first].modes;
      if (modes.size() < 2) continue;
      // `gap_of_mode[m]`: largest end-to-start gap of an edge enforced by mode
      // `m`.
      std::vector<int64_t> gap_of_mode(modes.size(), kint64min);
      bool all_mode_literals = true;
      for (const int i : edges) {
        const TaskPrecedence& p = precedences_[i];
        bool found = false;
        for (int m = 0; m < static_cast<int>(modes.size()); ++m) {
          if (modes[m].mode_lit == p.enforcement_lit) {
            const int64_t gap =
                p.min_delay - (p.from_start ? modes[m].duration : 0);
            gap_of_mode[m] = std::max(gap_of_mode[m], gap);
            found = true;
          }
        }
        if (!found) all_mode_literals = false;
      }
      if (!all_mode_literals) continue;
      const int64_t c = gap_of_mode[0];
      bool same_gap = c >= 0;
      for (int m = 0; m < static_cast<int>(modes.size()) && same_gap; ++m) {
        same_gap = gap_of_mode[m] == c;
      }
      if (!same_gap) continue;
      TaskPrecedence& kept = precedences_[edges[0]];
      kept.from_start = false;
      kept.min_delay = c;
      kept.enforcement_lit = kNoLiteral;
      for (int k = 1; k < static_cast<int>(edges.size()); ++k) {
        removed[edges[k]] = true;
      }
    }
    int new_size = 0;
    for (int i = 0; i < static_cast<int>(precedences_.size()); ++i) {
      if (!removed[i]) precedences_[new_size++] = precedences_[i];
    }
    precedences_.resize(new_size);
  }

  // --- Step 7d: Rigid links between tasks sharing a start variable ---
  // Tasks whose starts are `coeff * x + offset_i` on the same `x` (e.g. one
  // optional task per skill option, or a job split into several intervals)
  // are not independent: `time_j - time_i = offset_j - offset_i`. Make the
  // link explicit with two start-to-start edges, otherwise every engine moves
  // them separately and `WriteSolution()` keeps only the last start written.
  // The zero / negative delays make it a max-lag structure (the max-lag
  // engines handle such equality cycles).
  {
    // Tasks whose modes have different start variables are skipped: their
    // `start` is not the start of every mode.
    absl::flat_hash_map<int, std::vector<int>> var_to_tasks;
    for (int t = 0; t < static_cast<int>(tasks_.size()); ++t) {
      const TaskPrimitive& task = tasks_[t];
      if (task.start.is_constant()) continue;
      if (task.modes.size() > 1 && !task.shared_start_var) continue;
      var_to_tasks[task.start.var].push_back(t);
    }
    // A variable shared with different coefficients gives a non-constant gap.
    // The max-lag engines cannot handle such a pair, so add no link at all.
    bool mixed_coefficients = false;
    for (const auto& [var, tasks] : var_to_tasks) {
      for (const int t : tasks) {
        if (tasks_[t].start.coeff != tasks_[tasks[0]].start.coeff) {
          mixed_coefficients = true;
        }
      }
    }
    for (const auto& [var, tasks] : var_to_tasks) {
      if (mixed_coefficients) break;
      if (tasks.size() < 2) continue;
      // Anchor on a mandatory task so the links never hinge on an absent one.
      int anchor = -1;
      for (const int t : tasks) {
        if (!tasks_[t].is_optional) {
          anchor = t;
          break;
        }
      }
      if (anchor < 0) continue;
      const int64_t anchor_offset = tasks_[anchor].start.offset;
      for (const int t : tasks) {
        if (t == anchor) continue;
        const int64_t gap = tasks_[t].start.offset - anchor_offset;
        for (const auto& [from, to, delay] :
             {std::tuple<int, int, int64_t>{anchor, t, gap},
              std::tuple<int, int, int64_t>{t, anchor, -gap}}) {
          TaskPrecedence edge;
          edge.from_task = from;
          edge.to_task = to;
          edge.min_delay = delay;
          edge.from_start = true;
          precedences_.push_back(edge);
        }
      }
      has_max_lag_ = true;
    }
  }

  // --- Step 8: Decompose `SchedulingObjective` ---
  objective_.task_start_cost.assign(tasks_.size(), 0);
  objective_.residual_obj_coeffs = obj_coeffs_;

  // Helper to clear a covered objective variable from residual coeffs.
  auto consume_obj_var = [&](int v) { objective_.residual_obj_coeffs[v] = 0; };

  // Count remaining non-zero objective vars.
  std::vector<int> active_obj_vars;
  for (int v = 0; v < num_vars_; ++v) {
    if (obj_coeffs_[v] != 0) active_obj_vars.push_back(v);
  }

  // 8a. Single-variable makespan detection (all 4 presolved shapes, including
  // presolve-negated barrier makespan `M = H - mv` with `mw < 0`).
  if (active_obj_vars.size() == 1) {
    const int mv = active_obj_vars[0];
    const int64_t mw = obj_coeffs_[mv];

    // Shape 1: Barrier interval defines makespan (`start == M`, `start == H-M`,
    // `size == H-M`, or `end == M`).
    for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size());
         ++iv_idx) {
      const IntervalPrimitive& iv = intervals_[iv_idx];
      if (!iv.is_barrier) continue;
      if (iv.start.var == mv && ((iv.start.coeff == 1 && mw > 0) ||
                                 (iv.start.coeff == -1 && mw < 0))) {
        objective_.has_makespan = true;
        objective_.makespan_var = mv;
        objective_.makespan_expr = iv.start;
        objective_.makespan_weight = std::abs(mw);
        objective_.makespan_barrier_interval = iv_idx;
        consume_obj_var(mv);
        break;
      }
      if (iv.size.var == mv &&
          ((iv.size.coeff == -1 && mw > 0) || (iv.size.coeff == 1 && mw < 0))) {
        objective_.has_makespan = true;
        objective_.makespan_var = mv;
        objective_.makespan_expr = iv.start;
        objective_.makespan_weight = std::abs(mw);
        objective_.makespan_barrier_interval = iv_idx;
        consume_obj_var(mv);
        break;
      }
      if (iv.end.var == mv && iv.end.coeff == 1 && mw > 0) {
        objective_.has_makespan = true;
        objective_.makespan_var = mv;
        objective_.makespan_expr = iv.end;
        objective_.makespan_weight = mw;
        objective_.makespan_barrier_interval = iv_idx;
        consume_obj_var(mv);
        break;
      }
    }

    // Shape 2: `lin_max` makespan `mv = max(end_i)`.
    if (!objective_.has_makespan && mw > 0) {
      for (int c = 0; c < num_cts; ++c) {
        if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
        const ConstraintProto& ct = model.constraints(c);
        if (ct.constraint_case() != ConstraintProto::kLinMax ||
            HasEnforcementLiteral(ct)) {
          continue;
        }
        const auto& lm = ct.lin_max();
        if (lm.target().vars_size() != 1 || lm.target().vars(0) != mv ||
            lm.target().coeffs(0) != 1 || lm.target().offset() != 0) {
          continue;
        }
        bool all_task_ends = !lm.exprs().empty();
        for (const LinearExpressionProto& e : lm.exprs()) {
          if (e.vars_size() == 0) continue;
          if (e.vars_size() != 1 || std::abs(e.coeffs(0)) != 1) {
            all_task_ends = false;
            break;
          }
          if (!var_to_task_time.contains(e.vars(0))) {
            all_task_ends = false;
            break;
          }
        }
        if (all_task_ends) {
          objective_.has_makespan = true;
          objective_.makespan_var = mv;
          objective_.makespan_expr = AffineExpr::Var(mv);
          objective_.makespan_weight = mw;
          constraint_roles_[c] = ConstraintRole::kOwned;
          consume_obj_var(mv);
          break;
        }
      }
    }

    // Helper: checks if residual 2-var linear constraint `c` is a makespan
    // lower bound `makespan >= time[t] + req_lag` (handling both positive and
    // negated `mv`, negated task time vars, and optional 1-literal mode
    // enforcement on `t`, e.g., `rcpsp_mm_max`).
    struct MakespanLbMatch {
      int task = -1;
      int mode = -1;  // -1 if unenforced (applies to all modes of `task`).
      bool is_end = false;
      int64_t diff_lb = 0;  // Required `M - time[t] >= diff_lb`.
    };
    auto match_makespan_lb_row = [&](int c, int64_t mk_sign, int64_t mk_off,
                                     bool allow_mode_enf,
                                     MakespanLbMatch* out) -> bool {
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kLinear ||
          ct.linear().vars_size() != 2) {
        return false;
      }
      if (ct.enforcement_literal_size() > (allow_mode_enf ? 1 : 0)) {
        return false;
      }
      const auto& lin = ct.linear();
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() != 1 ||
          !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        return false;
      }
      const bool has_real_lb = rhs.Min() > min_act;
      const bool has_real_ub = rhs.Max() < max_act;
      if (has_real_lb && has_real_ub) return false;
      const int idx_m = (lin.vars(0) == mv) ? 0 : 1;
      const int idx_o = 1 - idx_m;
      const int ov = lin.vars(idx_o);
      auto oit = var_to_task_time.find(ov);
      if (oit == var_to_task_time.end()) return false;
      const TaskTimeBinding& tb = oit->second;
      int matched_mode = -1;
      if (ct.enforcement_literal_size() == 1) {
        const int elit = ct.enforcement_literal(0);
        auto mit = mode_lit_to_task_mode.find(elit);
        if (mit == mode_lit_to_task_mode.end() ||
            mit->second.first != tb.task) {
          return false;
        }
        matched_mode = mit->second.second;
      }
      const int64_t cm = lin.coeffs(idx_m);
      const int64_t co = lin.coeffs(idx_o);
      if (std::abs(cm) != 1 || std::abs(co) != 1) return false;
      // In terms of `M = mk_sign * mv + mk_off` and `T = tb.coeff * ov +
      // tb.offset`: `cm * mv + co * ov = s_m * (M - T) - s_m * (mk_off -
      // tb.offset)`.
      const int64_t s_m = cm * mk_sign;
      const int64_t s_t = co * tb.coeff;
      if (s_m != -s_t) return false;
      int64_t diff_lb = 0;
      if (s_m == 1 && has_real_lb) {
        diff_lb = rhs.Min() + (mk_off - tb.offset);
      } else if (s_m == -1 && has_real_ub) {
        diff_lb = (mk_off - tb.offset) - rhs.Max();
      } else {
        return false;
      }
      if (out != nullptr) {
        *out = {.task = tb.task,
                .mode = matched_mode,
                .is_end = tb.is_end,
                .diff_lb = diff_lb};
      }
      return true;
    };
    auto apply_makespan_lb_match = [&](const MakespanLbMatch& m) {
      auto update_mode = [&](TaskMode& tm) {
        const int64_t req = m.diff_lb + (m.is_end ? tm.duration : 0);
        if (req > tm.min_makespan_lag) tm.min_makespan_lag = req;
      };
      if (m.mode >= 0) {
        // Several modes may share the matched literal (see Step 5b).
        const int lit = tasks_[m.task].modes[m.mode].mode_lit;
        for (TaskMode& tm : tasks_[m.task].modes) {
          if (tm.mode_lit == lit) update_mode(tm);
        }
      } else {
        for (TaskMode& tm : tasks_[m.task].modes) update_mode(tm);
      }
    };

    // `M - time[t] >= lag(mode)` rows with a mode-dependent term, once the
    // `M - time[t] >= lag(mode)` rows with a mode-dependent term:
    // `cm * mv + co * start_var + ck * vk` (e.g. a presolved FJSSP task
    // without main interval: `start + 19 - 14 * mode_lit <= M`). Owns `c` and
    // updates the makespan lags of the task's modes on success. With
    // `apply == false`, only reports whether `c` matches.
    auto try_makespan_lag_3var = [&](int c, int64_t mk_sign, int64_t mk_off,
                                     bool apply) -> bool {
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kLinear ||
          HasEnforcementLiteral(ct) || ct.linear().vars_size() != 3) {
        return false;
      }
      const auto& lin = ct.linear();
      int idx_m = -1;
      for (int i = 0; i < 3; ++i) {
        if (lin.vars(i) == mv) idx_m = i;
      }
      if (idx_m < 0) return false;
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() != 1 ||
          !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        return false;
      }
      const bool has_real_lb = rhs.Min() > min_act;
      const bool has_real_ub = rhs.Max() < max_act;
      if (has_real_lb == has_real_ub) return false;
      const int64_t s_m = lin.coeffs(idx_m) * mk_sign;
      if (std::abs(s_m) != 1 || (s_m == 1) != has_real_lb) return false;
      for (int k = 0; k < 3; ++k) {
        if (k == idx_m) continue;
        const int i_t = 3 - idx_m - k;
        const auto oit = var_to_task_time.find(lin.vars(i_t));
        if (oit == var_to_task_time.end() || oit->second.is_end) continue;
        const TaskTimeBinding& tb = oit->second;
        if (lin.coeffs(i_t) * tb.coeff != -s_m) continue;
        const int vk = lin.vars(k);
        const int64_t ck = lin.coeffs(k);
        const int num_modes = static_cast<int>(tasks_[tb.task].modes.size());
        std::vector<int64_t> lags(num_modes);
        bool all_modes = true;
        for (int m = 0; m < num_modes && all_modes; ++m) {
          int64_t v = 0;
          all_modes = var_value_in_mode(tb.task, m, vk, &v);
          // s_m * (M - T) + ck * v in rhs + s_m * (mk_off - tb.offset).
          lags[m] = (s_m == 1) ? rhs.Min() + (mk_off - tb.offset) - ck * v
                               : ck * v - rhs.Max() + (mk_off - tb.offset);
        }
        if (!all_modes) continue;
        if (!apply) return true;
        for (int m = 0; m < num_modes; ++m) {
          TaskMode& tm = tasks_[tb.task].modes[m];
          tm.min_makespan_lag = std::max(tm.min_makespan_lag, lags[m]);
        }
        constraint_roles_[c] = ConstraintRole::kOwned;
        return true;
      }
      return false;
    };
    // If Shape 1 or 2 already detected makespan, sweep all makespan-bounding
    // linear rows referencing `mv` (e.g., RCPSP `s_i + v_mk <= H - dur_i`,
    // including mode-enforced sink lags on `rcpsp_mm_max`).
    if (objective_.has_makespan) {
      const int64_t mk_sign = objective_.makespan_expr.coeff;
      const int64_t mk_off = objective_.makespan_expr.offset;
      for (int c = 0; c < num_cts; ++c) {
        if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
        const auto& ct = model.constraints(c);
        MakespanLbMatch match;
        if (ct.constraint_case() == ConstraintProto::kLinear &&
            ct.linear().vars_size() == 2 &&
            (ct.linear().vars(0) == mv || ct.linear().vars(1) == mv) &&
            match_makespan_lb_row(c, mk_sign, mk_off, /*allow_mode_enf=*/true,
                                  &match)) {
          apply_makespan_lb_match(match);
          constraint_roles_[c] = ConstraintRole::kOwned;
          continue;
        }
        try_makespan_lag_3var(c, mk_sign, mk_off, /*apply=*/true);
      }
    }

    // Shape 3: `single_prec_makespan` (`M >= end_i` linear rows).
    // Presolve may also add redundant energetic lower-bound cuts on `M`
    // (e.g., `sum size_i - C * M <= rhs` on FJSP); allow those lower-bound
    // cuts without blocking makespan detection (leaving them in R if not
    // 2-var makespan rows).
    if (!objective_.has_makespan && mw != 0) {
      const int64_t mk_sign = (mw > 0) ? 1 : -1;
      const int64_t mk_off =
          (mk_sign == 1) ? 0 : static_cast<int64_t>(model.objective().offset());
      std::vector<std::pair<int, MakespanLbMatch>> mk_cts;
      // 3-var mode-dependent lag rows, applied after Shape 4 below.
      int num_lag_3var_cts = 0;
      bool has_upper_bound_on_mk = false;
      for (int c = 0; c < num_cts; ++c) {
        if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
        const ConstraintProto& ct = model.constraints(c);
        const std::vector<int> used = UsedVariables(ct);
        if (!absl::c_linear_search(used, mv)) continue;
        MakespanLbMatch match;
        if (match_makespan_lb_row(c, mk_sign, mk_off, /*allow_mode_enf=*/true,
                                  &match)) {
          mk_cts.push_back({c, match});
          continue;
        }
        if (try_makespan_lag_3var(c, mk_sign, mk_off, /*apply=*/false)) {
          ++num_lag_3var_cts;
          continue;
        }
        // Check if `c` is purely a lower bound on `M` (redundant relaxation).
        if (ct.constraint_case() == ConstraintProto::kLinear &&
            !HasEnforcementLiteral(ct)) {
          const auto& lin = ct.linear();
          const Domain rhs = ReadDomainFromProto(lin);
          int64_t min_act = 0;
          int64_t max_act = 0;
          if (rhs.NumIntervals() == 1 &&
              ComputeLinearActivityBounds(lin, var_domains_, &min_act,
                                          &max_act)) {
            int64_t cm = 0;
            for (int i = 0; i < lin.vars_size(); ++i) {
              if (lin.vars(i) == mv) cm += lin.coeffs(i);
            }
            const int64_t s_m = cm * mk_sign;
            const bool real_lb = rhs.Min() > min_act;
            const bool real_ub = rhs.Max() < max_act;
            if ((s_m > 0 && real_lb && !real_ub) ||
                (s_m < 0 && real_ub && !real_lb)) {
              continue;  // Pure lower-bound cut on makespan.
            }
          }
        }
        has_upper_bound_on_mk = true;
        break;
      }
      // 3-var lag rows alone do not define the makespan when `mv` is a task
      // time (e.g. the start of a Shape 4 sink task, written by that task).
      if (!has_upper_bound_on_mk &&
          (!mk_cts.empty() ||
           (num_lag_3var_cts > 0 && !var_to_task_time.contains(mv)))) {
        objective_.has_makespan = true;
        objective_.makespan_var = mv;
        objective_.makespan_expr =
            (mk_sign == 1)
                ? AffineExpr::Var(mv)
                : AffineExpr{.var = mv, .coeff = -1, .offset = mk_off};
        objective_.makespan_weight = std::abs(mw);
        for (const auto& [c, match] : mk_cts) {
          apply_makespan_lb_match(match);
          constraint_roles_[c] = ConstraintRole::kOwned;
        }
        consume_obj_var(mv);
      }
    }

    // Shape 4: Sink dummy task whose `start` IS `mv` (e.g., RCPSP sink task).
    if (!objective_.has_makespan && mw != 0) {
      if (auto it = var_to_task_time.find(mv);
          it != var_to_task_time.end() && !it->second.is_end &&
          ((it->second.coeff == 1 && mw > 0) ||
           (it->second.coeff == -1 && mw < 0))) {
        const int t = it->second.task;
        if (tasks_[t].modes.size() == 1 && tasks_[t].modes[0].duration == 0 &&
            tasks_[t].modes[0].machines.empty() &&
            tasks_[t].modes[0].cum_demands.empty()) {
          objective_.has_makespan = true;
          objective_.makespan_var = mv;
          objective_.makespan_expr = tasks_[t].start;
          objective_.makespan_weight = std::abs(mw);
          objective_.makespan_sink_task = t;
          consume_obj_var(mv);
        }
      }
    }

    // Shape 3 (detected after the sweep above) may leave such rows. Not with
    // a Shape 4 sink: `WriteSolution()` then writes `M = start[sink]` and
    // ignores `min_makespan_lag`, so these rows must stay residual.
    if (objective_.has_makespan && objective_.makespan_sink_task < 0) {
      for (int c = 0; c < num_cts; ++c) {
        if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
        try_makespan_lag_3var(c, objective_.makespan_expr.coeff,
                              objective_.makespan_expr.offset, /*apply=*/true);
      }
    }
  }

  // 8b. Piecewise-max tardiness & earliness terms (`jssp_wt`, `fzn_rcpsp-wet`).
  // Check `kLinMax` terms `obj_var = max(0, +/- (time_var + offset))`.
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
    const ConstraintProto& ct = model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinMax ||
        HasEnforcementLiteral(ct)) {
      continue;
    }
    const auto& lm = ct.lin_max();
    if (lm.target().vars_size() != 1 || lm.target().coeffs(0) != 1 ||
        lm.target().offset() != 0) {
      continue;
    }
    const int ov = lm.target().vars(0);
    if (objective_.residual_obj_coeffs[ov] <= 0 || lm.exprs_size() != 2) {
      continue;
    }
    int const_idx = -1;
    int var_idx = -1;
    for (int j = 0; j < 2; ++j) {
      if (lm.exprs(j).vars_size() == 0) {
        const_idx = j;
      } else if (lm.exprs(j).vars_size() == 1) {
        var_idx = j;
      }
    }
    if (const_idx < 0 && lm.exprs(0).vars_size() == 1 &&
        lm.exprs(1).vars_size() == 1 &&
        lm.exprs(0).vars(0) == lm.exprs(1).vars(0) &&
        std::abs(lm.exprs(0).coeffs(0)) == 1 &&
        lm.exprs(0).coeffs(0) == -lm.exprs(1).coeffs(0)) {
      // Symmetric absolute-deviation `ov = max(tv + off0, -tv + off1)` (common
      // in `fzn_rcpsp-wet` when `w_early == w_tard` so presolve emits `|E -
      // d|`).
      const int tv = lm.exprs(0).vars(0);
      auto tit = var_to_task_time.find(tv);
      if (tit != var_to_task_time.end() &&
          lm.exprs(0).offset() + lm.exprs(1).offset() == 0) {
        const TaskTimeBinding& tb = tit->second;
        const int64_t w = objective_.residual_obj_coeffs[ov];
        for (int j = 0; j < 2; ++j) {
          const int64_t eff_sign = lm.exprs(j).coeffs(0) * tb.coeff;
          TaskPiecewiseObjective term;
          term.task = tb.task;
          term.obj_var = ov;
          term.weight = w;
          term.from_end = tb.is_end;
          term.is_earliness = (eff_sign == -1);
          term.offset = lm.exprs(j).offset() - eff_sign * tb.offset;
          term.min_val = 0;
          if (term.is_earliness) objective_.has_earliness = true;
          objective_.piecewise_terms.push_back(term);
        }
        constraint_roles_[c] = ConstraintRole::kOwned;
        consume_obj_var(ov);
      }
      continue;
    }
    if (const_idx < 0 || var_idx < 0) continue;
    const auto& ve = lm.exprs(var_idx);
    const int tv = ve.vars(0);
    const int64_t tc = ve.coeffs(0);
    if (tc != 1 && tc != -1) continue;

    auto tit = var_to_task_time.find(tv);
    if (tit == var_to_task_time.end()) continue;
    const TaskTimeBinding& tb = tit->second;
    // ve = tc * tv + ve.offset() = (tc * tb.coeff) * (time - tb.offset) +
    //      ve.offset() = eff_sign * time + (ve.offset() - eff_sign *
    //      tb.offset).
    const int64_t eff_sign = tc * tb.coeff;

    TaskPiecewiseObjective term;
    term.task = tb.task;
    term.obj_var = ov;
    term.weight = objective_.residual_obj_coeffs[ov];
    term.from_end = tb.is_end;
    term.is_earliness = (eff_sign == -1);
    term.offset = ve.offset() - eff_sign * tb.offset;
    term.min_val = lm.exprs(const_idx).offset();
    if (term.is_earliness) objective_.has_earliness = true;
    objective_.piecewise_terms.push_back(term);
    constraint_roles_[c] = ConstraintRole::kOwned;
    consume_obj_var(ov);
  }

  // Also check linear lower-bounded tardiness/earliness rows (`jssp_wt`:
  // `t_i >= E_i - d_i`, `fzn_rcpsp-wet` linear tardiness/earliness).
  {
    std::vector<int> obj_var_res_count(num_vars_, 0);
    std::vector<int> obj_var_res_ct(num_vars_, -1);
    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      for (const int v : UsedVariables(model.constraints(c))) {
        ++obj_var_res_count[v];
        obj_var_res_ct[v] = c;
      }
      for (const int lit : model.constraints(c).enforcement_literal()) {
        ++obj_var_res_count[PositiveRef(lit)];
      }
    }
    for (int ov = 0; ov < num_vars_; ++ov) {
      if (objective_.residual_obj_coeffs[ov] <= 0 ||
          obj_var_res_count[ov] != 1) {
        continue;
      }
      const int c = obj_var_res_ct[ov];
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() != ConstraintProto::kLinear ||
          HasEnforcementLiteral(ct) || ct.linear().vars_size() != 2) {
        continue;
      }
      const auto& lin = ct.linear();
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t min_act = 0;
      int64_t max_act = 0;
      if (rhs.NumIntervals() != 1 ||
          !ComputeLinearActivityBounds(lin, var_domains_, &min_act, &max_act)) {
        continue;
      }
      const bool has_real_lb = rhs.Min() > min_act;
      const bool has_real_ub = rhs.Max() < max_act;
      const int idx_o = (lin.vars(0) == ov) ? 0 : 1;
      const int idx_t = 1 - idx_o;
      const int tv = lin.vars(idx_t);
      const int64_t co = lin.coeffs(idx_o);
      const int64_t ct_coeff = lin.coeffs(idx_t);

      // Normalize to `ov >= sign * tv + offset`.
      int64_t sign = 0;
      int64_t offset = 0;
      if (co == 1 && has_real_lb && !has_real_ub && std::abs(ct_coeff) == 1) {
        sign = -ct_coeff;
        offset = rhs.Min();
      } else if (co == -1 && has_real_ub && !has_real_lb &&
                 std::abs(ct_coeff) == 1) {
        sign = ct_coeff;
        offset = -rhs.Max();
      } else {
        continue;
      }

      auto tit = var_to_task_time.find(tv);
      if (tit == var_to_task_time.end()) continue;
      const TaskTimeBinding& tb = tit->second;
      const int64_t eff_sign = sign * tb.coeff;

      TaskPiecewiseObjective term;
      term.task = tb.task;
      term.obj_var = ov;
      term.weight = objective_.residual_obj_coeffs[ov];
      term.from_end = tb.is_end;
      term.is_earliness = (eff_sign == -1);
      term.offset = offset - eff_sign * tb.offset;
      term.min_val = var_domains_[ov].Min();
      if (term.is_earliness) objective_.has_earliness = true;
      objective_.piecewise_terms.push_back(term);
      constraint_roles_[c] = ConstraintRole::kOwned;
      consume_obj_var(ov);
    }
  }

  // 8c. Direct linear start/end costs (handling |coeff| == 1), mode literal
  // costs, and variable cumulative capacity costs (`fzn_racp`).
  for (int t = 0; t < static_cast<int>(tasks_.size()); ++t) {
    if (!tasks_[t].start.is_constant() &&
        std::abs(tasks_[t].start.coeff) == 1) {
      const int sv = tasks_[t].start.var;
      if (objective_.residual_obj_coeffs[sv] != 0) {
        objective_.task_start_cost[t] +=
            tasks_[t].start.coeff * objective_.residual_obj_coeffs[sv];
        consume_obj_var(sv);
      }
    }
    if (tasks_[t].modes.size() == 1) {
      for (const int iv_idx : tasks_[t].intervals) {
        const AffineExpr& ev = intervals_[iv_idx].end;
        if (!ev.is_constant() && std::abs(ev.coeff) == 1 &&
            objective_.residual_obj_coeffs[ev.var] != 0) {
          objective_.task_start_cost[t] +=
              ev.coeff * objective_.residual_obj_coeffs[ev.var];
          consume_obj_var(ev.var);
        }
      }
    }
    for (const TaskMode& mode : tasks_[t].modes) {
      if (mode.mode_lit != kNoLiteral &&
          mode.mode_lit != kImplicitAllFalseLit) {
        const int mv = PositiveRef(mode.mode_lit);
        if (objective_.residual_obj_coeffs[mv] != 0) {
          consume_obj_var(mv);
        }
      }
    }
  }
  for (int c_idx = 0; c_idx < static_cast<int>(cumulatives_.size()); ++c_idx) {
    const CumulativePrimitive& cum = cumulatives_[c_idx];
    if (!cum.is_redundant && !cum.capacity.is_constant() &&
        cum.capacity.coeff == 1) {
      const int cv = cum.capacity.var;
      if (objective_.residual_obj_coeffs[cv] > 0) {
        objective_.var_capacity_costs.push_back(
            {c_idx, cv, objective_.residual_obj_coeffs[cv]});
        consume_obj_var(cv);
      }
    }
  }

  for (int v = 0; v < num_vars_; ++v) {
    if (objective_.residual_obj_coeffs[v] != 0) {
      objective_.has_residual_obj = true;
      break;
    }
  }

  // --- Step 8d: Extract pairwise mode incompatibilities ---
  // Presolve on `rcpsp_mm_max` deduces pairwise incompatible modes (from
  // positive temporal cycles or non-renewable clashes) as `at_most_one` cliques
  // or canonical 2-clauses `enf: a, bool_and { ~b }` over mode literals.
  if (has_multi_mode_) {
    // Maps a literal `lit` to `(task, matching_modes)`:
    // - if `lit` is a mode literal `(t, m)` -> `(t, {m})`;
    // - if `NegatedRef(lit)` is a mode literal `(t, m)` -> `(t, all modes !=
    // m)`.
    auto resolve_mode_lit = [&](int lit, int* out_task,
                                std::vector<int>* out_modes) -> bool {
      out_modes->clear();
      if (auto it = mode_lit_to_task_mode.find(lit);
          it != mode_lit_to_task_mode.end()) {
        const int t = it->second.first;
        if (tasks_[t].is_optional) return false;
        *out_task = t;
        for (int m = 0; m < static_cast<int>(tasks_[t].modes.size()); ++m) {
          if (tasks_[t].modes[m].mode_lit == lit) out_modes->push_back(m);
        }
        return true;
      }
      if (auto nit = mode_lit_to_task_mode.find(NegatedRef(lit));
          nit != mode_lit_to_task_mode.end()) {
        const int t = nit->second.first;
        if (tasks_[t].is_optional) return false;
        *out_task = t;
        for (int m = 0; m < static_cast<int>(tasks_[t].modes.size()); ++m) {
          if (tasks_[t].modes[m].mode_lit != NegatedRef(lit)) {
            out_modes->push_back(m);
          }
        }
        return !out_modes->empty();
      }
      return false;
    };

    for (int c = 0; c < num_cts; ++c) {
      if (constraint_roles_[c] != ConstraintRole::kResidual) continue;
      const ConstraintProto& ct = model.constraints(c);
      if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
          !HasEnforcementLiteral(ct) && ct.at_most_one().literals_size() >= 2) {
        std::vector<std::pair<int, std::vector<int>>> entries;
        bool all_mode_lits = true;
        for (const int lit : ct.at_most_one().literals()) {
          int t = -1;
          std::vector<int> ms;
          if (!resolve_mode_lit(lit, &t, &ms)) {
            all_mode_lits = false;
            break;
          }
          entries.push_back({t, std::move(ms)});
        }
        auto sets_disjoint = [](absl::Span<const int> a,
                                absl::Span<const int> b) {
          for (const int x : a) {
            if (absl::c_linear_search(b, x)) return false;
          }
          return true;
        };
        if (all_mode_lits) {
          bool same_task_ok = true;
          for (size_t i = 0; i < entries.size() && same_task_ok; ++i) {
            for (size_t j = i + 1; j < entries.size(); ++j) {
              if (entries[i].first == entries[j].first &&
                  !sets_disjoint(entries[i].second, entries[j].second)) {
                same_task_ok = false;
                break;
              }
            }
          }
          if (!same_task_ok) continue;
          for (size_t i = 0; i < entries.size(); ++i) {
            for (size_t j = i + 1; j < entries.size(); ++j) {
              if (entries[i].first == entries[j].first) continue;
              for (const int m1 : entries[i].second) {
                for (const int m2 : entries[j].second) {
                  mode_conflicts_.push_back({.task1 = entries[i].first,
                                             .mode1 = m1,
                                             .task2 = entries[j].first,
                                             .mode2 = m2});
                }
              }
            }
          }
          constraint_roles_[c] = ConstraintRole::kOwned;
        }
      } else if (ct.constraint_case() == ConstraintProto::kBoolAnd &&
                 ct.enforcement_literal_size() == 1 &&
                 ct.bool_and().literals_size() >= 1) {
        int t1 = -1;
        std::vector<int> ms1;
        if (!resolve_mode_lit(ct.enforcement_literal(0), &t1, &ms1)) continue;
        std::vector<std::pair<int, std::vector<int>>> rhs_entries;
        bool all_match = true;
        for (const int b : ct.bool_and().literals()) {
          // `a => b` is equivalent to `at_most_one {a, ~b}`.
          int t2 = -1;
          std::vector<int> ms2;
          if (!resolve_mode_lit(NegatedRef(b), &t2, &ms2)) {
            all_match = false;
            break;
          }
          if (t1 == t2) {
            for (const int m1 : ms1) {
              if (absl::c_linear_search(ms2, m1)) {
                all_match = false;
                break;
              }
            }
            if (!all_match) break;
          }
          rhs_entries.push_back({t2, std::move(ms2)});
        }
        if (all_match) {
          for (const auto& [t2, ms2] : rhs_entries) {
            if (t1 == t2) continue;
            for (const int m1 : ms1) {
              for (const int m2 : ms2) {
                mode_conflicts_.push_back(
                    {.task1 = t1, .mode1 = m1, .task2 = t2, .mode2 = m2});
              }
            }
          }
          constraint_roles_[c] = ConstraintRole::kOwned;
        }
      }
    }
  }

  // --- Step 9: Build `FunctionalDag` over remaining non-owned constraints ---
  std::vector<bool> forbidden_targets(num_vars_, false);
  for (const IntervalPrimitive& iv : intervals_) {
    if (!iv.is_barrier) {
      if (!iv.start.is_constant()) forbidden_targets[iv.start.var] = true;
      if (iv.is_optional)
        forbidden_targets[PositiveRef(iv.presence_lit)] = true;
    }
  }
  for (const TaskPrimitive& task : tasks_) {
    if (!task.start.is_constant()) forbidden_targets[task.start.var] = true;
    for (const TaskMode& mode : task.modes) {
      if (mode.mode_lit != kNoLiteral &&
          mode.mode_lit != kImplicitAllFalseLit) {
        forbidden_targets[PositiveRef(mode.mode_lit)] = true;
      }
      for (const auto& [v, val] : mode.implied_var_vals) {
        forbidden_targets[v] = true;
      }
    }
  }
  for (const NoOverlapPrimitive& m : machines_) {
    if (!m.setup.valid()) continue;
    for (const int iv_idx : m.intervals) {
      if (!intervals_[iv_idx].size.is_constant()) {
        forbidden_targets[intervals_[iv_idx].size.var] = true;
      }
    }
    for (const int l : m.setup.depot_out_lit) {
      if (l != kNoLiteral) forbidden_targets[PositiveRef(l)] = true;
    }
    for (const int l : m.setup.depot_in_lit) {
      if (l != kNoLiteral) forbidden_targets[PositiveRef(l)] = true;
    }
    for (const auto& row : m.setup.arc_lit) {
      for (const int l : row) {
        if (l != kNoLiteral) forbidden_targets[PositiveRef(l)] = true;
      }
    }
  }
  if (objective_.has_makespan && objective_.makespan_var >= 0) {
    forbidden_targets[objective_.makespan_var] = true;
  }
  for (const auto& term : objective_.piecewise_terms) {
    if (term.obj_var >= 0) forbidden_targets[term.obj_var] = true;
  }
  for (const auto& vc : objective_.var_capacity_costs) {
    forbidden_targets[vc.cap_var] = true;
  }

  std::vector<bool> skip_cts(num_cts, false);
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] != ConstraintRole::kResidual) skip_cts[c] = true;
  }

  functional_dag_.Build(model, forbidden_targets, skip_cts,
                        /*allow_gap_reified_bools=*/true);

  is_residual_constraint_.assign(num_cts, false);
  num_residual_constraints_ = 0;
  for (int c = 0; c < num_cts; ++c) {
    if (constraint_roles_[c] == ConstraintRole::kResidual) {
      if (functional_dag_.IsConsumedConstraint(c)) {
        constraint_roles_[c] = ConstraintRole::kDerived;
      } else {
        is_residual_constraint_[c] = true;
        ++num_residual_constraints_;
      }
    }
  }
}

void SchedulingIndex::ExtractStateFromSolution(
    absl::Span<const int64_t> values, std::vector<int64_t>* task_starts,
    std::vector<int>* task_modes, std::vector<uint8_t>* task_active) const {
  const int n = num_tasks();
  task_starts->assign(n, 0);
  task_modes->assign(n, 0);
  task_active->assign(n, 1);

  for (int t = 0; t < n; ++t) {
    const TaskPrimitive& task = tasks_[t];
    if (task.is_optional && task.optional_presence_lit != kNoLiteral) {
      (*task_active)[t] =
          LiteralIsTrue(task.optional_presence_lit, values) ? 1 : 0;
    }
    int chosen_mode = 0;
    if (task.modes.size() > 1) {
      int implicit_idx = -1;
      bool matched = false;
      // Several modes may share a literal and differ by their implied values
      // (see Step 5b): prefer the one whose implied values all hold.
      for (int m = 0; m < static_cast<int>(task.modes.size()); ++m) {
        const TaskMode& mode = task.modes[m];
        const int lit = mode.mode_lit;
        if (lit == kImplicitAllFalseLit) {
          implicit_idx = m;
        } else if (lit != kNoLiteral && LiteralIsTrue(lit, values)) {
          if (!matched) chosen_mode = m;
          matched = true;
          if (absl::c_all_of(mode.implied_var_vals, [&](const auto& vv) {
                return values[vv.first] == vv.second;
              })) {
            chosen_mode = m;
            break;
          }
        }
      }
      if (!matched && implicit_idx >= 0) chosen_mode = implicit_idx;
    }
    (*task_modes)[t] = chosen_mode;
    if (!task.modes[chosen_mode].active_intervals.empty()) {
      const int iv_idx = task.modes[chosen_mode].active_intervals[0];
      (*task_starts)[t] = intervals_[iv_idx].start.ValueAt(values);
    } else if (!task.start.is_constant()) {
      (*task_starts)[t] = task.start.ValueAt(values);
    } else {
      (*task_starts)[t] = 0;
    }
  }
}

bool SchedulingIndex::WriteSolution(absl::Span<const int64_t> task_starts,
                                    absl::Span<const int> task_modes,
                                    absl::Span<const uint8_t> task_active,
                                    absl::Span<const int64_t> base_values,
                                    std::vector<int64_t>* out_values) const {
  DCHECK_EQ(static_cast<int>(task_starts.size()), num_tasks());
  DCHECK_EQ(static_cast<int>(task_modes.size()), num_tasks());
  DCHECK_EQ(static_cast<int>(task_active.size()), num_tasks());

  if (static_cast<int>(base_values.size()) == num_vars_) {
    out_values->assign(base_values.begin(), base_values.end());
  } else {
    out_values->resize(num_vars_);
    for (int v = 0; v < num_vars_; ++v) {
      (*out_values)[v] = var_domains_[v].Min();
    }
  }

  int64_t makespan = 0;
  std::vector<int64_t> iv_start_written(intervals_.size(), 0);
  std::vector<uint8_t> iv_is_active(intervals_.size(), 0);
  // Absent optional intervals of active tasks, written after all the active
  // ones (see below).
  struct AbsentInterval {
    int iv_idx;
    int64_t start;
    int64_t duration;
  };
  std::vector<AbsentInterval> absent_ivs;

  for (int t = 0; t < num_tasks(); ++t) {
    const TaskPrimitive& task = tasks_[t];
    const bool active = task_active[t] != 0;
    const int m = task_modes[t];
    DCHECK_GE(m, 0);
    DCHECK_LT(m, static_cast<int>(task.modes.size()));

    if (task.is_optional && task.optional_presence_lit != kNoLiteral) {
      SetLiteralValue(task.optional_presence_lit, active, out_values);
    }

    // Set all mode literals for multi-mode tasks.
    // Several modes may share a literal (see Step 5b): clear all of them
    // before setting the selected one.
    if (task.modes.size() > 1) {
      for (const TaskMode& mode : task.modes) {
        SetLiteralValue(mode.mode_lit, false, out_values);
      }
      SetLiteralValue(task.modes[m].mode_lit, active, out_values);
    }

    const TaskMode& mode = task.modes[m];
    for (const auto& [v, val] : mode.implied_var_vals) {
      if (!var_domains_[v].Contains(val)) return false;
      (*out_values)[v] = val;
    }

    const int64_t st = task_starts[t];
    const int64_t dur = mode.duration;
    const int64_t en = st + dur;
    if (active) {
      makespan = std::max(makespan, st + std::max(dur, mode.min_makespan_lag));
    }

    // Write active intervals for this task (and deactivate unused optional
    // intervals), or write start var directly for duration-0 milestone tasks.
    if (task.intervals.empty() && active && !task.start.is_constant()) {
      if (!AssignAffineValue(task.start, st, var_domains_, out_values)) {
        return false;
      }
    }
    absl::flat_hash_set<int> act_set(mode.active_intervals.begin(),
                                     mode.active_intervals.end());
    for (const int iv_idx : task.intervals) {
      const IntervalPrimitive& iv = intervals_[iv_idx];
      const bool iv_act = active && act_set.contains(iv_idx);
      if (iv.is_optional) {
        SetLiteralValue(iv.presence_lit, iv_act, out_values);
      }
      if (iv_act) {
        iv_is_active[iv_idx] = 1;
        iv_start_written[iv_idx] = st;
        if (!AssignAffineValue(iv.start, st, var_domains_, out_values)) {
          return false;
        }
        if (!AssignAffineValue(iv.size, dur, var_domains_, out_values)) {
          return false;
        }
        if (!AssignAffineValue(iv.end, en, var_domains_, out_values)) {
          return false;
        }
      }
    }
    if (active) {
      for (const int iv_idx : task.intervals) {
        if (!act_set.contains(iv_idx) && intervals_[iv_idx].is_optional) {
          absent_ivs.push_back({iv_idx, st, dur});
        }
      }
    }
  }

  // Absent optional intervals of active tasks are not enforced, but their
  // variables may appear in other rows (e.g. `start + size == end` posted as a
  // linear, or `end <= start[b]` owned as a precedence on the task end). Write
  // them consistently with the task mode, best effort, never touching a
  // variable of an active interval.
  if (!absent_ivs.empty()) {
    std::vector<uint8_t> written(num_vars_, 0);
    for (int iv_idx = 0; iv_idx < static_cast<int>(intervals_.size());
         ++iv_idx) {
      if (!iv_is_active[iv_idx]) continue;
      for (const AffineExpr* e :
           {&intervals_[iv_idx].start, &intervals_[iv_idx].size,
            &intervals_[iv_idx].end}) {
        if (!e->is_constant()) written[e->var] = 1;
      }
    }
    for (int t = 0; t < num_tasks(); ++t) {
      for (const auto& [v, val] :
           tasks_[t].modes[task_modes[t]].implied_var_vals) {
        written[v] = 1;
      }
    }
    auto try_assign = [&](const AffineExpr& e, int64_t value) {
      if (e.is_constant() || written[e.var]) return;
      AssignAffineValue(e, value, var_domains_, out_values);
    };
    for (const AbsentInterval& a : absent_ivs) {
      const IntervalPrimitive& iv = intervals_[a.iv_idx];
      try_assign(iv.start, a.start);
      try_assign(iv.size, a.duration);
      try_assign(iv.end,
                 iv.start.ValueAt(*out_values) + iv.size.ValueAt(*out_values));
    }
  }

  // Write barrier intervals (`start + size == end`).
  for (const IntervalPrimitive& iv : intervals_) {
    if (!iv.is_barrier) continue;
    const int64_t end_min = GetAffineExprMin(iv.end, *model_);
    const int64_t end_max = GetAffineExprMax(iv.end, *model_);
    if (end_min == end_max) {
      const int64_t st = std::clamp(makespan, iv.est, iv.lst);
      const int64_t sz = end_max - st;
      if (!AssignAffineValue(iv.start, st, var_domains_, out_values) ||
          !AssignAffineValue(iv.size, sz, var_domains_, out_values)) {
        return false;
      }
    } else if (iv.est == iv.lst) {
      const int64_t en = std::clamp(makespan, end_min, end_max);
      const int64_t sz = en - iv.est;
      if (!AssignAffineValue(iv.end, en, var_domains_, out_values) ||
          !AssignAffineValue(iv.size, sz, var_domains_, out_values)) {
        return false;
      }
    }
  }

  // Write SDST machine setup circuit arcs from sorted active task starts.
  for (const NoOverlapPrimitive& mach : machines_) {
    if (!mach.setup.valid()) continue;
    const MachineSetupPrimitive& setup = mach.setup;
    const int sz = static_cast<int>(mach.intervals.size());
    for (int i = 0; i < sz; ++i) {
      SetLiteralValue(setup.depot_out_lit[i], false, out_values);
      SetLiteralValue(setup.depot_in_lit[i], false, out_values);
      for (int j = 0; j < sz; ++j) {
        SetLiteralValue(setup.arc_lit[i][j], false, out_values);
      }
    }
    std::vector<int> active_locals;
    active_locals.reserve(sz);
    for (int i = 0; i < sz; ++i) {
      if (iv_is_active[mach.intervals[i]]) active_locals.push_back(i);
    }
    absl::c_sort(active_locals, [&](int a, int b) {
      return iv_start_written[mach.intervals[a]] <
             iv_start_written[mach.intervals[b]];
    });
    if (!active_locals.empty()) {
      SetLiteralValue(setup.depot_out_lit[active_locals.front()], true,
                      out_values);
      for (size_t k = 0; k + 1 < active_locals.size(); ++k) {
        const int loc_a = active_locals[k];
        const int loc_b = active_locals[k + 1];
        SetLiteralValue(setup.arc_lit[loc_a][loc_b], true, out_values);
        // If `iv_a` has variable SDST size (`dur + setup`), set exact
        // sequence-dependent size and end.
        const int iv_a_idx = mach.intervals[loc_a];
        const IntervalPrimitive& iv_a = intervals_[iv_a_idx];
        if (!iv_a.size.is_constant()) {
          const int64_t sdst_dur =
              iv_a.min_dur + setup.setup_time[loc_a][loc_b];
          if (!AssignAffineValue(iv_a.size, sdst_dur, var_domains_,
                                 out_values) ||
              !AssignAffineValue(iv_a.end,
                                 iv_start_written[iv_a_idx] + sdst_dur,
                                 var_domains_, out_values)) {
            return false;
          }
        }
      }
      SetLiteralValue(setup.depot_in_lit[active_locals.back()], true,
                      out_values);
    }
  }

  // Write objective variables: makespan, piecewise tardiness/earliness, and
  // variable cumulative capacities.
  if (objective_.has_makespan && objective_.makespan_var >= 0) {
    int64_t mk_val = makespan;
    if (objective_.makespan_sink_task >= 0) {
      mk_val = task_starts[objective_.makespan_sink_task];
    }
    if (!AssignAffineValue(objective_.makespan_expr, mk_val, var_domains_,
                           out_values)) {
      return false;
    }
  }
  // Compute each piecewise `obj_var` as the max over all terms targeting it
  // (handles both single `max(0, E - d)` and split `|E - d|` pairs).
  absl::flat_hash_map<int, int64_t> pw_var_vals;
  for (const TaskPiecewiseObjective& term : objective_.piecewise_terms) {
    const int t = term.task;
    const int64_t time_val =
        term.from_end
            ? (task_starts[t] + tasks_[t].modes[task_modes[t]].duration)
            : task_starts[t];
    const int64_t val = std::max(
        term.min_val, (term.is_earliness ? -time_val : time_val) + term.offset);
    auto [it, inserted] = pw_var_vals.emplace(term.obj_var, val);
    if (!inserted) it->second = std::max(it->second, val);
  }
  for (const auto& [ov, val] : pw_var_vals) {
    if (!var_domains_[ov].Contains(val)) return false;
    (*out_values)[ov] = val;
  }
  for (const auto& vc : objective_.var_capacity_costs) {
    // Compute peak usage of cumulative `vc.cum_idx` to set tightest capacity.
    const CumulativePrimitive& cum = cumulatives_[vc.cum_idx];
    std::vector<std::pair<int64_t, int64_t>> evs;
    for (size_t i = 0; i < cum.intervals.size(); ++i) {
      const int iv_idx = cum.intervals[i];
      if (!iv_is_active[iv_idx]) continue;
      const int t = interval_to_task_[iv_idx];
      const int64_t dur = tasks_[t].modes[task_modes[t]].duration;
      const int64_t dem = cum.demands[i].ValueAt(*out_values);
      if (dur > 0 && dem > 0) {
        evs.push_back({iv_start_written[iv_idx], dem});
        evs.push_back({iv_start_written[iv_idx] + dur, -dem});
      }
    }
    absl::c_sort(evs);
    int64_t cur = 0;
    int64_t peak = var_domains_[vc.cap_var].Min();
    for (size_t i = 0; i < evs.size();) {
      const int64_t t = evs[i].first;
      while (i < evs.size() && evs[i].first == t) {
        cur += evs[i].second;
        ++i;
      }
      peak = std::max(peak, cur);
    }
    if (!var_domains_[vc.cap_var].Contains(peak)) return false;
    (*out_values)[vc.cap_var] = peak;
  }

  // Track variables explicitly assigned by tasks/barriers/setup/objectives so
  // unassigned dummy time variables (e.g., 0-duration source/sink nodes in
  // `fzn_rcpsp-wet` removed by presolve) can be clamped into feasible bounds
  // from residual 2-variable linear inequalities.
  std::vector<uint8_t> var_assigned(num_vars_, 0);
  for (int v = 0; v < num_vars_; ++v) {
    if (var_domains_[v].IsFixed()) var_assigned[v] = 1;
  }
  for (int t = 0; t < num_tasks(); ++t) {
    const TaskPrimitive& task = tasks_[t];
    if (task.intervals.empty() && !task.start.is_constant()) {
      var_assigned[task.start.var] = 1;
    }
    if (task.is_optional && task.optional_presence_lit != kNoLiteral) {
      var_assigned[PositiveRef(task.optional_presence_lit)] = 1;
    }
    for (const TaskMode& tm : task.modes) {
      if (tm.mode_lit != kNoLiteral && tm.mode_lit != kImplicitAllFalseLit) {
        var_assigned[PositiveRef(tm.mode_lit)] = 1;
      }
      for (const auto& [v, val] : tm.implied_var_vals) var_assigned[v] = 1;
    }
    for (const int iv_idx : task.intervals) {
      const IntervalPrimitive& iv = intervals_[iv_idx];
      if (!iv.start.is_constant()) var_assigned[iv.start.var] = 1;
      if (!iv.size.is_constant()) var_assigned[iv.size.var] = 1;
      if (!iv.end.is_constant()) var_assigned[iv.end.var] = 1;
      if (iv.is_optional && iv.presence_lit != kNoLiteral) {
        var_assigned[PositiveRef(iv.presence_lit)] = 1;
      }
    }
  }
  if (objective_.has_makespan && objective_.makespan_var >= 0) {
    var_assigned[objective_.makespan_var] = 1;
  }
  for (const TaskPiecewiseObjective& term : objective_.piecewise_terms) {
    var_assigned[term.obj_var] = 1;
  }

  // Clamp unassigned variables participating in residual 2-var linear rows.
  if (num_residual_constraints_ > 0) {
    for (int pass = 0; pass < 2; ++pass) {
      bool any_clamped = false;
      std::vector<int64_t> lb(num_vars_, kint64min);
      std::vector<int64_t> ub(num_vars_, kint64max);
      std::vector<uint8_t> touched(num_vars_, 0);
      for (int c = 0; c < model_->constraints_size(); ++c) {
        if (!is_residual_constraint_[c]) continue;
        const ConstraintProto& ct = model_->constraints(c);
        if (ct.constraint_case() != ConstraintProto::kLinear ||
            HasEnforcementLiteral(ct) || ct.linear().vars_size() != 2) {
          continue;
        }
        const auto& lin = ct.linear();
        const int v0 = lin.vars(0);
        const int v1 = lin.vars(1);
        if (var_assigned[v0] == var_assigned[v1]) continue;
        const int u = var_assigned[v0] ? v1 : v0;
        const int k = var_assigned[v0] ? v0 : v1;
        const int64_t cu = var_assigned[v0] ? lin.coeffs(1) : lin.coeffs(0);
        const int64_t ck = var_assigned[v0] ? lin.coeffs(0) : lin.coeffs(1);
        if (std::abs(cu) != 1) continue;
        const Domain rhs = ReadDomainFromProto(lin);
        if (rhs.NumIntervals() != 1) continue;
        int64_t k_term = 0;
        if (MulIntoOverflow(ck, (*out_values)[k], &k_term)) continue;
        int64_t r_lo = kint64min;
        int64_t r_hi = kint64max;
        if (rhs.Min() > kint64min / 2 &&
            !SubIntoOverflow(rhs.Min(), k_term, &r_lo)) {
          // Valid lower bound.
        } else {
          r_lo = kint64min;
        }
        if (rhs.Max() < kint64max / 2 &&
            !SubIntoOverflow(rhs.Max(), k_term, &r_hi)) {
          // Valid upper bound.
        } else {
          r_hi = kint64max;
        }
        const int64_t u_lo =
            (cu == 1) ? r_lo : (r_hi == kint64max ? kint64min : -r_hi);
        const int64_t u_hi =
            (cu == 1) ? r_hi : (r_lo == kint64min ? kint64max : -r_lo);
        lb[u] = std::max(lb[u], u_lo);
        ub[u] = std::min(ub[u], u_hi);
        touched[u] = 1;
      }
      for (int v = 0; v < num_vars_; ++v) {
        if (!touched[v] || var_assigned[v]) continue;
        const int64_t lo = std::max(lb[v], var_domains_[v].Min());
        const int64_t hi = std::min(ub[v], var_domains_[v].Max());
        if (lo > hi) continue;
        const Domain inter = var_domains_[v].IntersectionWith(Domain(lo, hi));
        if (!inter.IsEmpty()) {
          (*out_values)[v] = (obj_coeffs_[v] < 0) ? inter.Max() : inter.Min();
          var_assigned[v] = 1;
          any_clamped = true;
        }
      }
      if (!any_clamped) break;
    }
  }

  // Propagate derived variables (lin_max, linear_eq, OpenShop reified bools).
  if (!functional_dag_.PropagateAll(absl::MakeSpan(*out_values))) {
    return false;
  }
  return true;
}

bool SchedulingIndex::IsPrecedenceActive(
    const TaskPrecedence& prec, absl::Span<const int> task_modes,
    absl::Span<const uint8_t> task_active) const {
  if (!task_active[prec.from_task] || !task_active[prec.to_task]) return false;
  auto lit_holds = [&](int lit) -> bool {
    if (lit == kNoLiteral) return true;
    for (const int t : {prec.from_task, prec.to_task}) {
      const TaskPrimitive& task = tasks_[t];
      if (task.optional_presence_lit == lit) return task_active[t] != 0;
      if (task.optional_presence_lit == NegatedRef(lit)) {
        return task_active[t] == 0;
      }
      if (task.modes.size() > 1) {
        const int chosen_lit = task.modes[task_modes[t]].mode_lit;
        if (chosen_lit == lit) return true;
        if (chosen_lit == NegatedRef(lit)) return false;
        for (const TaskMode& m : task.modes) {
          if (m.mode_lit == lit) return false;
          if (m.mode_lit == NegatedRef(lit)) return true;
        }
      }
    }
    return true;
  };
  return lit_holds(prec.enforcement_lit) && lit_holds(prec.enforcement_lit2);
}

std::string SchedulingIndex::SummaryString() const {
  return absl::StrCat(
      "tasks=", num_tasks(), " ivs=", num_intervals(),
      " machines=", num_machines(), " cums=", num_active_cumulatives(), "/",
      num_cumulatives(), " precs=", precedences_.size(),
      " nr=", num_non_renewables(), " mk=", objective_.has_makespan ? 1 : 0,
      " pw_obj=", objective_.piecewise_terms.size(),
      objective_.has_earliness ? " [EARLINESS]" : "",
      " fdag=", functional_dag_.num_defs(),
      " residual=", num_residual_constraints_,
      is_pure() ? " [PURE]" : " [SEMI-PURE]");
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
