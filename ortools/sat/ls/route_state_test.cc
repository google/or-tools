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
#include <cstdint>
#include <random>
#include <vector>

#include "gtest/gtest.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(RouteStateTest, TimeWarpSummaryAssociativityAndExactness) {
  // 4-node chain with waiting and lateness (time warp).
  const int64_t svc[4] = {2, 3, 2, 1};
  const int64_t early[4] = {0, 10, 12, 20};
  const int64_t late[4] = {5, 12, 14, 22};
  const int64_t tr[3] = {4, 5, 3};

  TimeWarpSummary n[4];
  for (int i = 0; i < 4; ++i) {
    n[i] = TimeWarpSummary::MakeSingle(i, svc[i], early[i], late[i]);
  }

  // Left-associated: (((n0 + n1) + n2) + n3)
  const TimeWarpSummary left = TimeWarpSummary::Compose(
      TimeWarpSummary::Compose(TimeWarpSummary::Compose(n[0], n[1], tr[0]),
                               n[2], tr[1]),
      n[3], tr[2]);
  // Right-associated: (n0 + (n1 + (n2 + n3)))
  const TimeWarpSummary right = TimeWarpSummary::Compose(
      n[0],
      TimeWarpSummary::Compose(
          n[1], TimeWarpSummary::Compose(n[2], n[3], tr[2]), tr[1]),
      tr[0]);
  // Balanced: ((n0 + n1) + (n2 + n3))
  const TimeWarpSummary mid = TimeWarpSummary::Compose(
      TimeWarpSummary::Compose(n[0], n[1], tr[0]),
      TimeWarpSummary::Compose(n[2], n[3], tr[2]), tr[1]);

  EXPECT_EQ(left.duration, right.duration);
  EXPECT_EQ(left.time_warp, right.time_warp);
  EXPECT_EQ(left.earliest, right.earliest);
  EXPECT_EQ(left.latest, right.latest);
  EXPECT_EQ(left.duration, mid.duration);
  EXPECT_EQ(left.time_warp, mid.time_warp);
  EXPECT_EQ(left.earliest, mid.earliest);
  EXPECT_EQ(left.latest, mid.latest);

  // Manual trace:
  // n0 starts at 0..5, svc 2, tr 4 -> arrives n1 at 6..11 -> starts n1 at 10
  // (svc 3, tr 5) -> arrives n2 at 18 > late[2]=14 -> time_warp = 4, warped
  // back to 14 -> leaves n2 at 16, tr 3 -> arrives n3 at 19 < early[3]=20 ->
  // wait 1, starts n3 at 20, ends at 21.
  EXPECT_EQ(left.time_warp, 4);
  EXPECT_EQ(left.MinEndTime(), 21);
}

TEST(RouteStateTest, DimensionRIQMatchesStepByStepPropagation) {
  std::mt19937_64 rng(42);
  const int n = 20;
  std::vector<int> nodes(n);
  std::vector<int64_t> win_lo(n), win_hi(n), tr_lo(n - 1), tr_hi(n - 1);
  for (int i = 0; i < n; ++i) {
    nodes[i] = i;
    win_lo[i] = i * 5;
    win_hi[i] = i * 5 + 30;
  }
  for (int i = 0; i < n - 1; ++i) {
    // Mix of positive and negative transits (e.g., P&D load / tight TW).
    tr_lo[i] = static_cast<int64_t>(rng() % 11) - 3;
    tr_hi[i] = tr_lo[i] + static_cast<int64_t>(rng() % 8);
  }

  DimensionRIQ riq;
  riq.Build(nodes, win_lo, win_hi, tr_lo, tr_hi);

  for (int l = 0; l < n; ++l) {
    for (int r = l; r < n; ++r) {
      const CumulSegmentTransfer seg = riq.Query(l, r);
      int64_t riq_lo = 0, riq_hi = 0;
      const bool riq_ok = seg.Propagate(win_lo[l], win_hi[l], &riq_lo, &riq_hi);

      // Exact step-by-step forward propagation.
      int64_t cur_lo = win_lo[l];
      int64_t cur_hi = win_hi[l];
      bool step_ok = (cur_lo <= cur_hi);
      for (int i = l; i < r && step_ok; ++i) {
        cur_lo = std::max(win_lo[i + 1], cur_lo + tr_lo[i]);
        cur_hi = std::min(win_hi[i + 1], cur_hi + tr_hi[i]);
        if (cur_lo > cur_hi) step_ok = false;
      }
      EXPECT_EQ(riq_ok, step_ok) << "l=" << l << " r=" << r;
      if (step_ok) {
        EXPECT_EQ(riq_lo, cur_lo) << "l=" << l << " r=" << r;
        EXPECT_EQ(riq_hi, cur_hi) << "l=" << l << " r=" << r;
      }
    }
  }
}

