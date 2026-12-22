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

#include "ortools/sat/ls/route_state.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

inline int64_t SafeAdd(int64_t a, int64_t b) {
  if (a >= kRouteMaxSafeVal || b >= kRouteMaxSafeVal) return kRouteMaxSafeVal;
  if (a <= -kRouteMaxSafeVal || b <= -kRouteMaxSafeVal) {
    return -kRouteMaxSafeVal;
  }
  return std::clamp(a + b, -kRouteMaxSafeVal, kRouteMaxSafeVal);
}

inline int64_t SafeSub(int64_t a, int64_t b) { return SafeAdd(a, -b); }

}  // namespace

// ============================================================================
// CumulSegmentTransfer & DimensionRIQ
// ============================================================================

CumulSegmentTransfer CumulSegmentTransfer::Compose(
    const CumulSegmentTransfer& a, int64_t tr_lo, int64_t tr_hi,
    const CumulSegmentTransfer& b) {
  CumulSegmentTransfer out;
  if (!a.valid || !b.valid || tr_lo > tr_hi) {
    out.valid = false;
    return out;
  }
  // Range reachable at start of `b` from `a`'s output across `[tr_lo, tr_hi]`:
  const int64_t reach_lo = SafeAdd(a.out_min, tr_lo);
  const int64_t reach_hi = SafeAdd(a.out_max, tr_hi);
  // Intersect with `b`'s feasible input range `[b.in_min, b.in_max]`.
  const int64_t mid_lo = std::max(reach_lo, b.in_min);
  const int64_t mid_hi = std::min(reach_hi, b.in_max);
  if (mid_lo > mid_hi) {
    out.valid = false;
    return out;
  }
  // Backward-restrict `a`'s feasible input range `[a.in_min, a.in_max]` so
  // `a.out` can reach `[mid_lo, mid_hi]`.
  const int64_t need_a_out_lo = SafeSub(mid_lo, tr_hi);
  const int64_t need_a_out_hi = SafeSub(mid_hi, tr_lo);
  out.in_min = std::max(a.in_min, SafeSub(need_a_out_lo, a.shift_max));
  out.in_max = std::min(a.in_max, SafeSub(need_a_out_hi, a.shift_min));
  if (out.in_min > out.in_max) {
    out.valid = false;
    return out;
  }
  // Forward-propagate `[mid_lo, mid_hi]` through `b`.
  out.out_min = std::max(b.out_min, SafeAdd(mid_lo, b.shift_min));
  out.out_max = std::min(b.out_max, SafeAdd(mid_hi, b.shift_max));
  if (out.out_min > out.out_max) {
    out.valid = false;
    return out;
  }
  out.shift_min = SafeAdd(SafeAdd(a.shift_min, tr_lo), b.shift_min);
  out.shift_max = SafeAdd(SafeAdd(a.shift_max, tr_hi), b.shift_max);
  out.valid = true;
  return out;
}

bool CumulSegmentTransfer::Propagate(int64_t cur_lo, int64_t cur_hi,
                                     int64_t* next_lo, int64_t* next_hi) const {
  if (!valid) return false;
  const int64_t lo = std::max(cur_lo, in_min);
  const int64_t hi = std::min(cur_hi, in_max);
  if (lo > hi) return false;
  const int64_t o_lo = std::max(out_min, SafeAdd(lo, shift_min));
  const int64_t o_hi = std::min(out_max, SafeAdd(hi, shift_max));
  if (o_lo > o_hi) return false;
  *next_lo = o_lo;
  *next_hi = o_hi;
  return true;
}

