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

#ifndef ORTOOLS_SAT_LS_TIME_PLACEMENT_H_
#define ORTOOLS_SAT_LS_TIME_PLACEMENT_H_

#include <cstdint>
#include <vector>

namespace operations_research {
namespace sat {
namespace ls {

// Optimal placement of time points under difference constraints with a convex
// piecewise-linear cost (linear terms, tardiness and earliness hinges):
//
//   min  sum_v c_v t_v + sum_h w_h max(0, t_h - d_h) + sum_g w_g max(0, d_g -
//   t_g) s.t. t_j >= t_i + l_ij          for every precedence (i, j),
//        lb_v <= t_v <= ub_v.
//
// This covers timing with fixed sequences: given the order of the visits of
// each route, or of the tasks on each resource, choose the start times (e.g.
// earliness/tardiness scheduling, soft time windows).
//
// Method. Hinges become auxiliary time points: a tardiness term adds
// `e >= t - d`, `e >= 0` with cost `w e`; an earliness term adds `u <= t`,
// `u <= d` with cost `-w u` (so `u = min(t, d)` and `-w u + w d` is the
// earliness). The problem is then an LP `min c.t` over difference constraints
// (bounds are arcs to a fixed origin node), whose dual is an uncapacitated
// min-cost flow:
//
//   max sum_a l_a f_a   s.t.  inflow(v) - outflow(v) = c_v,  f >= 0,
//
// solved with `SimpleMinCostFlow`. Optimal times are the longest-path
// potentials from the origin in the graph of the precedences plus the reverse
// of every arc carrying flow (complementary slackness), so they are integral.
// Cost: one min-cost flow on |V| + |hinges| nodes and |arcs| + 2|V| + 2|hinges|
// arcs, plus two Bellman-Ford passes (also used to detect infeasibility).
class TimePlacementProblem {
 public:
  // Adds a time point with domain [lb, ub] and linear cost `linear_cost * t`.
  // Returns its index (0, 1, ...).
  int AddTimePoint(int64_t lb, int64_t ub, int64_t linear_cost = 0);

  // t[to] >= t[from] + min_delay (min_delay may be negative).
  void AddPrecedence(int from, int to, int64_t min_delay);

  // Adds `weight * max(0, t[point] - due)`. Requires weight >= 0.
  void AddTardiness(int point, int64_t due, int64_t weight);

  // Adds `weight * max(0, due - t[point])`. Requires weight >= 0.
  void AddEarliness(int point, int64_t due, int64_t weight);

  int num_time_points() const { return static_cast<int>(lb_.size()); }

  // Total cost of `times` (one value per time point). `times` must satisfy
  // the bounds and precedences.
  int64_t Cost(const std::vector<int64_t>& times) const;

  // Computes optimal `times`. Returns false iff the constraints are
  // infeasible (then `times` is left unspecified).
  bool Solve(std::vector<int64_t>* times) const;

 private:
  struct Precedence {
    int from;
    int to;
    int64_t min_delay;
  };
  struct Hinge {
    int point;
    int64_t due;
    int64_t weight;
  };
  std::vector<int64_t> lb_;
  std::vector<int64_t> ub_;
  std::vector<int64_t> linear_cost_;
  std::vector<Precedence> precedences_;
  std::vector<Hinge> tardiness_;
  std::vector<Hinge> earliness_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_TIME_PLACEMENT_H_
