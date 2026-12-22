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

#include "ortools/sat/automaton.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/enforcement.h"
#include "ortools/sat/enforcement_helper.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_base.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/rev.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

std::vector<int64_t> SortedUniqueFinalStates(
    const AutomatonConstraintProto& proto) {
  std::vector<int64_t> finals(proto.final_states().begin(),
                              proto.final_states().end());
  gtl::STLSortAndRemoveDuplicates(&finals);
  return finals;
}

// Compact backtrackable bitset backed by 64-bit words and 32-bit per-word
// level stamps (each modified word is saved at most once per decision level).
class ReversibleBitset {
 public:
  ReversibleBitset(int num_bits, bool initial_value)
      : num_bits_(num_bits),
        words_((num_bits + 63) / 64, initial_value ? ~uint64_t{0} : 0),
        stamps_(words_.size(), 0) {
    if (initial_value && (num_bits & 63) != 0) {
      words_.back() = (uint64_t{1} << (num_bits & 63)) - 1;
    }
  }

  bool GetBit(int bit) const {
    DCHECK_GE(bit, 0);
    DCHECK_LT(bit, num_bits_);
    return (words_[bit >> 6] & (uint64_t{1} << (bit & 63))) != 0;
  }

  void SetBit(int bit) {
    DCHECK_GE(bit, 0);
    DCHECK_LT(bit, num_bits_);
    const int w = bit >> 6;
    const uint64_t mask = uint64_t{1} << (bit & 63);
    if ((words_[w] & mask) != 0) return;
    SaveWord(w);
    words_[w] |= mask;
  }

  void ClearBit(int bit) {
    DCHECK_GE(bit, 0);
    DCHECK_LT(bit, num_bits_);
    const int w = bit >> 6;
    const uint64_t mask = uint64_t{1} << (bit & 63);
    if ((words_[w] & mask) == 0) return;
    SaveWord(w);
    words_[w] &= ~mask;
  }

  int NumWords() const { return static_cast<int>(words_.size()); }
  uint64_t Word(int w) const { return words_[w]; }
  int Level() const { return static_cast<int>(level_starts_.size()); }

  void SetLevel(int level) {
    const int cur = static_cast<int>(level_starts_.size());
    if (level == cur) return;
    if (level > cur) {
      level_starts_.resize(level, static_cast<int32_t>(trail_.size()));
    } else {
      const int target = level_starts_[level];
      while (static_cast<int>(trail_.size()) > target) {
        const auto [w, old_word] = trail_.back();
        words_[w] = old_word;
        trail_.pop_back();
      }
      level_starts_.resize(level);
    }
    if (++current_stamp_ == 0) {
      stamps_.assign(stamps_.size(), 0);
      current_stamp_ = 1;
    }
  }

 private:
  void SaveWord(int w) {
    if (level_starts_.empty() || stamps_[w] == current_stamp_) return;
    stamps_[w] = current_stamp_;
    trail_.emplace_back(w, words_[w]);
  }

  const int num_bits_;
  uint32_t current_stamp_ = 1;
  std::vector<uint64_t> words_;
  std::vector<uint32_t> stamps_;
  std::vector<std::pair<int32_t, uint64_t>> trail_;
  std::vector<int32_t> level_starts_;
};

void AddEnforcedClause(absl::Span<const Literal> enforcement_literals,
                       absl::Span<const Literal> literals,
                       SatSolver* sat_solver) {
  std::vector<Literal> clause(literals.begin(), literals.end());
  for (const Literal lit : enforcement_literals) {
    clause.push_back(lit.Negated());
  }
  if (clause.empty()) {
    sat_solver->NotifyThatModelIsUnsat();
  } else {
    sat_solver->AddProblemClause(clause);
  }
}

// Scratch memory shared by all the AutomatonPropagator instances of a Model.
// Propagators run one at a time, so they can reuse the same buffers, keeping
// per-constraint memory small when many constraints share a large automaton.
// The buffers only grow.
struct AutomatonPropagatorScratch {
  void Resize(int num_nodes, int num_values, int num_layers) {
    if (visited_stamp.size() < num_nodes) visited_stamp.resize(num_nodes, 0);
    if (reason_val_stamp.size() < num_values) {
      reason_val_stamp.resize(num_values, 0);
    }
    if (fwd_queues.size() < num_layers + 1) {
      fwd_queues.resize(num_layers + 1);
      bwd_queues.resize(num_layers + 1);
    }
  }

  uint32_t cur_visit_stamp = 0;
  uint32_t cur_reason_stamp = 0;
  std::vector<uint32_t> visited_stamp;
  std::vector<uint32_t> reason_val_stamp;
  std::vector<std::pair<int, int32_t>> dfs_stack;
  std::vector<std::pair<int, int>> dead_vals;
  std::vector<std::vector<int32_t>> fwd_queues;
  std::vector<std::vector<int32_t>> bwd_queues;
  std::vector<Literal> reason;
};

