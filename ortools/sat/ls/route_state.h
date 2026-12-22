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

#ifndef ORTOOLS_SAT_LS_ROUTE_STATE_H_
#define ORTOOLS_SAT_LS_ROUTE_STATE_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {

// Safe sentinel upper bound for routing costs, loads, and arrival times.
constexpr int64_t kRouteMaxSafeVal = int64_t{1} << 50;

// ============================================================================
// 1. Vidal (2013 / 2022) O(1) Associative `TimeWarpSummary` Monoid
// ============================================================================
// Summarizes a contiguous route segment `[first_node ... last_node]` under
// single-window `[earliest_u, latest_u]` time windows and service+travel times.
// Two adjacent segments `a` and `b` connected by transit `travel_ab` merge in
// O(1) (6 integer ops):
//   delta = a.duration - a.time_warp + travel_ab
//   delta_wt = max(0, b.earliest - delta - a.latest)
//   delta_tw = max(0, a.earliest + delta - b.latest)
//   duration  = a.duration + b.duration + travel_ab + delta_wt
//   time_warp = a.time_warp + b.time_warp + delta_tw
//   earliest  = max(b.earliest - delta, a.earliest) - delta_wt
//   latest    = min(b.latest - delta, a.latest) + delta_tw
//
// Properties:
//   - Strictly associative (can merge arbitrary prefix, reversed middle, and
//     suffix chains in O(#chains)).
//   - Hard TW feasibility holds iff `time_warp == 0`.
//   - Smooth `time_warp` penalty drives HGS-VRPTW through tight TW bottlenecks.
struct TimeWarpSummary {
  int64_t duration = 0;  // Minimum travel + service + waiting time.
  int64_t earliest =
      0;  // Earliest departure from `first_node` attaining min dur.
  int64_t latest = kRouteMaxSafeVal;  // Latest departure attaining min dur.
  int64_t time_warp = 0;  // Minimum unavoidable lateness (> 0 => infeasible).
  int first_node = -1;
  int last_node = -1;
  bool empty = true;

  static TimeWarpSummary MakeSingle(int node, int64_t service_time,
                                    int64_t tw_early, int64_t tw_late) {
    TimeWarpSummary s;
    s.duration = service_time;
    s.earliest = tw_early;
    s.latest = tw_late;
    s.time_warp = 0;
    s.first_node = node;
    s.last_node = node;
    s.empty = false;
    return s;
  }

  static TimeWarpSummary Compose(const TimeWarpSummary& a,
                                 const TimeWarpSummary& b, int64_t travel_ab) {
    if (a.empty) return b;
    if (b.empty) return a;
    auto clamp_safe = [](int64_t x) -> int64_t {
      return std::clamp(x, -kRouteMaxSafeVal, kRouteMaxSafeVal);
    };
    const int64_t tr = clamp_safe(travel_ab);
    const int64_t delta = clamp_safe(clamp_safe(a.duration - a.time_warp) + tr);
    const int64_t delta_wt =
        std::max<int64_t>(0, clamp_safe(b.earliest - delta) - a.latest);
    const int64_t delta_tw =
        std::max<int64_t>(0, clamp_safe(a.earliest + delta) - b.latest);
    TimeWarpSummary out;
    out.duration = clamp_safe(clamp_safe(a.duration + b.duration) +
                              clamp_safe(tr + delta_wt));
    out.time_warp =
        clamp_safe(clamp_safe(a.time_warp + b.time_warp) + delta_tw);
    out.earliest = clamp_safe(
        std::max(clamp_safe(b.earliest - delta), a.earliest) - delta_wt);
    out.latest =
        clamp_safe(std::min(clamp_safe(b.latest - delta), a.latest) + delta_tw);
    out.first_node = a.first_node;
    out.last_node = b.last_node;
    out.empty = false;
    return out;
  }

  // Earliest completion time at `last_node` (assuming departure at `earliest`).
  int64_t MinEndTime() const {
    return empty ? 0 : (earliest + duration - time_warp);
  }
};

