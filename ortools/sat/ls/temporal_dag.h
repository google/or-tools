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

#ifndef ORTOOLS_SAT_LS_TEMPORAL_DAG_H_
#define ORTOOLS_SAT_LS_TEMPORAL_DAG_H_

#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {

// Safe sentinel upper bound for start times and horizons.
constexpr int64_t kDagMaxSafeTime = int64_t{1} << 50;

// Specification of one scheduling task node inside `IncrementalTemporalDag`.
struct DagNodeSpec {
  int64_t est = 0;                // Earliest start time (release date).
  int64_t lst = kDagMaxSafeTime;  // Latest start time (deadline).
  int64_t dur = 0;                // Processing duration (>= 0).
  bool active = true;             // False for currently unscheduled optionals.
  int64_t start_cost = 0;         // Linear cost term: start_cost * start[u].
  int64_t fixed_cost = 0;         // Constant cost term active iff `active`.
};

// Static precedence edge:
//   start[to] >= (from_start ? start[from] : start[from] + dur[from]) + delay.
// Enforced whenever both `from` and `to` are active.
struct DagPrecedenceEdge {
  int from = -1;
  int to = -1;
  int64_t min_delay = 0;
  bool from_start = false;
};

// Optional sequence-dependent setup data for one disjunctive machine.
// Indexed by local machine slot index `0..machine_size-1`.
struct DagMachineSetupSpec {
  std::vector<int64_t> init_setup_est;           // Head-of-machine min start.
  std::vector<std::vector<int64_t>> setup_time;  // Extra lag after dur[a].
};

// Piecewise-max objective group (e.g., weighted tardiness, max tardiness,
// weighted completion time):
//   contribution = weight * max(min_val, max_{e active} (val(e) + e.offset))
// where `val(e) = e.from_end ? (start[e.node] + dur[e.node]) : start[e.node]`.
struct DagObjGroupSpec {
  struct Entry {
    int node = -1;
    bool from_end = true;
    int64_t offset = 0;
  };
  int64_t weight = 0;
  int64_t min_val = 0;
  std::vector<Entry> entries;
};

// Zero-allocation reversible patch describing any composable scheduling move:
//   - Shift on a machine (N5 / N6 / N7 / N8 / WT / SDST): 1 remove + 1 insert.
//   - Swap on a machine: 1-2 removes + 1-2 inserts.
//   - Alternative / FJSP NA reassignment: 1+ removes + 1 node edit + 1+
//     inserts.
//   - Optional task toggle: 1 node edit + 0..k removes or inserts.
//   - Multi-mode duration / cost change: 1 node edit.
// Operations are applied in exact order:
//   (1) all `removes` -> (2) all `node_edits` -> (3) all `inserts`.
struct DagPatch {
  static constexpr int kMaxMachineEdits = 8;
  static constexpr int kMaxNodeEdits = 4;

  struct MachineInsert {
    int slot = -1;
    // -1 => insert at machine head; >= 0 => insert right after `after_slot`.
    int after_slot = -1;
  };

  struct NodeEdit {
    int node = -1;
    bool active = true;
    int64_t dur = 0;
    int64_t est = 0;
    int64_t lst = kDagMaxSafeTime;
    int64_t fixed_cost = 0;
  };

  int num_removes = 0;
  int num_inserts = 0;
  int num_node_edits = 0;
  std::array<int, kMaxMachineEdits> removes{};
  std::array<MachineInsert, kMaxMachineEdits> inserts{};
  std::array<NodeEdit, kMaxNodeEdits> node_edits{};

  void Clear() {
    num_removes = 0;
    num_inserts = 0;
    num_node_edits = 0;
  }

  void AddRemove(int slot) { removes[num_removes++] = slot; }

  void AddInsert(int slot, int after_slot) {
    inserts[num_inserts++] = {.slot = slot, .after_slot = after_slot};
  }

  void AddNodeEdit(const NodeEdit& edit) {
    node_edits[num_node_edits++] = edit;
  }
};

// Result of evaluating a trial `DagPatch` via incremental Bellman-Ford-Tarjan.
struct DagTrialResult {
  bool feasible = false;
  int64_t objective = kint64max;
  int64_t makespan = kint64max;
  int damaged_nodes = 0;  // Number of nodes recomputed in the damaged cone.
};

