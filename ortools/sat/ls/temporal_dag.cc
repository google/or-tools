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

#include "ortools/sat/ls/temporal_dag.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {

void IncrementalTemporalDag::Build(
    absl::Span<const DagNodeSpec> nodes,
    absl::Span<const DagPrecedenceEdge> precedences,
    const std::vector<std::vector<int>>& machine_nodes,
    const std::vector<DagMachineSetupSpec>& machine_setups,
    bool minimize_makespan, int64_t makespan_weight,
    absl::Span<const DagObjGroupSpec> obj_groups) {
  num_nodes_ = static_cast<int>(nodes.size());
  num_machines_ = static_cast<int>(machine_nodes.size());
  nodes_.assign(nodes.begin(), nodes.end());
  node_dur_.resize(num_nodes_);
  node_est_.resize(num_nodes_);
  node_lst_.resize(num_nodes_);
  node_active_.resize(num_nodes_);
  for (int u = 0; u < num_nodes_; ++u) {
    node_dur_[u] = nodes_[u].dur;
    node_est_[u] = nodes_[u].est;
    node_lst_[u] = nodes_[u].lst;
    node_active_[u] = nodes_[u].active ? 1 : 0;
  }
  start_.assign(num_nodes_, 0);
  parent_.assign(num_nodes_, -1);
  first_child_.assign(num_nodes_, -1);
  next_sib_.assign(num_nodes_, -1);
  prev_sib_.assign(num_nodes_, -1);

  // Build CSR static precedences (outgoing & incoming).
  std::vector<int> out_deg(num_nodes_, 0);
  std::vector<int> in_deg(num_nodes_, 0);
  for (const DagPrecedenceEdge& e : precedences) {
    DCHECK_GE(e.from, 0);
    DCHECK_LT(e.from, num_nodes_);
    DCHECK_GE(e.to, 0);
    DCHECK_LT(e.to, num_nodes_);
    if (e.from == e.to) continue;
    ++out_deg[e.from];
    ++in_deg[e.to];
  }
  prec_out_start_.assign(num_nodes_ + 1, 0);
  prec_in_start_.assign(num_nodes_ + 1, 0);
  for (int u = 0; u < num_nodes_; ++u) {
    prec_out_start_[u + 1] = prec_out_start_[u] + out_deg[u];
    prec_in_start_[u + 1] = prec_in_start_[u] + in_deg[u];
  }
  prec_out_edges_.resize(prec_out_start_[num_nodes_]);
  prec_out_to_.resize(prec_out_start_[num_nodes_]);
  prec_in_edges_.resize(prec_in_start_[num_nodes_]);
  prec_in_from_.resize(prec_in_start_[num_nodes_]);
  std::vector<int> out_cur = prec_out_start_;
  std::vector<int> in_cur = prec_in_start_;
  all_zero_delay_ = true;
  all_nonneg_weights_ = true;
  for (const DagPrecedenceEdge& e : precedences) {
    if (e.from == e.to) continue;
    if (e.min_delay < 0) all_nonneg_weights_ = false;
    if (e.min_delay != 0 || e.from_start) all_zero_delay_ = false;
    const int oi = out_cur[e.from]++;
    const int ii = in_cur[e.to]++;
    prec_out_edges_[oi] = e;
    prec_out_to_[oi] = e.to;
    prec_in_edges_[ii] = e;
    prec_in_from_[ii] = e.from;
  }

  // Build disjunctive machine slots (multi-machine native).
  mach_slots_start_.assign(num_machines_ + 1, 0);
  for (int m = 0; m < num_machines_; ++m) {
    mach_slots_start_[m + 1] =
        mach_slots_start_[m] + static_cast<int>(machine_nodes[m].size());
  }
  num_slots_ = mach_slots_start_[num_machines_];
  slot_node_.assign(num_slots_, -1);
  slot_machine_.assign(num_slots_, -1);
  slot_local_idx_.assign(num_slots_, -1);
  slot_prev_.assign(num_slots_, -1);
  slot_next_.assign(num_slots_, -1);
  slot_in_seq_.assign(num_slots_, 0);
  mach_slots_.resize(num_slots_);

  std::vector<int> node_slot_deg(num_nodes_, 0);
  for (int m = 0; m < num_machines_; ++m) {
    int s = mach_slots_start_[m];
    for (int li = 0; li < static_cast<int>(machine_nodes[m].size()); ++li) {
      const int u = machine_nodes[m][li];
      DCHECK_GE(u, 0);
      DCHECK_LT(u, num_nodes_);
      slot_node_[s] = u;
      slot_machine_[s] = m;
      slot_local_idx_[s] = li;
      mach_slots_[s] = s;
      ++node_slot_deg[u];
      ++s;
    }
  }
  node_slots_start_.assign(num_nodes_ + 1, 0);
  for (int u = 0; u < num_nodes_; ++u) {
    node_slots_start_[u + 1] = node_slots_start_[u] + node_slot_deg[u];
  }
  node_slots_.resize(num_slots_);
  std::vector<int> ns_cur = node_slots_start_;
  for (int s = 0; s < num_slots_; ++s) {
    node_slots_[ns_cur[slot_node_[s]]++] = s;
  }
  node_active_slot_.assign(num_nodes_, -1);
  node_active_count_.assign(num_nodes_, 0);
  node_mach_next_.assign(num_nodes_, -1);
  node_mach_prev_.assign(num_nodes_, -1);

  mach_head_.assign(num_machines_, -1);
  mach_tail_.assign(num_machines_, -1);
  mach_has_setup_.assign(num_machines_, 0);
  any_machine_has_setup_ = false;
  mach_setups_.resize(num_machines_);
  for (int m = 0; m < num_machines_; ++m) {
    if (m < static_cast<int>(machine_setups.size()) &&
        (!machine_setups[m].setup_time.empty() ||
         !machine_setups[m].init_setup_est.empty())) {
      mach_has_setup_[m] = 1;
      any_machine_has_setup_ = true;
      mach_setups_[m] = machine_setups[m];
    } else {
      mach_setups_[m] = {};
    }
  }

  // Composable objective setup.
  minimize_makespan_ = minimize_makespan;
  has_linear_node_costs_ = false;
  for (const DagNodeSpec& sp : nodes_) {
    if (sp.start_cost != 0 || sp.fixed_cost != 0) {
      has_linear_node_costs_ = true;
      break;
    }
  }
  makespan_weight_ = makespan_weight;
  obj_groups_.assign(obj_groups.begin(), obj_groups.end());
  group_val_.assign(obj_groups_.size(), 0);
  std::vector<int> ng_deg(num_nodes_, 0);
  for (int g = 0; g < static_cast<int>(obj_groups_.size()); ++g) {
    for (const auto& entry : obj_groups_[g].entries) {
      DCHECK_GE(entry.node, 0);
      DCHECK_LT(entry.node, num_nodes_);
      ++ng_deg[entry.node];
    }
  }
  node_groups_start_.assign(num_nodes_ + 1, 0);
  node_has_group_.assign(num_nodes_, 0);
  for (int u = 0; u < num_nodes_; ++u) {
    node_groups_start_[u + 1] = node_groups_start_[u] + ng_deg[u];
    if (ng_deg[u] > 0) node_has_group_[u] = 1;
  }
  node_groups_.resize(node_groups_start_[num_nodes_]);
  std::vector<int> ng_cur = node_groups_start_;
  for (int g = 0; g < static_cast<int>(obj_groups_.size()); ++g) {
    for (const auto& entry : obj_groups_[g].entries) {
      node_groups_[ng_cur[entry.node]++] = g;
    }
  }

  // Sink nodes for fast makespan recomputation. When all nodes remain active,
  // any node `u` having an outgoing end-to-start precedence with
  // `min_delay >= 0` satisfies `end[u] <= start[v] <= end[v]`, so checking
  // only `fast_sink_nodes_` is exact.
  sink_nodes_.clear();
  fast_sink_nodes_.clear();
  all_nodes_active_ = true;
  for (int u = 0; u < num_nodes_; ++u) {
    sink_nodes_.push_back(u);
    if (!nodes_[u].active) all_nodes_active_ = false;
    bool dominated = false;
    for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
      const DagPrecedenceEdge& e = prec_out_edges_[ei];
      if (!e.from_start && e.min_delay >= 0) {
        dominated = true;
        break;
      }
    }
    if (!dominated) {
      fast_sink_nodes_.push_back(u);
    }
  }

  // Allocate zero-allocation epoch-stamped scratch buffers once.
  epoch_ = 0;
  has_topo_ord_ = false;
  ord_.assign(num_nodes_, 0);
  ord_to_node_.assign(num_nodes_, 0);
  trial_ord_.assign(num_nodes_, 0);
  ord_trial_stamp_.assign(num_nodes_, 0);
  ord_touched_.reserve(64);
  pk_dfs_epoch_ = 0;
  pk_vis_stamp_.assign(num_nodes_, 0);
  pk_stack_.reserve(num_nodes_);
  pk_delta_f_.reserve(num_nodes_);
  pk_delta_b_.reserve(num_nodes_);
  pk_back_edges_.reserve(16);
  const int num_words = (num_nodes_ + 63) >> 6;
  pending_main_.assign(num_words, 0);
  pending_f_.assign(num_words, 0);

  trial_start_.assign(num_nodes_, 0);
  trial_parent_.assign(num_nodes_, -1);
  trial_stamp_.assign(num_nodes_, 0);
  trial_has_child_stamp_.assign(num_nodes_, 0);
  damaged_stamp_.assign(num_nodes_, 0);
  in_queue_stamp_.assign(num_nodes_, 0);
  touched_stamp_.assign(num_nodes_, 0);
  group_seen_stamp_.assign(obj_groups_.size(), 0);
  damaged_nodes_.reserve(num_nodes_);
  touched_nodes_.reserve(num_nodes_);
  touched_groups_.reserve(obj_groups_.size());
  // Circular deque capacity = power-of-2 >= 2 * num_nodes + 8.
  int dq_cap = 16;
  while (dq_cap < 2 * num_nodes_ + 8) dq_cap <<= 1;
  deque_buf_.assign(dq_cap, -1);
  ord_heap_.reserve(num_nodes_ + 8);

  undo_epoch_ = 0;
  slot_undo_stamp_.assign(num_slots_, 0);
  mach_undo_stamp_.assign(num_machines_, 0);
  node_active_undo_stamp_.assign(num_nodes_, 0);
  undo_slots_.reserve(32);
  undo_machines_.reserve(16);
  undo_nodes_.reserve(8);
  undo_node_active_.reserve(16);
  seed_slots_.reserve(32);
  damage_seeds_.reserve(32);
  increase_seeds_.reserve(32);
  scratch_in_deg_.assign(num_nodes_, 0);
  scratch_topo_.reserve(num_nodes_);
  scratch_mach_slots_.reserve(num_nodes_);
}

int IncrementalTemporalDag::FindSlot(int node, int machine) const {
  DCHECK_GE(node, 0);
  DCHECK_LT(node, num_nodes_);
  for (int i = node_slots_start_[node]; i < node_slots_start_[node + 1]; ++i) {
    const int s = node_slots_[i];
    if (slot_machine_[s] == machine) return s;
  }
  return -1;
}

int64_t IncrementalTemporalDag::SetupTime(int slot_a, int slot_b) const {
  const int m = slot_machine_[slot_a];
  if (!mach_has_setup_[m]) return 0;
  const auto& st = mach_setups_[m].setup_time;
  const int la = slot_local_idx_[slot_a];
  const int lb = slot_local_idx_[slot_b];
  if (la < static_cast<int>(st.size()) &&
      lb < static_cast<int>(st[la].size())) {
    return st[la][lb];
  }
  return 0;
}

int64_t IncrementalTemporalDag::InitSetupEst(int slot) const {
  const int m = slot_machine_[slot];
  if (!mach_has_setup_[m]) return 0;
  const auto& init = mach_setups_[m].init_setup_est;
  const int l = slot_local_idx_[slot];
  if (l < static_cast<int>(init.size())) {
    return init[l];
  }
  return 0;
}

