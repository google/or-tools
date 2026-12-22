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

#include "ortools/sat/ls/routing_filters.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/functional_dag.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

inline int64_t SafeTransit(const RouteGraphPrimitive& g,
                           const ArcDimensionPrimitive& dim, int u, int v) {
  const int a = g.FindArc(u, v);
  if (a == kNoArc) return kDimMaxInf;
  const int64_t d = dim.arc_min_delta[a];
  return d <= kDimMinInf ? 0 : d;
}

inline TimeWarpSummary MakeNodeTw(const RouteGraphPrimitive& g,
                                  const ArcDimensionPrimitive& dim, int u,
                                  bool is_end_depot) {
  int64_t lo = dim.node_min[u];
  int64_t hi = dim.node_max[u];
  if (g.is_depot[u]) {
    if (is_end_depot && (dim.node_var[u] < 0 || !g.is_giant_tour)) {
      lo = dim.depot_start_min;
      hi = dim.depot_end_max;
    } else if (dim.node_var[u] < 0) {
      lo = dim.depot_start_min;
      hi = dim.depot_start_max;
    }
  }
  return TimeWarpSummary::MakeSingle(u, /*service_time=*/0, lo, hi);
}

}  // namespace

void RoutingFilterManager::TimeWarpSparseTable::Build(
    absl::Span<const int> nodes, const RouteGraphPrimitive& g,
    const ArcDimensionPrimitive& dim) {
  size = static_cast<int>(nodes.size());
  table.clear();
  if (size == 0) return;
  const int levels = std::bit_width(static_cast<unsigned int>(size));
  table.resize(levels);
  table[0].resize(size);
  for (int i = 0; i < size; ++i) {
    table[0][i] = MakeNodeTw(g, dim, nodes[i], /*is_end_depot=*/i == size - 1);
  }
  for (int k = 1; k < levels; ++k) {
    const int half = 1 << (k - 1);
    const int len = 1 << k;
    const int count = size - len + 1;
    table[k].resize(count);
    for (int i = 0; i < count; ++i) {
      const int u = nodes[i + half - 1];
      const int v = nodes[i + half];
      const int64_t tr = SafeTransit(g, dim, u, v);
      table[k][i] =
          TimeWarpSummary::Compose(table[k - 1][i], table[k - 1][i + half], tr);
    }
  }
}

TimeWarpSummary RoutingFilterManager::TimeWarpSparseTable::Query(
    int l, int r, const RouteGraphPrimitive& g,
    const ArcDimensionPrimitive& dim, absl::Span<const int> nodes) const {
  DCHECK_GE(l, 0);
  DCHECK_LE(l, r);
  DCHECK_LT(r, size);
  int cur = l;
  bool first = true;
  TimeWarpSummary acc;
  int prev_node = -1;
  while (cur <= r) {
    const int rem = r - cur + 1;
    const int k = std::bit_width(static_cast<unsigned int>(rem)) - 1;
    const int step = 1 << k;
    if (first) {
      acc = table[k][cur];
      first = false;
    } else {
      const int64_t tr = SafeTransit(g, dim, prev_node, nodes[cur]);
      acc = TimeWarpSummary::Compose(acc, table[k][cur], tr);
    }
    prev_node = nodes[cur + step - 1];
    cur += step;
  }
  return acc;
}

RoutingFilterManager::RoutingFilterManager(const RoutingIndex& index,
                                           FlatPathState* state,
                                           absl::Span<const int64_t> base)
    : index_(index),
      graph_(index.primary_graph()),
      state_(state),
      base_solution_(base.begin(), base.end()) {
  DCHECK(index_.is_valid());
  DCHECK(state_ != nullptr);

  for (int d = 0; d < static_cast<int>(index_.dimensions().size()); ++d) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[d];
    if (dim.graph_index != 0) continue;
    switch (dim.kind) {
      case ArcDimensionPrimitive::Kind::kPureCapacity:
        cap_dims_.push_back(d);
        break;
      case ArcDimensionPrimitive::Kind::kTimeWindow:
        tw_dims_.push_back(d);
        break;
      case ArcDimensionPrimitive::Kind::kGeneralCumul:
        gen_dims_.push_back(d);
        break;
    }
  }

  dim_depot_end_coeff_.assign(tw_dims_.size(), 0);
  dim_depot_start_coeff_.assign(tw_dims_.size(), 0);
  gen_depot_start_coeff_.assign(gen_dims_.size(), 0);
  const int primary_depot =
      (graph_.single_depot >= 0)
          ? graph_.single_depot
          : (graph_.num_vehicles == 1 && !graph_.start_depots.empty()
                 ? graph_.start_depots[0]
                 : -1);
  for (const auto& term : index_.objective().dim_terms) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[term.dim_index];
    if (dim.graph_index != 0) continue;
    if (primary_depot >= 0 && term.node == primary_depot) {
      for (size_t t = 0; t < tw_dims_.size(); ++t) {
        if (tw_dims_[t] == term.dim_index) {
          if (dim.depot_end_var >= 0) {
            dim_depot_end_coeff_[t] =
                CapAdd(dim_depot_end_coeff_[t], term.coeff);
          } else if (dim.depot_start_var >= 0) {
            dim_depot_start_coeff_[t] =
                CapAdd(dim_depot_start_coeff_[t], term.coeff);
          }
        }
      }
      if (dim.depot_start_var >= 0) {
        for (size_t gi = 0; gi < gen_dims_.size(); ++gi) {
          if (gen_dims_[gi] == term.dim_index) {
            gen_depot_start_coeff_[gi] =
                CapAdd(gen_depot_start_coeff_[gi], term.coeff);
          }
        }
      }
    }
  }

  // Objective terms on the cumuls of dimensions that `WriteSolution()` times
  // optimally (`RoutingIndex::HasOptimallyTimedObjective()`, e.g. the end time
  // of every vehicle of a giant tour) are priced by optimal route timing, so
  // the filter cost equals the objective of the written solution.
  for (int d = 0; d < static_cast<int>(index_.dimensions().size()); ++d) {
    if (index_.dimensions()[d].graph_index != 0) continue;
    if (!index_.HasOptimallyTimedObjective(d)) continue;
    timed_dims_.push_back(d);
  }

  for (int b = 0; b < static_cast<int>(index_.arc_budgets().size()); ++b) {
    if (index_.arc_budgets()[b].graph_index == 0) {
      budget_indices_.push_back(b);
    }
  }

  for (const DepotDegreePrimitive& dd : index_.depot_degrees()) {
    if (dd.graph_index != 0) continue;
    min_vehicles_ = std::max(min_vehicles_, dd.min_vehicles);
    max_vehicles_ = std::min(max_vehicles_, dd.max_vehicles);
  }

  path_caches_.resize(state_->num_paths());
  total_budget_used_.assign(budget_indices_.size(), 0);

  if (!index_.residual_evaluator().empty()) {
    has_residual_ = true;
    residual_eval_.Build(index_.model(), index_.is_residual_constraint(),
                         index_.objective().residual_obj_coeffs);
    if (!index_.functional_dag().empty()) {
      residual_uses_dim_vars_ = true;
    } else {
      auto check_var = [&](int v) {
        if (v >= 0 && residual_eval_.VarAppearsInResidual(v)) {
          residual_uses_dim_vars_ = true;
        }
      };
      for (const ArcDimensionPrimitive& dim : index_.dimensions()) {
        if (dim.graph_index != 0) continue;
        check_var(dim.depot_end_var);
        check_var(dim.depot_start_var);
        for (const int v : dim.node_var) check_var(v);
        for (const int v : dim.split_out_var) check_var(v);
        for (const int v : dim.split_in_var) check_var(v);
        for (const int v : dim.split_prev_var) check_var(v);
        if (residual_uses_dim_vars_) break;
      }
    }
  }

  fast_relocate_ = index_.objective().is_pure_arc_cost && tw_dims_.empty() &&
                   gen_dims_.empty() && budget_indices_.empty() &&
                   !has_residual_ && index_.pickup_deliveries().empty() &&
                   !graph_.is_giant_tour;
  if (fast_relocate_ && graph_.num_nodes <= kDenseCostMaxNodes) {
    dense_cost_.assign(static_cast<size_t>(graph_.num_nodes) * graph_.num_nodes,
                       kDimMaxInf);
    for (const RouteArc& arc : graph_.arcs) {
      if (arc.tail == arc.head) continue;
      dense_cost_[static_cast<size_t>(arc.tail) * graph_.num_nodes + arc.head] =
          arc.cost;
    }
  }

  SyncAll();
}

void RoutingFilterManager::ResetState(FlatPathState* new_state) {
  DCHECK(new_state != nullptr);
  state_ = new_state;
  if (static_cast<int>(path_caches_.size()) != state_->num_paths()) {
    path_caches_.resize(state_->num_paths());
  }
  SyncAll();
}

void RoutingFilterManager::SyncAll() {
  for (int p = 0; p < state_->num_paths(); ++p) {
    RebuildPathCache(p);
  }
  RecomputeTotals();
  if (has_residual_) {
    if (index_.WriteSolution(*state_, &committed_sol_, base_solution_)) {
      residual_eval_.LoadAssignment(committed_sol_);
    } else {
      committed_sol_.assign(index_.num_variables(), 0);
      for (int v = 0; v < index_.num_variables(); ++v) {
        committed_sol_[v] = index_.VarMin(v);
      }
      residual_eval_.LoadAssignment(committed_sol_);
    }
    total_cost_ = CapAdd(total_cost_, residual_eval_.residual_objective());
  }
}

void RoutingFilterManager::SyncChangedPaths() {
  bool any = false;
  for (int p = 0; p < state_->num_paths(); ++p) {
    if (path_caches_[p].synced_epoch != state_->path_epoch(p)) {
      RebuildPathCache(p);
      any = true;
    }
  }
  if (any) {
    RecomputeTotals();
    if (has_residual_) {
      if (index_.WriteSolution(*state_, &committed_sol_, base_solution_)) {
        residual_eval_.LoadAssignment(committed_sol_);
      }
      total_cost_ = CapAdd(total_cost_, residual_eval_.residual_objective());
    }
  }
}

