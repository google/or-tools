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
#include <cstdlib>
#include <deque>
#include <limits>
#include <vector>

#include "absl/log/check.h"
#include "ortools/graph/min_cost_flow.h"
#include "ortools/util/saturated_arithmetic.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

// Difference arc `dist[to] >= dist[from] + length`.
struct DiffArc {
  int from;
  int to;
  int64_t length;
};

constexpr int64_t kUnreached = std::numeric_limits<int64_t>::min();

// Longest-path distances from node 0 (queue-based Bellman-Ford). Returns false
// on a positive cycle (infeasible difference constraints).
bool LongestPaths(int num_nodes, const std::vector<DiffArc>& arcs,
                  std::vector<int64_t>* dist) {
  std::vector<std::vector<int>> out(num_nodes);
  for (int a = 0; a < static_cast<int>(arcs.size()); ++a) {
    out[arcs[a].from].push_back(a);
  }
  dist->assign(num_nodes, kUnreached);
  (*dist)[0] = 0;
  // Number of arcs of the current longest path to each node.
  std::vector<int> path_length(num_nodes, 0);
  std::vector<bool> in_queue(num_nodes, false);
  std::deque<int> queue = {0};
  in_queue[0] = true;
  while (!queue.empty()) {
    const int u = queue.front();
    queue.pop_front();
    in_queue[u] = false;
    for (const int a : out[u]) {
      const int64_t cand = CapAdd((*dist)[u], arcs[a].length);
      const int v = arcs[a].to;
      if (cand <= (*dist)[v]) continue;
      (*dist)[v] = cand;
      // A longest path with num_nodes arcs repeats a node: positive cycle.
      path_length[v] = path_length[u] + 1;
      if (path_length[v] >= num_nodes) return false;
      if (!in_queue[v]) {
        in_queue[v] = true;
        queue.push_back(v);
      }
    }
  }
  return true;
}

}  // namespace

int TimePlacementProblem::AddTimePoint(int64_t lb, int64_t ub,
                                       int64_t linear_cost) {
  DCHECK_LE(lb, ub);
  lb_.push_back(lb);
  ub_.push_back(ub);
  linear_cost_.push_back(linear_cost);
  return static_cast<int>(lb_.size()) - 1;
}

void TimePlacementProblem::AddPrecedence(int from, int to, int64_t min_delay) {
  DCHECK_GE(from, 0);
  DCHECK_GE(to, 0);
  DCHECK_LT(from, num_time_points());
  DCHECK_LT(to, num_time_points());
  precedences_.push_back({from, to, min_delay});
}

void TimePlacementProblem::AddTardiness(int point, int64_t due,
                                        int64_t weight) {
  DCHECK_GE(weight, 0);
  if (weight > 0) tardiness_.push_back({point, due, weight});
}

void TimePlacementProblem::AddEarliness(int point, int64_t due,
                                        int64_t weight) {
  DCHECK_GE(weight, 0);
  if (weight > 0) earliness_.push_back({point, due, weight});
}

int64_t TimePlacementProblem::Cost(const std::vector<int64_t>& times) const {
  DCHECK_EQ(times.size(), lb_.size());
  int64_t cost = 0;
  for (int v = 0; v < num_time_points(); ++v)
    cost += linear_cost_[v] * times[v];
  for (const Hinge& h : tardiness_) {
    cost += h.weight * std::max<int64_t>(0, times[h.point] - h.due);
  }
  for (const Hinge& h : earliness_) {
    cost += h.weight * std::max<int64_t>(0, h.due - times[h.point]);
  }
  return cost;
}

bool TimePlacementProblem::Solve(std::vector<int64_t>* times) const {
  const int n = num_time_points();
  // Node 0 is the origin (t = 0); time point v is node v + 1; then one
  // auxiliary node per tardiness hinge and per earliness hinge.
  const int num_nodes =
      1 + n + static_cast<int>(tardiness_.size() + earliness_.size());
  std::vector<DiffArc> arcs;
  std::vector<int64_t> cost(num_nodes, 0);
  for (int v = 0; v < n; ++v) {
    arcs.push_back({0, v + 1, lb_[v]});
    arcs.push_back({v + 1, 0, -ub_[v]});
    cost[v + 1] = linear_cost_[v];
  }
  for (const Precedence& p : precedences_) {
    arcs.push_back({p.from + 1, p.to + 1, p.min_delay});
  }
  int aux = 1 + n;
  for (const Hinge& h : tardiness_) {
    // e >= t - due, e >= 0, cost w * e.
    arcs.push_back({h.point + 1, aux, -h.due});
    arcs.push_back({0, aux, 0});
    cost[aux++] = h.weight;
  }
  for (const Hinge& h : earliness_) {
    // u <= t, u <= due, cost -w * u (u = min(t, due) at the optimum). The lower
    // bound min(lb, due) only makes u reachable from the origin.
    arcs.push_back({aux, h.point + 1, 0});
    arcs.push_back({aux, 0, -h.due});
    arcs.push_back({0, aux, std::min(lb_[h.point], h.due)});
    cost[aux++] = -h.weight;
  }

  // Earliest times: feasibility check and fallback.
  std::vector<int64_t> dist;
  if (!LongestPaths(num_nodes, arcs, &dist)) return false;
  times->assign(dist.begin() + 1, dist.begin() + 1 + n);

  int64_t total_abs_cost = 0;
  for (int v = 1; v < num_nodes; ++v) {
    total_abs_cost += std::abs(cost[v]);
    cost[0] -= cost[v];
  }
  if (total_abs_cost == 0) return true;

  // Dual: inflow(v) - outflow(v) = cost[v], i.e. supply(v) = -cost[v]; arc
  // unit cost -length (maximize sum length * flow). No arc carries more than
  // the total positive supply.
  SimpleMinCostFlow flow(num_nodes, static_cast<int>(arcs.size()));
  for (const DiffArc& a : arcs) {
    flow.AddArcWithCapacityAndUnitCost(a.from, a.to, total_abs_cost, -a.length);
  }
  for (int v = 0; v < num_nodes; ++v) flow.SetNodeSupply(v, -cost[v]);
  // On failure (e.g. cost range overflow), keep the feasible earliest times.
  if (flow.Solve() != SimpleMinCostFlow::OPTIMAL) return true;

  // Complementary slackness: arcs with flow are tight. Their reverse arcs make
  // the longest-path potentials optimal.
  const int num_arcs = static_cast<int>(arcs.size());
  for (int a = 0; a < num_arcs; ++a) {
    if (flow.Flow(a) > 0) {
      arcs.push_back({arcs[a].to, arcs[a].from, -arcs[a].length});
    }
  }
  if (!LongestPaths(num_nodes, arcs, &dist) || dist[0] != 0) return true;
  times->assign(dist.begin() + 1, dist.begin() + 1 + n);
  return true;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