int64_t IncrementalTemporalDag::EffectiveEst(int u) const {
  int64_t e = nodes_[u].est;
  for (int i = node_slots_start_[u]; i < node_slots_start_[u + 1]; ++i) {
    const int s = node_slots_[i];
    if (slot_in_seq_[s] && slot_prev_[s] == -1 &&
        mach_has_setup_[slot_machine_[s]]) {
      e = std::max(e, InitSetupEst(s));
    }
  }
  return e;
}

void IncrementalTemporalDag::SetCommittedParent(int u, int new_p) {
  const int old_p = parent_[u];
  if (old_p == new_p) return;
  if (old_p >= 0) {
    if (prev_sib_[u] >= 0) {
      next_sib_[prev_sib_[u]] = next_sib_[u];
    } else {
      first_child_[old_p] = next_sib_[u];
    }
    if (next_sib_[u] >= 0) {
      prev_sib_[next_sib_[u]] = prev_sib_[u];
    }
  }
  parent_[u] = new_p;
  prev_sib_[u] = -1;
  if (new_p >= 0) {
    next_sib_[u] = first_child_[new_p];
    if (first_child_[new_p] >= 0) {
      prev_sib_[first_child_[new_p]] = u;
    }
    first_child_[new_p] = u;
  } else {
    next_sib_[u] = -1;
  }
}

void IncrementalTemporalDag::BumpEpoch() {
  ++epoch_;
  if (epoch_ == 0) {
    absl::c_fill(trial_stamp_, 0);
    absl::c_fill(trial_has_child_stamp_, 0);
    absl::c_fill(ord_trial_stamp_, 0);
    absl::c_fill(damaged_stamp_, 0);
    absl::c_fill(in_queue_stamp_, 0);
    absl::c_fill(touched_stamp_, 0);
    absl::c_fill(group_seen_stamp_, 0);
    epoch_ = 1;
  }
}

int64_t IncrementalTemporalDag::EvalGroupValue(int g, bool use_trial) const {
  const DagObjGroupSpec& grp = obj_groups_[g];
  int64_t best = grp.min_val;
  for (const auto& entry : grp.entries) {
    const int u = entry.node;
    if (!nodes_[u].active) continue;
    const int64_t st =
        (use_trial && trial_stamp_[u] == epoch_) ? trial_start_[u] : start_[u];
    const int64_t val =
        (entry.from_end ? (st + nodes_[u].dur) : st) + entry.offset;
    if (val > best) best = val;
  }
  return best;
}

bool IncrementalTemporalDag::ResetState(
    absl::Span<const DagNodeSpec> nodes,
    const std::vector<std::vector<int>>& machine_slot_seqs) {
  DCHECK_EQ(static_cast<int>(nodes.size()), num_nodes_);
  DCHECK_EQ(static_cast<int>(machine_slot_seqs.size()), num_machines_);

  nodes_.assign(nodes.begin(), nodes.end());
  all_nodes_active_ = true;
  has_linear_node_costs_ = false;
  for (int u = 0; u < num_nodes_; ++u) {
    node_dur_[u] = nodes_[u].dur;
    node_est_[u] = nodes_[u].est;
    node_lst_[u] = nodes_[u].lst;
    node_active_[u] = nodes_[u].active ? 1 : 0;
    if (!nodes_[u].active) all_nodes_active_ = false;
    if (nodes_[u].start_cost != 0 || nodes_[u].fixed_cost != 0) {
      has_linear_node_costs_ = true;
    }
  }
  absl::c_fill(slot_prev_, -1);
  absl::c_fill(slot_next_, -1);
  absl::c_fill(slot_in_seq_, 0);
  absl::c_fill(node_active_slot_, -1);
  absl::c_fill(node_active_count_, 0);
  absl::c_fill(node_mach_next_, -1);
  absl::c_fill(node_mach_prev_, -1);
  absl::c_fill(mach_head_, -1);
  absl::c_fill(mach_tail_, -1);

  for (int m = 0; m < num_machines_; ++m) {
    const std::vector<int>& seq = machine_slot_seqs[m];
    int prev_s = -1;
    for (const int s : seq) {
      DCHECK_GE(s, 0);
      DCHECK_LT(s, num_slots_);
      DCHECK_EQ(slot_machine_[s], m);
      const int u = slot_node_[s];
      if (!nodes_[u].active) continue;
      slot_in_seq_[s] = 1;
      const int cnt = ++node_active_count_[u];
      node_active_slot_[u] = (cnt == 1) ? s : -2;
      slot_prev_[s] = prev_s;
      slot_next_[s] = -1;
      if (prev_s >= 0) {
        slot_next_[prev_s] = s;
      } else {
        mach_head_[m] = s;
      }
      prev_s = s;
    }
    mach_tail_[m] = prev_s;
  }
  for (int u = 0; u < num_nodes_; ++u) {
    const int s = node_active_slot_[u];
    if (s >= 0) {
      node_mach_next_[u] =
          (slot_next_[s] >= 0) ? slot_node_[slot_next_[s]] : -1;
      node_mach_prev_[u] =
          (slot_prev_[s] >= 0) ? slot_node_[slot_prev_[s]] : -1;
    } else if (s == -2) {
      node_mach_next_[u] = -2;
      node_mach_prev_[u] = -2;
    }
  }

  return RunFullBft();
}

bool IncrementalTemporalDag::RunFullBft() {
  absl::c_fill(parent_, -1);
  absl::c_fill(first_child_, -1);
  absl::c_fill(next_sib_, -1);
  absl::c_fill(prev_sib_, -1);

  // Check if every live edge has strictly positive weight so any directed cycle
  // is guaranteed positive-weight and can be rejected directly by Pearce-Kelly.
  all_strictly_pos_edges_ = all_nonneg_weights_;
  if (all_strictly_pos_edges_) {
    for (int u = 0; u < num_nodes_; ++u) {
      if (nodes_[u].active && nodes_[u].dur <= 0) {
        all_strictly_pos_edges_ = false;
        break;
      }
    }
  }
  if (all_strictly_pos_edges_) {
    for (const DagPrecedenceEdge& e : prec_out_edges_) {
      if (e.from_start && e.min_delay <= 0) {
        all_strictly_pos_edges_ = false;
        break;
      }
    }
  }

  // Fast linear-time topological pass computing exact `ord_`, `start_`, and
  // `parent_` in one pass whenever the graph is acyclic.
  has_topo_ord_ = false;
  int num_active = 0;
  for (int u = 0; u < num_nodes_; ++u) {
    if (nodes_[u].active) ++num_active;
  }
  ComputeTopologicalOrder(&scratch_topo_);
  if (static_cast<int>(scratch_topo_.size()) == num_active) {
    has_topo_ord_ = true;
    int rank = 0;
    for (const int u : scratch_topo_) {
      ord_[u] = rank;
      ord_to_node_[rank] = u;
      ++rank;
    }
    for (int u = 0; u < num_nodes_; ++u) {
      if (!nodes_[u].active) {
        ord_[u] = rank;
        ord_to_node_[rank] = u;
        ++rank;
        start_[u] = nodes_[u].est;
      } else {
        const int64_t e = EffectiveEst(u);
        if (e > nodes_[u].lst) return false;
        start_[u] = e;
      }
    }
    for (const int u : scratch_topo_) {
      const int64_t dur_u = nodes_[u].dur;
      for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
        const DagPrecedenceEdge& e = prec_out_edges_[ei];
        const int v = e.to;
        if (!nodes_[v].active) continue;
        const int64_t cand =
            start_[u] + (e.from_start ? 0 : dur_u) + e.min_delay;
        if (cand > start_[v]) {
          if (cand > nodes_[v].lst) return false;
          start_[v] = cand;
          SetCommittedParent(v, u);
        }
      }
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s]) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          if (!nodes_[v].active) continue;
          const int64_t cand = start_[u] + dur_u + SetupTime(s, ns);
          if (cand > start_[v]) {
            if (cand > nodes_[v].lst) return false;
            start_[v] = cand;
            SetCommittedParent(v, u);
          }
        }
      }
    }
  } else {
    // Fallback SLF Bellman-Ford-Tarjan (handles structural 0/negative cycles).
    const int dq_mask = static_cast<int>(deque_buf_.size()) - 1;
    int dq_head = 0;
    int dq_tail = 0;
    BumpEpoch();

    for (int u = 0; u < num_nodes_; ++u) {
      if (!nodes_[u].active) {
        start_[u] = nodes_[u].est;
        continue;
      }
      const int64_t e = EffectiveEst(u);
      if (e > nodes_[u].lst) return false;
      start_[u] = e;
      in_queue_stamp_[u] = epoch_;
      deque_buf_[dq_tail] = u;
      dq_tail = (dq_tail + 1) & dq_mask;
    }

    auto relax = [&](int u, int v, int64_t w) -> bool {
      if (!nodes_[v].active) return true;
      const int64_t cand = start_[u] + w;
      if (cand <= start_[v]) return true;
      if (cand > nodes_[v].lst) return false;
      if (first_child_[v] >= 0) {
        int cur = u;
        while (cur >= 0) {
          if (cur == v) return false;
          cur = parent_[cur];
        }
      }
      start_[v] = cand;
      SetCommittedParent(v, u);
      if (in_queue_stamp_[v] != epoch_) {
        in_queue_stamp_[v] = epoch_;
        if (dq_head != dq_tail && start_[v] < start_[deque_buf_[dq_head]]) {
          dq_head = (dq_head - 1) & dq_mask;
          deque_buf_[dq_head] = v;
        } else {
          deque_buf_[dq_tail] = v;
          dq_tail = (dq_tail + 1) & dq_mask;
        }
      }
      return true;
    };

    while (dq_head != dq_tail) {
      const int u = deque_buf_[dq_head];
      dq_head = (dq_head + 1) & dq_mask;
      in_queue_stamp_[u] = 0;
      const int64_t dur_u = nodes_[u].dur;

      for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
        const DagPrecedenceEdge& e = prec_out_edges_[ei];
        const int64_t w = (e.from_start ? 0 : dur_u) + e.min_delay;
        if (!relax(u, e.to, w)) return false;
      }
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s]) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          const int64_t w = dur_u + SetupTime(s, ns);
          if (!relax(u, v, w)) return false;
        }
      }
    }
  }

  // Compute committed objective components.
  committed_makespan_ = 0;
  committed_linear_obj_ = 0;
  for (int u = 0; u < num_nodes_; ++u) {
    if (!nodes_[u].active) continue;
    committed_makespan_ =
        std::max(committed_makespan_, start_[u] + nodes_[u].dur);
    committed_linear_obj_ +=
        nodes_[u].start_cost * start_[u] + nodes_[u].fixed_cost;
  }
  committed_group_obj_ = 0;
  for (int g = 0; g < static_cast<int>(obj_groups_.size()); ++g) {
    group_val_[g] = EvalGroupValue(g, /*use_trial=*/false);
    committed_group_obj_ += obj_groups_[g].weight * group_val_[g];
  }
  committed_obj_ =
      (minimize_makespan_ ? makespan_weight_ * committed_makespan_ : 0) +
      committed_linear_obj_ + committed_group_obj_;
  return true;
}

void IncrementalTemporalDag::SaveSlotUndo(int s) {
  if (s < 0 || slot_undo_stamp_[s] == undo_epoch_) return;
  slot_undo_stamp_[s] = undo_epoch_;
  undo_slots_.push_back({s, slot_prev_[s], slot_next_[s], slot_in_seq_[s]});
}

void IncrementalTemporalDag::SaveMachineUndo(int m) {
  if (m < 0 || mach_undo_stamp_[m] == undo_epoch_) return;
  mach_undo_stamp_[m] = undo_epoch_;
  undo_machines_.push_back({m, mach_head_[m], mach_tail_[m]});
}

void IncrementalTemporalDag::SaveNodeActiveUndo(int u) {
  if (u < 0 || node_active_undo_stamp_[u] == undo_epoch_) return;
  node_active_undo_stamp_[u] = undo_epoch_;
  undo_node_active_.push_back({u, node_active_slot_[u], node_active_count_[u],
                               node_mach_next_[u], node_mach_prev_[u]});
}