int64_t RoutingFilterManager::TimedDimCost(absl::Span<const int> nodes,
                                           size_t slot) const {
  int64_t cost = 0;
  const int d = timed_dims_[slot];
  index_.OptimalDimensionTimes(d, nodes, index_.dim_node_obj_coeff(d),
                               /*y_lo=*/{}, /*y_hi=*/{}, &scratch_times_,
                               &cost);
  return cost;
}

void RoutingFilterManager::RebuildPathCache(int p) {
  PathCache& pc = path_caches_[p];
  pc.synced_epoch = state_->path_epoch(p);
  const absl::Span<const int> nodes = state_->PathNodes(p);
  const int len = static_cast<int>(nodes.size());
  pc.active = (len > 2);

  pc.fwd_cost.assign(len, 0);
  pc.rev_cost.assign(len, 0);
  pc.rev_earliest_valid.assign(len, 0);

  const bool empty_routes = (len < 2 || (!graph_.is_giant_tour && len == 2));
  if (!empty_routes) {
    for (int i = 1; i < len; ++i) {
      const int a = graph_.FindArc(nodes[i - 1], nodes[i]);
      const int64_t c = (a == kNoArc) ? kDimMaxInf : graph_.arcs[a].cost;
      pc.fwd_cost[i] = CapAdd(pc.fwd_cost[i - 1], c);

      const int ra = graph_.FindArc(nodes[i], nodes[i - 1]);
      if (ra == kNoArc) {
        pc.rev_earliest_valid[i] = i;
        pc.rev_cost[i] = pc.rev_cost[i - 1];
      } else {
        pc.rev_earliest_valid[i] = pc.rev_earliest_valid[i - 1];
        pc.rev_cost[i] = CapAdd(pc.rev_cost[i - 1], graph_.arcs[ra].cost);
      }
    }
    pc.arc_cost = pc.fwd_cost[len - 1];
  } else {
    pc.arc_cost = 0;
  }

  // Budgets.
  const int n_bud = static_cast<int>(budget_indices_.size());
  pc.fwd_budget.resize(n_bud);
  pc.rev_budget.resize(n_bud);
  pc.budget_used.assign(n_bud, 0);
  for (int b = 0; b < n_bud; ++b) {
    const GlobalArcBudgetPrimitive& bud =
        index_.arc_budgets()[budget_indices_[b]];
    pc.fwd_budget[b].assign(len, 0);
    pc.rev_budget[b].assign(len, 0);
    if (!empty_routes) {
      for (int i = 1; i < len; ++i) {
        const int a = graph_.FindArc(nodes[i - 1], nodes[i]);
        const int64_t w = (a == kNoArc) ? 0 : bud.arc_weights[a];
        pc.fwd_budget[b][i] = CapAdd(pc.fwd_budget[b][i - 1], w);

        const int ra = graph_.FindArc(nodes[i], nodes[i - 1]);
        const int64_t rw = (ra == kNoArc) ? 0 : bud.arc_weights[ra];
        pc.rev_budget[b][i] = CapAdd(pc.rev_budget[b][i - 1], rw);
      }
      pc.budget_used[b] = pc.fwd_budget[b][len - 1];
    }
  }

  // Pure capacity.
  const int n_cap = static_cast<int>(cap_dims_.size());
  pc.prefix_load.resize(n_cap);
  pc.cap_total.assign(n_cap, 0);
  pc.cap_excess.assign(n_cap, 0);
  for (int c = 0; c < n_cap; ++c) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[cap_dims_[c]];
    pc.prefix_load[c].assign(len, 0);
    for (int i = 0; i < len; ++i) {
      const int64_t prev = (i > 0) ? pc.prefix_load[c][i - 1] : 0;
      pc.prefix_load[c][i] = prev + dim.node_demand[nodes[i]];
    }
    pc.cap_total[c] = (len > 0) ? pc.prefix_load[c][len - 1] : 0;
    pc.cap_excess[c] =
        std::max<int64_t>(0, pc.cap_total[c] - dim.vehicle_capacity);
  }

  // Time windows.
  const int n_tw = static_cast<int>(tw_dims_.size());
  pc.fwd_tw.resize(n_tw);
  pc.bwd_tw.resize(n_tw);
  pc.tw_rmq.resize(n_tw);
  pc.tw_excess.assign(n_tw, 0);
  pc.tw_end_time.assign(n_tw, 0);
  pc.tw_start_latest.assign(n_tw, 0);
  for (int t = 0; t < n_tw; ++t) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[tw_dims_[t]];
    pc.fwd_tw[t].resize(len);
    pc.bwd_tw[t].resize(len);
    if (empty_routes || len == 0) {
      pc.tw_excess[t] = 0;
      pc.tw_end_time[t] = 0;
      pc.tw_start_latest[t] = 0;
      if (len >= 2) {
        pc.fwd_tw[t][0] = MakeNodeTw(graph_, dim, nodes[0], false);
        pc.fwd_tw[t][1] = MakeNodeTw(graph_, dim, nodes[1], true);
        pc.bwd_tw[t][1] = MakeNodeTw(graph_, dim, nodes[1], true);
        pc.bwd_tw[t][0] = MakeNodeTw(graph_, dim, nodes[0], false);
      }
      pc.tw_rmq[t].Build(nodes, graph_, dim);
      continue;
    }
    pc.fwd_tw[t][0] = MakeNodeTw(graph_, dim, nodes[0], false);
    for (int i = 1; i < len; ++i) {
      const int64_t tr = SafeTransit(graph_, dim, nodes[i - 1], nodes[i]);
      pc.fwd_tw[t][i] = TimeWarpSummary::Compose(
          pc.fwd_tw[t][i - 1], MakeNodeTw(graph_, dim, nodes[i], i == len - 1),
          tr);
    }
    pc.bwd_tw[t][len - 1] = MakeNodeTw(graph_, dim, nodes[len - 1], true);
    for (int i = len - 2; i >= 0; --i) {
      const int64_t tr = SafeTransit(graph_, dim, nodes[i], nodes[i + 1]);
      pc.bwd_tw[t][i] = TimeWarpSummary::Compose(
          MakeNodeTw(graph_, dim, nodes[i], false), pc.bwd_tw[t][i + 1], tr);
    }
    pc.tw_rmq[t].Build(nodes, graph_, dim);
    pc.tw_excess[t] = pc.fwd_tw[t][len - 1].time_warp;
    pc.tw_end_time[t] = pc.fwd_tw[t][len - 1].MinEndTime();
    pc.tw_start_latest[t] = pc.fwd_tw[t][len - 1].latest;
  }

  // Optimal-timing cost of the remaining cumul objective terms.
  pc.timed_cost.assign(timed_dims_.size(), 0);
  for (size_t k = 0; k < timed_dims_.size(); ++k) {
    if (!empty_routes) pc.timed_cost[k] = TimedDimCost(nodes, k);
  }

  // General cumul dimensions.
  const int n_gen = static_cast<int>(gen_dims_.size());
  pc.gen_excess.assign(n_gen, 0);
  pc.gen_start_latest.assign(n_gen, 0);
  for (int gi = 0; gi < n_gen; ++gi) {
    int64_t sl = 0;
    pc.gen_excess[gi] =
        empty_routes ? 0 : EvalNodesGeneralCumul(nodes, gi, &sl);
    pc.gen_start_latest[gi] = sl;
  }
}

void RoutingFilterManager::RecomputeTotals() {
  total_cost_ = index_.objective().constant_offset;
  total_cap_excess_ = 0;
  total_tw_excess_ = 0;
  active_routes_ = 0;
  total_budget_used_.assign(budget_indices_.size(), 0);
  for (size_t b = 0; b < budget_indices_.size(); ++b) {
    total_budget_used_[b] =
        index_.arc_budgets()[budget_indices_[b]].constant_offset;
  }

  for (int p = 0; p < state_->num_paths(); ++p) {
    const PathCache& pc = path_caches_[p];
    if (pc.active) ++active_routes_;
    total_cost_ = CapAdd(total_cost_, pc.arc_cost);
    for (size_t b = 0; b < budget_indices_.size(); ++b) {
      total_budget_used_[b] = CapAdd(total_budget_used_[b], pc.budget_used[b]);
    }
    for (const int64_t ex : pc.cap_excess) {
      total_cap_excess_ = CapAdd(total_cap_excess_, ex);
    }
    for (size_t t = 0; t < tw_dims_.size(); ++t) {
      total_tw_excess_ = CapAdd(total_tw_excess_, pc.tw_excess[t]);
      if (dim_depot_end_coeff_[t] != 0) {
        total_cost_ = CapAdd(
            total_cost_, CapProd(dim_depot_end_coeff_[t], pc.tw_end_time[t]));
      }
      if (dim_depot_start_coeff_[t] != 0) {
        total_cost_ = CapAdd(total_cost_, CapProd(dim_depot_start_coeff_[t],
                                                  pc.tw_start_latest[t]));
      }
    }
    for (const int64_t c : pc.timed_cost) total_cost_ = CapAdd(total_cost_, c);
    for (size_t gi = 0; gi < gen_dims_.size(); ++gi) {
      total_tw_excess_ = CapAdd(total_tw_excess_, pc.gen_excess[gi]);
      if (gen_depot_start_coeff_[gi] != 0) {
        total_cost_ = CapAdd(total_cost_, CapProd(gen_depot_start_coeff_[gi],
                                                  pc.gen_start_latest[gi]));
      }
    }
  }

  // Add self-arc costs & budgets for currently inactive optional nodes.
  for (int u = 0; u < graph_.num_nodes; ++u) {
    if (graph_.is_depot[u] || state_->is_active(u)) continue;
    if (graph_.is_optional[u] && graph_.self_arc_index[u] != kNoArc) {
      const int sa = graph_.self_arc_index[u];
      total_cost_ = CapAdd(total_cost_, graph_.arcs[sa].cost);
      for (size_t b = 0; b < budget_indices_.size(); ++b) {
        total_budget_used_[b] =
            CapAdd(total_budget_used_[b],
                   index_.arc_budgets()[budget_indices_[b]].arc_weights[sa]);
      }
    }
  }
  // Add giant-tour wrap-around arc costs & budgets (constant across all moves).
  if (graph_.is_giant_tour) {
    for (int v = 0; v < graph_.num_vehicles; ++v) {
      const int a =
          graph_.FindArc(graph_.end_depots[v],
                         graph_.start_depots[(v + 1) % graph_.num_vehicles]);
      if (a != kNoArc) {
        total_cost_ = CapAdd(total_cost_, graph_.arcs[a].cost);
        for (size_t b = 0; b < budget_indices_.size(); ++b) {
          total_budget_used_[b] =
              CapAdd(total_budget_used_[b],
                     index_.arc_budgets()[budget_indices_[b]].arc_weights[a]);
        }
      }
    }
  }

  total_budget_excess_ = 0;
  for (size_t b = 0; b < budget_indices_.size(); ++b) {
    const int64_t max_b = index_.arc_budgets()[budget_indices_[b]].max_budget;
    if (total_budget_used_[b] > max_b) {
      total_budget_excess_ =
          CapAdd(total_budget_excess_, total_budget_used_[b] - max_b);
    }
  }
  depot_degree_ok_ = (!graph_.is_routes || (active_routes_ >= min_vehicles_ &&
                                            active_routes_ <= max_vehicles_));
}