// GAC propagator for a compiled automaton using separate forward/backward
// reachability bitsets and exact cut-based LCG explanations (Gange, Stuckey &
// Szymanek, CP 2011).
//
// Invariants:
// - `val_dead_[flat_v]` is 1 iff `flat_v` has been observed false (or is
//   outside the initial expression domain) and processed.
// - `fwd_alive_[flat_u]` is 1 iff `u` has a path from root using only edges
//   whose label is not in `val_dead_`.
// - `bwd_alive_[flat_u]` is 1 iff `u` has a path to sink using only edges
//   whose label is not in `val_dead_`.
// - When an edge dies, the incoming (resp. outgoing) edges of its head (resp.
//   tail) are rescanned for another live support. Compared to per-node
//   watched supports, this avoids per-node memory and cache misses when many
//   constraints share a large automaton.
class AutomatonPropagator : public PropagatorInterface,
                            public ReversibleInterface {
 public:
  AutomatonPropagator(std::shared_ptr<const CompiledAutomaton> automaton,
                      std::vector<Literal> val_literals, bool has_repeated_vars,
                      absl::Span<const Literal> enforcement_literals,
                      Model* model)
      : automaton_(std::move(automaton)),
        val_literals_(std::move(val_literals)),
        has_repeated_vars_(has_repeated_vars),
        sink_node_(automaton_->layer_node_offset[automaton_->num_layers]),
        fwd_alive_(automaton_->total_nodes, /*initial_value=*/true),
        bwd_alive_(automaton_->total_nodes, /*initial_value=*/true),
        val_dead_(automaton_->total_values, /*initial_value=*/false),
        pruning_dirty_(automaton_->num_layers, /*initial_value=*/false),
        level0_fwd_dead_((automaton_->total_nodes + 63) / 64, 0),
        level0_bwd_dead_((automaton_->total_nodes + 63) / 64, 0),
        val_watch_(automaton_->total_values, -1),
        scratch_(model->GetOrCreate<AutomatonPropagatorScratch>()),
        trail_(model->GetOrCreate<Trail>()),
        assignment_(trail_->Assignment()),
        enforcement_helper_(model->GetOrCreate<EnforcementHelper>()),
        watcher_(model->GetOrCreate<GenericLiteralWatcher>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {
    scratch_->Resize(automaton_->total_nodes, automaton_->total_values,
                     automaton_->num_layers);
    for (int k = 0; k < automaton_->num_layers; ++k) {
      const CompiledAutomaton::Layer& layer = automaton_->layers[k];
      const int val_off = automaton_->layer_val_offset[k];
      for (int v = 0; v < static_cast<int>(layer.values.size()); ++v) {
        DCHECK(!layer.val_edges[v].empty());
        val_watch_[val_off + v] = layer.val_edges[v][0];
      }
    }

    watcher_id_ = watcher_->Register(this);
    // Pruning a value enqueues a literal we watch (and with repeated variables
    // can kill edges on other layers), so re-run until a fixed point.
    watcher_->NotifyThatPropagatorMayNotReachFixedPointInOnePass(watcher_id_);
    watcher_->RegisterReversibleClass(watcher_id_, this);
    enforcement_id_ = enforcement_helper_->Register(enforcement_literals,
                                                    watcher_, watcher_id_);
    absl::flat_hash_set<Literal> watched;
    for (const Literal lit : val_literals_) {
      if (lit.Index() == kNoLiteralIndex) continue;
      if (assignment_.LiteralIsAssigned(lit)) continue;
      if (watched.insert(lit).second) {
        watcher_->WatchLiteral(lit.Negated(), watcher_id_);
      }
    }
    watcher_->CallOnNextPropagate(watcher_id_);
  }

  void SetLevel(int level) final {
    fwd_alive_.SetLevel(level);
    bwd_alive_.SetLevel(level);
    val_dead_.SetLevel(level);
    pruning_dirty_.SetLevel(level);
  }

  bool Propagate() final {
    const EnforcementStatus status =
        enforcement_helper_->Status(enforcement_id_);
    if (status == EnforcementStatus::IS_FALSE ||
        status == EnforcementStatus::CANNOT_PROPAGATE) {
      return true;
    }

    const int n = automaton_->num_layers;
    const int level = trail_->CurrentDecisionLevel();
    const bool is_level0 = (level == 0);
    DCHECK_EQ(level, fwd_alive_.Level());

    // Roughly calibrated (about 1e-8s per work unit) on BinaryPuzzle-regular,
    // nonogram and WordDesign2 instances, where the observed range is
    // [6.6e-9, 1.2e-8].
    // TODO(user): refine the DeterministicTimer calibration.
    DeterministicTimer<{.scale = 1.0e-8, .offset = 5.0e-8}> timer(time_limit_);
    uint64_t work = n + val_dead_.NumWords();

    // 1. Collect newly-false literals into `val_dead_`.
    std::vector<std::pair<int, int>>& dead_vals = scratch_->dead_vals;
    dead_vals.clear();
    for (int k = 0; k < n; ++k) {
      const int base = automaton_->layer_val_offset[k];
      const int count = static_cast<int>(automaton_->layers[k].values.size());
      const int first_w = base >> 6;
      const int last_w = (base + count - 1) >> 6;
      for (int w = first_w; w <= last_w; ++w) {
        uint64_t alive_mask = ~val_dead_.Word(w);
        if (w == first_w && (base & 63) != 0) {
          alive_mask &= ~((uint64_t{1} << (base & 63)) - 1);
        }
        const int end_bit = base + count;
        if (w == last_w && (end_bit & 63) != 0) {
          alive_mask &= (uint64_t{1} << (end_bit & 63)) - 1;
        }
        while (alive_mask != 0) {
          const int b = std::countr_zero(alive_mask);
          alive_mask &= alive_mask - 1;
          const int flat_v = (w << 6) + b;
          const Literal lit = val_literals_[flat_v];
          if (lit.Index() == kNoLiteralIndex ||
              assignment_.LiteralIsFalse(lit)) {
            val_dead_.SetBit(flat_v);
            dead_vals.emplace_back(k, flat_v - base);
            pruning_dirty_.SetBit(k);
          }
        }
      }
    }

    // 2. Propagate dead edges forward and backward.
    bool conflict = !fwd_alive_.GetBit(sink_node_) || !bwd_alive_.GetBit(0);
    if (!conflict && !dead_vals.empty()) {
      for (const auto& [k, v] : dead_vals) {
        const CompiledAutomaton::Layer& layer = automaton_->layers[k];
        const int u_off = automaton_->layer_node_offset[k];
        const int w_off = automaton_->layer_node_offset[k + 1];
        for (const int32_t e : layer.val_edges[v]) {
          ++work;
          const CompiledAutomaton::Edge& edge = layer.edges[e];
          const int flat_w = w_off + edge.head;
          if (fwd_alive_.GetBit(flat_w) &&
              !HasLiveFwdSupport(k, edge.head, &work)) {
            KillFwd(k + 1, edge.head, is_level0);
          }
          const int flat_u = u_off + edge.tail;
          if (bwd_alive_.GetBit(flat_u) &&
              !HasLiveBwdSupport(k, edge.tail, &work)) {
            KillBwd(k, edge.tail, is_level0);
          }
        }
      }
      conflict = DrainQueues(is_level0, &work);
    }

    if (conflict) {
      scratch_->reason.clear();
      if (!is_level0) ExplainConflict(&work);
      timer.Advance(work);
      if (status == EnforcementStatus::CAN_PROPAGATE_ENFORCEMENT) {
        return enforcement_helper_->PropagateWhenFalse(enforcement_id_,
                                                       scratch_->reason, {});
      }
      return enforcement_helper_->ReportConflict(enforcement_id_,
                                                 scratch_->reason, {});
    }

    if (status != EnforcementStatus::IS_ENFORCED) {
      timer.Advance(work);
      return true;
    }

    // 3. Filter unsupported domain values on dirty layers.
    for (int k = 0; k < n; ++k) {
      if (!pruning_dirty_.GetBit(k)) continue;
      pruning_dirty_.ClearBit(k);
      const CompiledAutomaton::Layer& layer = automaton_->layers[k];
      const int u_off = automaton_->layer_node_offset[k];
      const int w_off = automaton_->layer_node_offset[k + 1];
      const int val_off = automaton_->layer_val_offset[k];
      const int count = static_cast<int>(layer.values.size());
      work += count;
      for (int v = 0; v < count; ++v) {
        const int flat_v = val_off + v;
        if (val_dead_.GetBit(flat_v)) continue;
        const CompiledAutomaton::Edge& wedge = layer.edges[val_watch_[flat_v]];
        if (fwd_alive_.GetBit(u_off + wedge.tail) &&
            bwd_alive_.GetBit(w_off + wedge.head)) {
          continue;
        }
        bool found = false;
        for (const int32_t e : layer.val_edges[v]) {
          ++work;
          const CompiledAutomaton::Edge& edge = layer.edges[e];
          if (fwd_alive_.GetBit(u_off + edge.tail) &&
              bwd_alive_.GetBit(w_off + edge.head)) {
            val_watch_[flat_v] = e;
            found = true;
            break;
          }
        }
        if (found) continue;

        scratch_->reason.clear();
        if (!is_level0) ExplainPruning(k, v, &work);
        const Literal lit = val_literals_[flat_v];
        if (assignment_.LiteralIsFalse(lit)) continue;
        if (assignment_.LiteralIsTrue(lit)) {
          timer.Advance(work);
          return enforcement_helper_->ReportConflict(enforcement_id_,
                                                     scratch_->reason, {});
        }
        if (!enforcement_helper_->EnqueueLiteral(enforcement_id_, lit.Negated(),
                                                 scratch_->reason, {})) {
          timer.Advance(work);
          return false;
        }
      }
    }

    timer.Advance(work);
    return true;
  }

 private:
  bool IsLevel0FwdDead(int flat_u) const {
    return (level0_fwd_dead_[flat_u >> 6] & (uint64_t{1} << (flat_u & 63))) !=
           0;
  }

  bool IsLevel0BwdDead(int flat_u) const {
    return (level0_bwd_dead_[flat_u >> 6] & (uint64_t{1} << (flat_u & 63))) !=
           0;
  }

  void KillFwd(int layer_k, int u, bool is_level0) {
    const int flat_u = automaton_->layer_node_offset[layer_k] + u;
    fwd_alive_.ClearBit(flat_u);
    if (is_level0) {
      level0_fwd_dead_[flat_u >> 6] |= uint64_t{1} << (flat_u & 63);
    }
    scratch_->fwd_queues[layer_k].push_back(u);
  }

  void KillBwd(int layer_k, int u, bool is_level0) {
    const int flat_u = automaton_->layer_node_offset[layer_k] + u;
    bwd_alive_.ClearBit(flat_u);
    if (is_level0) {
      level0_bwd_dead_[flat_u >> 6] |= uint64_t{1} << (flat_u & 63);
    }
    scratch_->bwd_queues[layer_k].push_back(u);
  }

  // Returns true iff node `w` at layer `k + 1` has a live incoming edge.
  bool HasLiveFwdSupport(int k, int w, uint64_t* work) {
    const CompiledAutomaton::Layer& layer = automaton_->layers[k];
    const int u_off = automaton_->layer_node_offset[k];
    const int val_off = automaton_->layer_val_offset[k];
    for (const int32_t e : layer.in_edges[w]) {
      ++(*work);
      const CompiledAutomaton::Edge& edge = layer.edges[e];
      if (!val_dead_.GetBit(val_off + edge.val_idx) &&
          fwd_alive_.GetBit(u_off + edge.tail)) {
        return true;
      }
    }
    return false;
  }

  // Returns true iff node `u` at layer `k` has a live outgoing edge.
  bool HasLiveBwdSupport(int k, int u, uint64_t* work) {
    const CompiledAutomaton::Layer& layer = automaton_->layers[k];
    const int w_off = automaton_->layer_node_offset[k + 1];
    const int val_off = automaton_->layer_val_offset[k];
    for (int32_t e = layer.out_starts[u]; e < layer.out_starts[u + 1]; ++e) {
      ++(*work);
      const CompiledAutomaton::Edge& edge = layer.edges[e];
      if (!val_dead_.GetBit(val_off + edge.val_idx) &&
          bwd_alive_.GetBit(w_off + edge.head)) {
        return true;
      }
    }
    return false;
  }

  void ClearQueues() {
    for (int k = 0; k <= automaton_->num_layers; ++k) {
      scratch_->fwd_queues[k].clear();
      scratch_->bwd_queues[k].clear();
    }
  }

  bool DrainQueues(bool is_level0, uint64_t* work) {
    const int n = automaton_->num_layers;
    for (int k = 1; k <= n; ++k) {
      std::vector<int32_t>& queue = scratch_->fwd_queues[k];
      if (queue.empty()) continue;
      if (k == n) {
        ClearQueues();
        return true;
      }
      pruning_dirty_.SetBit(k);
      const CompiledAutomaton::Layer& layer = automaton_->layers[k];
      const int w_off = automaton_->layer_node_offset[k + 1];
      const int val_off = automaton_->layer_val_offset[k];
      for (const int u : queue) {
        for (int32_t e = layer.out_starts[u]; e < layer.out_starts[u + 1];
             ++e) {
          ++(*work);
          const CompiledAutomaton::Edge& edge = layer.edges[e];
          if (val_dead_.GetBit(val_off + edge.val_idx)) continue;
          if (fwd_alive_.GetBit(w_off + edge.head) &&
              !HasLiveFwdSupport(k, edge.head, work)) {
            KillFwd(k + 1, edge.head, is_level0);
          }
        }
      }
      queue.clear();
    }

    for (int k = n - 1; k >= 0; --k) {
      std::vector<int32_t>& queue = scratch_->bwd_queues[k];
      if (queue.empty()) continue;
      if (k == 0) {
        ClearQueues();
        return true;
      }
      pruning_dirty_.SetBit(k - 1);
      const CompiledAutomaton::Layer& layer = automaton_->layers[k - 1];
      const int u_off = automaton_->layer_node_offset[k - 1];
      const int val_off = automaton_->layer_val_offset[k - 1];
      for (const int w : queue) {
        for (const int32_t e : layer.in_edges[w]) {
          ++(*work);
          const CompiledAutomaton::Edge& edge = layer.edges[e];
          if (val_dead_.GetBit(val_off + edge.val_idx)) continue;
          if (bwd_alive_.GetBit(u_off + edge.tail) &&
              !HasLiveBwdSupport(k - 1, edge.tail, work)) {
            KillBwd(k - 1, edge.tail, is_level0);
          }
        }
      }
      queue.clear();
    }
    return false;
  }

  void NextVisitStamp() {
    if (++scratch_->cur_visit_stamp == 0) {
      scratch_->visited_stamp.assign(scratch_->visited_stamp.size(), 0);
      scratch_->cur_visit_stamp = 1;
    }
  }

  void NextReasonStamp() {
    if (++scratch_->cur_reason_stamp == 0) {
      scratch_->reason_val_stamp.assign(scratch_->reason_val_stamp.size(), 0);
      scratch_->cur_reason_stamp = 1;
    }
  }

  void AddDeadValToReason(int flat_v) {
    if (scratch_->reason_val_stamp[flat_v] == scratch_->cur_reason_stamp) {
      return;
    }
    scratch_->reason_val_stamp[flat_v] = scratch_->cur_reason_stamp;
    const Literal lit = val_literals_[flat_v];
    if (lit.Index() == kNoLiteralIndex) return;
    if (trail_->Info(lit.Variable()).level > 0) {
      // CP-SAT's `literal_reason` takes currently-false literals (clause form).
      scratch_->reason.push_back(lit);
    }
  }

  // Forward cut separating `dfs_stack` (all `!bwd_alive_`) from the sink.
  void CollectForwardCut(uint64_t* work) {
    const int n = automaton_->num_layers;
    std::vector<std::pair<int, int32_t>>& dfs_stack = scratch_->dfs_stack;
    while (!dfs_stack.empty()) {
      const auto [k, u] = dfs_stack.back();
      dfs_stack.pop_back();
      DCHECK_LT(k, n);
      const CompiledAutomaton::Layer& layer = automaton_->layers[k];
      const int val_off = automaton_->layer_val_offset[k];
      const int w_off = automaton_->layer_node_offset[k + 1];
      for (int32_t e = layer.out_starts[u]; e < layer.out_starts[u + 1]; ++e) {
        ++(*work);
        const CompiledAutomaton::Edge& edge = layer.edges[e];
        const int flat_v = val_off + edge.val_idx;
        if (val_dead_.GetBit(flat_v)) {
          AddDeadValToReason(flat_v);
          continue;
        }
        const int flat_w = w_off + edge.head;
        if (IsLevel0BwdDead(flat_w)) continue;
        if (scratch_->visited_stamp[flat_w] == scratch_->cur_visit_stamp) {
          continue;
        }
        scratch_->visited_stamp[flat_w] = scratch_->cur_visit_stamp;
        DCHECK_LT(k + 1, n);
        dfs_stack.emplace_back(k + 1, edge.head);
      }
    }
  }

  // Backward cut separating `dfs_stack` (all `!fwd_alive_`) from the root.
  void CollectBackwardCut(uint64_t* work) {
    std::vector<std::pair<int, int32_t>>& dfs_stack = scratch_->dfs_stack;
    while (!dfs_stack.empty()) {
      const auto [k, w] = dfs_stack.back();
      dfs_stack.pop_back();
      DCHECK_GT(k, 0);
      const CompiledAutomaton::Layer& layer = automaton_->layers[k - 1];
      const int val_off = automaton_->layer_val_offset[k - 1];
      const int u_off = automaton_->layer_node_offset[k - 1];
      for (const int32_t e : layer.in_edges[w]) {
        ++(*work);
        const CompiledAutomaton::Edge& edge = layer.edges[e];
        const int flat_v = val_off + edge.val_idx;
        if (val_dead_.GetBit(flat_v)) {
          AddDeadValToReason(flat_v);
          continue;
        }
        const int flat_u = u_off + edge.tail;
        if (IsLevel0FwdDead(flat_u)) continue;
        if (scratch_->visited_stamp[flat_u] == scratch_->cur_visit_stamp) {
          continue;
        }
        scratch_->visited_stamp[flat_u] = scratch_->cur_visit_stamp;
        DCHECK_GT(k - 1, 0);
        dfs_stack.emplace_back(k - 1, edge.tail);
      }
    }
  }

  void ExplainConflict(uint64_t* work) {
    if (IsLevel0BwdDead(0) || IsLevel0FwdDead(sink_node_)) return;
    NextVisitStamp();
    NextReasonStamp();
    scratch_->dfs_stack.clear();
    scratch_->visited_stamp[0] = scratch_->cur_visit_stamp;
    scratch_->dfs_stack.emplace_back(0, 0);
    CollectForwardCut(work);
    if (has_repeated_vars_) gtl::STLSortAndRemoveDuplicates(&scratch_->reason);
  }

  void ExplainPruning(int k, int v, uint64_t* work) {
    const CompiledAutomaton::Layer& layer = automaton_->layers[k];
    const int u_off = automaton_->layer_node_offset[k];
    const int w_off = automaton_->layer_node_offset[k + 1];
    NextReasonStamp();

    // Every edge (u, w, v) has either !fwd_alive_[u] or !bwd_alive_[w].
    // Backward cut covers all edges with !fwd_alive_[u].
    NextVisitStamp();
    scratch_->dfs_stack.clear();
    for (const int32_t e : layer.val_edges[v]) {
      ++(*work);
      const CompiledAutomaton::Edge& edge = layer.edges[e];
      const int flat_u = u_off + edge.tail;
      if (fwd_alive_.GetBit(flat_u) || IsLevel0FwdDead(flat_u)) continue;
      if (scratch_->visited_stamp[flat_u] == scratch_->cur_visit_stamp) {
        continue;
      }
      scratch_->visited_stamp[flat_u] = scratch_->cur_visit_stamp;
      scratch_->dfs_stack.emplace_back(k, edge.tail);
    }
    CollectBackwardCut(work);

    // Forward cut covers remaining edges (where fwd_alive_[u], so
    // !bwd_alive_[w]).
    NextVisitStamp();
    scratch_->dfs_stack.clear();
    for (const int32_t e : layer.val_edges[v]) {
      ++(*work);
      const CompiledAutomaton::Edge& edge = layer.edges[e];
      if (!fwd_alive_.GetBit(u_off + edge.tail)) continue;
      const int flat_w = w_off + edge.head;
      DCHECK(!bwd_alive_.GetBit(flat_w));
      if (IsLevel0BwdDead(flat_w)) continue;
      if (scratch_->visited_stamp[flat_w] == scratch_->cur_visit_stamp) {
        continue;
      }
      scratch_->visited_stamp[flat_w] = scratch_->cur_visit_stamp;
      scratch_->dfs_stack.emplace_back(k + 1, edge.head);
    }
    CollectForwardCut(work);

    if (has_repeated_vars_) gtl::STLSortAndRemoveDuplicates(&scratch_->reason);
  }

  const std::shared_ptr<const CompiledAutomaton> automaton_;
  const std::vector<Literal> val_literals_;
  const bool has_repeated_vars_;
  const int sink_node_;

  ReversibleBitset fwd_alive_;
  ReversibleBitset bwd_alive_;
  ReversibleBitset val_dead_;
  ReversibleBitset pruning_dirty_;
  std::vector<uint64_t> level0_fwd_dead_;
  std::vector<uint64_t> level0_bwd_dead_;

  std::vector<int32_t> val_watch_;
  AutomatonPropagatorScratch* const scratch_;

  Trail* const trail_;
  const VariablesAssignment& assignment_;
  EnforcementHelper* const enforcement_helper_;
  GenericLiteralWatcher* const watcher_;
  TimeLimit* const time_limit_;
  int watcher_id_ = -1;
  EnforcementId enforcement_id_;
};

}  // namespace