void IncrementalTemporalDag::RefreshNodeMachLinks(int u) {
  if (u < 0) return;
  SaveNodeActiveUndo(u);
  const int s = node_active_slot_[u];
  if (s >= 0) {
    const int ns = slot_next_[s];
    const int ps = slot_prev_[s];
    node_mach_next_[u] = (ns >= 0) ? slot_node_[ns] : -1;
    node_mach_prev_[u] = (ps >= 0) ? slot_node_[ps] : -1;
  } else if (s == -1) {
    node_mach_next_[u] = -1;
    node_mach_prev_[u] = -1;
  } else {
    node_mach_next_[u] = -2;
    node_mach_prev_[u] = -2;
  }
}

void IncrementalTemporalDag::UnlinkSlot(int s) {
  DCHECK_GE(s, 0);
  DCHECK_LT(s, num_slots_);
  if (!slot_in_seq_[s]) return;
  const int m = slot_machine_[s];
  const int p = slot_prev_[s];
  const int q = slot_next_[s];
  SaveMachineUndo(m);
  SaveSlotUndo(s);
  SaveSlotUndo(p);
  SaveSlotUndo(q);

  const int u = slot_node_[s];
  // Record broken support edges for Phase-1 seeding.
  if (p >= 0) {
    if (parent_[u] == slot_node_[p]) damage_seeds_.push_back(u);
    seed_slots_.push_back(p);
  } else if (mach_has_setup_[m] && parent_[u] == -1) {
    damage_seeds_.push_back(u);
  }
  if (q >= 0) {
    if (parent_[slot_node_[q]] == u) damage_seeds_.push_back(slot_node_[q]);
    seed_slots_.push_back(q);
  }
  seed_slots_.push_back(s);

  if (p >= 0) {
    slot_next_[p] = q;
  } else {
    mach_head_[m] = q;
  }
  if (q >= 0) {
    slot_prev_[q] = p;
  } else {
    mach_tail_[m] = p;
  }
  slot_prev_[s] = -1;
  slot_next_[s] = -1;
  slot_in_seq_[s] = 0;

  SaveNodeActiveUndo(u);
  const int new_cnt = --node_active_count_[u];
  if (new_cnt <= 0) {
    node_active_slot_[u] = -1;
  } else if (new_cnt == 1) {
    int rem = -1;
    for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
      const int cs = node_slots_[si];
      if (slot_in_seq_[cs]) {
        rem = cs;
        break;
      }
    }
    node_active_slot_[u] = rem;
  }
  RefreshNodeMachLinks(u);
  if (p >= 0) RefreshNodeMachLinks(slot_node_[p]);
  if (q >= 0) RefreshNodeMachLinks(slot_node_[q]);
}

void IncrementalTemporalDag::InsertSlotAfter(int s, int after_slot) {
  DCHECK_GE(s, 0);
  DCHECK_LT(s, num_slots_);
  const int m = slot_machine_[s];
  const int q = (after_slot >= 0) ? slot_next_[after_slot] : mach_head_[m];
  SaveMachineUndo(m);
  SaveSlotUndo(s);
  SaveSlotUndo(after_slot);
  SaveSlotUndo(q);

  // Inserting `s` between `after_slot` and `q` breaks edge `after_slot -> q`
  // (or removes head status of `q` on a setup machine).
  if (q >= 0) {
    const int q_node = slot_node_[q];
    if (after_slot >= 0) {
      if (parent_[q_node] == slot_node_[after_slot]) {
        damage_seeds_.push_back(q_node);
      }
    } else if (mach_has_setup_[m] && parent_[q_node] == -1) {
      damage_seeds_.push_back(q_node);
    }
    seed_slots_.push_back(q);
  }
  if (after_slot >= 0) seed_slots_.push_back(after_slot);
  seed_slots_.push_back(s);

  const int u = slot_node_[s];
  if (!slot_in_seq_[s]) {
    SaveNodeActiveUndo(u);
    const int new_cnt = ++node_active_count_[u];
    node_active_slot_[u] = (new_cnt == 1) ? s : -2;
  }
  slot_in_seq_[s] = 1;
  slot_prev_[s] = after_slot;
  slot_next_[s] = q;
  if (after_slot >= 0) {
    slot_next_[after_slot] = s;
  } else {
    mach_head_[m] = s;
  }
  if (q >= 0) {
    slot_prev_[q] = s;
  } else {
    mach_tail_[m] = s;
  }
  RefreshNodeMachLinks(u);
  if (after_slot >= 0) RefreshNodeMachLinks(slot_node_[after_slot]);
  if (q >= 0) RefreshNodeMachLinks(slot_node_[q]);
}

void IncrementalTemporalDag::ApplyPatchReversible(const DagPatch& patch) {
  ++undo_epoch_;
  if (undo_epoch_ == 0) {
    absl::c_fill(slot_undo_stamp_, 0);
    absl::c_fill(mach_undo_stamp_, 0);
    absl::c_fill(node_active_undo_stamp_, 0);
    undo_epoch_ = 1;
  }
  undo_slots_.clear();
  undo_machines_.clear();
  undo_nodes_.clear();
  undo_node_active_.clear();
  seed_slots_.clear();
  damage_seeds_.clear();
  increase_seeds_.clear();

  // 1. Machine removes.
  for (int i = 0; i < patch.num_removes; ++i) {
    UnlinkSlot(patch.removes[i]);
  }

  // 2. Node edits.
  for (int i = 0; i < patch.num_node_edits; ++i) {
    const DagPatch::NodeEdit& ed = patch.node_edits[i];
    const int u = ed.node;
    DCHECK_GE(u, 0);
    DCHECK_LT(u, num_nodes_);
    const DagNodeSpec old = nodes_[u];
    undo_nodes_.push_back({u, old});
    nodes_[u].active = ed.active;
    nodes_[u].dur = ed.dur;
    nodes_[u].est = ed.est;
    nodes_[u].lst = ed.lst;
    nodes_[u].fixed_cost = ed.fixed_cost;
    node_active_[u] = ed.active ? 1 : 0;
    node_dur_[u] = ed.dur;
    node_est_[u] = ed.est;
    node_lst_[u] = ed.lst;

    if (!ed.active || !old.active || ed.est < old.est) {
      damage_seeds_.push_back(u);
    }
    if (!ed.active || ed.dur < old.dur) {
      for (int c = first_child_[u]; c >= 0; c = next_sib_[c]) {
        damage_seeds_.push_back(c);
      }
    }
    if (ed.active && (!old.active || ed.est > old.est || ed.dur > old.dur)) {
      increase_seeds_.push_back(u);
    }
  }

  // 3. Machine inserts.
  for (int i = 0; i < patch.num_inserts; ++i) {
    InsertSlotAfter(patch.inserts[i].slot, patch.inserts[i].after_slot);
  }
}

void IncrementalTemporalDag::RestorePatch() {
  for (int i = static_cast<int>(undo_nodes_.size()) - 1; i >= 0; --i) {
    const int u = undo_nodes_[i].node;
    const DagNodeSpec& sp = undo_nodes_[i].spec;
    nodes_[u] = sp;
    node_active_[u] = sp.active ? 1 : 0;
    node_dur_[u] = sp.dur;
    node_est_[u] = sp.est;
    node_lst_[u] = sp.lst;
  }
  for (const UndoSlotLink& u : undo_slots_) {
    slot_prev_[u.slot] = u.prev;
    slot_next_[u.slot] = u.next;
    slot_in_seq_[u.slot] = u.in_seq;
  }
  for (const UndoMachineEnds& m : undo_machines_) {
    mach_head_[m.machine] = m.head;
    mach_tail_[m.machine] = m.tail;
  }
  for (const UndoNodeActive& na : undo_node_active_) {
    node_active_slot_[na.node] = na.active_slot;
    node_active_count_[na.node] = na.active_count;
    node_mach_next_[na.node] = na.mach_next;
    node_mach_prev_[na.node] = na.mach_prev;
  }
}