double RoutingFilterManager::PenalizedObjective(
    const RoutingPenaltyWeights& w) const {
  return static_cast<double>(total_cost_) +
         w.capacity * static_cast<double>(total_cap_excess_) +
         w.time_warp * static_cast<double>(total_tw_excess_) +
         w.budget * static_cast<double>(total_budget_excess_) +
         w.residual * static_cast<double>(total_residual_violation());
}

int RoutingFilterManager::PlanFirstNode(const PathPlan& plan,
                                        int chain_idx) const {
  const PathChain& ch = plan.chains[chain_idx];
  if (ch.begin_idx < 0) return -(ch.begin_idx + 1);
  return state_
      ->committed_nodes()[ch.reversed ? (ch.end_idx - 1) : ch.begin_idx];
}

int RoutingFilterManager::PlanLastNode(const PathPlan& plan,
                                       int chain_idx) const {
  const PathChain& ch = plan.chains[chain_idx];
  if (ch.begin_idx < 0) return -(ch.begin_idx + 1);
  return state_
      ->committed_nodes()[ch.reversed ? ch.begin_idx : (ch.end_idx - 1)];
}

bool RoutingFilterManager::CheckPlanArcsAndCost(const PathPlan& plan,
                                                int64_t* new_arc_cost,
                                                int* new_num_nodes) const {
  int total_len = 0;
  for (int i = 0; i < plan.num_chains; ++i) {
    total_len += plan.chains[i].length();
  }
  *new_num_nodes = total_len;
  if (total_len < 2) return false;
  if (!graph_.is_giant_tour && total_len == 2) {
    *new_arc_cost = 0;
    return true;
  }

  int64_t cost = 0;
  const absl::Span<const int> cnodes = state_->committed_nodes();
  for (int i = 0; i < plan.num_chains; ++i) {
    const PathChain& ch = plan.chains[i];
    if (ch.begin_idx >= 0 && ch.length() > 1) {
      // Find owning committed path via first interior/endpoint node, or simply
      // locate offset in owning path. Note: `FlatPathState` chains always slice
      // a single committed path!
      const int sample_node = cnodes[ch.begin_idx];
      int src_p = state_->node_path(sample_node);
      if (src_p < 0) {
        // Depot node: check second node in chain (which is non-depot or
        // unique endpoint of plan.path).
        if (ch.length() >= 2 &&
            state_->node_path(cnodes[ch.begin_idx + 1]) >= 0) {
          src_p = state_->node_path(cnodes[ch.begin_idx + 1]);
        } else {
          src_p = plan.path;
        }
      }
      // Verify ch lies within src_p's committed range (handles shared depot
      // slices cleanly).
      if (ch.begin_idx < state_->path_begin(src_p) ||
          ch.end_idx > state_->path_end(src_p)) {
        // Fallback: find the path whose [path_begin, path_end] contains ch.
        for (int q = 0; q < state_->num_paths(); ++q) {
          if (ch.begin_idx >= state_->path_begin(q) &&
              ch.end_idx <= state_->path_end(q)) {
            src_p = q;
            break;
          }
        }
      }
      const int base = state_->path_begin(src_p);
      const int l = ch.begin_idx - base;
      const int r = ch.end_idx - 1 - base;
      const PathCache& pc = path_caches_[src_p];
      if (!ch.reversed) {
        cost = CapAdd(cost, pc.fwd_cost[r] - pc.fwd_cost[l]);
      } else {
        if (pc.rev_earliest_valid[r] > l) return false;
        cost = CapAdd(cost, pc.rev_cost[r] - pc.rev_cost[l]);
      }
    }
    if (i + 1 < plan.num_chains) {
      const int u = PlanLastNode(plan, i);
      const int v = PlanFirstNode(plan, i + 1);
      const int a = graph_.FindArc(u, v);
      if (a == kNoArc) return false;
      cost = CapAdd(cost, graph_.arcs[a].cost);
    }
  }
  *new_arc_cost = cost;
  return true;
}

void RoutingFilterManager::EvalPlanBudgets(
    const PathPlan& plan, std::vector<int64_t>* new_budgets) const {
  const int n_bud = static_cast<int>(budget_indices_.size());
  new_budgets->assign(n_bud, 0);
  int total_len = 0;
  for (int i = 0; i < plan.num_chains; ++i)
    total_len += plan.chains[i].length();
  if (!graph_.is_giant_tour && total_len == 2) return;

  const absl::Span<const int> cnodes = state_->committed_nodes();
  for (int i = 0; i < plan.num_chains; ++i) {
    const PathChain& ch = plan.chains[i];
    if (ch.begin_idx >= 0 && ch.length() > 1) {
      int src_p = plan.path;
      if (ch.begin_idx < state_->path_begin(src_p) ||
          ch.end_idx > state_->path_end(src_p)) {
        const int sample = cnodes[ch.begin_idx];
        src_p = state_->node_path(sample);
        if (src_p < 0 || ch.begin_idx < state_->path_begin(src_p) ||
            ch.end_idx > state_->path_end(src_p)) {
          for (int q = 0; q < state_->num_paths(); ++q) {
            if (ch.begin_idx >= state_->path_begin(q) &&
                ch.end_idx <= state_->path_end(q)) {
              src_p = q;
              break;
            }
          }
        }
      }
      const int base = state_->path_begin(src_p);
      const int l = ch.begin_idx - base;
      const int r = ch.end_idx - 1 - base;
      const PathCache& pc = path_caches_[src_p];
      for (int b = 0; b < n_bud; ++b) {
        const int64_t seg = ch.reversed
                                ? (pc.rev_budget[b][r] - pc.rev_budget[b][l])
                                : (pc.fwd_budget[b][r] - pc.fwd_budget[b][l]);
        (*new_budgets)[b] = CapAdd((*new_budgets)[b], seg);
      }
    }
    if (i + 1 < plan.num_chains) {
      const int a =
          graph_.FindArc(PlanLastNode(plan, i), PlanFirstNode(plan, i + 1));
      if (a != kNoArc) {
        for (int b = 0; b < n_bud; ++b) {
          const int64_t w =
              index_.arc_budgets()[budget_indices_[b]].arc_weights[a];
          (*new_budgets)[b] = CapAdd((*new_budgets)[b], w);
        }
      }
    }
  }
}

int64_t RoutingFilterManager::EvalPlanCapacity(const PathPlan& plan,
                                               int cap_slot) const {
  const ArcDimensionPrimitive& dim = index_.dimensions()[cap_dims_[cap_slot]];
  const absl::Span<const int> cnodes = state_->committed_nodes();
  int64_t load = 0;
  for (int i = 0; i < plan.num_chains; ++i) {
    const PathChain& ch = plan.chains[i];
    if (ch.begin_idx < 0) {
      load += dim.node_demand[-(ch.begin_idx + 1)];
      continue;
    }
    if (ch.length() == 1) {
      load += dim.node_demand[cnodes[ch.begin_idx]];
      continue;
    }
    int src_p = plan.path;
    if (ch.begin_idx < state_->path_begin(src_p) ||
        ch.end_idx > state_->path_end(src_p)) {
      const int sample = cnodes[ch.begin_idx];
      src_p = state_->node_path(sample);
      if (src_p < 0 || ch.begin_idx < state_->path_begin(src_p) ||
          ch.end_idx > state_->path_end(src_p)) {
        for (int q = 0; q < state_->num_paths(); ++q) {
          if (ch.begin_idx >= state_->path_begin(q) &&
              ch.end_idx <= state_->path_end(q)) {
            src_p = q;
            break;
          }
        }
      }
    }
    const int base = state_->path_begin(src_p);
    const int l = ch.begin_idx - base;
    const int r = ch.end_idx - 1 - base;
    const auto& pref = path_caches_[src_p].prefix_load[cap_slot];
    load += pref[r] - (l > 0 ? pref[l - 1] : 0);
  }
  return std::max<int64_t>(0, load - dim.vehicle_capacity);
}