TEST(RouteStateTest, FlatPathStateMovesCommitRevertAndCompaction) {
  // 2 vehicles with distinct start/end depots: V0: (0 -> 1), V1: (2 -> 3).
  // Customers: 4, 5, 6, 7, 8, 9.
  FlatPathState st;
  st.Init(10, {0, 2}, {1, 3});
  st.ResetRoutes({{0, 4, 5, 6, 1}, {2, 7, 8, 3}});
  EXPECT_EQ(st.num_active_paths(), 2);
  EXPECT_TRUE(st.is_active(4));
  EXPECT_FALSE(st.is_active(9));

  // 2-opt on V0: reverse [4, 5, 6] -> [6, 5, 4].
  PathPlan p1, p2;
  ASSERT_TRUE(st.BuildTwoOptPlan(0, 1, 3, &p1));
  st.StagePlan(p1);
  st.Commit();
  EXPECT_EQ(std::vector<int>(st.PathNodes(0).begin(), st.PathNodes(0).end()),
            (std::vector<int>{0, 6, 5, 4, 1}));

  // Inter-route 2-opt*: preserves each vehicle's own end depot (`1` and `3`)!
  ASSERT_TRUE(st.BuildTwoOptStarPlan(0, 1, 1, 1, &p1, &p2));
  st.StagePlan(p1);
  st.StagePlan(p2);
  st.Commit();
  EXPECT_EQ(std::vector<int>(st.PathNodes(0).begin(), st.PathNodes(0).end()),
            (std::vector<int>{0, 6, 8, 1}));
  EXPECT_EQ(std::vector<int>(st.PathNodes(1).begin(), st.PathNodes(1).end()),
            (std::vector<int>{2, 7, 5, 4, 3}));

  // SWAP*: remove pos 1 (6) from V0 and pos 2 (5) from V1; insert 5 after pos 1
  // of reduced V0 ([0, 8, 1] -> [0, 8, 5, 1]) and 6 after pos 0 of reduced V1
  // ([2, 7, 4, 3] -> [2, 6, 7, 4, 3]).
  ASSERT_TRUE(st.BuildSwapStarPlan(0, 1, 1, 1, 2, 0, &p1, &p2));
  st.StagePlan(p1);
  st.StagePlan(p2);
  st.Commit();
  EXPECT_EQ(std::vector<int>(st.PathNodes(0).begin(), st.PathNodes(0).end()),
            (std::vector<int>{0, 8, 5, 1}));
  EXPECT_EQ(std::vector<int>(st.PathNodes(1).begin(), st.PathNodes(1).end()),
            (std::vector<int>{2, 6, 7, 4, 3}));

  // Insert inactive node 9 after depot 0 on V0, then remove it.
  ASSERT_TRUE(st.BuildInsertNodePlan(9, 0, 0, &p1));
  st.StagePlan(p1);
  st.Commit();
  EXPECT_TRUE(st.is_active(9));
  EXPECT_EQ(st.node_path(9), 0);
  EXPECT_EQ(st.node_pos(9), 1);

  ASSERT_TRUE(st.BuildRemoveNodePlan(9, &p1));
  st.StagePlan(p1);
  st.Commit();
  EXPECT_FALSE(st.is_active(9));
}

TEST(RouteStateTest, NodeEntryQueueEpochInvalidation) {
  NodeEntryQueue q;
  q.Reset(5);
  q.Push(/*node=*/2, /*path=*/0, /*insert_after=*/0, /*delta=*/10);
  q.Push(/*node=*/3, /*path=*/0, /*insert_after=*/0, /*delta=*/5);
  q.Push(/*node=*/4, /*path=*/0, /*insert_after=*/1, /*delta=*/12);

  // Invalidate bucket 0 -> both entries for insert_after=0 become stale!
  q.InvalidateBucket(0);
  q.Push(/*node=*/3, /*path=*/0, /*insert_after=*/0, /*delta=*/20);

  NodeEntryQueue::Entry best;
  ASSERT_TRUE(q.PopBest(&best));
  EXPECT_EQ(best.node, 4);
  EXPECT_EQ(best.delta_cost, 12);

  q.MarkInserted(3);
  EXPECT_FALSE(q.PopBest(&best));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