DagTrialResult IncrementalTemporalDag::RunIncrementalBftOnAppliedPatch(
    const DagPatch& patch, bool is_trial) {
  BumpEpoch();
  damaged_nodes_.clear();
  touched_nodes_.clear();
  touched_groups_.clear();

  auto get_start = [&](int u) -> int64_t {
    return (trial_stamp_[u] == epoch_) ? trial_start_[u] : start_[u];
  };
  auto get_parent = [&](int u) -> int {
    return (trial_stamp_[u] == epoch_) ? trial_parent_[u] : parent_[u];
  };
  auto mark_touched = [&](int u) {
    if (touched_stamp_[u] != epoch_) {
      touched_stamp_[u] = epoch_;
      touched_nodes_.push_back(u);
    }
  };

  // Mark edited nodes touched since dur/active/fixed_cost/lst may affect
  // objective or feasibility even if start[u] is unchanged.
  bool all_active_trial = all_nodes_active_;
  bool strict_pos_trial = all_strictly_pos_edges_;
  bool any_linear_trial = has_linear_node_costs_;
  for (int i = 0; i < patch.num_node_edits; ++i) {
    const int u = patch.node_edits[i].node;
    if (!nodes_[u].active) {
      all_active_trial = false;
    } else if (nodes_[u].dur <= 0) {
      strict_pos_trial = false;
    }
    if (nodes_[u].fixed_cost != 0) any_linear_trial = true;
    if (nodes_[u].active && get_start(u) > nodes_[u].lst) {
      return {.feasible = false};
    }
    mark_touched(u);
  }

  // --- Phase 0: Pearce-Kelly (2006) Incremental Topological Order Repair ---
  // Maintains a valid strict bijective topological rank `get_ord(u)` across
  // `E'` in O(|Delta_F| + |Delta_B|), providing:
  //   1. Instant O(|Delta_F|) cycle detection before Phase 1/2, and
  //   2. Exact 1-pop-per-affected-node propagation in Phase 2 (zero waves,
  //      zero duplicate heap entries, zero Tarjan ancestor walks).
  bool use_topo_heap = has_topo_ord_;
  bool use_virt_key = false;
  int virt_anchor_ord = 0;
  int virt_min_ord = 0;
  uint32_t virt_vis_f = 0;
  ord_touched_.clear();
  auto get_ord = [&](int u) -> int {
    return (ord_trial_stamp_[u] == epoch_) ? trial_ord_[u] : ord_[u];
  };
  auto set_trial_ord = [&](int u, int r) {
    if (ord_trial_stamp_[u] != epoch_) {
      ord_trial_stamp_[u] = epoch_;
      ord_touched_.push_back(u);
    }
    trial_ord_[u] = r;
  };
  auto next_pk_vis = [&]() -> uint32_t {
    ++pk_dfs_epoch_;
    if (pk_dfs_epoch_ == 0) {
      absl::c_fill(pk_vis_stamp_, 0);
      pk_dfs_epoch_ = 1;
    }
    return pk_dfs_epoch_;
  };

  if (use_topo_heap) {
    pk_back_edges_.clear();
    auto maybe_add_back = [&](int a, int b) {
      if (!nodes_[a].active || !nodes_[b].active) return;
      if (ord_[a] < ord_[b]) return;
      for (const auto& [ea, eb] : pk_back_edges_) {
        if (ea == a && eb == b) return;
      }
      pk_back_edges_.push_back({a, b});
    };
    for (const int s : seed_slots_) {
      if (!slot_in_seq_[s]) continue;
      const int ns = slot_next_[s];
      if (ns >= 0) maybe_add_back(slot_node_[s], slot_node_[ns]);
    }
    for (const UndoNode& un : undo_nodes_) {
      const int u = un.node;
      if (!un.spec.active && nodes_[u].active) {
        for (int ei = prec_in_start_[u]; ei < prec_in_start_[u + 1]; ++ei) {
          maybe_add_back(prec_in_edges_[ei].from, u);
        }
        for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
          maybe_add_back(u, prec_out_edges_[ei].to);
        }
        for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1];
             ++si) {
          const int s = node_slots_[si];
          if (!slot_in_seq_[s]) continue;
          if (slot_prev_[s] >= 0) maybe_add_back(slot_node_[slot_prev_[s]], u);
          if (slot_next_[s] >= 0) maybe_add_back(u, slot_node_[slot_next_[s]]);
        }
      }
    }

    const int num_back = static_cast<int>(pk_back_edges_.size());
    if (is_trial && num_back == 1) {
      // Zero-sort 1-back-edge trial fast path: Forward DFS alone certifies
      // acyclicity and yields exact 2-part lexicographic topological ranks
      // without Backward DFS, sorting, or `trial_ord_` writes.
      const int a = pk_back_edges_[0].first;
      const int b = pk_back_edges_[0].second;
      const int ord_a = ord_[a];
      if (a == b) {
        if (strict_pos_trial) return {.feasible = false};
        use_topo_heap = false;
      } else {
        const uint32_t vis_f = next_pk_vis();
        pk_stack_.clear();
        pk_vis_stamp_[b] = vis_f;
        pk_stack_.push_back(b);
        const int* const po_start = prec_out_start_.data();
        const int* const po_to = prec_out_to_.data();
        const int* const mn = node_mach_next_.data();
        const uint8_t* const act = node_active_.data();
        const int* const ord_p = ord_.data();
        uint32_t* const vis_p = pk_vis_stamp_.data();
        bool found_cycle = false;
        while (!pk_stack_.empty() && !found_cycle) {
          const int w = pk_stack_.back();
          pk_stack_.pop_back();
          const int oe = po_start[w + 1];
          for (int ei = po_start[w]; ei < oe; ++ei) {
            const int v = po_to[ei];
            if (!act[v]) continue;
            if (v == a) {
              found_cycle = true;
              break;
            }
            if (ord_p[v] <= ord_a && vis_p[v] != vis_f) {
              vis_p[v] = vis_f;
              pk_stack_.push_back(v);
            }
          }
          if (found_cycle) break;
          const int mv = mn[w];
          if (mv >= 0) {
            if (act[mv]) {
              if (mv == a) {
                found_cycle = true;
                break;
              }
              if (ord_p[mv] <= ord_a && vis_p[mv] != vis_f) {
                vis_p[mv] = vis_f;
                pk_stack_.push_back(mv);
              }
            }
          } else if (mv == -2) {
            for (int si = node_slots_start_[w]; si < node_slots_start_[w + 1];
                 ++si) {
              const int s = node_slots_[si];
              if (!slot_in_seq_[s]) continue;
              const int ns = slot_next_[s];
              if (ns < 0) continue;
              const int v = slot_node_[ns];
              if (!act[v]) continue;
              if (v == a) {
                found_cycle = true;
                break;
              }
              if (ord_p[v] <= ord_a && vis_p[v] != vis_f) {
                vis_p[v] = vis_f;
                pk_stack_.push_back(v);
              }
            }
          }
        }
        if (found_cycle) {
          if (strict_pos_trial) return {.feasible = false};
          use_topo_heap = false;
        } else {
          use_virt_key = true;
          virt_anchor_ord = ord_a;
          virt_min_ord = ord_[b];
          virt_vis_f = vis_f;
        }
      }
    } else {
      const bool single_back = (num_back == 1);
      for (int bk = 0; bk < num_back; ++bk) {
        const int a = pk_back_edges_[bk].first;
        const int b = pk_back_edges_[bk].second;
        const int ord_a = get_ord(a);
        const int ord_b = get_ord(b);
        if (ord_a < ord_b) continue;
        if (a == b) {
          if (strict_pos_trial) return {.feasible = false};
          use_topo_heap = false;
          break;
        }

        auto is_deferred = [&](int u, int v) -> bool {
          if (single_back) return false;
          for (int j = bk; j < num_back; ++j) {
            if (pk_back_edges_[j].first == u && pk_back_edges_[j].second == v) {
              return true;
            }
          }
          return false;
        };

        // Forward DFS from `b` bounded by `get_ord(w) <= ord_a`.
        const uint32_t vis_f = next_pk_vis();
        pk_delta_f_.clear();
        pk_stack_.clear();
        pk_vis_stamp_[b] = vis_f;
        pk_stack_.push_back(b);
        pk_delta_f_.push_back((static_cast<uint64_t>(ord_b) << 32) |
                              static_cast<uint32_t>(b));
        bool found_cycle = false;
        while (!pk_stack_.empty() && !found_cycle) {
          const int w = pk_stack_.back();
          pk_stack_.pop_back();
          for (int ei = prec_out_start_[w]; ei < prec_out_start_[w + 1]; ++ei) {
            const int v = prec_out_edges_[ei].to;
            if (!nodes_[v].active || is_deferred(w, v)) continue;
            if (v == a) {
              found_cycle = true;
              break;
            }
            const int ov = get_ord(v);
            if (ov <= ord_a && pk_vis_stamp_[v] != vis_f) {
              pk_vis_stamp_[v] = vis_f;
              pk_stack_.push_back(v);
              pk_delta_f_.push_back((static_cast<uint64_t>(ov) << 32) |
                                    static_cast<uint32_t>(v));
            }
          }
          if (found_cycle) break;
          const int ws = node_active_slot_[w];
          if (ws >= 0) {
            const int ns = slot_next_[ws];
            if (ns >= 0) {
              const int v = slot_node_[ns];
              if (nodes_[v].active && !is_deferred(w, v)) {
                if (v == a) {
                  found_cycle = true;
                  break;
                }
                const int ov = get_ord(v);
                if (ov <= ord_a && pk_vis_stamp_[v] != vis_f) {
                  pk_vis_stamp_[v] = vis_f;
                  pk_stack_.push_back(v);
                  pk_delta_f_.push_back((static_cast<uint64_t>(ov) << 32) |
                                        static_cast<uint32_t>(v));
                }
              }
            }
          } else if (ws == -2) {
            for (int si = node_slots_start_[w]; si < node_slots_start_[w + 1];
                 ++si) {
              const int s = node_slots_[si];
              if (!slot_in_seq_[s]) continue;
              const int ns = slot_next_[s];
              if (ns < 0) continue;
              const int v = slot_node_[ns];
              if (!nodes_[v].active || is_deferred(w, v)) continue;
              if (v == a) {
                found_cycle = true;
                break;
              }
              const int ov = get_ord(v);
              if (ov <= ord_a && pk_vis_stamp_[v] != vis_f) {
                pk_vis_stamp_[v] = vis_f;
                pk_stack_.push_back(v);
                pk_delta_f_.push_back((static_cast<uint64_t>(ov) << 32) |
                                      static_cast<uint32_t>(v));
              }
            }
          }
        }
        if (found_cycle) {
          if (strict_pos_trial) return {.feasible = false};
          use_topo_heap = false;
          break;
        }

        // Backward DFS from `a` bounded by `get_ord(w) >= ord_b`.
        const uint32_t vis_b = next_pk_vis();
        pk_delta_b_.clear();
        pk_stack_.clear();
        pk_vis_stamp_[a] = vis_b;
        pk_stack_.push_back(a);
        pk_delta_b_.push_back((static_cast<uint64_t>(ord_a) << 32) |
                              static_cast<uint32_t>(a));
        while (!pk_stack_.empty()) {
          const int w = pk_stack_.back();
          pk_stack_.pop_back();
          for (int ei = prec_in_start_[w]; ei < prec_in_start_[w + 1]; ++ei) {
            const int p = prec_in_edges_[ei].from;
            if (!nodes_[p].active || is_deferred(p, w)) continue;
            const int op = get_ord(p);
            if (op >= ord_b && pk_vis_stamp_[p] != vis_b) {
              pk_vis_stamp_[p] = vis_b;
              pk_stack_.push_back(p);
              pk_delta_b_.push_back((static_cast<uint64_t>(op) << 32) |
                                    static_cast<uint32_t>(p));
            }
          }
          const int ws = node_active_slot_[w];
          if (ws >= 0) {
            const int ps = slot_prev_[ws];
            if (ps >= 0) {
              const int p = slot_node_[ps];
              if (nodes_[p].active && !is_deferred(p, w)) {
                const int op = get_ord(p);
                if (op >= ord_b && pk_vis_stamp_[p] != vis_b) {
                  pk_vis_stamp_[p] = vis_b;
                  pk_stack_.push_back(p);
                  pk_delta_b_.push_back((static_cast<uint64_t>(op) << 32) |
                                        static_cast<uint32_t>(p));
                }
              }
            }
          } else if (ws == -2) {
            for (int si = node_slots_start_[w]; si < node_slots_start_[w + 1];
                 ++si) {
              const int s = node_slots_[si];
              if (!slot_in_seq_[s]) continue;
              const int ps = slot_prev_[s];
              if (ps < 0) continue;
              const int p = slot_node_[ps];
              if (!nodes_[p].active || is_deferred(p, w)) continue;
              const int op = get_ord(p);
              if (op >= ord_b && pk_vis_stamp_[p] != vis_b) {
                pk_vis_stamp_[p] = vis_b;
                pk_stack_.push_back(p);
                pk_delta_b_.push_back((static_cast<uint64_t>(op) << 32) |
                                      static_cast<uint32_t>(p));
              }
            }
          }
        }

        // Merge and reassign sorted ranks (`delta_b` strictly before `delta_f`)
        // using 2 sorts + O(|B|+|F|) linear merge.
        absl::c_sort(pk_delta_b_);
        absl::c_sort(pk_delta_f_);
        const size_t nb = pk_delta_b_.size();
        const size_t nf = pk_delta_f_.size();
        size_t ib = 0;
        size_t if_ = 0;
        auto next_rank = [&]() -> int {
          if (ib < nb && (if_ >= nf ||
                          (pk_delta_b_[ib] >> 32) < (pk_delta_f_[if_] >> 32))) {
            return static_cast<int>(pk_delta_b_[ib++] >> 32);
          }
          return static_cast<int>(pk_delta_f_[if_++] >> 32);
        };
        for (size_t k = 0; k < nb; ++k) {
          set_trial_ord(static_cast<int>(pk_delta_b_[k] & 0xffffffffULL),
                        next_rank());
        }
        for (size_t k = 0; k < nf; ++k) {
          set_trial_ord(static_cast<int>(pk_delta_f_[k] & 0xffffffffULL),
                        next_rank());
        }
      }
    }
  }
  last_trial_used_topo_ = use_topo_heap;
  const bool fast_group_only_trial = is_trial && use_topo_heap &&
                                     !minimize_makespan_ && !any_linear_trial &&
                                     undo_nodes_.empty();
  int trial_touch_count = 0;
  auto set_trial = [&](int u, int64_t st, int p) {
    if (fast_group_only_trial) {
      if (trial_stamp_[u] != epoch_) ++trial_touch_count;
      trial_stamp_[u] = epoch_;
      trial_start_[u] = st;
      if (node_has_group_[u]) mark_touched(u);
      return;
    }
    trial_stamp_[u] = epoch_;
    trial_start_[u] = st;
    if (!is_trial || !use_topo_heap) {
      trial_parent_[u] = p;
      if (!use_topo_heap && p >= 0) trial_has_child_stamp_[p] = epoch_;
    }
    mark_touched(u);
  };

  // --- Phase 1: O(|D|) Support-Tree Subtree Disassembly ---
  // Collect the exact downward-closed damaged cone D in the committed
  // `parent_` support forest.
  for (const int seed : damage_seeds_) {
    if (damaged_stamp_[seed] == epoch_) continue;
    damaged_stamp_[seed] = epoch_;
    damaged_nodes_.push_back(seed);
  }
  for (size_t head = 0; head < damaged_nodes_.size(); ++head) {
    const int u = damaged_nodes_[head];
    for (int c = first_child_[u]; c >= 0; c = next_sib_[c]) {
      if (damaged_stamp_[c] != epoch_) {
        damaged_stamp_[c] = epoch_;
        damaged_nodes_.push_back(c);
      }
    }
  }

  const int num_words = static_cast<int>(pending_main_.size());
  // Use the dense 64-bit `countr_zero` bitset queue when topological ranks are
  // unmodified (or virtual-keyed) and the word table fits in L1 cache.
  const bool use_bitset = use_topo_heap &&
                          (use_virt_key || ord_touched_.empty()) &&
                          num_words <= 256;
  int min_main_w = num_words;
  int max_main_w = -1;
  int min_f_w = num_words;
  int max_f_w = -1;

  auto fail_infeasible = [&]() -> DagTrialResult {
    if (use_bitset) {
      for (int w = min_main_w; w <= max_main_w; ++w) {
        pending_main_[w] = 0;
      }
      if (use_virt_key) {
        for (int w = min_f_w; w <= max_f_w; ++w) {
          pending_f_[w] = 0;
        }
      }
    }
    return {.feasible = false};
  };

  auto get_heap_key = [&](int u) -> uint64_t {
    if (use_virt_key) {
      return (pk_vis_stamp_[u] == virt_vis_f)
                 ? ((static_cast<uint64_t>(virt_anchor_ord) << 32) |
                    static_cast<uint32_t>(ord_[u] + 1))
                 : (static_cast<uint64_t>(ord_[u]) << 32);
    }
    return static_cast<uint64_t>(get_ord(u));
  };
  auto heap_cmp = [](const std::pair<uint64_t, int>& a,
                     const std::pair<uint64_t, int>& b) {
    return a.first > b.first;
  };
  ord_heap_.clear();
  const int dq_mask = static_cast<int>(deque_buf_.size()) - 1;
  int dq_head = 0;
  int dq_tail = 0;

  auto push_node = [&](int v) {
    if (use_bitset) {
      const int r = ord_[v];
      const int w = r >> 6;
      const uint64_t bit = uint64_t{1} << (r & 63);
      if (use_virt_key && pk_vis_stamp_[v] == virt_vis_f) {
        pending_f_[w] |= bit;
        if (w < min_f_w) min_f_w = w;
        if (w > max_f_w) max_f_w = w;
      } else {
        pending_main_[w] |= bit;
        if (w < min_main_w) min_main_w = w;
        if (w > max_main_w) max_main_w = w;
      }
      return;
    }
    if (in_queue_stamp_[v] == epoch_) return;
    in_queue_stamp_[v] = epoch_;
    if (use_topo_heap) {
      ord_heap_.push_back({get_heap_key(v), v});
      std::push_heap(ord_heap_.begin(), ord_heap_.end(), heap_cmp);
    } else {
      if (dq_head != dq_tail && get_start(v) < get_start(deque_buf_[dq_head])) {
        dq_head = (dq_head - 1) & dq_mask;
        deque_buf_[dq_head] = v;
      } else {
        deque_buf_[dq_tail] = v;
        dq_tail = (dq_tail + 1) & dq_mask;
      }
    }
  };

  // Initialize every active node in D from its boundary lower bound:
  //   max(EffectiveEst(v), max_{p not in D, (p -> v) in E'} (start_[p] + w)).
  const uint8_t* const act_p = node_active_.data();
  const int64_t* const dur_p = node_dur_.data();
  const int64_t* const est_p = node_est_.data();
  const int64_t* const lst_p = node_lst_.data();
  const int64_t* const st_p = start_.data();
  const uint32_t* const dmg_p = damaged_stamp_.data();
  const int* const pi_start = prec_in_start_.data();
  const int* const pi_from = prec_in_from_.data();
  const int* const mp_p = node_mach_prev_.data();
  const bool fast_unit_graph = all_zero_delay_ && !any_machine_has_setup_;

  for (const int v : damaged_nodes_) {
    if (!act_p[v]) {
      set_trial(v, est_p[v], -1);
      continue;
    }
    int64_t best_st = any_machine_has_setup_ ? EffectiveEst(v) : est_p[v];
    int best_p = -1;
    if (fast_unit_graph) {
      const int pe = pi_start[v + 1];
      for (int ei = pi_start[v]; ei < pe; ++ei) {
        const int p = pi_from[ei];
        if (!act_p[p] || dmg_p[p] == epoch_) continue;
        const int64_t cand = st_p[p] + dur_p[p];
        if (cand > best_st) {
          best_st = cand;
          best_p = p;
        }
      }
      const int mp = mp_p[v];
      if (mp >= 0) {
        if (act_p[mp] && dmg_p[mp] != epoch_) {
          const int64_t cand = st_p[mp] + dur_p[mp];
          if (cand > best_st) {
            best_st = cand;
            best_p = mp;
          }
        }
      } else if (mp == -2) {
        for (int si = node_slots_start_[v]; si < node_slots_start_[v + 1];
             ++si) {
          const int s = node_slots_[si];
          if (!slot_in_seq_[s]) continue;
          const int ps = slot_prev_[s];
          if (ps < 0) continue;
          const int p = slot_node_[ps];
          if (!act_p[p] || dmg_p[p] == epoch_) continue;
          const int64_t cand = st_p[p] + dur_p[p];
          if (cand > best_st) {
            best_st = cand;
            best_p = p;
          }
        }
      }
    } else {
      for (int ei = pi_start[v]; ei < pi_start[v + 1]; ++ei) {
        const DagPrecedenceEdge& e = prec_in_edges_[ei];
        const int p = e.from;
        if (!act_p[p] || dmg_p[p] == epoch_) continue;
        const int64_t cand =
            st_p[p] + (e.from_start ? 0 : dur_p[p]) + e.min_delay;
        if (cand > best_st) {
          best_st = cand;
          best_p = p;
        }
      }
      const int vs = node_active_slot_[v];
      if (vs >= 0) {
        const int ps = slot_prev_[vs];
        if (ps >= 0) {
          const int p = slot_node_[ps];
          if (act_p[p] && dmg_p[p] != epoch_) {
            const int64_t cand =
                st_p[p] + dur_p[p] +
                (any_machine_has_setup_ ? SetupTime(ps, vs) : 0);
            if (cand > best_st) {
              best_st = cand;
              best_p = p;
            }
          }
        }
      } else if (vs == -2) {
        for (int si = node_slots_start_[v]; si < node_slots_start_[v + 1];
             ++si) {
          const int s = node_slots_[si];
          if (!slot_in_seq_[s]) continue;
          const int ps = slot_prev_[s];
          if (ps < 0) continue;
          const int p = slot_node_[ps];
          if (!act_p[p] || dmg_p[p] == epoch_) continue;
          const int64_t cand = st_p[p] + dur_p[p] +
                               (any_machine_has_setup_ ? SetupTime(ps, s) : 0);
          if (cand > best_st) {
            best_st = cand;
            best_p = p;
          }
        }
      }
    }
    if (best_st > lst_p[v]) return fail_infeasible();
    set_trial(v, best_st, best_p);
    if (use_bitset) {
      push_node(v);
    } else if (use_topo_heap) {
      in_queue_stamp_[v] = epoch_;
      ord_heap_.push_back({get_heap_key(v), v});
    } else {
      push_node(v);
    }
  }
  if (!use_bitset && use_topo_heap && !ord_heap_.empty()) {
    std::make_heap(ord_heap_.begin(), ord_heap_.end(), heap_cmp);
  }

  // Relaxes edge (u -> v, weight w). Under `use_topo_heap`, acyclicity is
  // already certified by Phase 0 so no ancestor walk is needed.
  auto relax_edge = [&](int u, int v, int64_t w) -> bool {
    if (!act_p[v]) return true;
    const int64_t cand = get_start(u) + w;
    if (cand <= get_start(v)) return true;
    if (cand > lst_p[v]) return false;
    if (!use_topo_heap) {
      const bool v_has_children = (trial_has_child_stamp_[v] == epoch_) ||
                                  (dmg_p[v] != epoch_ && first_child_[v] >= 0);
      if (v_has_children) {
        int cur = u;
        while (cur >= 0) {
          if (cur == v) return false;
          cur = get_parent(cur);
        }
      }
    }
    set_trial(v, cand, u);
    push_node(v);
    return true;
  };

  // Seed Phase-2 increases from NodeEdits (est / dur increases).
  for (const int u : increase_seeds_) {
    if (!act_p[u]) continue;
    const int64_t e = any_machine_has_setup_ ? EffectiveEst(u) : est_p[u];
    if (e > get_start(u)) {
      if (e > lst_p[u]) return fail_infeasible();
      set_trial(u, e, -1);
    }
    push_node(u);
  }

  // Seed Phase-2 increases from newly formed machine links and new setup heads.
  for (const int s : seed_slots_) {
    if (!slot_in_seq_[s]) continue;
    const int u = slot_node_[s];
    if (!act_p[u]) continue;
    if (any_machine_has_setup_ && slot_prev_[s] == -1 &&
        mach_has_setup_[slot_machine_[s]]) {
      const int64_t e = EffectiveEst(u);
      if (e > get_start(u)) {
        if (e > lst_p[u]) return fail_infeasible();
        set_trial(u, e, -1);
        push_node(u);
      }
    }
    const int ns = slot_next_[s];
    if (ns >= 0 && dmg_p[u] != epoch_) {
      const int v = slot_node_[ns];
      const int64_t setup = any_machine_has_setup_ ? SetupTime(s, ns) : 0;
      if (!relax_edge(u, v, dur_p[u] + setup)) {
        return fail_infeasible();
      }
    }
  }

  // Relaxes all outgoing edges of an active popped node `u`.
  const int* const po_start = prec_out_start_.data();
  const int* const po_to = prec_out_to_.data();
  const int* const mn_p = node_mach_next_.data();
  auto relax_outgoing = [&](int u) -> bool {
    if (!act_p[u]) return true;
    const int64_t dur_u = dur_p[u];
    if (fast_unit_graph) {
      const int64_t comp_u = get_start(u) + dur_u;
      const int oe = po_start[u + 1];
      for (int ei = po_start[u]; ei < oe; ++ei) {
        const int v = po_to[ei];
        if (!act_p[v] || comp_u <= get_start(v)) continue;
        if (comp_u > lst_p[v]) return false;
        if (!use_topo_heap) {
          if (!relax_edge(u, v, dur_u)) return false;
          continue;
        }
        set_trial(v, comp_u, u);
        push_node(v);
      }
      const int mv = mn_p[u];
      if (mv >= 0) {
        if (act_p[mv] && comp_u > get_start(mv)) {
          if (comp_u > lst_p[mv]) return false;
          if (!use_topo_heap) {
            if (!relax_edge(u, mv, dur_u)) return false;
          } else {
            set_trial(mv, comp_u, u);
            push_node(mv);
          }
        }
      } else if (mv == -2) {
        for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1];
             ++si) {
          const int s = node_slots_[si];
          if (!slot_in_seq_[s]) continue;
          const int ns = slot_next_[s];
          if (ns >= 0) {
            if (!relax_edge(u, slot_node_[ns], dur_u)) return false;
          }
        }
      }
      return true;
    }
    for (int ei = po_start[u]; ei < po_start[u + 1]; ++ei) {
      const DagPrecedenceEdge& e = prec_out_edges_[ei];
      const int64_t w = (e.from_start ? 0 : dur_u) + e.min_delay;
      if (!relax_edge(u, e.to, w)) return false;
    }
    const int us = node_active_slot_[u];
    if (us >= 0) {
      const int ns = slot_next_[us];
      if (ns >= 0) {
        const int v = slot_node_[ns];
        const int64_t w =
            dur_u + (any_machine_has_setup_ ? SetupTime(us, ns) : 0);
        if (!relax_edge(u, v, w)) return false;
      }
    } else if (us == -2) {
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s]) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          const int64_t w =
              dur_u + (any_machine_has_setup_ ? SetupTime(s, ns) : 0);
          if (!relax_edge(u, v, w)) return false;
        }
      }
    }
    return true;
  };

  // --- Phase 2: 3-Tier Topological Propagation / SLF Fallback ---
  if (use_bitset) {
    if (!use_virt_key) {
      for (int w = min_main_w; w <= max_main_w; ++w) {
        while (pending_main_[w] != 0) {
          const int b = std::countr_zero(pending_main_[w]);
          pending_main_[w] &= pending_main_[w] - 1;
          if (!relax_outgoing(ord_to_node_[(w << 6) | b])) {
            return fail_infeasible();
          }
        }
      }
    } else {
      const int w_anchor = virt_anchor_ord >> 6;
      const int bit_anchor = virt_anchor_ord & 63;
      const uint64_t low_mask = (bit_anchor == 63)
                                    ? ~uint64_t{0}
                                    : ((uint64_t{1} << (bit_anchor + 1)) - 1);
      // Pass A: nodes not in F with ord <= virt_anchor_ord.
      for (int w = min_main_w; w < w_anchor && w <= max_main_w; ++w) {
        while (pending_main_[w] != 0) {
          const int b = std::countr_zero(pending_main_[w]);
          pending_main_[w] &= pending_main_[w] - 1;
          if (!relax_outgoing(ord_to_node_[(w << 6) | b])) {
            return fail_infeasible();
          }
        }
      }
      if (min_main_w <= w_anchor && w_anchor <= max_main_w) {
        while (const uint64_t m = pending_main_[w_anchor] & low_mask) {
          const int b = std::countr_zero(m);
          pending_main_[w_anchor] &= ~(uint64_t{1} << b);
          if (!relax_outgoing(ord_to_node_[(w_anchor << 6) | b])) {
            return fail_infeasible();
          }
        }
      }
      // Pass B: nodes in F (all have virt_min_ord <= ord < virt_anchor_ord).
      const int w_f_start = std::max(virt_min_ord >> 6, min_f_w);
      const int w_f_end = std::min(w_anchor, max_f_w);
      for (int w = w_f_start; w <= w_f_end; ++w) {
        while (pending_f_[w] != 0) {
          const int b = std::countr_zero(pending_f_[w]);
          pending_f_[w] &= pending_f_[w] - 1;
          if (!relax_outgoing(ord_to_node_[(w << 6) | b])) {
            return fail_infeasible();
          }
        }
      }
      // Pass C: nodes not in F with ord > virt_anchor_ord.
      for (int w = w_anchor; w <= max_main_w; ++w) {
        while (pending_main_[w] != 0) {
          const int b = std::countr_zero(pending_main_[w]);
          pending_main_[w] &= pending_main_[w] - 1;
          if (!relax_outgoing(ord_to_node_[(w << 6) | b])) {
            return fail_infeasible();
          }
        }
      }
    }
  } else if (use_topo_heap) {
    while (!ord_heap_.empty()) {
      std::pop_heap(ord_heap_.begin(), ord_heap_.end(), heap_cmp);
      const int u = ord_heap_.back().second;
      ord_heap_.pop_back();
      if (!relax_outgoing(u)) return {.feasible = false};
    }
  } else {
    while (dq_head != dq_tail) {
      const int u = deque_buf_[dq_head];
      dq_head = (dq_head + 1) & dq_mask;
      in_queue_stamp_[u] = 0;
      if (!relax_outgoing(u)) return {.feasible = false};
    }
  }

  // --- Phase 3: Exact Incremental Objective Evaluation ---
  if (fast_group_only_trial) {
    for (const int u : touched_nodes_) {
      for (int gi = node_groups_start_[u]; gi < node_groups_start_[u + 1];
           ++gi) {
        const int g = node_groups_[gi];
        if (group_seen_stamp_[g] != epoch_) {
          group_seen_stamp_[g] = epoch_;
          touched_groups_.push_back(g);
        }
      }
    }
    int64_t group_delta = 0;
    for (const int g : touched_groups_) {
      const int64_t new_gv = EvalGroupValue(g, /*use_trial=*/true);
      group_delta += obj_groups_[g].weight * (new_gv - group_val_[g]);
    }
    return {
        .feasible = true,
        .objective = committed_group_obj_ + group_delta,
        .makespan = committed_makespan_,
        .damaged_nodes = trial_touch_count,
    };
  }

  auto get_old_spec = [&](int u) -> const DagNodeSpec& {
    for (const UndoNode& un : undo_nodes_) {
      if (un.node == u) return un.spec;
    }
    return nodes_[u];
  };

  int64_t linear_delta = 0;
  int64_t max_touched_end = 0;
  bool any_critical_dropped = false;

  for (const int u : touched_nodes_) {
    const DagNodeSpec& old_s = get_old_spec(u);
    const DagNodeSpec& new_s = nodes_[u];
    const int64_t old_st = start_[u];
    const int64_t new_st = get_start(u);

    if (old_s.active) {
      linear_delta -= old_s.start_cost * old_st + old_s.fixed_cost;
      if (old_st + old_s.dur == committed_makespan_) {
        if (!new_s.active || new_st + new_s.dur < committed_makespan_) {
          any_critical_dropped = true;
        }
      }
    }
    if (new_s.active) {
      linear_delta += new_s.start_cost * new_st + new_s.fixed_cost;
      max_touched_end = std::max(max_touched_end, new_st + new_s.dur);
    }

    for (int gi = node_groups_start_[u]; gi < node_groups_start_[u + 1]; ++gi) {
      const int g = node_groups_[gi];
      if (group_seen_stamp_[g] != epoch_) {
        group_seen_stamp_[g] = epoch_;
        touched_groups_.push_back(g);
      }
    }
  }

  int64_t new_makespan = committed_makespan_;
  if (!any_critical_dropped) {
    new_makespan = std::max(committed_makespan_, max_touched_end);
  } else {
    new_makespan = 0;
    const std::vector<int>& sinks =
        all_active_trial ? fast_sink_nodes_ : sink_nodes_;
    for (const int u : sinks) {
      if (!nodes_[u].active) continue;
      new_makespan = std::max(new_makespan, get_start(u) + nodes_[u].dur);
    }
  }

  int64_t group_delta = 0;
  for (const int g : touched_groups_) {
    const int64_t new_gv = EvalGroupValue(g, /*use_trial=*/true);
    group_delta += obj_groups_[g].weight * (new_gv - group_val_[g]);
  }

  const int64_t new_obj =
      (minimize_makespan_ ? makespan_weight_ * new_makespan : 0) +
      (committed_linear_obj_ + linear_delta) +
      (committed_group_obj_ + group_delta);

  return {
      .feasible = true,
      .objective = new_obj,
      .makespan = new_makespan,
      .damaged_nodes = static_cast<int>(touched_nodes_.size()),
  };
}