std::shared_ptr<const CompiledAutomaton> CompileAutomaton(
    const CpModelProto& model, const AutomatonConstraintProto& proto) {
  const absl::Span<const int64_t> tails =
      GetAutomatonTransitionTails(model, proto);
  const absl::Span<const int64_t> heads =
      GetAutomatonTransitionHeads(model, proto);
  const absl::Span<const int64_t> labels =
      GetAutomatonTransitionLabels(model, proto);
  auto automaton = std::make_shared<CompiledAutomaton>();
  const int n = proto.exprs_size();
  automaton->num_layers = n;
  if (n == 0) {
    automaton->is_empty =
        !absl::c_linear_search(proto.final_states(), proto.starting_state());
    return automaton;
  }
  if (tails.empty()) {
    automaton->is_empty = true;
    return automaton;
  }

  // Remap arbitrary int64_t automaton states to dense IDs.
  absl::flat_hash_map<int64_t, int> state_to_id;
  auto get_id = [&](int64_t s) -> int {
    const auto [it, inserted] = state_to_id.emplace(s, state_to_id.size());
    return it->second;
  };
  const int start_id = get_id(proto.starting_state());
  std::vector<int> final_ids;
  final_ids.reserve(proto.final_states_size());
  for (const int64_t f : proto.final_states()) {
    final_ids.push_back(get_id(f));
  }
  const int num_trs = tails.size();
  std::vector<std::vector<std::pair<int64_t, int>>> adj;
  for (int i = 0; i < num_trs; ++i) {
    const int u = get_id(tails[i]);
    const int v = get_id(heads[i]);
    if (std::max(u, v) >= static_cast<int>(adj.size())) {
      adj.resize(std::max(u, v) + 1);
    }
    adj[u].emplace_back(labels[i], v);
  }
  const int num_states = static_cast<int>(state_to_id.size());
  if (static_cast<int>(adj.size()) < num_states) adj.resize(num_states);
  std::vector<bool> is_final(num_states, false);
  for (const int f : final_ids) is_final[f] = true;

  // Forward unrolling across layers 0 .. n.
  struct RawLayerEdge {
    int tail_idx;
    int64_t label;
    int head_idx;
  };
  std::vector<std::vector<int>> layer_states(n + 1);
  std::vector<std::vector<RawLayerEdge>> raw_edges(n);
  layer_states[0].push_back(start_id);
  std::vector<int> state_to_next_idx(num_states, -1);
  for (int k = 0; k < n; ++k) {
    for (int u_idx = 0; u_idx < static_cast<int>(layer_states[k].size());
         ++u_idx) {
      const int u = layer_states[k][u_idx];
      for (const auto& [label, v] : adj[u]) {
        if (k + 1 == n && !is_final[v]) continue;
        int& v_idx = state_to_next_idx[v];
        if (v_idx == -1) {
          v_idx = static_cast<int>(layer_states[k + 1].size());
          layer_states[k + 1].push_back(v);
        }
        raw_edges[k].push_back({u_idx, label, v_idx});
      }
    }
    for (const int v : layer_states[k + 1]) state_to_next_idx[v] = -1;
    if (layer_states[k + 1].empty()) {
      automaton->is_empty = true;
      return automaton;
    }
  }

  // Backward reachability + bottom-up Bryant reduction.
  std::vector<int32_t> next_new_id(layer_states[n].size(), 0);
  int32_t next_num_nodes = 1;
  automaton->layers.resize(n);
  for (int k = n - 1; k >= 0; --k) {
    const int num_u = static_cast<int>(layer_states[k].size());
    std::vector<std::vector<std::pair<int64_t, int32_t>>> out_lists(num_u);
    for (const RawLayerEdge& e : raw_edges[k]) {
      const int32_t nh = next_new_id[e.head_idx];
      if (nh >= 0) out_lists[e.tail_idx].emplace_back(e.label, nh);
    }
    std::vector<int32_t> cur_new_id(num_u, -1);
    absl::flat_hash_map<std::vector<std::pair<int64_t, int32_t>>, int32_t>
        sig_to_id;
    std::vector<std::vector<std::pair<int64_t, int32_t>>> unique_nodes;
    for (int u = 0; u < num_u; ++u) {
      auto& sig = out_lists[u];
      if (sig.empty()) continue;
      gtl::STLSortAndRemoveDuplicates(&sig);
      const auto [it, inserted] = sig_to_id.emplace(sig, unique_nodes.size());
      if (inserted) unique_nodes.push_back(std::move(sig));
      cur_new_id[u] = it->second;
    }
    if (unique_nodes.empty()) {
      automaton->is_empty = true;
      return automaton;
    }

    CompiledAutomaton::Layer& layer = automaton->layers[k];
    layer.num_nodes = static_cast<int32_t>(unique_nodes.size());
    for (const auto& sig : unique_nodes) {
      for (const auto& [label, nh] : sig) layer.values.push_back(label);
    }
    gtl::STLSortAndRemoveDuplicates(&layer.values);
    absl::flat_hash_map<int64_t, int32_t> label_to_idx;
    label_to_idx.reserve(layer.values.size());
    for (int i = 0; i < static_cast<int>(layer.values.size()); ++i) {
      label_to_idx.emplace(layer.values[i], i);
    }

    layer.out_starts.resize(layer.num_nodes + 1);
    int64_t edge_total = 0;
    for (const auto& sig : unique_nodes) edge_total += sig.size();
    layer.edges.reserve(edge_total);
    for (int32_t u = 0; u < layer.num_nodes; ++u) {
      layer.out_starts[u] = static_cast<int32_t>(layer.edges.size());
      for (const auto& [label, nh] : unique_nodes[u]) {
        layer.edges.push_back({u, nh, label_to_idx.at(label)});
      }
    }
    layer.out_starts[layer.num_nodes] =
        static_cast<int32_t>(layer.edges.size());

    CompactVectorVectorBuilder<int, int32_t> in_builder;
    CompactVectorVectorBuilder<int, int32_t> val_builder;
    in_builder.ReserveNumItems(layer.edges.size());
    val_builder.ReserveNumItems(layer.edges.size());
    for (int32_t e = 0; e < static_cast<int32_t>(layer.edges.size()); ++e) {
      in_builder.Add(layer.edges[e].head, e);
      val_builder.Add(layer.edges[e].val_idx, e);
    }
    layer.in_edges.ResetFromBuilder(std::move(in_builder), next_num_nodes);
    layer.val_edges.ResetFromBuilder(std::move(val_builder),
                                     static_cast<int>(layer.values.size()));

    next_new_id = std::move(cur_new_id);
    next_num_nodes = layer.num_nodes;
    raw_edges[k].clear();
    raw_edges[k].shrink_to_fit();
  }

  DCHECK_EQ(automaton->layers[0].num_nodes, 1);
  automaton->layer_node_offset.resize(n + 1);
  automaton->layer_val_offset.resize(n);
  int32_t node_off = 0;
  int32_t val_off = 0;
  int64_t total_edges = 0;
  for (int k = 0; k < n; ++k) {
    automaton->layer_node_offset[k] = node_off;
    node_off += automaton->layers[k].num_nodes;
    automaton->layer_val_offset[k] = val_off;
    val_off += static_cast<int32_t>(automaton->layers[k].values.size());
    total_edges += automaton->layers[k].edges.size();
  }
  automaton->layer_node_offset[n] = node_off;
  automaton->total_nodes = node_off + 1;  // Include merged sink.
  automaton->total_values = val_off;
  automaton->total_edges = total_edges;
  return automaton;
}

