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

#include "ortools/sat/ls/chain_timing.h"

#include <algorithm>
#include <cstdint>
#include <random>
#include <vector>

#include "absl/random/distributions.h"
#include "gtest/gtest.h"
#include "ortools/sat/ls/time_placement.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

int64_t VisitCost(const ChainTiming::Visit& v, int64_t t) {
  return v.linear_cost * t +
         v.tardiness_weight * std::max<int64_t>(0, t - v.tardiness_due) +
         v.earliness_weight * std::max<int64_t>(0, v.earliness_due - t);
}

// Compares with `TimePlacementProblem` (min-cost-flow, itself checked against
// brute force) on random chains.
TEST(ChainTimingTest, MatchesTimePlacementOnRandomChains) {
  std::mt19937_64 rng(4242);
  ChainTiming dp;
  int num_feasible = 0;
  for (int iter = 0; iter < 5000; ++iter) {
    const int n = absl::Uniform<int>(rng, 1, 8);
    std::vector<ChainTiming::Visit> visits(n);
    std::vector<int64_t> gaps(n - 1);
    TimePlacementProblem oracle;
    for (int k = 0; k < n; ++k) {
      ChainTiming::Visit& v = visits[k];
      v.lb = absl::Uniform<int64_t>(rng, -5, 30);
      v.ub = v.lb + absl::Uniform<int64_t>(rng, 0, 25);
      v.linear_cost = absl::Uniform<int64_t>(rng, -2, 3);
      if (absl::Bernoulli(rng, 0.6)) {
        v.tardiness_due = absl::Uniform<int64_t>(rng, -5, 50);
        v.tardiness_weight = absl::Uniform<int64_t>(rng, 0, 5);
      }
      if (absl::Bernoulli(rng, 0.6)) {
        v.earliness_due = absl::Uniform<int64_t>(rng, -5, 50);
        v.earliness_weight = absl::Uniform<int64_t>(rng, 0, 5);
      }
      const int p = oracle.AddTimePoint(v.lb, v.ub, v.linear_cost);
      oracle.AddTardiness(p, v.tardiness_due, v.tardiness_weight);
      oracle.AddEarliness(p, v.earliness_due, v.earliness_weight);
      if (k > 0) {
        gaps[k - 1] = absl::Uniform<int64_t>(rng, -3, 10);
        oracle.AddPrecedence(k - 1, k, gaps[k - 1]);
      }
    }
    std::vector<int64_t> expected_times;
    const bool expected_feasible = oracle.Solve(&expected_times);
    std::vector<int64_t> times;
    int64_t cost;
    ASSERT_EQ(dp.Solve(visits, gaps, &times, &cost), expected_feasible)
        << "iter " << iter;
    if (!expected_feasible) continue;
    ++num_feasible;
    // Feasible, consistent and optimal.
    int64_t recomputed = 0;
    for (int k = 0; k < n; ++k) {
      ASSERT_GE(times[k], visits[k].lb) << "iter " << iter;
      ASSERT_LE(times[k], visits[k].ub) << "iter " << iter;
      if (k > 0) {
        ASSERT_GE(times[k], times[k - 1] + gaps[k - 1]);
      }
      recomputed += VisitCost(visits[k], times[k]);
    }
    EXPECT_EQ(recomputed, cost) << "iter " << iter;
    EXPECT_EQ(cost, oracle.Cost(expected_times)) << "iter " << iter;
  }
  EXPECT_GT(num_feasible, 1000);
  EXPECT_LT(num_feasible, 5000);
}

TEST(ChainTimingTest, ZeroCostIsEarliestArrival) {
  // Route with windows [0, 100], [20, 30], [0, 100], unbounded last window.
  std::vector<ChainTiming::Visit> visits(4);
  visits[1].lb = 20;
  visits[1].ub = 30;
  visits[0].ub = visits[2].ub = 100;
  const std::vector<int64_t> gaps = {5, 7, 3};
  ChainTiming dp;
  std::vector<int64_t> times;
  int64_t cost;
  ASSERT_TRUE(dp.Solve(visits, gaps, &times, &cost));
  EXPECT_EQ(cost, 0);
  EXPECT_EQ(times, (std::vector<int64_t>{0, 20, 27, 30}));
}

TEST(ChainTimingTest, SoftWindowWaitsInsteadOfArrivingEarly) {
  // Visit 1 prefers [40, 50] (earliness weight 3, tardiness weight 1) but can
  // be reached at 10: the optimum waits until 40. Visit 2 then has a lateness
  // cost of 2 per unit after 45 and gets 45 = 40 + 5.
  std::vector<ChainTiming::Visit> visits(3);
  visits[1].earliness_due = 40;
  visits[1].earliness_weight = 3;
  visits[1].tardiness_due = 50;
  visits[1].tardiness_weight = 1;
  visits[2].tardiness_due = 45;
  visits[2].tardiness_weight = 2;
  const std::vector<int64_t> gaps = {10, 5};
  ChainTiming dp;
  std::vector<int64_t> times;
  int64_t cost;
  ASSERT_TRUE(dp.Solve(visits, gaps, &times, &cost));
  EXPECT_EQ(cost, 0);
  EXPECT_EQ(times, (std::vector<int64_t>{0, 40, 45}));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