DagTrialResult IncrementalTemporalDag::EvaluatePatch(const DagPatch& patch) {
  ApplyPatchReversible(patch);
  const DagTrialResult res =
      RunIncrementalBftOnAppliedPatch(patch, /*is_trial=*/true);
  RestorePatch();
  return res;
}

bool IncrementalTemporalDag::CommitPatch(const DagPatch& patch) {
  ApplyPatchReversible(patch);
  const DagTrialResult res =
      RunIncrementalBftOnAppliedPatch(patch, /*is_trial=*/false);
  if (!res.feasible) {
    RestorePatch();
    return false;
  }

  // Persist Pearce-Kelly topological rank updates.
  if (last_trial_used_topo_) {
    for (const int u : ord_touched_) {
      const int r = trial_ord_[u];
      ord_[u] = r;
      ord_to_node_[r] = u;
    }
  } else {
    has_topo_ord_ = false;
  }
  for (int i = 0; i < patch.num_node_edits; ++i) {
    const int u = patch.node_edits[i].node;
    if (nodes_[u].active && nodes_[u].dur <= 0) {
      all_strictly_pos_edges_ = false;
    }
  }

  // Permanently commit trial starts and O(1) support-tree parent updates.
  for (const int u : touched_nodes_) {
    if (nodes_[u].active) {
      if (trial_stamp_[u] == epoch_) {
        start_[u] = trial_start_[u];
        SetCommittedParent(u, trial_parent_[u]);
      }
    } else {
      start_[u] = nodes_[u].est;
      SetCommittedParent(u, -1);
      all_nodes_active_ = false;
    }
  }
  if (!all_nodes_active_ && patch.num_node_edits > 0) {
    bool all_act = true;
    for (int u = 0; u < num_nodes_; ++u) {
      if (!nodes_[u].active) {
        all_act = false;
        break;
      }
    }
    all_nodes_active_ = all_act;
  }

  // Update committed objective components.
  committed_makespan_ = res.makespan;
  for (const int g : touched_groups_) {
    const int64_t new_gv = EvalGroupValue(g, /*use_trial=*/false);
    committed_group_obj_ += obj_groups_[g].weight * (new_gv - group_val_[g]);
    group_val_[g] = new_gv;
  }
  committed_linear_obj_ =
      res.objective -
      (minimize_makespan_ ? makespan_weight_ * committed_makespan_ : 0) -
      committed_group_obj_;
  committed_obj_ = res.objective;
  return true;
}