int64_t RoutingFilterManager::EvalPlanTimeWindow(
    const PathPlan& plan, int tw_slot, int64_t* new_end_time,
    int64_t* new_start_latest) const {
  int total_len = 0;
  for (int i = 0; i < plan.num_chains; ++i)
    total_len += plan.chains[i].length();
  if (!graph_.is_giant_tour && total_len == 2) {
    if (new_end_time != nullptr) *new_end_time = 0;
    if (new_start_latest != nullptr) *new_start_latest = 0;
    return 0;
  }

  const ArcDimensionPrimitive& dim = index_.dimensions()[tw_dims_[tw_slot]];
  const absl::Span<const int> cnodes = state_->committed_nodes();
  TimeWarpSummary acc;
  bool first = true;
  int prev_node = -1;

  for (int i = 0; i < plan.num_chains; ++i) {
    const PathChain& ch = plan.chains[i];
    const bool is_last_chain = (i + 1 == plan.num_chains);
    TimeWarpSummary seg;
    int seg_first = -1;
    int seg_last = -1;

    if (ch.begin_idx < 0) {
      const int u = -(ch.begin_idx + 1);
      seg_first = seg_last = u;
      seg = MakeNodeTw(graph_, dim, u, false);
    } else if (ch.length() == 1) {
      const int u = cnodes[ch.begin_idx];
      seg_first = seg_last = u;
      seg = MakeNodeTw(graph_, dim, u, is_last_chain);
    } else if (!ch.reversed) {
      int src_p = plan.path;
      if (ch.begin_idx < state_->path_begin(src_p) ||
          ch.end_idx > state_->path_end(src_p)) {
        const int sample = cnodes[ch.begin_idx];
        src_p = state_->node_path(sample);
        if (src_p < 0 || ch.begin_idx < state_->path_begin(src_p) ||
            ch.end_idx > state_->path_end(src_p)) {
          for (int q = 0; q < state_->num_paths(); ++q) {
            if (ch.begin_idx >= state_->path_begin(q) &&
                ch.end_idx <= state_->path_end(q)) {
              src_p = q;
              break;
            }
          }
        }
      }
      const int base = state_->path_begin(src_p);
      const int l = ch.begin_idx - base;
      const int r = ch.end_idx - 1 - base;
      const PathCache& pc = path_caches_[src_p];
      const absl::Span<const int> pnodes = state_->PathNodes(src_p);
      seg_first = pnodes[l];
      seg_last = pnodes[r];
      if (l == 0) {
        seg = pc.fwd_tw[tw_slot][r];
      } else if (r == static_cast<int>(pnodes.size()) - 1) {
        seg = pc.bwd_tw[tw_slot][l];
      } else {
        seg = pc.tw_rmq[tw_slot].Query(l, r, graph_, dim, pnodes);
      }
    } else {
      // Reversed interior subchain: compose backwards in O(chain len).
      seg_first = cnodes[ch.end_idx - 1];
      seg_last = cnodes[ch.begin_idx];
      seg = MakeNodeTw(graph_, dim, seg_first, false);
      int pnode = seg_first;
      for (int idx = ch.end_idx - 2; idx >= ch.begin_idx; --idx) {
        const int u = cnodes[idx];
        const int64_t tr = SafeTransit(graph_, dim, pnode, u);
        seg = TimeWarpSummary::Compose(seg, MakeNodeTw(graph_, dim, u, false),
                                       tr);
        pnode = u;
      }
    }

    if (first) {
      acc = seg;
      first = false;
    } else {
      const int64_t tr = SafeTransit(graph_, dim, prev_node, seg_first);
      acc = TimeWarpSummary::Compose(acc, seg, tr);
    }
    prev_node = seg_last;
  }
  if (new_end_time != nullptr) *new_end_time = acc.MinEndTime();
  if (new_start_latest != nullptr) *new_start_latest = acc.latest;
  return acc.time_warp;
}

int64_t RoutingFilterManager::EvalNodesGeneralCumul(
    absl::Span<const int> nodes, int gen_slot,
    int64_t* new_start_latest) const {
  const int len = static_cast<int>(nodes.size());
  if (len < 2 || (!graph_.is_giant_tour && len == 2)) {
    if (new_start_latest != nullptr) *new_start_latest = 0;
    return 0;
  }

  const ArcDimensionPrimitive& dim = index_.dimensions()[gen_dims_[gen_slot]];
  if (new_start_latest != nullptr && dim.negated_vars &&
      dim.depot_start_var >= 0) {
    // Exact backward pass computing `-y[nodes[1]]` = max feasible
    // z[depot_start].
    int64_t y_next = 0;
    for (int i = len - 2; i >= 1; --i) {
      const int u = nodes[i];
      const int next_u = nodes[i + 1];
      const int a = graph_.FindArc(u, next_u);
      if (a == kNoArc) break;
      const int64_t d_a =
          (dim.arc_min_delta[a] > kDimMinInf) ? dim.arc_min_delta[a] : 0;
      int64_t dep = CapAdd(y_next, d_a);
      if (dim.node_var[u] >= 0) {
        const int64_t orig_min = -dim.node_max[u];
        const int64_t orig_max = -dim.node_min[u];
        dep = std::max(orig_min, dep);
        if (dim.has_holey_domains && dep <= orig_max) {
          const Domain orig = dim.node_domains[u].Negation();
          const Domain inter = orig.IntersectionWith(Domain(dep, orig_max));
          if (!inter.IsEmpty()) dep = inter.Min();
        }
        if (dep > orig_max) dep = orig_max;
      }
      y_next = dep;
    }
    *new_start_latest = -y_next;
  } else if (new_start_latest != nullptr) {
    *new_start_latest = 0;
  }
  const bool has_eb = !dim.arc_tail_lb.empty();
  const bool has_pair_eb = !dim.arc_has_pair_bound.empty();
  const int u0 = nodes[0];
  int64_t cur_lo =
      (dim.node_var[u0] >= 0)
          ? dim.node_min[u0]
          : (graph_.is_depot[u0] ? dim.depot_start_min : kDimMinInf);
  int64_t cur_hi =
      (dim.node_var[u0] >= 0)
          ? dim.node_max[u0]
          : (graph_.is_depot[u0] ? dim.depot_start_max : kDimMaxInf);
  int64_t pending_head_lb = kDimMinInf;
  int64_t pending_head_ub = kDimMaxInf;
  int64_t excess = 0;
  for (int i = 1; i < len; ++i) {
    const int u = nodes[i - 1];
    const int v = nodes[i];
    const int a = graph_.FindArc(u, v);
    if (a == kNoArc) return kDimMaxInf;
    if (has_eb) {
      const int64_t t_lb = dim.arc_tail_lb[a];
      const int64_t t_ub = dim.arc_tail_ub[a];
      if (t_lb > cur_lo) cur_lo = t_lb;
      if (t_ub < cur_hi) cur_hi = t_ub;
    }
    int64_t mid_lb = kDimMinInf;
    int64_t mid_ub = kDimMaxInf;
    int64_t next_head_lb = kDimMinInf;
    int64_t next_head_ub = kDimMaxInf;
    if (has_pair_eb && dim.arc_has_pair_bound[a] && i + 1 < len) {
      const int a_next = graph_.FindArc(v, nodes[i + 1]);
      if (a_next != kNoArc) {
        const auto it = dim.arc_pair_bounds_map.find({a, a_next});
        if (it != dim.arc_pair_bounds_map.end()) {
          const auto& pw = it->second;
          if (pw.tail_lb > cur_lo) cur_lo = pw.tail_lb;
          if (pw.tail_ub < cur_hi) cur_hi = pw.tail_ub;
          mid_lb = pw.mid_lb;
          mid_ub = pw.mid_ub;
          next_head_lb = pw.head_lb;
          next_head_ub = pw.head_ub;
        }
      }
    }
    if (cur_lo > cur_hi) {
      excess = CapAdd(excess, CapSub(cur_lo, cur_hi));
      cur_lo = cur_hi;
    }
    int64_t w_lo = (dim.node_var[v] >= 0)
                       ? dim.node_min[v]
                       : (graph_.is_depot[v] ? (i == len - 1 ? kDimMinInf : 0)
                                             : kDimMinInf);
    int64_t w_hi = (dim.node_var[v] >= 0)
                       ? dim.node_max[v]
                       : (graph_.is_depot[v] ? (i == len - 1 ? kDimMaxInf : 0)
                                             : kDimMaxInf);
    if (has_eb) {
      if (dim.arc_head_lb[a] > w_lo) w_lo = dim.arc_head_lb[a];
      if (dim.arc_head_ub[a] < w_hi) w_hi = dim.arc_head_ub[a];
    }
    if (pending_head_lb > w_lo) w_lo = pending_head_lb;
    if (pending_head_ub < w_hi) w_hi = pending_head_ub;
    if (mid_lb > w_lo) w_lo = mid_lb;
    if (mid_ub < w_hi) w_hi = mid_ub;
    pending_head_lb = next_head_lb;
    pending_head_ub = next_head_ub;
    if (w_lo > w_hi) {
      excess = CapAdd(excess, CapSub(w_lo, w_hi));
      w_lo = w_hi;
    }
    const int64_t next_lo = (dim.arc_min_delta[a] <= kDimMinInf)
                                ? w_lo
                                : CapAdd(cur_lo, dim.arc_min_delta[a]);
    const int64_t next_hi = (dim.arc_max_delta[a] >= kDimMaxInf)
                                ? w_hi
                                : CapAdd(cur_hi, dim.arc_max_delta[a]);
    cur_lo = std::max(w_lo, next_lo);
    cur_hi = std::min(w_hi, next_hi);
    if (dim.has_holey_domains && dim.node_var[v] >= 0 && cur_lo <= cur_hi) {
      const Domain inter =
          dim.node_domains[v].IntersectionWith(Domain(cur_lo, cur_hi));
      if (inter.IsEmpty()) {
        excess = CapAdd(excess, 1);
      } else {
        cur_lo = inter.Min();
        cur_hi = inter.Max();
      }
    }
    if (cur_lo > cur_hi) {
      excess = CapAdd(excess, CapSub(cur_lo, cur_hi));
      cur_lo = cur_hi = std::clamp(cur_hi, w_lo, w_hi);
    }
  }
  return excess;
}

int64_t RoutingFilterManager::EvalPlanGeneralCumul(
    const PathPlan& plan, int gen_slot, int64_t* new_start_latest) const {
  state_->MaterializePlan(plan, &scratch_nodes_);
  return EvalNodesGeneralCumul(scratch_nodes_, gen_slot, new_start_latest);
}