void DimensionRIQ::Build(absl::Span<const int> nodes,
                         absl::Span<const int64_t> win_lo,
                         absl::Span<const int64_t> win_hi,
                         absl::Span<const int64_t> tr_lo,
                         absl::Span<const int64_t> tr_hi) {
  size_ = static_cast<int>(nodes.size());
  table_.clear();
  arc_tr_lo_.assign(tr_lo.begin(), tr_lo.end());
  arc_tr_hi_.assign(tr_hi.begin(), tr_hi.end());
  if (size_ == 0) return;

  const int levels =
      static_cast<int>(std::bit_width(static_cast<uint32_t>(size_)));
  table_.resize(levels);
  table_[0].resize(size_);
  for (int i = 0; i < size_; ++i) {
    const int u = nodes[i];
    table_[0][i] = CumulSegmentTransfer::MakeNode(win_lo[u], win_hi[u]);
  }
  for (int k = 1; k < levels; ++k) {
    const int half = 1 << (k - 1);
    const int span = 1 << k;
    const int count = size_ - span + 1;
    if (count <= 0) {
      table_.resize(k);
      break;
    }
    table_[k].resize(count);
    for (int i = 0; i < count; ++i) {
      const int bridge = i + half - 1;
      table_[k][i] = CumulSegmentTransfer::Compose(
          table_[k - 1][i], arc_tr_lo_[bridge], arc_tr_hi_[bridge],
          table_[k - 1][i + half]);
    }
  }
}

CumulSegmentTransfer DimensionRIQ::Query(int l, int r) const {
  DCHECK_GE(l, 0);
  DCHECK_LE(l, r);
  DCHECK_LT(r, size_);
  int cur = l;
  bool has_acc = false;
  CumulSegmentTransfer acc;
  while (cur <= r) {
    const int rem = r - cur + 1;
    const int k = std::min<int>(
        static_cast<int>(table_.size()) - 1,
        static_cast<int>(std::bit_width(static_cast<uint32_t>(rem))) - 1);
    const int step = 1 << k;
    const CumulSegmentTransfer& blk = table_[k][cur];
    if (!has_acc) {
      acc = blk;
      has_acc = true;
    } else {
      const int bridge = cur - 1;
      acc = CumulSegmentTransfer::Compose(acc, arc_tr_lo_[bridge],
                                          arc_tr_hi_[bridge], blk);
      if (!acc.valid) return acc;
    }
    cur += step;
  }
  return acc;
}

// ============================================================================
// FlatPathState
// ============================================================================

void FlatPathState::Init(int num_nodes, absl::Span<const int> start_depots,
                         absl::Span<const int> end_depots) {
  DCHECK_EQ(start_depots.size(), end_depots.size());
  num_nodes_ = num_nodes;
  num_paths_ = static_cast<int>(start_depots.size());
  num_active_paths_ = 0;
  start_depots_.assign(start_depots.begin(), start_depots.end());
  end_depots_.assign(end_depots.begin(), end_depots.end());
  is_depot_.assign(num_nodes_, 0);
  for (int p = 0; p < num_paths_; ++p) {
    DCHECK_GE(start_depots_[p], 0);
    DCHECK_LT(start_depots_[p], num_nodes_);
    DCHECK_GE(end_depots_[p], 0);
    DCHECK_LT(end_depots_[p], num_nodes_);
    is_depot_[start_depots_[p]] = 1;
    is_depot_[end_depots_[p]] = 1;
  }
  committed_nodes_.clear();
  committed_nodes_.reserve(static_cast<size_t>(num_nodes_ + 2 * num_paths_) *
                           4);
  path_begin_.assign(num_paths_, 0);
  path_end_.assign(num_paths_, 0);
  node_path_.assign(num_nodes_, -1);
  node_pos_.assign(num_nodes_, -1);
  path_epoch_.assign(num_paths_, 1);
  global_epoch_ = 1;
  num_staged_plans_ = 0;
  commit_scratch_.reserve(num_nodes_ + 2);
}