bool IncrementalTemporalDag::TightenNodeBounds(int u, int64_t new_est,
                                               int64_t new_lst) {
  DCHECK_GE(u, 0);
  DCHECK_LT(u, num_nodes_);
  const int64_t clamped_est = std::max(nodes_[u].est, new_est);
  const int64_t clamped_lst = std::min(nodes_[u].lst, new_lst);
  if (clamped_est > clamped_lst) return false;
  if (clamped_est == nodes_[u].est && clamped_lst == nodes_[u].lst) return true;
  DagPatch patch;
  patch.AddNodeEdit({.node = u,
                     .active = nodes_[u].active,
                     .dur = nodes_[u].dur,
                     .est = clamped_est,
                     .lst = clamped_lst,
                     .fixed_cost = nodes_[u].fixed_cost});
  return CommitPatch(patch);
}

int64_t IncrementalTemporalDag::ComputeJobHead(int u) const {
  DCHECK_GE(u, 0);
  DCHECK_LT(u, num_nodes_);
  int64_t h = nodes_[u].est;
  for (int ei = prec_in_start_[u]; ei < prec_in_start_[u + 1]; ++ei) {
    const DagPrecedenceEdge& e = prec_in_edges_[ei];
    if (!nodes_[e.from].active) continue;
    const int64_t cand =
        start_[e.from] + (e.from_start ? 0 : nodes_[e.from].dur) + e.min_delay;
    if (cand > h) h = cand;
  }
  return h;
}

void IncrementalTemporalDag::ComputeJobHeads(
    std::vector<int64_t>* job_heads_out) const {
  job_heads_out->resize(num_nodes_);
  int64_t* const jhp = job_heads_out->data();
  const int64_t* const est_p = node_est_.data();
  const int64_t* const dur_p = node_dur_.data();
  const int64_t* const st_p = start_.data();
  const int* const pi_start = prec_in_start_.data();
  if (all_zero_delay_ && all_nodes_active_) {
    const int* const pi_from = prec_in_from_.data();
    for (int u = 0; u < num_nodes_; ++u) {
      int64_t h = est_p[u];
      const int ie = pi_start[u + 1];
      for (int ei = pi_start[u]; ei < ie; ++ei) {
        const int p = pi_from[ei];
        const int64_t cand = st_p[p] + dur_p[p];
        if (cand > h) h = cand;
      }
      jhp[u] = h;
    }
    return;
  }
  const uint8_t* const act_p = node_active_.data();
  for (int u = 0; u < num_nodes_; ++u) {
    int64_t h = est_p[u];
    const int ie = pi_start[u + 1];
    for (int ei = pi_start[u]; ei < ie; ++ei) {
      const DagPrecedenceEdge& e = prec_in_edges_[ei];
      if (!act_p[e.from]) continue;
      const int64_t cand =
          st_p[e.from] + (e.from_start ? 0 : dur_p[e.from]) + e.min_delay;
      if (cand > h) h = cand;
    }
    jhp[u] = h;
  }
}