bool ComputeAutomatonSupport(const CompiledAutomaton& automaton,
                             const std::vector<bool>& allowed,
                             std::vector<bool>* supported) {
  DCHECK(!automaton.is_empty);
  DCHECK_GT(automaton.num_layers, 0);
  DCHECK_EQ(allowed.size(), automaton.total_values);
  const int n = automaton.num_layers;

  // Nodes reachable from the root using allowed values.
  std::vector<bool> fwd(automaton.total_nodes, false);
  fwd[0] = true;
  for (int k = 0; k < n; ++k) {
    const CompiledAutomaton::Layer& layer = automaton.layers[k];
    const int32_t tail_offset = automaton.layer_node_offset[k];
    const int32_t head_offset = automaton.layer_node_offset[k + 1];
    const int32_t val_offset = automaton.layer_val_offset[k];
    for (const CompiledAutomaton::Edge& edge : layer.edges) {
      if (allowed[val_offset + edge.val_idx] && fwd[tail_offset + edge.tail]) {
        fwd[head_offset + edge.head] = true;
      }
    }
  }
  const int32_t sink = automaton.layer_node_offset[n];
  if (!fwd[sink]) return false;

  // Nodes reaching the sink using allowed values. An edge is on an allowed
  // root to sink path iff its tail is in fwd, its label is allowed, and its
  // head is in bwd.
  supported->assign(automaton.total_values, false);
  std::vector<bool> bwd(automaton.total_nodes, false);
  bwd[sink] = true;
  for (int k = n - 1; k >= 0; --k) {
    const CompiledAutomaton::Layer& layer = automaton.layers[k];
    const int32_t tail_offset = automaton.layer_node_offset[k];
    const int32_t head_offset = automaton.layer_node_offset[k + 1];
    const int32_t val_offset = automaton.layer_val_offset[k];
    for (const CompiledAutomaton::Edge& edge : layer.edges) {
      const int32_t value = val_offset + edge.val_idx;
      if (!allowed[value] || !bwd[head_offset + edge.head]) continue;
      bwd[tail_offset + edge.tail] = true;
      if (fwd[tail_offset + edge.tail]) (*supported)[value] = true;
    }
  }
  return true;
}