void FlatPathState::ResetRoutes(const std::vector<std::vector<int>>& routes) {
  DCHECK_EQ(static_cast<int>(routes.size()), num_paths_);
  committed_nodes_.clear();
  node_path_.assign(num_nodes_, -1);
  node_pos_.assign(num_nodes_, -1);
  num_active_paths_ = 0;
  num_staged_plans_ = 0;
  ++global_epoch_;

  for (int p = 0; p < num_paths_; ++p) {
    path_begin_[p] = static_cast<int>(committed_nodes_.size());
    if (routes[p].empty()) {
      committed_nodes_.push_back(start_depots_[p]);
      committed_nodes_.push_back(end_depots_[p]);
    } else {
      DCHECK_EQ(routes[p].front(), start_depots_[p]);
      DCHECK_EQ(routes[p].back(), end_depots_[p]);
      committed_nodes_.insert(committed_nodes_.end(), routes[p].begin(),
                              routes[p].end());
    }
    path_end_[p] = static_cast<int>(committed_nodes_.size());
    if (path_end_[p] - path_begin_[p] > 2) ++num_active_paths_;
    RebuildNodeIndexForPath(p);
    path_epoch_[p] = global_epoch_;
  }
}

void FlatPathState::RebuildNodeIndexForPath(int p) {
  const int b = path_begin_[p];
  const int e = path_end_[p];
  for (int idx = b + 1; idx < e - 1; ++idx) {
    const int u = committed_nodes_[idx];
    node_path_[u] = p;
    node_pos_[u] = idx - b;
  }
}

void FlatPathState::ClearTrial() { num_staged_plans_ = 0; }

void FlatPathState::StagePlan(const PathPlan& plan) {
  DCHECK_LT(num_staged_plans_, kMaxStagedPaths);
  staged_plans_[num_staged_plans_++] = plan;
}

void FlatPathState::Revert() { num_staged_plans_ = 0; }

void FlatPathState::MaterializePlan(const PathPlan& plan,
                                    std::vector<int>* out_nodes) const {
  out_nodes->clear();
  for (int i = 0; i < plan.num_chains; ++i) {
    const PathChain& ch = plan.chains[i];
    if (ch.begin_idx < 0) {
      out_nodes->push_back(-(ch.begin_idx + 1));
    } else if (!ch.reversed) {
      for (int idx = ch.begin_idx; idx < ch.end_idx; ++idx) {
        out_nodes->push_back(committed_nodes_[idx]);
      }
    } else {
      for (int idx = ch.end_idx - 1; idx >= ch.begin_idx; --idx) {
        out_nodes->push_back(committed_nodes_[idx]);
      }
    }
  }
}

void FlatPathState::Commit() {
  if (num_staged_plans_ == 0) return;
  ++global_epoch_;

  // First clear `node_path_` for interior nodes of all staged paths so moved
  // or removed nodes don't keep stale memberships.
  for (int s = 0; s < num_staged_plans_; ++s) {
    const int p = staged_plans_[s].path;
    const int old_b = path_begin_[p];
    const int old_e = path_end_[p];
    if (old_e - old_b > 2) --num_active_paths_;
    for (int idx = old_b + 1; idx < old_e - 1; ++idx) {
      const int u = committed_nodes_[idx];
      if (node_path_[u] == p) {
        node_path_[u] = -1;
        node_pos_[u] = -1;
      }
    }
  }

  // Append each new path sequence to `committed_nodes_` (reading safely from
  // old slices before updating `path_begin_`/`path_end_`).
  std::array<std::pair<int, int>, kMaxStagedPaths> new_ranges{};
  for (int s = 0; s < num_staged_plans_; ++s) {
    MaterializePlan(staged_plans_[s], &commit_scratch_);
    const int new_b = static_cast<int>(committed_nodes_.size());
    committed_nodes_.insert(committed_nodes_.end(), commit_scratch_.begin(),
                            commit_scratch_.end());
    const int new_e = static_cast<int>(committed_nodes_.size());
    new_ranges[s] = {new_b, new_e};
  }

  for (int s = 0; s < num_staged_plans_; ++s) {
    const int p = staged_plans_[s].path;
    path_begin_[p] = new_ranges[s].first;
    path_end_[p] = new_ranges[s].second;
    if (path_end_[p] - path_begin_[p] > 2) ++num_active_paths_;
    RebuildNodeIndexForPath(p);
    path_epoch_[p] = global_epoch_;
  }
  num_staged_plans_ = 0;
  CompactIfNeeded();
}