int64_t IncrementalTemporalDag::EstimateMachineShiftMakespanFast(
    int slot, int after_slot, bool is_forward,
    absl::Span<const int64_t> job_heads, absl::Span<const int64_t> job_tails,
    absl::Span<const int64_t> tails, int64_t prune_threshold) const {
  DCHECK_GE(slot, 0);
  DCHECK_LT(slot, num_slots_);
  DCHECK(slot_in_seq_[slot]);
  DCHECK(!mach_has_setup_[slot_machine_[slot]]);
  const int moved_u = slot_node_[slot];
  const int64_t* const dur_p = node_dur_.data();
  const int64_t* const lst_p = node_lst_.data();
  const int64_t* const st_p = start_.data();
  const int64_t* const jh_p = job_heads.data();
  const int64_t* const jt_p = job_tails.data();
  const int64_t* const t_p = tails.data();
  const int* const snode_p = slot_node_.data();
  const int* const snext_p = slot_next_.data();
  const int* const sprev_p = slot_prev_.data();

  // O(1) job-level lower bound prune.
  if (jh_p[moved_u] + dur_p[moved_u] + jt_p[moved_u] > prune_threshold) {
    return kint64max;
  }

  // Collect displaced segment nodes directly in their new machine order.
  scratch_mach_slots_.clear();
  int before_slot = -1;
  int after_seg_slot = -1;
  if (is_forward) {
    for (int cur = snext_p[slot]; cur >= 0; cur = snext_p[cur]) {
      scratch_mach_slots_.push_back(snode_p[cur]);
      if (cur == after_slot) break;
    }
    scratch_mach_slots_.push_back(moved_u);
    before_slot = sprev_p[slot];
    after_seg_slot = snext_p[after_slot];
  } else {
    scratch_mach_slots_.push_back(moved_u);
    const int start_cur = (after_slot >= 0) ? snext_p[after_slot]
                                            : mach_head_[slot_machine_[slot]];
    for (int cur = start_cur; cur >= 0 && cur != slot; cur = snext_p[cur]) {
      scratch_mach_slots_.push_back(snode_p[cur]);
    }
    before_slot = after_slot;
    after_seg_slot = snext_p[slot];
  }

  const int seg_len = static_cast<int>(scratch_mach_slots_.size());
  if (seg_len <= 1) return kint64max;

  const int* const seg_nodes = scratch_mach_slots_.data();
  scratch_seg_heads_.resize(seg_len);
  int64_t* const seg_heads = scratch_seg_heads_.data();

  // Forward pass computing new heads with early threshold pruning.
  int64_t head = kint64min;
  if (before_slot >= 0) {
    const int b = snode_p[before_slot];
    head = st_p[b] + dur_p[b];
  }
  for (int i = 0; i < seg_len; ++i) {
    const int u = seg_nodes[i];
    if (jh_p[u] > head) head = jh_p[u];
    if (head > lst_p[u]) return kint64max;
    seg_heads[i] = head;
    const int64_t d = dur_p[u];
    if (head + d + jt_p[u] > prune_threshold) return kint64max;
    head += d;
  }

  // Backward pass fused with makespan max and early threshold pruning.
  int64_t tail = 0;
  if (after_seg_slot >= 0) {
    const int v = snode_p[after_seg_slot];
    tail = dur_p[v] + t_p[v];
  }
  int64_t est_mk = 0;
  for (int i = seg_len - 1; i >= 0; --i) {
    const int u = seg_nodes[i];
    if (jt_p[u] > tail) tail = jt_p[u];
    const int64_t d = dur_p[u];
    const int64_t path = seg_heads[i] + d + tail;
    if (path > prune_threshold) return kint64max;
    if (path > est_mk) est_mk = path;
    tail += d;
  }
  return est_mk;
}

int64_t IncrementalTemporalDag::EstimateMachineShiftMakespan(
    int slot, int after_slot, absl::Span<const int64_t> tails) const {
  DCHECK_GE(slot, 0);
  DCHECK_LT(slot, num_slots_);
  DCHECK(slot_in_seq_[slot]);
  DCHECK_EQ(static_cast<int>(tails.size()), num_nodes_);
  if (after_slot == slot || after_slot == slot_prev_[slot]) return kint64max;

  const int m = slot_machine_[slot];
  DCHECK(after_slot == -1 ||
         (slot_machine_[after_slot] == m && slot_in_seq_[after_slot]));

  // Collect the displaced segment in its NEW machine order into
  // `scratch_mach_slots_`, along with `before_slot` and `after_seg_slot`.
  scratch_mach_slots_.clear();
  int before_slot = -1;
  int after_seg_slot = -1;

  // Check if `after_slot` lies after `slot` (forward shift).
  bool is_forward = false;
  if (after_slot >= 0) {
    for (int cur = slot_next_[slot]; cur >= 0; cur = slot_next_[cur]) {
      scratch_mach_slots_.push_back(cur);
      if (cur == after_slot) {
        is_forward = true;
        break;
      }
    }
  }
  if (is_forward) {
    scratch_mach_slots_.push_back(slot);
    before_slot = slot_prev_[slot];
    after_seg_slot = slot_next_[after_slot];
  } else {
    // Backward shift: `slot` moves right after `after_slot` (or to head).
    scratch_mach_slots_.clear();
    scratch_mach_slots_.push_back(slot);
    const int start_cur =
        (after_slot >= 0) ? slot_next_[after_slot] : mach_head_[m];
    for (int cur = start_cur; cur >= 0 && cur != slot; cur = slot_next_[cur]) {
      scratch_mach_slots_.push_back(cur);
    }
    before_slot = after_slot;
    after_seg_slot = slot_next_[slot];
  }

  const int seg_len = static_cast<int>(scratch_mach_slots_.size());
  if (seg_len <= 1) return kint64max;

  // Helper: earliest start of `u` ignoring machine `m`.
  auto non_machine_head = [&](int u) -> int64_t {
    int64_t h = ComputeJobHead(u);
    if (node_active_count_[u] > 1) {
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s] || slot_machine_[s] == m) continue;
        const int ps = slot_prev_[s];
        if (ps >= 0) {
          const int p = slot_node_[ps];
          const int64_t cand = start_[p] + node_dur_[p] + SetupTime(ps, s);
          if (cand > h) h = cand;
        } else if (mach_has_setup_[slot_machine_[s]]) {
          h = std::max(h, InitSetupEst(s));
        }
      }
    }
    return h;
  };

  // Helper: tail of `u` ignoring machine `m`.
  auto non_machine_tail = [&](int u) -> int64_t {
    const int64_t dur_u = node_dur_[u];
    int64_t t = 0;
    for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
      const DagPrecedenceEdge& e = prec_out_edges_[ei];
      if (!node_active_[e.to]) continue;
      const int64_t cand = e.min_delay - (e.from_start ? dur_u : 0) +
                           node_dur_[e.to] + tails[e.to];
      if (cand > t) t = cand;
    }
    if (node_active_count_[u] > 1) {
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s] || slot_machine_[s] == m) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          const int64_t cand = SetupTime(s, ns) + node_dur_[v] + tails[v];
          if (cand > t) t = cand;
        }
      }
    }
    return t;
  };

  // Forward pass computing Balas-Vazacopoulos new heads along the segment.
  scratch_seg_heads_.resize(seg_len);
  int64_t* const seg_heads = scratch_seg_heads_.data();
  for (int i = 0; i < seg_len; ++i) {
    const int cur_s = scratch_mach_slots_[i];
    const int u = slot_node_[cur_s];
    int64_t h = non_machine_head(u);
    if (i == 0) {
      if (before_slot >= 0) {
        const int b = slot_node_[before_slot];
        h = std::max(h,
                     start_[b] + node_dur_[b] + SetupTime(before_slot, cur_s));
      } else if (mach_has_setup_[m]) {
        h = std::max(h, InitSetupEst(cur_s));
      }
    } else {
      const int prev_s = scratch_mach_slots_[i - 1];
      const int p = slot_node_[prev_s];
      h = std::max(h,
                   seg_heads[i - 1] + node_dur_[p] + SetupTime(prev_s, cur_s));
    }
    if (h > node_lst_[u]) return kint64max;
    seg_heads[i] = h;
  }

  // Backward pass computing exact BV new tails and lower-bound makespan.
  int64_t est_mk = 0;
  int64_t next_tail = 0;
  for (int i = seg_len - 1; i >= 0; --i) {
    const int cur_s = scratch_mach_slots_[i];
    const int u = slot_node_[cur_s];
    int64_t t = non_machine_tail(u);
    if (i == seg_len - 1) {
      if (after_seg_slot >= 0) {
        const int v = slot_node_[after_seg_slot];
        t = std::max(
            t, SetupTime(cur_s, after_seg_slot) + node_dur_[v] + tails[v]);
      }
    } else {
      const int next_s = scratch_mach_slots_[i + 1];
      const int v = slot_node_[next_s];
      t = std::max(t, SetupTime(cur_s, next_s) + node_dur_[v] + next_tail);
    }
    next_tail = t;
    est_mk = std::max(est_mk, seg_heads[i] + node_dur_[u] + t);
  }
  return est_mk;
}

BestMachineInsertion IncrementalTemporalDag::FindBestMachineInsertion(
    int slot, int64_t new_dur, int64_t new_est, int64_t r_job, int64_t q_job,
    absl::Span<const int64_t> tails) const {
  DCHECK_GE(slot, 0);
  DCHECK_LT(slot, num_slots_);
  DCHECK(!slot_in_seq_[slot]);
  DCHECK_EQ(static_cast<int>(tails.size()), num_nodes_);

  const int u = slot_node_[slot];
  const int m = slot_machine_[slot];
  const int64_t base_r = std::max(r_job, new_est);

  scratch_mach_slots_.clear();
  for (int cur = mach_head_[m]; cur >= 0; cur = slot_next_[cur]) {
    scratch_mach_slots_.push_back(cur);
  }
  const int k = static_cast<int>(scratch_mach_slots_.size());
  if (k == 0) {
    const int64_t st =
        mach_has_setup_[m] ? std::max(base_r, InitSetupEst(slot)) : base_r;
    if (st > node_lst_[u]) return {.found = false};
    return {.found = true,
            .after_slot = -1,
            .estimated_makespan = st + new_dur + q_job};
  }

  // Mastrolilli-Gambardella Theorem 1 feasible window on zero-setup machines:
  //   - R[i] = start[v_i] + dur[v_i] is non-decreasing with i.
  //     Every ancestor of u has R[i] <= base_r, so `low` = first i with
  //     R[i] > base_r is strictly after all ancestors.
  //   - Q[i] = dur[v_i] + tails[v_i] is non-increasing with i.
  //     Every descendant of u has Q[i] <= q_job, so `high` = first i with
  //     Q[i] <= q_job is at or before all descendants.
  auto slot_r = [&](int idx) -> int64_t {
    const int v = slot_node_[scratch_mach_slots_[idx]];
    return start_[v] + node_dur_[v];
  };
  auto slot_q = [&](int idx) -> int64_t {
    const int v = slot_node_[scratch_mach_slots_[idx]];
    return node_dur_[v] + tails[v];
  };

  int low = 0;
  int high = k;
  if (!mach_has_setup_[m]) {
    // Binary search for `low` using conjunctive `r_job` (not `new_est`) so
    // larger mode release dates `new_est > start[u]` cannot push `low` past a
    // job descendant while still staying strictly after all ancestors.
    const bool zero_dur = (new_dur == 0);
    int lo = 0;
    int hi = k;
    while (lo < hi) {
      const int mid = lo + ((hi - lo) >> 1);
      const int64_t rm = slot_r(mid);
      if (zero_dur ? (rm < r_job) : (rm <= r_job)) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    low = lo;

    // Binary search for `high` (first idx where Q[idx] <= q_job).
    lo = 0;
    hi = k;
    while (lo < hi) {
      const int mid = lo + ((hi - lo) >> 1);
      if (slot_q(mid) > q_job) {
        lo = mid + 1;
      } else {
        hi = mid;
      }
    }
    high = lo;
    // When `low > high`, every index `j` in `[high, low]` achieves the exact
    // lower bound `base_r + new_dur + q_job`, and `j = low` is strictly after
    // every node with `R[i] <= r_job` (so after all ancestors in both LS and
    // topological constructive insertion).
    if (low > high) high = low;
  }

  BestMachineInsertion best;
  const bool has_setup = mach_has_setup_[m] != 0;
  for (int j = low; j <= high; ++j) {
    int64_t head = base_r;
    if (j > 0) {
      const int prev_s = scratch_mach_slots_[j - 1];
      const int p = slot_node_[prev_s];
      head = std::max(head, start_[p] + node_dur_[p] +
                                (has_setup ? SetupTime(prev_s, slot) : 0));
    } else if (has_setup) {
      head = std::max(head, InitSetupEst(slot));
    }
    if (head > node_lst_[u]) continue;

    int64_t tail = q_job;
    if (j < k) {
      const int next_s = scratch_mach_slots_[j];
      const int v = slot_node_[next_s];
      tail = std::max(tail, (has_setup ? SetupTime(slot, next_s) : 0) +
                                node_dur_[v] + tails[v]);
    }
    const int64_t mk = head + new_dur + tail;
    if (!best.found || mk < best.estimated_makespan) {
      best.found = true;
      best.after_slot = (j == 0) ? -1 : scratch_mach_slots_[j - 1];
      best.estimated_makespan = mk;
    }
  }
  return best;
}

void IncrementalTemporalDag::ComputeTopologicalOrder(
    std::vector<int>* topo_out) const {
  topo_out->clear();
  if (num_nodes_ == 0) return;
  if (static_cast<int>(topo_out->capacity()) < num_nodes_) {
    topo_out->reserve(num_nodes_);
  }
  if (has_topo_ord_) {
    if (all_nodes_active_) {
      topo_out->assign(ord_to_node_.begin(), ord_to_node_.end());
    } else {
      for (int r = 0; r < num_nodes_; ++r) {
        const int u = ord_to_node_[r];
        if (nodes_[u].active) topo_out->push_back(u);
      }
    }
    return;
  }
  scratch_in_deg_.assign(num_nodes_, 0);
  for (int u = 0; u < num_nodes_; ++u) {
    if (!nodes_[u].active) continue;
    for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
      const int v = prec_out_edges_[ei].to;
      if (nodes_[v].active) ++scratch_in_deg_[v];
    }
    for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
      const int s = node_slots_[si];
      if (!slot_in_seq_[s]) continue;
      const int ns = slot_next_[s];
      if (ns >= 0 && nodes_[slot_node_[ns]].active) {
        ++scratch_in_deg_[slot_node_[ns]];
      }
    }
  }
  for (int u = 0; u < num_nodes_; ++u) {
    if (nodes_[u].active && scratch_in_deg_[u] == 0) topo_out->push_back(u);
  }
  for (size_t head = 0; head < topo_out->size(); ++head) {
    const int u = (*topo_out)[head];
    for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
      const int v = prec_out_edges_[ei].to;
      if (nodes_[v].active && --scratch_in_deg_[v] == 0) topo_out->push_back(v);
    }
    for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
      const int s = node_slots_[si];
      if (!slot_in_seq_[s]) continue;
      const int ns = slot_next_[s];
      if (ns >= 0) {
        const int v = slot_node_[ns];
        if (nodes_[v].active && --scratch_in_deg_[v] == 0) {
          topo_out->push_back(v);
        }
      }
    }
  }
}

