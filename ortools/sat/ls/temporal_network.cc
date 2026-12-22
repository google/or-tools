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

#include "ortools/sat/ls/temporal_network.h"

#include <algorithm>
#include <cstdint>
#include <vector>

#include "absl/log/check.h"
#include "absl/types/span.h"

namespace operations_research {
namespace sat {
namespace ls {

void TemporalNetwork::Build(int num_nodes, absl::Span<const int> tails,
                            absl::Span<const int> heads,
                            absl::Span<const int64_t> weights) {
  DCHECK_EQ(tails.size(), heads.size());
  DCHECK_EQ(tails.size(), weights.size());
  num_nodes_ = num_nodes;
  const int num_arcs = static_cast<int>(tails.size());
  out_start_.assign(num_nodes + 1, 0);
  in_start_.assign(num_nodes + 1, 0);
  for (int a = 0; a < num_arcs; ++a) {
    DCHECK(tails[a] >= 0 && tails[a] < num_nodes);
    DCHECK(heads[a] >= 0 && heads[a] < num_nodes);
    ++out_start_[tails[a] + 1];
    ++in_start_[heads[a] + 1];
  }
  for (int u = 0; u < num_nodes; ++u) {
    out_start_[u + 1] += out_start_[u];
    in_start_[u + 1] += in_start_[u];
  }
  out_head_.resize(num_arcs);
  out_w_.resize(num_arcs);
  in_tail_.resize(num_arcs);
  in_w_.resize(num_arcs);
  std::vector<int> out_pos(out_start_.begin(), out_start_.end() - 1);
  std::vector<int> in_pos(in_start_.begin(), in_start_.end() - 1);
  for (int a = 0; a < num_arcs; ++a) {
    const int o = out_pos[tails[a]]++;
    out_head_[o] = heads[a];
    out_w_[o] = weights[a];
    const int i = in_pos[heads[a]]++;
    in_tail_[i] = tails[a];
    in_w_[i] = weights[a];
  }
  est_.assign(num_nodes, 0);
  lst_.assign(num_nodes, 0);
  lst_witness_.assign(num_nodes, -1);
  path_len_.assign(num_nodes, 0);
  in_queue_.assign(num_nodes, false);
  fixed_.assign(num_nodes, false);
  fix_time_.assign(num_nodes, 0);
  queue_.clear();
}

bool TemporalNetwork::Reset(absl::Span<const int64_t> est0,
                            absl::Span<const int64_t> lst0) {
  DCHECK_EQ(est0.size(), num_nodes_);
  DCHECK_EQ(lst0.size(), num_nodes_);
  est0_.assign(est0.begin(), est0.end());
  lst0_.assign(lst0.begin(), lst0.end());
  release_ = est0_;
  fixed_.assign(num_nodes_, false);
  return Recompute();
}

void TemporalNetwork::RaiseRelease(int t, int64_t r) {
  DCHECK(!fixed_[t]);
  release_[t] = std::max(release_[t], r);
}

bool TemporalNetwork::ClearQueueAndFail() {
  for (const int t : queue_) in_queue_[t] = false;
  queue_.clear();
  return false;
}

bool TemporalNetwork::PropagateEst() {
  // Queue-based label correcting (SPFA). A node reached through a path of
  // more than num_nodes_ arcs proves a positive cycle.
  for (size_t head = 0; head < queue_.size(); ++head) {
    const int u = queue_[head];
    in_queue_[u] = false;
    for (int a = out_start_[u]; a < out_start_[u + 1]; ++a) {
      const int v = out_head_[a];
      const int64_t cand = est_[u] + out_w_[a];
      if (cand <= est_[v]) continue;
      if (fixed_[v] || cand > lst_[v]) return ClearQueueAndFail();
      est_[v] = cand;
      path_len_[v] = path_len_[u] + 1;
      if (path_len_[v] > num_nodes_) return ClearQueueAndFail();
      if (!in_queue_[v]) {
        in_queue_[v] = true;
        queue_.push_back(v);
      }
    }
  }
  queue_.clear();
  return true;
}

bool TemporalNetwork::PropagateLst() {
  for (size_t head = 0; head < queue_.size(); ++head) {
    const int v = queue_[head];
    in_queue_[v] = false;
    for (int a = in_start_[v]; a < in_start_[v + 1]; ++a) {
      const int u = in_tail_[a];
      const int64_t cand = lst_[v] - in_w_[a];
      if (cand >= lst_[u]) continue;
      if (fixed_[u] || cand < est_[u]) return ClearQueueAndFail();
      lst_[u] = cand;
      lst_witness_[u] = v;
      path_len_[u] = path_len_[v] + 1;
      if (path_len_[u] > num_nodes_) return ClearQueueAndFail();
      if (!in_queue_[u]) {
        in_queue_[u] = true;
        queue_.push_back(u);
      }
    }
  }
  queue_.clear();
  return true;
}

bool TemporalNetwork::Recompute() {
  // Upper bounds first so that PropagateEst() can detect empty windows (lst is
  // not closed yet, but any violation already proves inconsistency); the lst
  // pass then re-checks every window against the final est.
  for (int t = 0; t < num_nodes_; ++t) {
    lst_[t] = lst0_[t];
    est_[t] = release_[t];
    lst_witness_[t] = -1;
    path_len_[t] = 0;
    in_queue_[t] = false;
  }
  for (int t = 0; t < num_nodes_; ++t) {
    if (!fixed_[t]) continue;
    est_[t] = fix_time_[t];
    lst_[t] = fix_time_[t];
  }
  queue_.clear();
  for (int t = 0; t < num_nodes_; ++t) {
    if (est_[t] > lst_[t]) return false;
    in_queue_[t] = true;
    queue_.push_back(t);
  }
  if (!PropagateEst()) return false;
  for (int t = 0; t < num_nodes_; ++t) {
    path_len_[t] = 0;
    in_queue_[t] = true;
    queue_.push_back(t);
  }
  return PropagateLst();
}

bool TemporalNetwork::Fix(int t, int64_t s) {
  DCHECK(!fixed_[t]);
  DCHECK_GE(s, est_[t]);
  DCHECK_LE(s, lst_[t]);
  fixed_[t] = true;
  fix_time_[t] = s;
  const bool est_changed = s > est_[t];
  const bool lst_changed = s < lst_[t];
  est_[t] = s;
  lst_[t] = s;
  lst_witness_[t] = -1;
  if (est_changed) {
    path_len_[t] = 0;
    in_queue_[t] = true;
    queue_.push_back(t);
    if (!PropagateEst()) return false;
  }
  if (lst_changed) {
    path_len_[t] = 0;
    in_queue_[t] = true;
    queue_.push_back(t);
    if (!PropagateLst()) return false;
  }
  return true;
}

int TemporalNetwork::LatestBoundRoot(int t) const {
  int node = t;
  // The witness graph is acyclic (strict decreases only); the bound is a
  // safety net against stale witnesses after Unfix() without Recompute().
  for (int steps = 0; steps <= num_nodes_; ++steps) {
    if (fixed_[node] && node != t) return node;
    const int next = lst_witness_[node];
    if (next < 0) return -1;
    node = next;
  }
  return -1;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