// Result of scanning a disjunctive machine for the best insertion position of a
// task (used by Mastrolilli-Gambardella NA moves and NEH/Taillard insertion).
struct BestMachineInsertion {
  bool found = false;
  // -1 => insert at head of machine; >= 0 => insert right after `after_slot`.
  int after_slot = -1;
  int64_t estimated_makespan = kint64max;
};

// Zero-allocation Incremental Dynamic Scheduling Temporal DAG.
//
// Composes arbitrary scheduling primitives:
//   - Tasks (mandatory or optional, with release dates `est`, deadlines `lst`,
//     mutable durations `dur`, and linear/fixed costs),
//   - Static precedence edges (end-to-start or start-to-start with lags,
//     including negative/max-lag edges),
//   - Disjunctive (`no_overlap`) machines where each task may belong to 0, 1,
//     or multiple machines (with optional sequence-dependent setup times),
//   - Composable objectives (makespan + arbitrary weighted piecewise-max /
//     tardiness / completion-time / linear / fixed mode costs).
//
// Maintains exact cached earliest start times `start_[u]`, a dynamic
// topological ordering (`ord_`) via Pearce-Kelly (2006) whenever acyclic, and
// an acyclic support-tree parent forest (`parent_[u]` + intrusive child/sibling
// lists). Trial moves are evaluated strictly over the damaged cone using:
//   Phase 0: Pearce-Kelly dynamic topological order repair (with zero-sort
//            1-back-edge virtual-key fast path on trials).
//   Phase 1: O(|D|) support-tree disassembly to find all nodes whose cached
//            earliest start time could drop or whose support edge broke.
//   Phase 2: 3-tier propagation queue (64-bit `countr_zero` bitset queue ->
//            binary min-heap -> Bertsekas SLF deque for 0/negative cycles) with
//            O(1) deadline (`lst`) infeasibility pruning.
//   Phase 3: Incremental objective evaluation over touched nodes and groups.
// Zero heap allocations occur during `EvaluatePatch()` or `CommitPatch()`.
class IncrementalTemporalDag {
 public:
  IncrementalTemporalDag() = default;

  // Builds the static graph topology (nodes, static precedences, machine slot
  // memberships, optional setups, and composable objective). Must be followed
  // by `ResetState()` before evaluating moves.
  void Build(absl::Span<const DagNodeSpec> nodes,
             absl::Span<const DagPrecedenceEdge> precedences,
             const std::vector<std::vector<int>>& machine_nodes,
             const std::vector<DagMachineSetupSpec>& machine_setups,
             bool minimize_makespan, int64_t makespan_weight,
             absl::Span<const DagObjGroupSpec> obj_groups);

  // Installs a full initial state (per-node overrides + per-machine active
  // slot sequences) and computes exact `start_`, `parent_` tree, `ord_`, and
  // objective from scratch. Returns false if infeasible (positive cycle or
  // deadline violation).
  bool ResetState(absl::Span<const DagNodeSpec> nodes,
                  const std::vector<std::vector<int>>& machine_slot_seqs);

  // Evaluates `patch` side-effect-free on the committed DAG in O(|Damaged|).
  // Restores all temporary machine/node edits before returning.
  DagTrialResult EvaluatePatch(const DagPatch& patch);

  // Permanently commits `patch` to the DAG in O(|Damaged|).
  // Returns false (leaving state unchanged) if `patch` is infeasible.
  bool CommitPatch(const DagPatch& patch);

  // Tightens `[est, lst]` bounds on node `u` (e.g., from `SharedBoundsManager`)
  // and incrementally re-propagates. Returns false (leaving state unchanged) if
  // the current schedule violates the tightened bounds.
  bool TightenNodeBounds(int u, int64_t new_est, int64_t new_lst);

  // Computes a topological ordering of all active nodes in the committed DAG
  // (zero heap allocations when `topo_out` has sufficient capacity).
  void ComputeTopologicalOrder(std::vector<int>* topo_out) const;

  // Computes exact backward tails `q[u]` (longest path from end of `u` to any
  // active sink) and critical flags (`start[u] + dur[u] + q[u] >= makespan`)
  // on the current committed DAG. Optionally also fills conjunctive-only tails
  // `q_job_out` and the topological order `topo_out` in the same pass.
  void ComputeTailsAndCritical(std::vector<int64_t>* q_out,
                               std::vector<uint8_t>* is_crit_out,
                               std::vector<int64_t>* q_job_out = nullptr,
                               std::vector<int>* topo_out = nullptr) const;

