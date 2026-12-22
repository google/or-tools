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

#ifndef ORTOOLS_SAT_LS_TEMPORAL_NETWORK_H_
#define ORTOOLS_SAT_LS_TEMPORAL_NETWORK_H_

#include <cstdint>
#include <vector>

#include "absl/types/span.h"

namespace operations_research {
namespace sat {
namespace ls {

// Difference-constraint network over the start times s_0, ..., s_{n-1}.
//
// Notation:
// - Arc (u, v, w) encodes s_v - s_u >= w. A minimum time lag d >= 0 from u to
//   v is the arc (u, v, d); a maximum time lag D from u to v (s_v - s_u <= D)
//   is the arc (v, u, -D).
// - Each node t has a static window [est0_t, lst0_t] and a release r_t >=
// est0_t
//   (raised by `RaiseRelease()`). A node is either free or fixed at a time
//   f_t (`Fix()`).
// - est_t / lst_t are the tightest bounds implied by the arcs, the windows of
//   free nodes ([r_t, lst0_t]) and the fixed times ([f_t, f_t]): est is the
//   longest-path closure from the lower bounds, lst the longest-path closure
//   (backwards) from the upper bounds.
//
// Lemma 1 (windows). If no positive cycle exists and est_t <= lst_t for all t,
// then for any free t and any s in [est_t, lst_t] there is an assignment of all
// free nodes respecting every arc, window and fixed time with s_t = s (classic
// STN result: est/lst are exact projections of the feasible region).
//
// Lemma 2 (witness). The latest bound lst_t is either lst0_t or lst_v - w for
// the last arc (t, v, w) that strictly decreased it; following these witness
// arcs from t ends at the node whose own upper bound (a fixed time, or a static
// deadline) determines lst_t. `LatestBoundRoot(t)` returns that node when it
// is fixed, which is the node a max-lag unscheduling step must delay.
//
// Complexity: `Fix()` runs an incremental label-correcting pass touching only
// nodes whose bound changes; `Recompute()` is a full pass, O(n * m) worst case
// (Bellman-Ford), typically near-linear. Positive cycles are detected when a
// label-correcting path uses more than n arcs.
class TemporalNetwork {
 public:
  // Builds the arc structure (CSR). Arcs may be added in any order.
  void Build(int num_nodes, absl::Span<const int> tails,
             absl::Span<const int> heads, absl::Span<const int64_t> weights);

  // Sets static windows, clears releases and fixed nodes, and computes the
  // bounds. Returns false if the network is inconsistent.
  bool Reset(absl::Span<const int64_t> est0, absl::Span<const int64_t> lst0);

  // Fixes free node `t` at `s`, which must lie in [est(t), lst(t)], and
  // propagates. Returns false only on an internal inconsistency.
  bool Fix(int t, int64_t s);

  // Frees node `t` (bounds are stale until `Recompute()`).
  void Unfix(int t) { fixed_[t] = false; }

  // Raises the release of free node `t` to at least `r` (bounds are stale until
  // `Recompute()`).
  void RaiseRelease(int t, int64_t r);

  // Full recomputation from windows, releases and fixed times. Returns false if
  // the network is inconsistent (positive cycle or empty window).
  bool Recompute();

  // Fixed node whose time determines lst(t) (Lemma 2), or -1 if lst(t) comes
  // from a static deadline.
  int LatestBoundRoot(int t) const;

  int num_nodes() const { return num_nodes_; }
  int64_t est(int t) const { return est_[t]; }
  int64_t lst(int t) const { return lst_[t]; }
  bool fixed(int t) const { return fixed_[t]; }
  int64_t release(int t) const { return release_[t]; }

 private:
  // Label-correcting passes from the nodes in `queue_` (forward on est,
  // backward on lst). Return false on a positive cycle or empty window.
  // Leaves the propagation queue empty (and `in_queue_` all false) on
  // failure, so the network can be reused without a full reset.
  bool ClearQueueAndFail();
  bool PropagateEst();
  bool PropagateLst();

  int num_nodes_ = 0;
  // Outgoing arcs of u: [out_start_[u], out_start_[u + 1]) in out_head_/out_w_.
  std::vector<int> out_start_;
  std::vector<int> out_head_;
  std::vector<int64_t> out_w_;
  // Incoming arcs of v: [in_start_[v], in_start_[v + 1]) in in_tail_/in_w_.
  std::vector<int> in_start_;
  std::vector<int> in_tail_;
  std::vector<int64_t> in_w_;

  std::vector<int64_t> est0_;
  std::vector<int64_t> lst0_;
  std::vector<int64_t> release_;
  std::vector<bool> fixed_;
  std::vector<int64_t> fix_time_;
  std::vector<int64_t> est_;
  std::vector<int64_t> lst_;
  // Head of the arc that last decreased lst_t, or -1 (Lemma 2).
  std::vector<int> lst_witness_;
  // Number of arcs on the current label-correcting path (cycle detection).
  std::vector<int> path_len_;
  std::vector<bool> in_queue_;
  std::vector<int> queue_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_TEMPORAL_NETWORK_H_