bool RoutingFilterManager::IsRouteNodesFeasible(absl::Span<const int> nodes,
                                                int64_t* arc_cost) const {
  const int len = static_cast<int>(nodes.size());
  if (len < 2) return false;
  if (len == 2 && !graph_.is_giant_tour) {
    if (arc_cost != nullptr) *arc_cost = 0;
    return true;
  }
  int64_t cost = 0;
  for (int i = 1; i < len; ++i) {
    int64_t c = 0;
    if (!LookupArcCost(nodes[i - 1], nodes[i], &c)) return false;
    cost += c;
  }
  for (const int d_idx : cap_dims_) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[d_idx];
    int64_t load = 0;
    for (int i = 1; i < len - 1; ++i) {
      load += dim.node_demand[nodes[i]];
      if (load > dim.vehicle_capacity) return false;
    }
  }
  for (const int d_idx : tw_dims_) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[d_idx];
    TimeWarpSummary acc =
        MakeNodeTw(graph_, dim, nodes[0], /*is_end_depot=*/false);
    for (int i = 1; i < len; ++i) {
      const int64_t tr = SafeTransit(graph_, dim, nodes[i - 1], nodes[i]);
      acc = TimeWarpSummary::Compose(
          acc, MakeNodeTw(graph_, dim, nodes[i], /*is_end_depot=*/i == len - 1),
          tr);
      if (acc.time_warp > 0) return false;
    }
  }
  for (int g_slot = 0; g_slot < static_cast<int>(gen_dims_.size()); ++g_slot) {
    if (EvalNodesGeneralCumul(nodes, g_slot, nullptr) > 0) return false;
  }
  if (arc_cost != nullptr) *arc_cost = cost;
  return true;
}

bool RoutingFilterManager::CheckPlanPickupDeliveries(
    const PathPlan& plan) const {
  if (index_.pickup_deliveries().empty()) return true;
  state_->MaterializePlan(plan, &scratch_nodes_);
  // Quick node->pos lookup for nodes on this path.
  for (const PickupDeliveryPrimitive& pd : index_.pickup_deliveries()) {
    if (pd.graph_index != 0) continue;
    int pos_p = -1;
    int pos_d = -1;
    for (int i = 0; i < static_cast<int>(scratch_nodes_.size()); ++i) {
      if (scratch_nodes_[i] == pd.pickup_node) pos_p = i;
      if (scratch_nodes_[i] == pd.delivery_node) pos_d = i;
    }
    if (pos_p >= 0 && pos_d >= 0 && pos_p > pos_d) return false;
  }
  return true;
}

