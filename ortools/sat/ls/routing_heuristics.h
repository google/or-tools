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

#ifndef ORTOOLS_SAT_LS_ROUTING_HEURISTICS_H_
#define ORTOOLS_SAT_LS_ROUTING_HEURISTICS_H_

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

// A verified constructive routing solution produced at t = 0.00s.
// Every returned result is strictly verified with `sat::SolutionIsFeasible`.
struct RoutingHeuristicResult {
  std::string heuristic_name;
  int64_t inner_objective = std::numeric_limits<int64_t>::max();
  FlatPathState state;
  std::vector<int64_t> verified_solution;
};

// Exact Vidal/Prins Split DP partitioning a customer giant tour into optimal
// feasible routes (respecting PureCapacity, TimeWindowMonoid, and optional
// soft capacity/TW penalties when `weights` is non-zero).
// Returns true iff a valid partition into `<= max_vehicles` routes is found.
bool RunVidalSplitDp(const RoutingIndex& index,
                     absl::Span<const int> giant_tour, int max_vehicles,
                     double cap_penalty, double tw_penalty,
                     std::vector<std::vector<int>>* out_routes);

// Runs quick intra-route 2-opt polish on every active path of `state` under
// strict hard feasibility.
void PolishRoutesTwoOpt(const RoutingIndex& index, FlatPathState* state,
                        TimeLimit* time_limit);

// Runs the full constraint-up routing first-solution portfolio tailored to the
// detected primitives in `index`:
//   - Optional / Budget (`fzn_mario`, `cvrp_solomon`): PrizePerBudgetInsertion
//     with periodic 2-opt budget compaction + EmptyOptional baseline.
//   - TSP / ATSP (`kCircuit`, 1 vehicle): NearestNeighbor, FarthestInsertion,
//     MST-Eulerian shortcut + 2-opt polish.
//   - CVRP / VRPTW (`kRoutes` / giant-tour `kCircuit`):
//       * Randomized Parallel Clarke-Wright Savings (multiple lambdas),
//       * Demand-Sorted Best-Fit-Decreasing (BFD) Bin Packing + Cheapest
//       Insert,
//       * MST/Farthest Giant Tour + Vidal Split DP,
//       * Parallel/Local Cheapest Insertion (Tightest-TW, EDD, Largest-Demand,
//         Farthest-Seed) with soft-penalty repair fallback,
//       * PathCheapestArc fallback for sparse/general graphs.
//
// Every returned solution is strictly verified via `SolutionIsFeasible`.
// Results are sorted by ascending `inner_objective`.
std::vector<RoutingHeuristicResult> RunRoutingFirstSolutionPortfolio(
    const RoutingIndex& index, absl::BitGenRef rng, TimeLimit* time_limit);

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_ROUTING_HEURISTICS_H_