void FlatPathState::CompactIfNeeded() {
  const int threshold = std::max(1024, 4 * (num_nodes_ + 2 * num_paths_));
  if (static_cast<int>(committed_nodes_.size()) <= threshold) return;
  std::vector<int> compacted;
  compacted.reserve(static_cast<size_t>(num_nodes_ + 2 * num_paths_) * 2);
  for (int p = 0; p < num_paths_; ++p) {
    const int nb = static_cast<int>(compacted.size());
    compacted.insert(compacted.end(), committed_nodes_.begin() + path_begin_[p],
                     committed_nodes_.begin() + path_end_[p]);
    path_begin_[p] = nb;
    path_end_[p] = static_cast<int>(compacted.size());
  }
  committed_nodes_.swap(compacted);
}

bool FlatPathState::BuildTwoOptPlan(int path, int pos_l, int pos_r,
                                    PathPlan* plan) const {
  const int len = path_size(path);
  if (pos_l < 1 || pos_r >= len - 1 || pos_l >= pos_r) return false;
  const int b = path_begin_[path];
  const int e = path_end_[path];
  plan->Clear(path);
  plan->AddSlice(b, b + pos_l, false);
  plan->AddSlice(b + pos_l, b + pos_r + 1, true);
  plan->AddSlice(b + pos_r + 1, e, false);
  return true;
}

bool FlatPathState::BuildRelocatePlan(int src_path, int pos, int chain_len,
                                      int dst_path, int dst_after_pos,
                                      bool reverse_chain, PathPlan* plan1,
                                      PathPlan* plan2) const {
  const int src_len = path_size(src_path);
  const int dst_len = path_size(dst_path);
  if (chain_len <= 0 || pos < 1 || pos + chain_len > src_len - 1) return false;
  if (dst_after_pos < 0 || dst_after_pos >= dst_len - 1) return false;

  const int sb = path_begin_[src_path];
  const int se = path_end_[src_path];
  const int seg_b = sb + pos;
  const int seg_e = seg_b + chain_len;

  if (src_path == dst_path) {
    // No-op if inserting back in the exact same slot without reversal.
    if (dst_after_pos >= pos - 1 && dst_after_pos < pos + chain_len) {
      if (!reverse_chain || chain_len == 1) return false;
      return BuildTwoOptPlan(src_path, pos, pos + chain_len - 1, plan1);
    }
    plan1->Clear(src_path);
    if (dst_after_pos < pos - 1) {
      plan1->AddSlice(sb, sb + dst_after_pos + 1, false);
      plan1->AddSlice(seg_b, seg_e, reverse_chain);
      plan1->AddSlice(sb + dst_after_pos + 1, seg_b, false);
      plan1->AddSlice(seg_e, se, false);
    } else {
      plan1->AddSlice(sb, seg_b, false);
      plan1->AddSlice(seg_e, sb + dst_after_pos + 1, false);
      plan1->AddSlice(seg_b, seg_e, reverse_chain);
      plan1->AddSlice(sb + dst_after_pos + 1, se, false);
    }
    return true;
  }

  // Inter-route relocate.
  DCHECK(plan2 != nullptr);
  const int db = path_begin_[dst_path];
  const int de = path_end_[dst_path];
  plan1->Clear(src_path);
  plan1->AddSlice(sb, seg_b, false);
  plan1->AddSlice(seg_e, se, false);

  plan2->Clear(dst_path);
  plan2->AddSlice(db, db + dst_after_pos + 1, false);
  plan2->AddSlice(seg_b, seg_e, reverse_chain);
  plan2->AddSlice(db + dst_after_pos + 1, de, false);
  return true;
}