bool RoutingFilterManager::EvaluateStaged(const RoutingPenaltyWeights& weights,
                                          double max_penalized_delta,
                                          RouteMoveEval* out) {
  *out = RouteMoveEval();
  const absl::Span<const PathPlan> plans = state_->staged_plans();
  if (plans.empty()) return false;

  // P0 + P1 + P2: Arc validity, DepotDegree, and exact ArcCost delta.
  int64_t cost_delta = 0;
  int active_delta = 0;
  int old_visits_sum = 0;
  int new_visits_sum = 0;
  for (const PathPlan& plan : plans) {
    const int p = plan.path;
    int64_t new_cost = 0;
    int new_len = 0;
    if (!CheckPlanArcsAndCost(plan, &new_cost, &new_len)) return false;
    const PathCache& pc = path_caches_[p];
    cost_delta = CapAdd(cost_delta, new_cost - pc.arc_cost);
    const bool new_active = (new_len > 2);
    if (new_active != pc.active) {
      active_delta += new_active ? 1 : -1;
    }
    old_visits_sum += std::max(0, state_->path_size(p) - 2);
    new_visits_sum += std::max(0, new_len - 2);
  }

  // P1: DepotDegree hard check.
  if (graph_.is_routes) {
    const int new_active_routes = active_routes_ + active_delta;
    if (new_active_routes < min_vehicles_ ||
        new_active_routes > max_vehicles_) {
      return false;
    }
  }

  // Self-arc cost & budget adjustment when optional visits are added/removed.
  int64_t self_arc_cost_delta = 0;
  int removed_node = -1;
  int inserted_node = -1;
  if (new_visits_sum != old_visits_sum) {
    if (new_visits_sum > old_visits_sum) {
      for (const PathPlan& plan : plans) {
        for (int i = 0; i < plan.num_chains; ++i) {
          if (plan.chains[i].begin_idx < 0) {
            inserted_node = -(plan.chains[i].begin_idx + 1);
            if (graph_.self_arc_index[inserted_node] != kNoArc) {
              self_arc_cost_delta = CapSub(
                  self_arc_cost_delta,
                  graph_.arcs[graph_.self_arc_index[inserted_node]].cost);
            }
          }
        }
      }
    } else if (plans.size() == 1 && plans[0].num_chains == 2 &&
               plans[0].chains[0].begin_idx >= 0 &&
               plans[0].chains[1].begin_idx >= 0) {
      // Single-node removal: gap between chains[0].end_idx and
      // chains[1].begin_idx.
      for (int idx = plans[0].chains[0].end_idx;
           idx < plans[0].chains[1].begin_idx; ++idx) {
        removed_node = state_->committed_nodes()[idx];
        if (!graph_.is_optional[removed_node] ||
            graph_.self_arc_index[removed_node] == kNoArc) {
          return false;
        }
        self_arc_cost_delta =
            CapAdd(self_arc_cost_delta,
                   graph_.arcs[graph_.self_arc_index[removed_node]].cost);
      }
    }
  }
  cost_delta = CapAdd(cost_delta, self_arc_cost_delta);

  // Progressive cutoff: in strict hard mode with pure arc-cost objective, if
  // cost_delta already >= cutoff, skip all downstream dimension / residual
  // checks!
  if (weights.IsStrictlyHard() && index_.objective().is_pure_arc_cost &&
      static_cast<double>(cost_delta) >= max_penalized_delta) {
    return false;
  }

  // P3: GlobalArcBudget filter.
  int64_t budget_used_delta = 0;
  int64_t budget_excess_delta = 0;
  if (!budget_indices_.empty()) {
    const int n_bud = static_cast<int>(budget_indices_.size());
    std::vector<int64_t> bud_deltas(n_bud, 0);
    for (const PathPlan& plan : plans) {
      EvalPlanBudgets(plan, &scratch_budgets_);
      const PathCache& pc = path_caches_[plan.path];
      for (int b = 0; b < n_bud; ++b) {
        bud_deltas[b] =
            CapAdd(bud_deltas[b], scratch_budgets_[b] - pc.budget_used[b]);
      }
    }
    if (inserted_node >= 0 && graph_.self_arc_index[inserted_node] != kNoArc) {
      const int sa = graph_.self_arc_index[inserted_node];
      for (int b = 0; b < n_bud; ++b) {
        bud_deltas[b] =
            CapSub(bud_deltas[b],
                   index_.arc_budgets()[budget_indices_[b]].arc_weights[sa]);
      }
    }
    if (removed_node >= 0 && graph_.self_arc_index[removed_node] != kNoArc) {
      const int sa = graph_.self_arc_index[removed_node];
      for (int b = 0; b < n_bud; ++b) {
        bud_deltas[b] =
            CapAdd(bud_deltas[b],
                   index_.arc_budgets()[budget_indices_[b]].arc_weights[sa]);
      }
    }
    int64_t new_bud_excess = 0;
    for (int b = 0; b < n_bud; ++b) {
      budget_used_delta = CapAdd(budget_used_delta, bud_deltas[b]);
      const int64_t max_b = index_.arc_budgets()[budget_indices_[b]].max_budget;
      const int64_t new_used = CapAdd(total_budget_used_[b], bud_deltas[b]);
      if (new_used > max_b) {
        new_bud_excess = CapAdd(new_bud_excess, new_used - max_b);
      }
    }
    if (weights.budget == 0.0 && new_bud_excess > 0) return false;
    budget_excess_delta = new_bud_excess - total_budget_excess_;
  }

  // P4a: PureCapacity filter.
  int64_t cap_excess_delta = 0;
  for (int c = 0; c < static_cast<int>(cap_dims_.size()); ++c) {
    for (const PathPlan& plan : plans) {
      const int64_t new_ex = EvalPlanCapacity(plan, c);
      if (weights.capacity == 0.0 && new_ex > 0) return false;
      cap_excess_delta = CapAdd(cap_excess_delta,
                                new_ex - path_caches_[plan.path].cap_excess[c]);
    }
  }

  // P4b: TimeWindowMonoid filter (+ O(1) depot_end/start objective delta).
  int64_t tw_excess_delta = 0;
  for (int t = 0; t < static_cast<int>(tw_dims_.size()); ++t) {
    for (const PathPlan& plan : plans) {
      int64_t new_end = 0;
      int64_t new_start = 0;
      const int64_t new_ex = EvalPlanTimeWindow(plan, t, &new_end, &new_start);
      if (weights.time_warp == 0.0 && new_ex > 0) return false;
      tw_excess_delta = CapAdd(tw_excess_delta,
                               new_ex - path_caches_[plan.path].tw_excess[t]);
      if (dim_depot_end_coeff_[t] != 0) {
        cost_delta =
            CapAdd(cost_delta,
                   CapProd(dim_depot_end_coeff_[t],
                           new_end - path_caches_[plan.path].tw_end_time[t]));
      }
      if (dim_depot_start_coeff_[t] != 0) {
        cost_delta = CapAdd(
            cost_delta,
            CapProd(dim_depot_start_coeff_[t],
                    new_start - path_caches_[plan.path].tw_start_latest[t]));
      }
    }
  }

  // P4c: GeneralCumul filter (+ depot_start_var objective delta).
  for (int gi = 0; gi < static_cast<int>(gen_dims_.size()); ++gi) {
    for (const PathPlan& plan : plans) {
      int64_t new_sl = 0;
      const int64_t new_ex = EvalPlanGeneralCumul(
          plan, gi, gen_depot_start_coeff_[gi] != 0 ? &new_sl : nullptr);
      if (weights.time_warp == 0.0 && new_ex > 0) return false;
      tw_excess_delta = CapAdd(tw_excess_delta,
                               new_ex - path_caches_[plan.path].gen_excess[gi]);
      if (gen_depot_start_coeff_[gi] != 0) {
        cost_delta = CapAdd(
            cost_delta,
            CapProd(gen_depot_start_coeff_[gi],
                    new_sl - path_caches_[plan.path].gen_start_latest[gi]));
      }
    }
  }

  // P4d: optimal-timing cost of the remaining cumul objective terms.
  if (!timed_dims_.empty()) {
    for (const PathPlan& plan : plans) {
      state_->MaterializePlan(plan, &scratch_nodes_);
      const bool empty_route =
          scratch_nodes_.size() < 2 ||
          (!graph_.is_giant_tour && scratch_nodes_.size() == 2);
      for (size_t k = 0; k < timed_dims_.size(); ++k) {
        const int64_t new_cost =
            empty_route ? 0 : TimedDimCost(scratch_nodes_, k);
        cost_delta = CapAdd(cost_delta,
                            new_cost - path_caches_[plan.path].timed_cost[k]);
      }
    }
  }

  // P5a: Pickup & Delivery precedence check.
  if (!index_.pickup_deliveries().empty()) {
    for (const PathPlan& plan : plans) {
      if (!CheckPlanPickupDeliveries(plan)) return false;
    }
  }

  // P5b: ResidualConstraintFilter (only active on Semi-Pure models).
  int64_t res_viol_delta = 0;
  if (has_residual_) {
    // Compute exact symmetric difference of old vs new active arc literals
    // across staged paths (avoids falsely turning OFF untouched arcs!).
    scratch_primary_deltas_.clear();
    absl::flat_hash_map<int, int64_t> delta_map;
    auto record_lit = [&](int lit, int val) {
      const int var = PositiveRef(lit);
      const int64_t v_val = RefIsPositive(lit) ? val : (1 - val);
      delta_map[var] = v_val;
    };
    for (const PathPlan& plan : plans) {
      const absl::Span<const int> old_nodes = state_->PathNodes(plan.path);
      if (!(!graph_.is_giant_tour && old_nodes.size() == 2)) {
        for (size_t i = 0; i + 1 < old_nodes.size(); ++i) {
          const int a = graph_.FindArc(old_nodes[i], old_nodes[i + 1]);
          if (a != kNoArc) record_lit(graph_.arcs[a].lit, 0);
        }
      }
    }
    for (const PathPlan& plan : plans) {
      state_->MaterializePlan(plan, &scratch_nodes_);
      if (!(!graph_.is_giant_tour && scratch_nodes_.size() == 2)) {
        for (size_t i = 0; i + 1 < scratch_nodes_.size(); ++i) {
          const int a =
              graph_.FindArc(scratch_nodes_[i], scratch_nodes_[i + 1]);
          if (a != kNoArc) record_lit(graph_.arcs[a].lit, 1);
        }
      }
    }
    if (inserted_node >= 0 && graph_.self_arc_index[inserted_node] != kNoArc) {
      record_lit(graph_.arcs[graph_.self_arc_index[inserted_node]].lit, 0);
    }
    if (removed_node >= 0 && graph_.self_arc_index[removed_node] != kNoArc) {
      record_lit(graph_.arcs[graph_.self_arc_index[removed_node]].lit, 1);
    }
    // Also propagate updated dimension node variables along staged paths when
    // FunctionalDag or residual constraints/objective depend on them (e.g.,
    // `tsp_tardiness_sat` tardiness = `max(0, arrival[u] - due[u])`).
    if (residual_uses_dim_vars_ && !index_.dimensions().empty()) {
      for (const ArcDimensionPrimitive& dim : index_.dimensions()) {
        if (dim.graph_index != 0) continue;
        if (removed_node >= 0 && dim.node_var[removed_node] >= 0) {
          delta_map[dim.node_var[removed_node]] =
              dim.negated_vars ? -dim.node_min[removed_node]
                               : dim.node_min[removed_node];
        }
        for (const PathPlan& plan : plans) {
          state_->MaterializePlan(plan, &scratch_nodes_);
          if (scratch_nodes_.size() < 2 ||
              (!graph_.is_giant_tour && scratch_nodes_.size() == 2)) {
            continue;
          }
          const int u0 = scratch_nodes_[0];
          int64_t cur = (dim.node_var[u0] >= 0)
                            ? dim.node_min[u0]
                            : (graph_.is_depot[u0] ? dim.depot_start_min : 0);
          if (dim.node_var[u0] >= 0) {
            delta_map[dim.node_var[u0]] = dim.negated_vars ? -cur : cur;
          }
          for (size_t i = 1; i < scratch_nodes_.size(); ++i) {
            const int prev = scratch_nodes_[i - 1];
            const int u = scratch_nodes_[i];
            const int a = graph_.FindArc(prev, u);
            if (a != kNoArc && dim.arc_min_delta[a] > kDimMinInf) {
              cur = CapAdd(cur, dim.arc_min_delta[a]);
            }
            if (i + 1 == scratch_nodes_.size() && !graph_.is_giant_tour &&
                u == graph_.single_depot) {
              if (dim.depot_end_var >= 0) {
                delta_map[dim.depot_end_var] =
                    std::clamp(cur, index_.VarMin(dim.depot_end_var),
                               index_.VarMax(dim.depot_end_var));
              }
              break;
            }
            if (dim.node_var[u] >= 0) {
              cur = std::clamp(cur, dim.node_min[u], dim.node_max[u]);
              delta_map[dim.node_var[u]] = dim.negated_vars ? -cur : cur;
            }
          }
        }
      }
    }
    // Side variables propagated along active arcs (e.g. vehicle labels).
    index_.UpdateArcGroupLiterals(committed_sol_, &delta_map);
    if (index_.has_arc_equalities()) {
      // Propagate in place on `committed_sol_` overlaid with `delta_map`, then
      // collect the changes and restore it.
      scratch_undo_.clear();
      for (const auto& [var, v_val] : delta_map) {
        if (committed_sol_[var] == v_val) continue;
        scratch_undo_.push_back({var, committed_sol_[var]});
        committed_sol_[var] = v_val;
      }
      const size_t num_overlaid = scratch_undo_.size();
      for (const PathPlan& plan : plans) {
        state_->MaterializePlan(plan, &scratch_nodes_);
        index_.PropagateArcEqualitiesAlongPath(scratch_nodes_, &committed_sol_,
                                               &scratch_undo_);
      }
      for (size_t i = num_overlaid; i < scratch_undo_.size(); ++i) {
        const int var = scratch_undo_[i].first;
        delta_map[var] = committed_sol_[var];
      }
      for (auto it = scratch_undo_.rbegin(); it != scratch_undo_.rend(); ++it) {
        committed_sol_[it->first] = it->second;
      }
    }
    for (const auto& [var, v_val] : delta_map) {
      if (committed_sol_[var] != v_val) {
        scratch_primary_deltas_.push_back({var, v_val});
      }
    }
    if (!scratch_primary_deltas_.empty()) {
      absl::Span<const VarDelta> eval_deltas = scratch_primary_deltas_;
      if (!index_.functional_dag().empty()) {
        scratch_all_deltas_.clear();
        if (index_.functional_dag().PropagateDeltas(committed_sol_,
                                                    scratch_primary_deltas_,
                                                    &scratch_all_deltas_)) {
          eval_deltas = scratch_all_deltas_;
        }
      }
      const ResidualEvaluation rev = residual_eval_.EvaluateDeltas(eval_deltas);
      const int64_t new_res_viol =
          residual_eval_.total_violation() + rev.violation_delta;
      if (weights.residual == 0.0 && new_res_viol > 0) return false;
      res_viol_delta = rev.violation_delta;
      cost_delta = CapAdd(cost_delta, rev.residual_obj_delta);
    }
  }

  const double pen_delta =
      static_cast<double>(cost_delta) +
      weights.capacity * static_cast<double>(cap_excess_delta) +
      weights.time_warp * static_cast<double>(tw_excess_delta) +
      weights.budget * static_cast<double>(budget_excess_delta) +
      weights.residual * static_cast<double>(res_viol_delta);

  if (pen_delta >= max_penalized_delta) return false;

  out->accepted = true;
  out->cost_delta = cost_delta;
  out->cap_excess_delta = cap_excess_delta;
  out->tw_excess_delta = tw_excess_delta;
  out->budget_used_delta = budget_used_delta;
  out->budget_excess_delta = budget_excess_delta;
  out->residual_viol_delta = res_viol_delta;
  out->penalized_delta = pen_delta;
  out->hard_feasible = (total_cap_excess_ + cap_excess_delta == 0) &&
                       (total_tw_excess_ + tw_excess_delta == 0) &&
                       (total_budget_excess_ + budget_excess_delta == 0) &&
                       (total_residual_violation() + res_viol_delta == 0);
  return true;
}

void RoutingFilterManager::CommitStaged() {
  state_->Commit();
  SyncChangedPaths();
}

void RoutingFilterManager::RevertStaged() { state_->Revert(); }