  // Computes the conjunctive-only earliest start time `r_job[u]` from `est[u]`
  // and active static predecessors of `u`.
  int64_t ComputeJobHead(int u) const;

  // Computes `r_job[u]` for all nodes in a single O(N + E) pass (zero
  // reallocations once `job_heads_out` has size `num_nodes()`).
  void ComputeJobHeads(std::vector<int64_t>* job_heads_out) const;

  // Balas-Vazacopoulos O(k) segment makespan lower-bound estimator for shifting
  // `slot` on its current machine to immediately follow `after_slot` (-1 for
  // head). Uses exact `q` tails and `q_job` / `r_job` (or `ComputeJobHead()`
  // along the displaced segment) and handles machine setup times natively.
  // Returns `kint64max` if the move is a no-op or violates a node deadline.
  int64_t EstimateMachineShiftMakespan(int slot, int after_slot,
                                       absl::Span<const int64_t> tails) const;

  // Fast Balas-Vazacopoulos makespan lower-bound estimator for single-slot
  // zero-setup machines using precomputed `job_heads`, `job_tails`, known
  // shift direction `is_forward`, and early exit whenever the lower bound
  // strictly exceeds `prune_threshold`.
  int64_t EstimateMachineShiftMakespanFast(int slot, int after_slot,
                                           bool is_forward,
                                           absl::Span<const int64_t> job_heads,
                                           absl::Span<const int64_t> job_tails,
                                           absl::Span<const int64_t> tails,
                                           int64_t prune_threshold) const;

  // Mastrolilli-Gambardella / Taillard single-pass best insertion scanner for
  // inserting `slot` (which must belong to `machine` and NOT currently be in
  // `machine`'s sequence) with duration `new_dur`, release date `new_est`,
  // conjunctive head `r_job`, and conjunctive tail `q_job`.
  //
  // Restricts candidate positions to the cycle-free window `[L, U]` certified
  // by `ord_` (or static precedence checks when `has_topo_ord_` is false) and
  // finds the slot minimizing `max(r_job, R_{j-1}) + new_dur + max(q_job, Q_j)`
  // in O(log n_m) on zero-setup machines (using binary search over monotone R/Q
  // after collecting the window) or O(n_m) on setup machines.
  BestMachineInsertion FindBestMachineInsertion(
      int slot, int64_t new_dur, int64_t new_est, int64_t r_job, int64_t q_job,
      absl::Span<const int64_t> tails) const;

  // Convenience patch builders for common moves.
  // Shifts `slot` to immediately follow `after_slot` (-1 for head) on its
  // machine. Returns false if this is a no-op.
  bool MakeShiftPatch(int slot, int after_slot, DagPatch* patch) const;

  // Swaps two slots currently sequenced on the same machine.
  // Returns false if either slot is inactive or they are identical.
  bool MakeSwapPatch(int slot_a, int slot_b, DagPatch* patch) const;

  // Diagnostic self-check: recomputes all earliest starts and objective from
  // scratch via full Bellman-Ford and returns an empty string on exact match,
  // or a detailed mismatch message on any discrepancy.
  std::string VerifyAgainstFullBellmanFord() const;

  // --- Accessors ---
  int num_nodes() const { return num_nodes_; }
  int num_machines() const { return num_machines_; }
  int num_slots() const { return num_slots_; }

  bool is_active(int u) const { return nodes_[u].active; }
  int64_t start(int u) const { return start_[u]; }
  absl::Span<const int64_t> starts() const { return start_; }
  int64_t dur(int u) const { return nodes_[u].dur; }
  int64_t end(int u) const { return start_[u] + nodes_[u].dur; }
  int64_t est(int u) const { return nodes_[u].est; }
  int64_t lst(int u) const { return nodes_[u].lst; }
  int64_t start_cost(int u) const { return nodes_[u].start_cost; }
  int64_t fixed_cost(int u) const { return nodes_[u].fixed_cost; }
  int parent(int u) const { return parent_[u]; }
  bool has_topo_ord() const { return has_topo_ord_; }
  int ord(int u) const { return ord_[u]; }
  absl::Span<const int> ord_to_node() const { return ord_to_node_; }