bool FlatPathState::BuildSwapPlan(int p1, int pos1, int len1, int p2, int pos2,
                                  int len2, PathPlan* plan1,
                                  PathPlan* plan2) const {
  const int sz1 = path_size(p1);
  const int sz2 = path_size(p2);
  if (len1 <= 0 || len2 <= 0 || pos1 < 1 || pos1 + len1 > sz1 - 1 || pos2 < 1 ||
      pos2 + len2 > sz2 - 1) {
    return false;
  }
  const int b1 = path_begin_[p1];
  const int e1 = path_end_[p1];
  const int b2 = path_begin_[p2];
  const int e2 = path_end_[p2];

  if (p1 == p2) {
    if (pos1 > pos2) {
      std::swap(pos1, pos2);
      std::swap(len1, len2);
    }
    if (pos1 + len1 > pos2) return false;  // Overlapping segments.
    plan1->Clear(p1);
    plan1->AddSlice(b1, b1 + pos1, false);
    plan1->AddSlice(b1 + pos2, b1 + pos2 + len2, false);
    plan1->AddSlice(b1 + pos1 + len1, b1 + pos2, false);
    plan1->AddSlice(b1 + pos1, b1 + pos1 + len1, false);
    plan1->AddSlice(b1 + pos2 + len2, e1, false);
    return true;
  }

  DCHECK(plan2 != nullptr);
  plan1->Clear(p1);
  plan1->AddSlice(b1, b1 + pos1, false);
  plan1->AddSlice(b2 + pos2, b2 + pos2 + len2, false);
  plan1->AddSlice(b1 + pos1 + len1, e1, false);

  plan2->Clear(p2);
  plan2->AddSlice(b2, b2 + pos2, false);
  plan2->AddSlice(b1 + pos1, b1 + pos1 + len1, false);
  plan2->AddSlice(b2 + pos2 + len2, e2, false);
  return true;
}

bool FlatPathState::BuildTwoOptStarPlan(int p1, int pos1, int p2, int pos2,
                                        PathPlan* plan1,
                                        PathPlan* plan2) const {
  if (p1 == p2) return false;
  const int sz1 = path_size(p1);
  const int sz2 = path_size(p2);
  if (pos1 < 0 || pos1 >= sz1 - 1 || pos2 < 0 || pos2 >= sz2 - 1) return false;
  // No-op if both tails are empty or both prefixes are empty.
  const bool t1_empty = (pos1 == sz1 - 2);
  const bool t2_empty = (pos2 == sz2 - 2);
  if (t1_empty && t2_empty) return false;
  if (pos1 == 0 && pos2 == 0) return false;

  const int b1 = path_begin_[p1];
  const int e1 = path_end_[p1];
  const int b2 = path_begin_[p2];
  const int e2 = path_end_[p2];

  // Preserve each vehicle's own end depot (`e1 - 1` and `e2 - 1`)!
  plan1->Clear(p1);
  plan1->AddSlice(b1, b1 + pos1 + 1, false);
  plan1->AddSlice(b2 + pos2 + 1, e2 - 1, false);
  plan1->AddSlice(e1 - 1, e1, false);

  plan2->Clear(p2);
  plan2->AddSlice(b2, b2 + pos2 + 1, false);
  plan2->AddSlice(b1 + pos1 + 1, e1 - 1, false);
  plan2->AddSlice(e2 - 1, e2, false);
  return true;
}