RoutingFilterManager::FastEval RoutingFilterManager::FastRelocateDelta(
    int sp, int pos, int len, int dp, int vpos, bool reversed,
    const RoutingPenaltyWeights& w, double* pen_delta) const {
  DCHECK(fast_relocate_);
  const absl::Span<const int> src = state_->PathNodes(sp);
  const absl::Span<const int> dst = state_->PathNodes(dp);
  const int src_size = static_cast<int>(src.size());
  const int dst_size = static_cast<int>(dst.size());
  DCHECK_GE(pos, 1);
  DCHECK_LE(pos + len, src_size - 1);
  DCHECK_GE(vpos, 0);
  DCHECK_LE(vpos, dst_size - 2);
  // Depot-degree changes (emptying `sp` or opening an empty `dp`) are left to
  // the full `EvaluateStaged()` pipeline.
  if (sp != dp && (len == src_size - 2 || dst_size == 2)) {
    return FastEval::kFallback;
  }
  const PathCache& spc = path_caches_[sp];
  const int seg_l = pos;
  const int seg_r = pos + len - 1;
  const int a = src[seg_l - 1];
  const int f = src[seg_l];
  const int l = src[seg_r];
  const int b = src[seg_r + 1];
  const int x = dst[vpos];
  const int y = dst[vpos + 1];

  auto arc = [&](int t, int h, int64_t* c) { return LookupArcCost(t, h, c); };
  int64_t c_ab, c_af, c_lb, c_xy, c_in1, c_in2;
  if (!arc(a, b, &c_ab) || !arc(a, f, &c_af) || !arc(l, b, &c_lb) ||
      !arc(x, y, &c_xy)) {
    return FastEval::kReject;
  }
  int64_t seg_delta = 0;
  if (!reversed) {
    if (!arc(x, f, &c_in1) || !arc(l, y, &c_in2)) return FastEval::kReject;
  } else {
    if (spc.rev_earliest_valid[seg_r] > seg_l) return FastEval::kReject;
    if (!arc(x, l, &c_in1) || !arc(f, y, &c_in2)) return FastEval::kReject;
    seg_delta = (spc.rev_cost[seg_r] - spc.rev_cost[seg_l]) -
                (spc.fwd_cost[seg_r] - spc.fwd_cost[seg_l]);
  }
  const int64_t cost_delta =
      c_ab - c_af - c_lb + c_in1 + c_in2 - c_xy + seg_delta;

  // Capacity (mirrors `EvalPlanCapacity()` on each staged path; intra-route
  // moves keep the route load unchanged).
  int64_t cap_excess_delta = 0;
  const PathCache& dpc = path_caches_[dp];
  for (int c = 0; c < static_cast<int>(cap_dims_.size()); ++c) {
    if (sp == dp) {
      if (w.capacity == 0.0 && spc.cap_excess[c] > 0) return FastEval::kReject;
      continue;
    }
    const int64_t cap = index_.dimensions()[cap_dims_[c]].vehicle_capacity;
    const auto& pref = spc.prefix_load[c];
    const int64_t seg_load = pref[seg_r] - pref[seg_l - 1];
    const int64_t new_src_ex =
        std::max<int64_t>(0, spc.cap_total[c] - seg_load - cap);
    const int64_t new_dst_ex =
        std::max<int64_t>(0, dpc.cap_total[c] + seg_load - cap);
    if (w.capacity == 0.0 && (new_src_ex > 0 || new_dst_ex > 0)) {
      return FastEval::kReject;
    }
    cap_excess_delta +=
        (new_src_ex - spc.cap_excess[c]) + (new_dst_ex - dpc.cap_excess[c]);
  }
  *pen_delta = static_cast<double>(cost_delta) +
               w.capacity * static_cast<double>(cap_excess_delta);
  return FastEval::kComputed;
}

RoutingFilterManager::FastEval RoutingFilterManager::FastSwapDelta(
    int p1, int pos1, int len1, int p2, int pos2, int len2,
    const RoutingPenaltyWeights& w, double* pen_delta) const {
  DCHECK(fast_relocate_);
  if (p1 == p2) return FastEval::kFallback;
  const absl::Span<const int> n1 = state_->PathNodes(p1);
  const absl::Span<const int> n2 = state_->PathNodes(p2);
  DCHECK_GE(pos1, 1);
  DCHECK_GE(pos2, 1);
  DCHECK_LE(pos1 + len1, static_cast<int>(n1.size()) - 1);
  DCHECK_LE(pos2 + len2, static_cast<int>(n2.size()) - 1);
  const int a1 = n1[pos1 - 1];
  const int f1 = n1[pos1];
  const int g1 = n1[pos1 + len1 - 1];
  const int b1 = n1[pos1 + len1];
  const int a2 = n2[pos2 - 1];
  const int f2 = n2[pos2];
  const int g2 = n2[pos2 + len2 - 1];
  const int b2 = n2[pos2 + len2];
  int64_t c_a1f1, c_g1b1, c_a2f2, c_g2b2, c_a1f2, c_g2b1, c_a2f1, c_g1b2;
  if (!LookupArcCost(a1, f1, &c_a1f1) || !LookupArcCost(g1, b1, &c_g1b1) ||
      !LookupArcCost(a2, f2, &c_a2f2) || !LookupArcCost(g2, b2, &c_g2b2) ||
      !LookupArcCost(a1, f2, &c_a1f2) || !LookupArcCost(g2, b1, &c_g2b1) ||
      !LookupArcCost(a2, f1, &c_a2f1) || !LookupArcCost(g1, b2, &c_g1b2)) {
    return FastEval::kReject;
  }
  const int64_t cost_delta =
      (c_a1f2 + c_g2b1 + c_a2f1 + c_g1b2) - (c_a1f1 + c_g1b1 + c_a2f2 + c_g2b2);
  int64_t cap_excess_delta = 0;
  const PathCache& pc1 = path_caches_[p1];
  const PathCache& pc2 = path_caches_[p2];
  for (int c = 0; c < static_cast<int>(cap_dims_.size()); ++c) {
    const int64_t cap = index_.dimensions()[cap_dims_[c]].vehicle_capacity;
    const int64_t load1 =
        pc1.prefix_load[c][pos1 + len1 - 1] - pc1.prefix_load[c][pos1 - 1];
    const int64_t load2 =
        pc2.prefix_load[c][pos2 + len2 - 1] - pc2.prefix_load[c][pos2 - 1];
    const int64_t new_ex1 =
        std::max<int64_t>(0, pc1.cap_total[c] - load1 + load2 - cap);
    const int64_t new_ex2 =
        std::max<int64_t>(0, pc2.cap_total[c] - load2 + load1 - cap);
    if (w.capacity == 0.0 && (new_ex1 > 0 || new_ex2 > 0)) {
      return FastEval::kReject;
    }
    cap_excess_delta +=
        (new_ex1 - pc1.cap_excess[c]) + (new_ex2 - pc2.cap_excess[c]);
  }
  *pen_delta = static_cast<double>(cost_delta) +
               w.capacity * static_cast<double>(cap_excess_delta);
  return FastEval::kComputed;
}

RoutingFilterManager::FastEval RoutingFilterManager::FastTwoOptStarDelta(
    int p1, int pos1, int p2, int pos2, const RoutingPenaltyWeights& w,
    double* pen_delta) const {
  DCHECK(fast_relocate_);
  DCHECK_NE(p1, p2);
  const absl::Span<const int> n1 = state_->PathNodes(p1);
  const absl::Span<const int> n2 = state_->PathNodes(p2);
  const int end1 = static_cast<int>(n1.size()) - 1;
  const int end2 = static_cast<int>(n2.size()) - 1;
  DCHECK_GE(pos1, 0);
  DCHECK_LT(pos1, end1);
  DCHECK_GE(pos2, 0);
  DCHECK_LT(pos2, end2);
  // Tails are `n1[pos1 + 1 .. end1 - 1]` and `n2[pos2 + 1 .. end2 - 1]`.
  const bool tail1_empty = pos1 + 1 == end1;
  const bool tail2_empty = pos2 + 1 == end2;
  if ((pos1 == 0 && tail2_empty) || (pos2 == 0 && tail1_empty)) {
    return FastEval::kFallback;
  }
  const PathCache& pc1 = path_caches_[p1];
  const PathCache& pc2 = path_caches_[p2];
  // New cost of the path made of `prefix` (ending at position `pos` of path
  // `pa`) followed by the tail of `pb` after `pos_b`, then `end_node`.
  auto new_path_cost = [&](const PathCache& pca, absl::Span<const int> na,
                           int pos, const PathCache& pcb,
                           absl::Span<const int> nb, int pos_b, int end_b,
                           int end_node, int64_t* cost) {
    const int last_prefix = na[pos];
    int64_t c_link = 0;
    if (pos_b + 1 == end_b) {
      if (!LookupArcCost(last_prefix, end_node, &c_link)) return false;
      *cost = pca.fwd_cost[pos] + c_link;
      return true;
    }
    int64_t c_end = 0;
    if (!LookupArcCost(last_prefix, nb[pos_b + 1], &c_link) ||
        !LookupArcCost(nb[end_b - 1], end_node, &c_end)) {
      return false;
    }
    *cost = pca.fwd_cost[pos] + c_link +
            (pcb.fwd_cost[end_b - 1] - pcb.fwd_cost[pos_b + 1]) + c_end;
    return true;
  };
  int64_t new1 = 0;
  int64_t new2 = 0;
  if (!new_path_cost(pc1, n1, pos1, pc2, n2, pos2, end2, n1[end1], &new1) ||
      !new_path_cost(pc2, n2, pos2, pc1, n1, pos1, end1, n2[end2], &new2)) {
    return FastEval::kReject;
  }
  const int64_t cost_delta =
      new1 + new2 - pc1.fwd_cost[end1] - pc2.fwd_cost[end2];
  int64_t cap_excess_delta = 0;
  for (int c = 0; c < static_cast<int>(cap_dims_.size()); ++c) {
    const int64_t cap = index_.dimensions()[cap_dims_[c]].vehicle_capacity;
    const int64_t head1 = pc1.prefix_load[c][pos1];
    const int64_t head2 = pc2.prefix_load[c][pos2];
    const int64_t new_ex1 =
        std::max<int64_t>(0, head1 + (pc2.cap_total[c] - head2) - cap);
    const int64_t new_ex2 =
        std::max<int64_t>(0, head2 + (pc1.cap_total[c] - head1) - cap);
    if (w.capacity == 0.0 && (new_ex1 > 0 || new_ex2 > 0)) {
      return FastEval::kReject;
    }
    cap_excess_delta +=
        (new_ex1 - pc1.cap_excess[c]) + (new_ex2 - pc2.cap_excess[c]);
  }
  *pen_delta = static_cast<double>(cost_delta) +
               w.capacity * static_cast<double>(cap_excess_delta);
  return FastEval::kComputed;
}

