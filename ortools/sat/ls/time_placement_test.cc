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

#include "ortools/sat/ls/time_placement.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "gtest/gtest.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

struct RandomInstance {
  TimePlacementProblem problem;
  std::vector<int64_t> lb;
  std::vector<int64_t> ub;
  std::vector<std::vector<int64_t>> precedences;  // {from, to, delay}.
};

RandomInstance MakeRandomInstance(absl::BitGenRef rng) {
  RandomInstance inst;
  const int n = absl::Uniform<int>(rng, 1, 5);
  for (int v = 0; v < n; ++v) {
    const int64_t lb = absl::Uniform<int64_t>(rng, -2, 4);
    const int64_t ub = lb + absl::Uniform<int64_t>(rng, 0, 7);
    inst.lb.push_back(lb);
    inst.ub.push_back(ub);
    inst.problem.AddTimePoint(lb, ub, absl::Uniform<int64_t>(rng, -3, 4));
  }
  const int num_precedences = absl::Uniform<int>(rng, 0, 2 * n + 1);
  for (int k = 0; k < num_precedences; ++k) {
    const int from = absl::Uniform<int>(rng, 0, n);
    const int to = absl::Uniform<int>(rng, 0, n);
    const int64_t delay = absl::Uniform<int64_t>(rng, -3, 5);
    inst.problem.AddPrecedence(from, to, delay);
    inst.precedences.push_back({from, to, delay});
  }
  const int num_hinges = absl::Uniform<int>(rng, 0, 4);
  for (int k = 0; k < num_hinges; ++k) {
    const int point = absl::Uniform<int>(rng, 0, n);
    const int64_t due = absl::Uniform<int64_t>(rng, -2, 10);
    const int64_t weight = absl::Uniform<int64_t>(rng, 0, 5);
    if (absl::Bernoulli(rng, 0.5)) {
      inst.problem.AddTardiness(point, due, weight);
    } else {
      inst.problem.AddEarliness(point, due, weight);
    }
  }
  return inst;
}

bool IsFeasible(const RandomInstance& inst, const std::vector<int64_t>& t) {
  for (int v = 0; v < static_cast<int>(t.size()); ++v) {
    if (t[v] < inst.lb[v] || t[v] > inst.ub[v]) return false;
  }
  for (const std::vector<int64_t>& p : inst.precedences) {
    if (t[p[1]] < t[p[0]] + p[2]) return false;
  }
  return true;
}

// Enumerates every integer assignment in the domains. Returns false if none is
// feasible.
bool BruteForceOptimum(const RandomInstance& inst, int64_t* best_cost) {
  const int n = static_cast<int>(inst.lb.size());
  std::vector<int64_t> t = inst.lb;
  bool found = false;
  *best_cost = std::numeric_limits<int64_t>::max();
  while (true) {
    if (IsFeasible(inst, t)) {
      found = true;
      *best_cost = std::min(*best_cost, inst.problem.Cost(t));
    }
    int v = 0;
    while (v < n && t[v] == inst.ub[v]) {
      t[v] = inst.lb[v];
      ++v;
    }
    if (v == n) break;
    ++t[v];
  }
  return found;
}

TEST(TimePlacementTest, MatchesBruteForceOnRandomInstances) {
  std::mt19937_64 rng(12345);
  int num_feasible = 0;
  for (int iter = 0; iter < 3000; ++iter) {
    const RandomInstance inst = MakeRandomInstance(rng);
    int64_t expected_cost;
    const bool expected_feasible = BruteForceOptimum(inst, &expected_cost);
    std::vector<int64_t> times;
    ASSERT_EQ(inst.problem.Solve(&times), expected_feasible) << "iter " << iter;
    if (!expected_feasible) continue;
    ++num_feasible;
    ASSERT_TRUE(IsFeasible(inst, times)) << "iter " << iter;
    EXPECT_EQ(inst.problem.Cost(times), expected_cost) << "iter " << iter;
  }
  // Both outcomes are exercised.
  EXPECT_GT(num_feasible, 1000);
  EXPECT_LT(num_feasible, 3000);
}

TEST(TimePlacementTest, EarlinessTardinessChain) {
  // Two jobs on one machine in a fixed order: t1 >= t0 + 4 (job 0 lasts 4).
  // Job 0 is due at 10 (earliness weight 2), job 1 at 12 (tardiness weight 3,
  // earliness weight 1). Optimum: t0 = 8, t1 = 12, i.e. job 0 is 2 early (cost
  // 4) and job 1 on time.
  TimePlacementProblem problem;
  const int t0 = problem.AddTimePoint(0, 100);
  const int t1 = problem.AddTimePoint(0, 100);
  problem.AddPrecedence(t0, t1, 4);
  problem.AddEarliness(t0, 10, 2);
  problem.AddTardiness(t0, 10, 5);
  problem.AddEarliness(t1, 12, 1);
  problem.AddTardiness(t1, 12, 3);
  std::vector<int64_t> times;
  ASSERT_TRUE(problem.Solve(&times));
  EXPECT_EQ(problem.Cost(times), 4);
  EXPECT_EQ(times[t1], 12);
  EXPECT_EQ(times[t0], 8);
}

TEST(TimePlacementTest, InfeasibleCycle) {
  TimePlacementProblem problem;
  const int a = problem.AddTimePoint(0, 10);
  const int b = problem.AddTimePoint(0, 10);
  problem.AddPrecedence(a, b, 3);
  problem.AddPrecedence(b, a, -2);
  std::vector<int64_t> times;
  EXPECT_FALSE(problem.Solve(&times));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