bool SharedAutomatonCache::EntryMatches(const Entry& entry, int num_layers,
                                        int64_t starting_state,
                                        absl::Span<const int64_t> sorted_finals,
                                        absl::Span<const int64_t> tails,
                                        absl::Span<const int64_t> labels,
                                        absl::Span<const int64_t> heads) {
  return entry.num_layers == num_layers &&
         entry.starting_state == starting_state &&
         entry.final_states == sorted_finals &&
         absl::c_equal(entry.tail, tails) &&
         absl::c_equal(entry.label, labels) && absl::c_equal(entry.head, heads);
}

std::shared_ptr<const CompiledAutomaton> SharedAutomatonCache::GetOrCompile(
    const CpModelProto& model, const AutomatonConstraintProto& proto) {
  const absl::Span<const int64_t> tails =
      GetAutomatonTransitionTails(model, proto);
  const absl::Span<const int64_t> heads =
      GetAutomatonTransitionHeads(model, proto);
  const absl::Span<const int64_t> labels =
      GetAutomatonTransitionLabels(model, proto);
  std::vector<int64_t> sorted_finals = SortedUniqueFinalStates(proto);
  const size_t hash = absl::HashOf(proto.exprs_size(), proto.starting_state(),
                                   sorted_finals, tails, labels, heads);
  {
    absl::MutexLock lock(&mutex_);
    const auto it = cache_.find(hash);
    if (it != cache_.end()) {
      for (const Entry& entry : it->second) {
        if (EntryMatches(entry, proto.exprs_size(), proto.starting_state(),
                         sorted_finals, tails, labels, heads)) {
          return entry.automaton;
        }
      }
    }
  }

  std::shared_ptr<const CompiledAutomaton> compiled =
      CompileAutomaton(model, proto);
  absl::MutexLock lock(&mutex_);
  auto& bucket = cache_[hash];
  for (const Entry& entry : bucket) {
    if (EntryMatches(entry, proto.exprs_size(), proto.starting_state(),
                     sorted_finals, tails, labels, heads)) {
      return entry.automaton;
    }
  }
  Entry entry;
  entry.num_layers = proto.exprs_size();
  entry.starting_state = proto.starting_state();
  entry.final_states = std::move(sorted_finals);
  entry.tail.assign(tails.begin(), tails.end());
  entry.label.assign(labels.begin(), labels.end());
  entry.head.assign(heads.begin(), heads.end());
  entry.automaton = compiled;
  bucket.push_back(std::move(entry));
  return compiled;
}