// ============================================================================
// 2. O(1) General-Dimension Range Incremental Query (`DimensionRIQ`)
// ============================================================================
// Propagates an interval `[min_val, max_val]` across an arbitrary untouched
// subchain `[l..r]` (including negative transits, pickup/delivery loads, or
// bounded waiting / max-delay transits `c_{i+1} - c_i in [min_t, max_t]`) in
// O(1) via a power-of-2 sparse table over a route's committed sequence.
//
// Each segment transfer function maps an input cumul `x` at `l` to the feasible
// output range at `r`:
//   - `valid`: false if the segment itself is internally infeasible.
//   - `[in_min, in_max]`: feasible input range at `l` that can survive to `r`.
//   - `[out_min, out_max]`: clamped output range at `r`.
//   - `[shift_min, shift_max]`: net cumulative shift `sum [min_t, max_t]` when
//     clamping does not saturate.
struct CumulSegmentTransfer {
  bool valid = true;
  int64_t in_min = -kRouteMaxSafeVal;
  int64_t in_max = kRouteMaxSafeVal;
  int64_t out_min = -kRouteMaxSafeVal;
  int64_t out_max = kRouteMaxSafeVal;
  int64_t shift_min = 0;
  int64_t shift_max = 0;

  static CumulSegmentTransfer MakeNode(int64_t win_lo, int64_t win_hi) {
    CumulSegmentTransfer t;
    t.valid = (win_lo <= win_hi);
    t.in_min = win_lo;
    t.in_max = win_hi;
    t.out_min = win_lo;
    t.out_max = win_hi;
    t.shift_min = 0;
    t.shift_max = 0;
    return t;
  }

  // Composes segment `a` followed by arc transit `[tr_lo, tr_hi]` and segment
  // `b`.
  static CumulSegmentTransfer Compose(const CumulSegmentTransfer& a,
                                      int64_t tr_lo, int64_t tr_hi,
                                      const CumulSegmentTransfer& b);

  // Propagates an incoming cumul interval `[cur_lo, cur_hi]` through this
  // segment, writing the resulting feasible output interval `[next_lo,
  // next_hi]`.
  bool Propagate(int64_t cur_lo, int64_t cur_hi, int64_t* next_lo,
                 int64_t* next_hi) const;
};

class DimensionRIQ {
 public:
  DimensionRIQ() = default;

  // Builds the sparse table over `nodes` with node windows `[win_lo[u],
  // win_hi[u]]` and adjacent arc transits `(tr_lo[i], tr_hi[i])` for `nodes[i]
  // -> nodes[i+1]`.
  void Build(absl::Span<const int> nodes, absl::Span<const int64_t> win_lo,
             absl::Span<const int64_t> win_hi, absl::Span<const int64_t> tr_lo,
             absl::Span<const int64_t> tr_hi);

  // Returns the exact transfer across committed positions `[l, r]` inclusive
  // (`0 <= l <= r < size`) in O(log(r - l + 1)) worst-case (O(1) for power-of-2
  // blocks, zero allocations).
  CumulSegmentTransfer Query(int l, int r) const;

  int size() const { return size_; }

 private:
  int size_ = 0;
  std::vector<int64_t> arc_tr_lo_;
  std::vector<int64_t> arc_tr_hi_;
  // `table_[k][i]` = transfer for `[i, i + (1 << k) - 1]`.
  std::vector<std::vector<CumulSegmentTransfer>> table_;
};

// ============================================================================
// 3. Zero-Allocation Reversible `FlatPathState` (Multi-Depot / Giant-Tour
// Ready)
// ============================================================================
// Contiguous slice of `committed_nodes_` representing an untouched subchain
// (forward if `!reversed`, backward if `reversed`).
struct PathChain {
  int begin_idx =
      0;            // Inclusive index into `FlatPathState::committed_nodes()`.
  int end_idx = 0;  // Exclusive index (`begin_idx < end_idx`).
  bool reversed = false;

  int length() const { return end_idx - begin_idx; }
};

// A single tentative or committed path modification expressed as a small list
// of `PathChain` slices (plus optional newly inserted standalone nodes not yet
// in `committed_nodes_` via negative sentinel `begin_idx = -(node + 1)`).
struct PathPlan {
  static constexpr int kMaxChains = 8;
  int path = -1;
  int num_chains = 0;
  std::array<PathChain, kMaxChains> chains{};

  void Clear(int p) {
    path = p;
    num_chains = 0;
  }
  void AddSlice(int begin_idx, int end_idx, bool reversed = false) {
    if (begin_idx >= end_idx) return;
    chains[num_chains++] = {begin_idx, end_idx, reversed};
  }
  void AddSingleNode(int node) {
    chains[num_chains++] = {-(node + 1), -node, false};
  }
};