  int64_t objective() const { return committed_obj_; }
  int64_t makespan() const { return committed_makespan_; }
  bool minimize_makespan() const { return minimize_makespan_; }
  int num_obj_groups() const { return static_cast<int>(obj_groups_.size()); }
  bool all_zero_delay() const { return all_zero_delay_; }
  bool any_machine_has_setup() const { return any_machine_has_setup_; }

  int slot_node(int s) const { return slot_node_[s]; }
  int slot_machine(int s) const { return slot_machine_[s]; }
  int slot_local_idx(int s) const { return slot_local_idx_[s]; }
  int slot_prev(int s) const { return slot_prev_[s]; }
  int slot_next(int s) const { return slot_next_[s]; }
  bool slot_in_seq(int s) const { return slot_in_seq_[s] != 0; }
  int machine_head(int m) const { return mach_head_[m]; }
  int machine_tail(int m) const { return mach_tail_[m]; }
  bool machine_has_setup(int m) const { return mach_has_setup_[m] != 0; }

  // Looks up slot index for `(node, machine)` (-1 if `node` is not on
  // `machine`).
  int FindSlot(int node, int machine) const;
  absl::Span<const int> NodeSlots(int node) const {
    return absl::MakeConstSpan(
        node_slots_.data() + node_slots_start_[node],
        node_slots_start_[node + 1] - node_slots_start_[node]);
  }
  absl::Span<const int> MachineAllSlots(int m) const {
    return absl::MakeConstSpan(mach_slots_.data() + mach_slots_start_[m],
                               mach_slots_start_[m + 1] - mach_slots_start_[m]);
  }

  // Returns the setup lag (excluding dur[slot_a]) between two slots on the same
  // machine.
  int64_t SetupTime(int slot_a, int slot_b) const;
  int64_t InitSetupEst(int slot) const;

  // Static precedence CSR accessors.
  int prec_out_begin(int u) const { return prec_out_start_[u]; }
  int prec_out_end(int u) const { return prec_out_start_[u + 1]; }
  const DagPrecedenceEdge& prec_out_edge(int idx) const {
    return prec_out_edges_[idx];
  }
  int prec_in_begin(int u) const { return prec_in_start_[u]; }
  int prec_in_end(int u) const { return prec_in_start_[u + 1]; }
  const DagPrecedenceEdge& prec_in_edge(int idx) const {
    return prec_in_edges_[idx];
  }

 private:
  struct UndoSlotLink {
    int slot;
    int prev;
    int next;
    uint8_t in_seq;
  };
  struct UndoMachineEnds {
    int machine;
    int head;
    int tail;
  };
  struct UndoNode {
    int node;
    DagNodeSpec spec;
  };
  struct UndoNodeActive {
    int node;
    int active_slot;
    int active_count;
    int mach_next;
    int mach_prev;
  };

  bool RunFullBft();
  int64_t EffectiveEst(int u) const;
  void SetCommittedParent(int u, int new_p);
  void BumpEpoch();
  int64_t EvalGroupValue(int g, bool use_trial) const;

  void SaveSlotUndo(int s);
  void SaveMachineUndo(int m);
  void SaveNodeActiveUndo(int u);
  void RefreshNodeMachLinks(int u);
  void UnlinkSlot(int s);
  void InsertSlotAfter(int s, int after_slot);
  void ApplyPatchReversible(const DagPatch& patch);
  void RestorePatch();

  DagTrialResult RunIncrementalBftOnAppliedPatch(const DagPatch& patch,
                                                 bool is_trial);

  int num_nodes_ = 0;
  int num_machines_ = 0;
  int num_slots_ = 0;

  // Per-node specs and hot SoA caches.
  std::vector<DagNodeSpec> nodes_;
  std::vector<int64_t> node_dur_;
  std::vector<int64_t> node_est_;
  std::vector<int64_t> node_lst_;
  std::vector<uint8_t> node_active_;
  std::vector<int64_t> start_;

  // Intrusive committed support-tree parent forest.
  std::vector<int> parent_;
  std::vector<int> first_child_;
  std::vector<int> next_sib_;
  std::vector<int> prev_sib_;

  // Static precedences in CSR (outgoing & incoming).
  std::vector<int> prec_out_start_;
  std::vector<DagPrecedenceEdge> prec_out_edges_;
  std::vector<int> prec_out_to_;
  std::vector<int> prec_in_start_;
  std::vector<DagPrecedenceEdge> prec_in_edges_;
  std::vector<int> prec_in_from_;
  bool all_zero_delay_ = true;
  bool all_nonneg_weights_ = true;
  bool all_strictly_pos_edges_ = true;