std::shared_ptr<const CompiledAutomaton> AutomatonMemo::GetOrCompile(
    const CpModelProto& model, const AutomatonConstraintProto& proto,
    SharedAutomatonCache* cache) {
  if (!proto.has_transition_tail_array() ||
      !proto.has_transition_head_array() ||
      !proto.has_transition_label_array()) {
    return cache->GetOrCompile(model, proto);
  }
  if (model_ != &model) {
    model_ = &model;
    automata_.clear();
  }
  std::shared_ptr<const CompiledAutomaton>& automaton = automata_[{
      proto.exprs_size(), proto.starting_state(),
      SortedUniqueFinalStates(proto), proto.transition_tail_array(),
      proto.transition_head_array(), proto.transition_label_array()}];
  if (automaton == nullptr) automaton = cache->GetOrCompile(model, proto);
  return automaton;
}

void AddAutomatonConstraint(absl::Span<const Literal> enforcement_literals,
                            absl::Span<const AffineExpression> expressions,
                            const CpModelProto& model_proto,
                            const AutomatonConstraintProto& proto,
                            Model* model) {
  auto* sat_solver = model->GetOrCreate<SatSolver>();
  CHECK_EQ(0, sat_solver->CurrentDecisionLevel());
  if (sat_solver->ModelIsUnsat()) return;
  CHECK_EQ(static_cast<int>(expressions.size()), proto.exprs_size());

  std::shared_ptr<const CompiledAutomaton> automaton =
      model->GetOrCreate<AutomatonMemo>()->GetOrCompile(
          model_proto, proto, model->GetOrCreate<SharedAutomatonCache>());
  // Roughly calibrated (observed range [1.7e-8, 9e-8]s per node or value).
  // TODO(user): refine the DeterministicTimer calibration.
  DeterministicTimer<{.scale = 2.0e-8, .offset = 1.0e-7}> load_timer(
      model->GetOrCreate<TimeLimit>(),
      automaton->total_nodes + automaton->total_values);
  if (automaton->is_empty) {
    AddEnforcedClause(enforcement_literals, {}, sat_solver);
    return;
  }
  if (automaton->num_layers == 0) return;

  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  const Literal true_literal =
      model->GetOrCreate<TrivialLiterals>()->TrueLiteral();
  const VariablesAssignment& assignment = sat_solver->Assignment();

  std::vector<Literal> val_literals(automaton->total_values,
                                    Literal(kNoLiteralIndex));
  absl::flat_hash_set<Literal> seen_literals;
  bool has_repeated_vars = false;
  for (int k = 0; k < automaton->num_layers; ++k) {
    const AffineExpression& expr = expressions[k];
    const CompiledAutomaton::Layer& layer = automaton->layers[k];
    const int base = automaton->layer_val_offset[k];
    if (integer_trail->IsFixed(expr)) {
      const int64_t fixed_val = integer_trail->FixedValue(expr).value();
      const auto it = absl::c_lower_bound(layer.values, fixed_val);
      if (it == layer.values.end() || *it != fixed_val) {
        AddEnforcedClause(enforcement_literals, {}, sat_solver);
        return;
      }
      val_literals[base + (it - layer.values.begin())] = true_literal;
      continue;
    }

    const IntegerVariable var = expr.var;
    if (!encoder->VariableIsFullyEncoded(var)) {
      encoder->FullyEncodeVariable(var);
      if (sat_solver->ModelIsUnsat()) return;
    }
    const std::vector<ValueLiteralPair> encoding =
        encoder->FullDomainEncoding(var);
    for (const ValueLiteralPair& pair : encoding) {
      if (assignment.LiteralIsFalse(pair.literal)) continue;
      const int64_t label = expr.ValueAt(pair.value).value();
      const auto it = absl::c_lower_bound(layer.values, label);
      if (it == layer.values.end() || *it != label) {
        AddEnforcedClause(enforcement_literals, {pair.literal.Negated()},
                          sat_solver);
        if (sat_solver->ModelIsUnsat()) return;
        continue;
      }
      if (!seen_literals.insert(pair.literal).second) {
        has_repeated_vars = true;
      }
      val_literals[base + (it - layer.values.begin())] = pair.literal;
    }
  }

  model->TakeOwnership(
      new AutomatonPropagator(std::move(automaton), std::move(val_literals),
                              has_repeated_vars, enforcement_literals, model));
}

}  // namespace sat
}  // namespace operations_research
