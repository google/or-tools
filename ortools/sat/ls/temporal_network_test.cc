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
#include <limits>
#include <vector>

#include "absl/random/random.h"
#include "gtest/gtest.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

struct Arc {
  int u;
  int v;
  int64_t w;
};

TemporalNetwork MakeNetwork(int n, const std::vector<Arc>& arcs) {
  std::vector<int> tails, heads;
  std::vector<int64_t> weights;
  for (const Arc& a : arcs) {
    tails.push_back(a.u);
    heads.push_back(a.v);
    weights.push_back(a.w);
  }
  TemporalNetwork net;
  net.Build(n, tails, heads, weights);
  return net;
}

TEST(TemporalNetworkTest, MinAndMaxLag) {
  // s1 - s0 >= 3 (min lag), s1 - s0 <= 5 (max lag).
  TemporalNetwork net = MakeNetwork(2, {{0, 1, 3}, {1, 0, -5}});
  ASSERT_TRUE(net.Reset({0, 0}, {10, 10}));
  EXPECT_EQ(net.est(0), 0);
  EXPECT_EQ(net.lst(0), 7);
  EXPECT_EQ(net.est(1), 3);
  EXPECT_EQ(net.lst(1), 10);
  ASSERT_TRUE(net.Fix(0, 2));
  EXPECT_EQ(net.est(1), 5);
  EXPECT_EQ(net.lst(1), 7);
  // lst(1) = f0 + 5 comes from the fixed node 0.
  EXPECT_EQ(net.LatestBoundRoot(1), 0);
}

TEST(TemporalNetworkTest, PositiveCycleIsInconsistent) {
  TemporalNetwork net = MakeNetwork(2, {{0, 1, 3}, {1, 0, -2}});
  EXPECT_FALSE(net.Reset({0, 0}, {100, 100}));
}

TEST(TemporalNetworkTest, ReleaseAndUnfix) {
  TemporalNetwork net = MakeNetwork(3, {{0, 1, 2}, {1, 2, 2}, {2, 0, -6}});
  ASSERT_TRUE(net.Reset({0, 0, 0}, {20, 20, 20}));
  ASSERT_TRUE(net.Fix(0, 0));
  EXPECT_EQ(net.lst(2), 6);
  EXPECT_EQ(net.LatestBoundRoot(2), 0);
  // Delaying node 0 by 3 (max-lag unscheduling step).
  net.Unfix(0);
  net.RaiseRelease(0, 3);
  ASSERT_TRUE(net.Recompute());
  EXPECT_EQ(net.est(0), 3);
  EXPECT_EQ(net.est(2), 7);
}

// Brute force: enumerates all assignments in [0, H]^n.
TEST(TemporalNetworkTest, RandomBoundsMatchBruteForce) {
  absl::BitGen gen;
  constexpr int kHorizon = 6;
  for (int iter = 0; iter < 400; ++iter) {
    const int n = absl::Uniform<int>(gen, 2, 5);
    std::vector<Arc> arcs;
    const int m = absl::Uniform<int>(gen, 1, 2 * n + 1);
    for (int k = 0; k < m; ++k) {
      const int u = absl::Uniform<int>(gen, 0, n);
      int v = absl::Uniform<int>(gen, 0, n);
      if (v == u) v = (u + 1) % n;
      arcs.push_back({u, v, absl::Uniform<int64_t>(gen, -4, 4)});
    }
    std::vector<int64_t> est0(n), lst0(n);
    for (int t = 0; t < n; ++t) {
      est0[t] = absl::Uniform<int64_t>(gen, 0, 3);
      lst0[t] = absl::Uniform<int64_t>(gen, 3, kHorizon + 1);
    }
    // Optionally fix one node.
    const int fixed_node =
        absl::Bernoulli(gen, 0.5) ? absl::Uniform<int>(gen, 0, n) : -1;
    const int64_t fixed_time = absl::Uniform<int64_t>(gen, 0, kHorizon + 1);

    std::vector<int64_t> bf_min(n, std::numeric_limits<int64_t>::max());
    std::vector<int64_t> bf_max(n, std::numeric_limits<int64_t>::min());
    std::vector<int64_t> s(n, 0);
    bool any = false;
    int total = 1;
    for (int t = 0; t < n; ++t) total *= kHorizon + 1;
    for (int code = 0; code < total; ++code) {
      int c = code;
      for (int t = 0; t < n; ++t) {
        s[t] = c % (kHorizon + 1);
        c /= kHorizon + 1;
      }
      bool ok = true;
      for (int t = 0; t < n && ok; ++t) {
        ok = s[t] >= est0[t] && s[t] <= lst0[t];
      }
      if (fixed_node >= 0) ok = ok && s[fixed_node] == fixed_time;
      for (const Arc& a : arcs) ok = ok && s[a.v] - s[a.u] >= a.w;
      if (!ok) continue;
      any = true;
      for (int t = 0; t < n; ++t) {
        bf_min[t] = std::min(bf_min[t], s[t]);
        bf_max[t] = std::max(bf_max[t], s[t]);
      }
    }

    TemporalNetwork net = MakeNetwork(n, arcs);
    bool consistent = net.Reset(est0, lst0);
    if (consistent && fixed_node >= 0) {
      if (fixed_time < net.est(fixed_node) ||
          fixed_time > net.lst(fixed_node)) {
        consistent = false;
      } else {
        consistent = net.Fix(fixed_node, fixed_time);
      }
    }
    ASSERT_EQ(consistent, any) << "iter " << iter;
    if (!any) continue;
    for (int t = 0; t < n; ++t) {
      EXPECT_EQ(net.est(t), bf_min[t]) << "iter " << iter << " t " << t;
      EXPECT_EQ(net.lst(t), bf_max[t]) << "iter " << iter << " t " << t;
    }
    // Recompute() from scratch must agree with the incremental Fix().
    if (fixed_node >= 0) {
      std::vector<int64_t> est(n), lst(n);
      for (int t = 0; t < n; ++t) {
        est[t] = net.est(t);
        lst[t] = net.lst(t);
      }
      ASSERT_TRUE(net.Recompute());
      for (int t = 0; t < n; ++t) {
        EXPECT_EQ(net.est(t), est[t]);
        EXPECT_EQ(net.lst(t), lst[t]);
      }
      // Witness: if lst(t) < lst0(t) for a free t, and the root is the fixed
      // node, lst(t) must equal f + (a path bound); check root is fixed.
      for (int t = 0; t < n; ++t) {
        const int root = net.LatestBoundRoot(t);
        if (root >= 0) {
          EXPECT_TRUE(net.fixed(root));
        }
      }
    }
  }
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