// Zero-allocation reversible multi-path state with append-only committed
// buffer, per-path modification epochs (`ActivePaths`), and direct chain
// builders for all classic routing neighborhoods (2-opt, Or-opt, Relocate,
// Swap, Cross / 2-opt*, SWAP*, MakeActive, MakeInactive, SwapActive).
class FlatPathState {
 public:
  FlatPathState() = default;

  // Initializes `num_nodes` nodes (`0..num_nodes-1`) and `num_paths` routes
  // with explicit per-path `(start_depots[p], end_depots[p])` (supports both
  // shared depot `0` and distinct per-vehicle start/end depots for giant-tour
  // circuits and multi-depot VRP).
  void Init(int num_nodes, absl::Span<const int> start_depots,
            absl::Span<const int> end_depots);

  // Installs full committed routes (each route `p` must start with
  // `start_depots[p]` and end with `end_depots[p]`; any non-depot node not in
  // any route is marked inactive / optional-dropped).
  void ResetRoutes(const std::vector<std::vector<int>>& routes);

  // --- Tentative Move Staging (Zero Allocations) ---
  void ClearTrial();
  // Stages a tentative modification for `plan.path`. Multiple paths (e.g., 2
  // paths for inter-route Relocate/Swap/2-opt*/SWAP*) can be staged together.
  void StagePlan(const PathPlan& plan);

  // Reverts all staged plans in O(#staged paths).
  void Revert();

  // Commits all staged plans into `committed_nodes_` in O(sum changed path
  // lengths), increments `path_epoch_[p]` for every modified path, and compacts
  // `committed_nodes_` whenever it exceeds `4 * num_nodes_`.
  void Commit();

  // --- Convenience Chain Builders (Zero Allocations) ---
  // Reverses segment `[pos_l, pos_r]` (inclusive, interior positions
  // `1..len-2`) on `path` (`2-opt`).
  bool BuildTwoOptPlan(int path, int pos_l, int pos_r, PathPlan* plan) const;

  // Relocates contiguous chain `[pos, pos + len - 1]` on `src_path` to
  // immediately follow `dst_after_pos` on `dst_path` (`Or-opt` / `Relocate`),
  // optionally reversed. Handles both intra-route (`src == dst`) and
  // inter-route (`src != dst`, filling `plan1` and `plan2`).
  bool BuildRelocatePlan(int src_path, int pos, int chain_len, int dst_path,
                         int dst_after_pos, bool reverse_chain, PathPlan* plan1,
                         PathPlan* plan2) const;

  // Swaps segment `[pos1, pos1 + len1 - 1]` on `p1` with `[pos2, pos2 + len2 -
  // 1]` on `p2` (`Swap(1,1)`, `Swap(2,1)`, `Swap(2,2)`).
  bool BuildSwapPlan(int p1, int pos1, int len1, int p2, int pos2, int len2,
                     PathPlan* plan1, PathPlan* plan2) const;

  // Inter-route `2-opt*` / Cross: exchanges tails after `pos1` on `p1` and
  // after `pos2` on `p2` (preserving each vehicle's own `end_depot`).
  bool BuildTwoOptStarPlan(int p1, int pos1, int p2, int pos2, PathPlan* plan1,
                           PathPlan* plan2) const;

  // Vidal's `SWAP*`: removes `pos1` from `p1` and `pos2` from `p2`, inserting
  // `node2` after `ins1_after` on `p1` (indexed in `p1` *after* removing
  // `pos1`!) and `node1` after `ins2_after` on `p2` (indexed after removing
  // `pos2`).
  bool BuildSwapStarPlan(int p1, int pos1, int ins1_after_reduced, int p2,
                         int pos2, int ins2_after_reduced, PathPlan* plan1,
                         PathPlan* plan2) const;

  // Optional-visit moves (`fzn_mario`, `fzn_tpp`, prize-collecting).
  bool BuildInsertNodePlan(int node, int dst_path, int dst_after_pos,
                           PathPlan* plan) const;
  bool BuildRemoveNodePlan(int node, PathPlan* plan) const;

  // --- Accessors ---
  int num_nodes() const { return num_nodes_; }
  int num_paths() const { return num_paths_; }
  int num_active_paths() const { return num_active_paths_; }