bool FlatPathState::BuildSwapStarPlan(int p1, int pos1, int ins1_after_reduced,
                                      int p2, int pos2, int ins2_after_reduced,
                                      PathPlan* plan1, PathPlan* plan2) const {
  if (p1 == p2) return false;
  const int sz1 = path_size(p1);
  const int sz2 = path_size(p2);
  if (pos1 < 1 || pos1 >= sz1 - 1 || pos2 < 1 || pos2 >= sz2 - 1) return false;
  // Reduced route sizes after removing `pos1` / `pos2`: `sz1 - 1` / `sz2 - 1`.
  if (ins1_after_reduced < 0 || ins1_after_reduced >= sz1 - 2) return false;
  if (ins2_after_reduced < 0 || ins2_after_reduced >= sz2 - 2) return false;

  const int b1 = path_begin_[p1];
  const int e1 = path_end_[p1];
  const int b2 = path_begin_[p2];
  const int e2 = path_end_[p2];

  auto build_one = [](int p, int b, int e, int rem_pos, int ins_red,
                      int foreign_idx, PathPlan* out) {
    out->Clear(p);
    if (ins_red < rem_pos) {
      out->AddSlice(b, b + ins_red + 1, false);
      out->AddSlice(foreign_idx, foreign_idx + 1, false);
      out->AddSlice(b + ins_red + 1, b + rem_pos, false);
      out->AddSlice(b + rem_pos + 1, e, false);
    } else {
      // `ins_red >= rem_pos` corresponds to original index `ins_red + 1`.
      out->AddSlice(b, b + rem_pos, false);
      out->AddSlice(b + rem_pos + 1, b + ins_red + 2, false);
      out->AddSlice(foreign_idx, foreign_idx + 1, false);
      out->AddSlice(b + ins_red + 2, e, false);
    }
  };
  build_one(p1, b1, e1, pos1, ins1_after_reduced, b2 + pos2, plan1);
  build_one(p2, b2, e2, pos2, ins2_after_reduced, b1 + pos1, plan2);
  return true;
}

bool FlatPathState::BuildInsertNodePlan(int node, int dst_path,
                                        int dst_after_pos,
                                        PathPlan* plan) const {
  if (node < 0 || node >= num_nodes_ || is_depot_[node] || is_active(node)) {
    return false;
  }
  const int dst_len = path_size(dst_path);
  if (dst_after_pos < 0 || dst_after_pos >= dst_len - 1) return false;
  const int db = path_begin_[dst_path];
  const int de = path_end_[dst_path];
  plan->Clear(dst_path);
  plan->AddSlice(db, db + dst_after_pos + 1, false);
  plan->AddSingleNode(node);
  plan->AddSlice(db + dst_after_pos + 1, de, false);
  return true;
}

bool FlatPathState::BuildRemoveNodePlan(int node, PathPlan* plan) const {
  if (node < 0 || node >= num_nodes_ || is_depot_[node] || !is_active(node)) {
    return false;
  }
  const int p = node_path_[node];
  const int pos = node_pos_[node];
  const int b = path_begin_[p];
  const int e = path_end_[p];
  plan->Clear(p);
  plan->AddSlice(b, b + pos, false);
  plan->AddSlice(b + pos + 1, e, false);
  return true;
}

// ============================================================================
// NodeEntryQueue
// ============================================================================

void NodeEntryQueue::Reset(int num_nodes) {
  bucket_epoch_.assign(num_nodes, 1);
  inserted_.assign(num_nodes, 0);
  heap_.clear();
}

void NodeEntryQueue::InvalidateBucket(int insert_after_node) {
  DCHECK_GE(insert_after_node, 0);
  DCHECK_LT(insert_after_node, static_cast<int>(bucket_epoch_.size()));
  ++bucket_epoch_[insert_after_node];
}

void NodeEntryQueue::MarkInserted(int node) {
  DCHECK_GE(node, 0);
  DCHECK_LT(node, static_cast<int>(inserted_.size()));
  inserted_[node] = 1;
}

void NodeEntryQueue::Push(int node, int path, int insert_after_node,
                          int64_t delta_cost) {
  Entry e;
  e.node = node;
  e.path = path;
  e.insert_after_node = insert_after_node;
  e.delta_cost = delta_cost;
  e.bucket_epoch = bucket_epoch_[insert_after_node];
  heap_.push_back(e);
  std::push_heap(heap_.begin(), heap_.end(), HeapCmp{});
}

bool NodeEntryQueue::PopBest(Entry* out) {
  while (!heap_.empty()) {
    std::pop_heap(heap_.begin(), heap_.end(), HeapCmp{});
    const Entry top = heap_.back();
    heap_.pop_back();
    if (inserted_[top.node]) continue;
    if (top.bucket_epoch != bucket_epoch_[top.insert_after_node]) continue;
    *out = top;
    return true;
  }
  return false;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