  // Multi-machine disjunctive slots.
  std::vector<int> mach_slots_start_;
  std::vector<int> mach_slots_;
  std::vector<int> slot_node_;
  std::vector<int> slot_machine_;
  std::vector<int> slot_local_idx_;
  std::vector<int> slot_prev_;
  std::vector<int> slot_next_;
  std::vector<uint8_t> slot_in_seq_;
  std::vector<int> node_slots_start_;
  std::vector<int> node_slots_;
  // Fast single-machine links per node: >= 0 for unique active slot/neighbor,
  // -1 for none, -2 when node is active on >= 2 machines (e.g., OpenShop).
  std::vector<int> node_active_slot_;
  std::vector<int> node_active_count_;
  std::vector<int> node_mach_next_;
  std::vector<int> node_mach_prev_;
  std::vector<int> mach_head_;
  std::vector<int> mach_tail_;
  std::vector<uint8_t> mach_has_setup_;
  bool any_machine_has_setup_ = false;
  std::vector<DagMachineSetupSpec> mach_setups_;

  // Objective state.
  bool minimize_makespan_ = false;
  bool has_linear_node_costs_ = false;
  int64_t makespan_weight_ = 1;
  std::vector<DagObjGroupSpec> obj_groups_;
  std::vector<int64_t> group_val_;
  std::vector<int> node_groups_start_;
  std::vector<int> node_groups_;
  std::vector<uint8_t> node_has_group_;
  std::vector<int> sink_nodes_;
  std::vector<int> fast_sink_nodes_;
  bool all_nodes_active_ = true;
  int64_t committed_makespan_ = 0;
  int64_t committed_linear_obj_ = 0;
  int64_t committed_group_obj_ = 0;
  int64_t committed_obj_ = 0;

  // Epoch-stamped zero-allocation trial scratch buffers.
  uint32_t epoch_ = 0;
  bool has_topo_ord_ = false;
  bool last_trial_used_topo_ = false;
  std::vector<int> ord_;
  std::vector<int> ord_to_node_;
  std::vector<int> trial_ord_;
  std::vector<uint32_t> ord_trial_stamp_;
  std::vector<int> ord_touched_;
  uint32_t pk_dfs_epoch_ = 0;
  std::vector<uint32_t> pk_vis_stamp_;
  std::vector<int> pk_stack_;
  std::vector<uint64_t> pk_delta_f_;
  std::vector<uint64_t> pk_delta_b_;
  std::vector<std::pair<int, int>> pk_back_edges_;
  std::vector<uint64_t> pending_main_;
  std::vector<uint64_t> pending_f_;

  std::vector<int64_t> trial_start_;
  std::vector<int> trial_parent_;
  std::vector<uint32_t> trial_stamp_;
  std::vector<uint32_t> trial_has_child_stamp_;
  std::vector<uint32_t> damaged_stamp_;
  std::vector<uint32_t> in_queue_stamp_;
  std::vector<uint32_t> touched_stamp_;
  std::vector<uint32_t> group_seen_stamp_;
  std::vector<int> damaged_nodes_;
  std::vector<int> touched_nodes_;
  std::vector<int> touched_groups_;
  std::vector<int> deque_buf_;
  std::vector<std::pair<uint64_t, int>> ord_heap_;

  // Patch undo trail.
  uint32_t undo_epoch_ = 0;
  std::vector<uint32_t> slot_undo_stamp_;
  std::vector<uint32_t> mach_undo_stamp_;
  std::vector<uint32_t> node_active_undo_stamp_;
  std::vector<UndoSlotLink> undo_slots_;
  std::vector<UndoMachineEnds> undo_machines_;
  std::vector<UndoNode> undo_nodes_;
  std::vector<UndoNodeActive> undo_node_active_;
  std::vector<int> seed_slots_;
  std::vector<int> damage_seeds_;
  std::vector<int> increase_seeds_;

  // Reusable scratch buffers for topological sort and insertion scanning.
  mutable std::vector<int> scratch_in_deg_;
  mutable std::vector<int> scratch_topo_;
  mutable std::vector<int> scratch_mach_slots_;
  mutable std::vector<int64_t> scratch_seg_heads_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_TEMPORAL_DAG_H_