  int start_depot(int p) const { return start_depots_[p]; }
  int end_depot(int p) const { return end_depots_[p]; }
  bool is_depot(int u) const { return is_depot_[u] != 0; }
  bool is_active(int u) const { return node_path_[u] >= 0; }
  int node_path(int u) const { return node_path_[u]; }
  int node_pos(int u) const { return node_pos_[u]; }

  int path_begin(int p) const { return path_begin_[p]; }
  int path_end(int p) const { return path_end_[p]; }
  int path_size(int p) const { return path_end_[p] - path_begin_[p]; }
  // Number of customer visits on path `p` (excluding start & end depots).
  int path_num_visits(int p) const { return std::max(0, path_size(p) - 2); }
  int path_node(int p, int pos) const {
    return committed_nodes_[path_begin_[p] + pos];
  }
  absl::Span<const int> PathNodes(int p) const {
    return absl::MakeConstSpan(committed_nodes_.data() + path_begin_[p],
                               path_end_[p] - path_begin_[p]);
  }
  absl::Span<const int> committed_nodes() const { return committed_nodes_; }

  uint64_t path_epoch(int p) const { return path_epoch_[p]; }
  uint64_t global_epoch() const { return global_epoch_; }

  // Materializes a `PathPlan` into `out_nodes` (for filter inspection or
  // debug).
  void MaterializePlan(const PathPlan& plan, std::vector<int>* out_nodes) const;

  absl::Span<const PathPlan> staged_plans() const {
    return absl::MakeConstSpan(staged_plans_.data(), num_staged_plans_);
  }

 private:
  void CompactIfNeeded();
  void RebuildNodeIndexForPath(int p);

  int num_nodes_ = 0;
  int num_paths_ = 0;
  int num_active_paths_ = 0;

  std::vector<int> start_depots_;
  std::vector<int> end_depots_;
  std::vector<uint8_t> is_depot_;

  std::vector<int> committed_nodes_;
  std::vector<int> path_begin_;
  std::vector<int> path_end_;
  std::vector<int> node_path_;  // -1 if inactive or shared depot.
  std::vector<int>
      node_pos_;  // Position within `path_begin_[p]..path_end_[p]`.

  std::vector<uint64_t> path_epoch_;
  uint64_t global_epoch_ = 1;

  static constexpr int kMaxStagedPaths = 4;
  int num_staged_plans_ = 0;
  std::array<PathPlan, kMaxStagedPaths> staged_plans_{};
  std::vector<int> commit_scratch_;
};

// ============================================================================
// 4. Bucketed Best-Insertion Queue (`NodeEntryQueue`)
// ============================================================================
// Maintains candidate insertions `(node, dst_path, insert_after_node, cost)`
// bucketed by `insert_after_node` with epoch invalidation (clean-room design
// inspired by OR-Tools `routing/search.cc` `NodeEntryQueue`).
// Inserting `u` after `p` invalidates ONLY bucket `p` in O(1), avoiding
// O(N^2) priority-queue rebuilds during Global Cheapest Insertion and SISR!
class NodeEntryQueue {
 public:
  struct Entry {
    int node = -1;
    int path = -1;
    int insert_after_node = -1;
    int64_t delta_cost = kRouteMaxSafeVal;
    uint32_t bucket_epoch = 0;
  };

  void Reset(int num_nodes);

  // Invalidates all queued insertions immediately following
  // `insert_after_node`.
  void InvalidateBucket(int insert_after_node);

  // Marks `node` as already inserted so stale entries for `node` are skipped.
  void MarkInserted(int node);

  // Pushes a candidate insertion into the min-heap with current bucket epoch.
  void Push(int node, int path, int insert_after_node, int64_t delta_cost);

  // Pops the lowest-cost valid (non-stale, non-inserted) entry. Returns false
  // if no valid entries remain.
  bool PopBest(Entry* out);

  bool empty() const { return heap_.empty(); }

 private:
  struct HeapCmp {
    bool operator()(const Entry& a, const Entry& b) const {
      if (a.delta_cost != b.delta_cost) return a.delta_cost > b.delta_cost;
      return a.node > b.node;
    }
  };

  std::vector<uint32_t> bucket_epoch_;
  std::vector<uint8_t> inserted_;
  std::vector<Entry> heap_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_ROUTE_STATE_H_
