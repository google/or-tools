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

#ifndef ORTOOLS_SAT_LS_CHAIN_TIMING_H_
#define ORTOOLS_SAT_LS_CHAIN_TIMING_H_

#include <cstdint>
#include <utility>
#include <vector>

namespace operations_research {
namespace sat {
namespace ls {

// Convex piecewise-linear function over an integer interval [lo, hi] (hi may
// be "unbounded", see `kUnboundedTime`). Represented by its value at `lo` and
// its slopes: `slopes[i] = {x_i, s_i}` means slope s_i on [x_i, x_{i+1}), with
// x_0 == lo and s_i nondecreasing.
struct ConvexPwl {
  int64_t lo = 0;
  int64_t hi = 0;
  int64_t value_at_lo = 0;
  std::vector<std::pair<int64_t, int64_t>> slopes;

  bool empty() const { return lo > hi; }
  int64_t Value(int64_t x) const;
  // Smallest minimizer of the function over [lo, std::min(hi, bound)].
  // Requires lo <= bound.
  int64_t LeftmostArgMinUpTo(int64_t bound) const;
};

inline constexpr int64_t kUnboundedTime = int64_t{1} << 61;

// Optimal timing of a fixed sequence of visits (one route, or one machine
// order) by forward dynamic programming over convex piecewise-linear
// functions:
//
//   min  sum_k cost_k(t_k)
//   s.t. t_{k+1} >= t_k + gap_k,   lb_k <= t_k <= ub_k,
//
// where each cost_k is a sum of a linear term, a tardiness hinge
// `w max(0, t - d)` and an earliness hinge `w max(0, d - t)` (soft time
// windows, earliness/tardiness, linear time costs).
//
// F_1 = cost_1 on [lb_1, ub_1]; F_{k+1}(t) = cost_{k+1}(t) + min_{s <= t -
// gap_k} F_k(s) on [lb_{k+1}, ub_{k+1}]. The inner prefix-minimum keeps the
// decreasing part of F_k and flattens the rest, so every F_k stays convex.
// Times are recovered backward, preferring the earliest optimal time: with
// zero costs this is the usual earliest-arrival propagation.
// Complexity: O(sum_k |breakpoints of F_k|), at most O(n^2), typically O(n).
class ChainTiming {
 public:
  struct Visit {
    int64_t lb = 0;
    int64_t ub = kUnboundedTime;
    int64_t linear_cost = 0;
    int64_t tardiness_due = 0;
    int64_t tardiness_weight = 0;  // >= 0.
    int64_t earliness_due = 0;
    int64_t earliness_weight = 0;  // >= 0.
  };

  // `gaps[k]` is the minimum delay between visit k and visit k + 1
  // (gaps.size() == visits.size() - 1). Returns false if the hard windows
  // cannot be met. Otherwise fills `times` and the optimal `cost`.
  bool Solve(const std::vector<Visit>& visits, const std::vector<int64_t>& gaps,
             std::vector<int64_t>* times, int64_t* cost);

 private:
  std::vector<ConvexPwl> forward_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_CHAIN_TIMING_H_