void IncrementalTemporalDag::ComputeTailsAndCritical(
    std::vector<int64_t>* q_out, std::vector<uint8_t>* is_crit_out,
    std::vector<int64_t>* q_job_out, std::vector<int>* topo_out) const {
  if (num_nodes_ == 0) {
    q_out->clear();
    if (is_crit_out != nullptr) is_crit_out->clear();
    if (q_job_out != nullptr) q_job_out->clear();
    if (topo_out != nullptr) topo_out->clear();
    return;
  }

  const bool fast_all_active = has_topo_ord_ && all_nodes_active_;
  if (fast_all_active) {
    q_out->resize(num_nodes_);
    if (q_job_out != nullptr) q_job_out->resize(num_nodes_);
    if (is_crit_out != nullptr) is_crit_out->resize(num_nodes_);
    if (topo_out != nullptr) {
      topo_out->assign(ord_to_node_.begin(), ord_to_node_.end());
    }
  } else {
    q_out->assign(num_nodes_, 0);
    if (is_crit_out != nullptr) is_crit_out->assign(num_nodes_, 0);
    if (q_job_out != nullptr) q_job_out->assign(num_nodes_, 0);
    std::vector<int>* const topo_ptr =
        (topo_out != nullptr) ? topo_out : &scratch_topo_;
    ComputeTopologicalOrder(topo_ptr);
  }
  const std::vector<int>& topo =
      fast_all_active ? ord_to_node_
                      : *(topo_out != nullptr ? topo_out : &scratch_topo_);

  const int* const po_start = prec_out_start_.data();
  const int* const po_to = prec_out_to_.data();
  const int* const mn_p = node_mach_next_.data();
  const int64_t* const dur_p = node_dur_.data();
  const uint8_t* const act_p = node_active_.data();
  int64_t* const qp = q_out->data();
  int64_t* const qjp = (q_job_out != nullptr) ? q_job_out->data() : nullptr;
  uint8_t* const cp = (is_crit_out != nullptr) ? is_crit_out->data() : nullptr;

  if (all_zero_delay_ && !any_machine_has_setup_ && all_nodes_active_) {
    for (int i = static_cast<int>(topo.size()) - 1; i >= 0; --i) {
      const int u = topo[i];
      int64_t q_j = 0;
      const int oe = po_start[u + 1];
      for (int ei = po_start[u]; ei < oe; ++ei) {
        const int v = po_to[ei];
        const int64_t cand = dur_p[v] + qp[v];
        if (cand > q_j) q_j = cand;
      }
      int64_t q = q_j;
      const int mv = mn_p[u];
      if (mv >= 0) {
        const int64_t cand = dur_p[mv] + qp[mv];
        if (cand > q) q = cand;
      } else if (mv == -2) {
        for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1];
             ++si) {
          const int s = node_slots_[si];
          if (!slot_in_seq_[s]) continue;
          const int ns = slot_next_[s];
          if (ns >= 0) {
            const int v = slot_node_[ns];
            const int64_t cand = dur_p[v] + qp[v];
            if (cand > q) q = cand;
          }
        }
      }
      if (qjp != nullptr) qjp[u] = q_j;
      qp[u] = q;
      if (cp != nullptr) {
        cp[u] = (start_[u] + dur_p[u] + q >= committed_makespan_) ? 1 : 0;
      }
    }
    return;
  }

  for (int i = static_cast<int>(topo.size()) - 1; i >= 0; --i) {
    const int u = topo[i];
    const int64_t dur_u = dur_p[u];
    int64_t q_j = 0;
    for (int ei = po_start[u]; ei < po_start[u + 1]; ++ei) {
      const DagPrecedenceEdge& e = prec_out_edges_[ei];
      if (!act_p[e.to]) continue;
      const int64_t cand =
          e.min_delay - (e.from_start ? dur_u : 0) + dur_p[e.to] + qp[e.to];
      if (cand > q_j) q_j = cand;
    }
    int64_t q = q_j;
    const int us = node_active_slot_[u];
    if (us >= 0) {
      const int ns = slot_next_[us];
      if (ns >= 0) {
        const int v = slot_node_[ns];
        if (act_p[v]) {
          const int64_t setup = any_machine_has_setup_ ? SetupTime(us, ns) : 0;
          const int64_t cand = setup + dur_p[v] + qp[v];
          if (cand > q) q = cand;
        }
      }
    } else if (us == -2) {
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s]) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          if (!act_p[v]) continue;
          const int64_t setup = any_machine_has_setup_ ? SetupTime(s, ns) : 0;
          const int64_t cand = setup + dur_p[v] + qp[v];
          if (cand > q) q = cand;
        }
      }
    }
    if (qjp != nullptr) qjp[u] = q_j;
    qp[u] = q;
    if (cp != nullptr) {
      cp[u] = (start_[u] + dur_u + q >= committed_makespan_) ? 1 : 0;
    }
  }
}

bool IncrementalTemporalDag::MakeShiftPatch(int slot, int after_slot,
                                            DagPatch* patch) const {
  if (slot < 0 || slot >= num_slots_ || !slot_in_seq_[slot]) return false;
  if (after_slot == slot) return false;
  if (after_slot >= 0) {
    if (after_slot >= num_slots_ || !slot_in_seq_[after_slot] ||
        slot_machine_[after_slot] != slot_machine_[slot]) {
      return false;
    }
  }
  if (slot_prev_[slot] == after_slot) return false;
  patch->Clear();
  patch->AddRemove(slot);
  patch->AddInsert(slot, after_slot);
  return true;
}

bool IncrementalTemporalDag::MakeSwapPatch(int slot_a, int slot_b,
                                           DagPatch* patch) const {
  if (slot_a < 0 || slot_a >= num_slots_ || !slot_in_seq_[slot_a]) return false;
  if (slot_b < 0 || slot_b >= num_slots_ || !slot_in_seq_[slot_b]) return false;
  if (slot_a == slot_b || slot_machine_[slot_a] != slot_machine_[slot_b]) {
    return false;
  }
  patch->Clear();
  if (slot_next_[slot_a] == slot_b) {
    patch->AddRemove(slot_a);
    patch->AddInsert(slot_a, slot_b);
    return true;
  }
  if (slot_next_[slot_b] == slot_a) {
    patch->AddRemove(slot_b);
    patch->AddInsert(slot_b, slot_a);
    return true;
  }
  const int prev_a = slot_prev_[slot_a];
  const int prev_b = slot_prev_[slot_b];
  patch->AddRemove(slot_a);
  patch->AddRemove(slot_b);
  patch->AddInsert(slot_b, prev_a);
  patch->AddInsert(slot_a, prev_b);
  return true;
}

std::string IncrementalTemporalDag::VerifyAgainstFullBellmanFord() const {
  std::vector<int64_t> ref_start(num_nodes_, 0);
  for (int u = 0; u < num_nodes_; ++u) {
    ref_start[u] = nodes_[u].active ? EffectiveEst(u) : nodes_[u].est;
    if (nodes_[u].active && ref_start[u] > nodes_[u].lst) {
      return absl::StrCat("Initial deadline violation at node ", u);
    }
  }

  for (int iter = 0; iter <= num_nodes_; ++iter) {
    bool changed = false;
    for (int u = 0; u < num_nodes_; ++u) {
      if (!nodes_[u].active) continue;
      for (int ei = prec_out_start_[u]; ei < prec_out_start_[u + 1]; ++ei) {
        const DagPrecedenceEdge& e = prec_out_edges_[ei];
        if (!nodes_[e.to].active) continue;
        const int64_t cand =
            ref_start[u] + (e.from_start ? 0 : nodes_[u].dur) + e.min_delay;
        if (cand > ref_start[e.to]) {
          ref_start[e.to] = cand;
          changed = true;
        }
      }
      for (int si = node_slots_start_[u]; si < node_slots_start_[u + 1]; ++si) {
        const int s = node_slots_[si];
        if (!slot_in_seq_[s]) continue;
        const int ns = slot_next_[s];
        if (ns >= 0) {
          const int v = slot_node_[ns];
          if (!nodes_[v].active) continue;
          const int64_t cand = ref_start[u] + nodes_[u].dur + SetupTime(s, ns);
          if (cand > ref_start[v]) {
            ref_start[v] = cand;
            changed = true;
          }
        }
      }
    }
    if (!changed) break;
    if (iter == num_nodes_) return "Positive cycle detected in committed DAG.";
  }

  int64_t ref_mk = 0;
  int64_t ref_lin = 0;
  for (int u = 0; u < num_nodes_; ++u) {
    if (ref_start[u] != start_[u]) {
      return absl::StrCat("Start mismatch at node ", u, ": got ", start_[u],
                          " expected ", ref_start[u]);
    }
    if (!nodes_[u].active) continue;
    if (ref_start[u] > nodes_[u].lst) {
      return absl::StrCat("Deadline exceeded at node ", u);
    }
    ref_mk = std::max(ref_mk, ref_start[u] + nodes_[u].dur);
    ref_lin += nodes_[u].start_cost * ref_start[u] + nodes_[u].fixed_cost;
  }
  int64_t ref_grp = 0;
  for (int g = 0; g < static_cast<int>(obj_groups_.size()); ++g) {
    int64_t best = obj_groups_[g].min_val;
    for (const auto& entry : obj_groups_[g].entries) {
      if (!nodes_[entry.node].active) continue;
      const int64_t val =
          (entry.from_end ? (ref_start[entry.node] + nodes_[entry.node].dur)
                          : ref_start[entry.node]) +
          entry.offset;
      if (val > best) best = val;
    }
    ref_grp += obj_groups_[g].weight * best;
  }
  const int64_t ref_obj =
      (minimize_makespan_ ? makespan_weight_ * ref_mk : 0) + ref_lin + ref_grp;
  if (ref_mk != committed_makespan_) {
    return absl::StrCat("Makespan mismatch: got ", committed_makespan_,
                        " expected ", ref_mk);
  }
  if (ref_obj != committed_obj_) {
    return absl::StrCat("Objective mismatch: got ", committed_obj_,
                        " expected ", ref_obj);
  }
  return "";
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