bool RoutingFilterManager::EvaluateSingleInsert(
    int node, int path, int after_pos, const RoutingPenaltyWeights& weights,
    double max_penalized_delta, RouteMoveEval* out) const {
  *out = RouteMoveEval();
  const absl::Span<const int> nodes = state_->PathNodes(path);
  const int len = static_cast<int>(nodes.size());
  if (after_pos < 0 || after_pos + 1 >= len) return false;

  const int u = nodes[after_pos];
  const int v = nodes[after_pos + 1];
  const int a1 = graph_.FindArc(u, node);
  const int a2 = graph_.FindArc(node, v);
  if (a1 == kNoArc || a2 == kNoArc) return false;

  const bool was_empty_route = (!graph_.is_giant_tour && len == 2);
  if (was_empty_route && graph_.is_routes &&
      active_routes_ + 1 > max_vehicles_) {
    return false;
  }

  int64_t old_arc_cost = 0;
  int old_a = kNoArc;
  if (!was_empty_route) {
    old_a = graph_.FindArc(u, v);
    if (old_a != kNoArc) old_arc_cost = graph_.arcs[old_a].cost;
  }
  int64_t cost_delta =
      CapAdd(graph_.arcs[a1].cost, graph_.arcs[a2].cost) - old_arc_cost;
  if (graph_.self_arc_index[node] != kNoArc) {
    cost_delta =
        CapSub(cost_delta, graph_.arcs[graph_.self_arc_index[node]].cost);
  }

  if (weights.IsStrictlyHard() && index_.objective().is_pure_arc_cost &&
      static_cast<double>(cost_delta) >= max_penalized_delta) {
    return false;
  }

  // Budget check.
  int64_t budget_excess_delta = 0;
  if (!budget_indices_.empty()) {
    int64_t new_bud_excess = 0;
    const int sa = graph_.self_arc_index[node];
    for (size_t b = 0; b < budget_indices_.size(); ++b) {
      const GlobalArcBudgetPrimitive& bud =
          index_.arc_budgets()[budget_indices_[b]];
      int64_t d = bud.arc_weights[a1] + bud.arc_weights[a2];
      if (old_a != kNoArc) d -= bud.arc_weights[old_a];
      if (sa != kNoArc) d -= bud.arc_weights[sa];
      const int64_t new_used = total_budget_used_[b] + d;
      if (new_used > bud.max_budget) {
        new_bud_excess += (new_used - bud.max_budget);
      }
    }
    if (weights.budget == 0.0 && new_bud_excess > 0) return false;
    budget_excess_delta = new_bud_excess - total_budget_excess_;
  }

  // O(1) PureCapacity check.
  const PathCache& pc = path_caches_[path];
  int64_t cap_excess_delta = 0;
  for (size_t c = 0; c < cap_dims_.size(); ++c) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[cap_dims_[c]];
    const int64_t new_load = pc.cap_total[c] + dim.node_demand[node];
    const int64_t new_ex =
        std::max<int64_t>(0, new_load - dim.vehicle_capacity);
    if (weights.capacity == 0.0 && new_ex > 0) return false;
    cap_excess_delta += (new_ex - pc.cap_excess[c]);
  }

  // O(1) TimeWindowMonoid check: Compose(fwd_tw[after_pos], node,
  // bwd_tw[after_pos+1]).
  int64_t tw_excess_delta = 0;
  for (size_t t = 0; t < tw_dims_.size(); ++t) {
    const ArcDimensionPrimitive& dim = index_.dimensions()[tw_dims_[t]];
    const TimeWarpSummary node_tw = MakeNodeTw(graph_, dim, node, false);
    const int64_t tr1 = SafeTransit(graph_, dim, u, node);
    const int64_t tr2 = SafeTransit(graph_, dim, node, v);
    const TimeWarpSummary left =
        TimeWarpSummary::Compose(pc.fwd_tw[t][after_pos], node_tw, tr1);
    const TimeWarpSummary full =
        TimeWarpSummary::Compose(left, pc.bwd_tw[t][after_pos + 1], tr2);
    if (weights.time_warp == 0.0 && full.time_warp > 0) return false;
    tw_excess_delta += (full.time_warp - pc.tw_excess[t]);
    if (dim_depot_end_coeff_[t] != 0) {
      cost_delta =
          CapAdd(cost_delta, CapProd(dim_depot_end_coeff_[t],
                                     full.MinEndTime() - pc.tw_end_time[t]));
    }
    if (dim_depot_start_coeff_[t] != 0) {
      cost_delta =
          CapAdd(cost_delta, CapProd(dim_depot_start_coeff_[t],
                                     full.latest - pc.tw_start_latest[t]));
    }
  }

  // General cumul fallback if any kGeneralCumul dimension exists.
  if (!gen_dims_.empty()) {
    PathPlan plan;
    if (!state_->BuildInsertNodePlan(node, path, after_pos, &plan))
      return false;
    for (size_t gi = 0; gi < gen_dims_.size(); ++gi) {
      int64_t new_sl = 0;
      const int64_t new_ex = EvalPlanGeneralCumul(
          plan, static_cast<int>(gi),
          gen_depot_start_coeff_[gi] != 0 ? &new_sl : nullptr);
      if (weights.time_warp == 0.0 && new_ex > 0) return false;
      tw_excess_delta += (new_ex - pc.gen_excess[gi]);
      if (gen_depot_start_coeff_[gi] != 0) {
        cost_delta =
            CapAdd(cost_delta, CapProd(gen_depot_start_coeff_[gi],
                                       new_sl - pc.gen_start_latest[gi]));
      }
    }
  }

  const double pen_delta =
      static_cast<double>(cost_delta) +
      weights.capacity * static_cast<double>(cap_excess_delta) +
      weights.time_warp * static_cast<double>(tw_excess_delta) +
      weights.budget * static_cast<double>(budget_excess_delta);
  if (pen_delta >= max_penalized_delta) return false;

  out->accepted = true;
  out->cost_delta = cost_delta;
  out->cap_excess_delta = cap_excess_delta;
  out->tw_excess_delta = tw_excess_delta;
  out->budget_excess_delta = budget_excess_delta;
  out->penalized_delta = pen_delta;
  out->hard_feasible = (total_cap_excess_ + cap_excess_delta == 0) &&
                       (total_tw_excess_ + tw_excess_delta == 0) &&
                       (total_budget_excess_ + budget_excess_delta == 0);
  return true;
}

bool RoutingFilterManager::FindBestInsertion(
    int node, int path, const RoutingPenaltyWeights& weights,
    int* best_after_pos, RouteMoveEval* best_eval) const {
  const int max_pos = state_->path_size(path) - 2;
  double best_pen = std::numeric_limits<double>::infinity();
  bool found = false;
  for (int pos = 0; pos <= max_pos; ++pos) {
    RouteMoveEval ev;
    if (EvaluateSingleInsert(node, path, pos, weights, best_pen, &ev)) {
      best_pen = ev.penalized_delta;
      *best_after_pos = pos;
      *best_eval = ev;
      found = true;
    }
  }
  return found;
}

int RoutingFilterManager::FindTop3Insertions(
    int node, int path, const RoutingPenaltyWeights& weights,
    std::array<InsertionSlot, 3>* top3) const {
  for (auto& s : *top3) s = InsertionSlot();
  const int max_pos = state_->path_size(path) - 2;
  // On pure arc-cost CVRP and a non-empty route, the capacity part of the
  // insertion delta does not depend on the position: compute it once, then
  // each position costs three arc lookups (same result as
  // `EvaluateSingleInsert()`).
  const bool fast = fast_relocate_ && max_pos >= 1;
  const absl::Span<const int> nodes = state_->PathNodes(path);
  const int self_arc = graph_.self_arc_index[node];
  const int64_t self_cost = self_arc == kNoArc ? 0 : graph_.arcs[self_arc].cost;
  double cap_pen = 0.0;
  if (fast) {
    const PathCache& pc = path_caches_[path];
    int64_t cap_excess_delta = 0;
    for (size_t c = 0; c < cap_dims_.size(); ++c) {
      const ArcDimensionPrimitive& dim = index_.dimensions()[cap_dims_[c]];
      const int64_t new_ex = std::max<int64_t>(
          0, pc.cap_total[c] + dim.node_demand[node] - dim.vehicle_capacity);
      if (weights.capacity == 0.0 && new_ex > 0) return 0;
      cap_excess_delta += new_ex - pc.cap_excess[c];
    }
    cap_pen = weights.capacity * static_cast<double>(cap_excess_delta);
  }
  int count = 0;
  for (int pos = 0; pos <= max_pos; ++pos) {
    const double cutoff = (count == 3)
                              ? (*top3)[2].penalized_delta
                              : std::numeric_limits<double>::infinity();
    InsertionSlot slot;
    if (fast) {
      int64_t c_in, c_out, c_old;
      if (!LookupArcCost(nodes[pos], node, &c_in) ||
          !LookupArcCost(node, nodes[pos + 1], &c_out) ||
          !LookupArcCost(nodes[pos], nodes[pos + 1], &c_old)) {
        continue;
      }
      const int64_t delta = c_in + c_out - c_old - self_cost;
      const double pen = static_cast<double>(delta) + cap_pen;
      if (pen >= cutoff) continue;
      slot = InsertionSlot{pos, pen, delta, true};
    } else {
      RouteMoveEval ev;
      if (!EvaluateSingleInsert(node, path, pos, weights, cutoff, &ev)) {
        continue;
      }
      slot = InsertionSlot{pos, ev.penalized_delta, ev.cost_delta, true};
    }
    int k = std::min(count, 2);
    if (count < 3) ++count;
    while (k > 0 && slot.penalized_delta < (*top3)[k - 1].penalized_delta) {
      (*top3)[k] = (*top3)[k - 1];
      --k;
    }
    (*top3)[k] = slot;
  }
  return count;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
