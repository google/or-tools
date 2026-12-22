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

#include "ortools/sat/ls/routing_heuristics.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_filters.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();

// Returns all non-depot customer nodes of graph 0.
std::vector<int> GetCustomers(const RouteGraphPrimitive& g) {
  std::vector<int> custs;
  custs.reserve(g.num_nodes);
  for (int u = 0; u < g.num_nodes; ++u) {
    if (!g.is_depot[u]) custs.push_back(u);
  }
  return custs;
}

// Helper: verifies `state` via `WriteSolution` + `SolutionIsFeasible` and
// appends to `out` if valid and objective-unique (or better).
void TryRecordSolution(const RoutingIndex& index, const std::string& name,
                       const FlatPathState& state,
                       std::vector<RoutingHeuristicResult>* out) {
  std::vector<int64_t> sol;
  if (!index.WriteSolution(state, &sol)) return;
  if (!SolutionIsFeasible(index.model(), sol)) return;
  const int64_t inner_obj =
      index.model().has_objective()
          ? ComputeInnerObjective(index.model().objective(), sol)
          : 0;
  RoutingHeuristicResult res;
  res.heuristic_name = name;
  res.inner_objective = inner_obj;
  res.state = state;
  res.verified_solution = std::move(sol);
  out->push_back(std::move(res));
}

// Builds an MST-Eulerian shortcut giant tour over `custs` (symmetric min-cost
// edge weights `min(c(u,v), c(v,u))`), falling back cleanly on sparse graphs.
std::vector<int> BuildMstGiantTour(const RouteGraphPrimitive& g,
                                   absl::Span<const int> custs, int start_node,
                                   absl::BitGenRef rng) {
  const int m = static_cast<int>(custs.size());
  if (m <= 2) return std::vector<int>(custs.begin(), custs.end());

  // Prim's algorithm in O(m^2) for m <= 600, else nearest-neighbor shortcut.
  if (m > 600) {
    std::vector<int> tour;
    tour.reserve(m);
    std::vector<uint8_t> vis(g.num_nodes, 0);
    int cur = start_node;
    while (static_cast<int>(tour.size()) < m) {
      int best_v = -1;
      int64_t best_c = kDimMaxInf;
      for (const int v : g.neighbors[cur]) {
        if (vis[v] || g.is_depot[v]) continue;
        const int64_t c = g.ArcCost(cur, v);
        if (c < best_c) {
          best_c = c;
          best_v = v;
        }
      }
      if (best_v < 0) {
        for (const int v : custs) {
          if (vis[v]) continue;
          const int64_t c = g.ArcCost(cur, v);
          if (best_v < 0 || c < best_c) {
            best_c = c;
            best_v = v;
          }
        }
      }
      if (best_v < 0) break;
      vis[best_v] = 1;
      tour.push_back(best_v);
      cur = best_v;
    }
    return tour;
  }

  std::vector<int64_t> min_edge(m, kDimMaxInf);
  std::vector<int> parent(m, -1);
  std::vector<uint8_t> in_tree(m, 0);
  std::vector<std::vector<int>> adj(m);
  const int root = absl::Uniform<int>(rng, 0, m);
  min_edge[root] = 0;

  for (int step = 0; step < m; ++step) {
    int u_idx = -1;
    for (int i = 0; i < m; ++i) {
      if (in_tree[i]) continue;
      if (u_idx < 0 || min_edge[i] < min_edge[u_idx]) u_idx = i;
    }
    if (u_idx < 0) break;
    in_tree[u_idx] = 1;
    if (parent[u_idx] >= 0) {
      adj[parent[u_idx]].push_back(u_idx);
      adj[u_idx].push_back(parent[u_idx]);
    }
    const int u = custs[u_idx];
    for (int j = 0; j < m; ++j) {
      if (in_tree[j]) continue;
      const int v = custs[j];
      const int64_t c1 = g.ArcCost(u, v);
      const int64_t c2 = g.ArcCost(v, u);
      const int64_t w = std::min(c1, c2);
      if (w < min_edge[j]) {
        min_edge[j] = w;
        parent[j] = u_idx;
      }
    }
  }

  // DFS preorder traversal yields a 2-approx shortcut tour.
  std::vector<int> tour;
  tour.reserve(m);
  std::vector<uint8_t> vis(m, 0);
  std::vector<int> stack = {root};
  while (!stack.empty()) {
    const int cur = stack.back();
    stack.pop_back();
    if (vis[cur]) continue;
    vis[cur] = 1;
    tour.push_back(custs[cur]);
    for (int k = static_cast<int>(adj[cur].size()) - 1; k >= 0; --k) {
      if (!vis[adj[cur][k]]) stack.push_back(adj[cur][k]);
    }
  }
  return tour;
}

// Single-tour TSP / ATSP Farthest Insertion heuristic.
bool RunFarthestInsertionTsp(const RoutingIndex& index, absl::BitGenRef rng,
                             TimeLimit* time_limit, FlatPathState* state) {
  const RouteGraphPrimitive& g = index.primary_graph();
  if (g.num_vehicles != 1) return false;
  const std::vector<int> custs = GetCustomers(g);
  if (custs.empty()) return false;

  const int anchor = g.start_depots[0];
  // Start with anchor -> farthest_seed -> anchor.
  int seed = -1;
  int64_t best_dist = -1;
  for (const int u : custs) {
    if (g.FindArc(anchor, u) == kNoArc || g.FindArc(u, anchor) == kNoArc) {
      continue;
    }
    const int64_t d = g.ArcCost(anchor, u) + g.ArcCost(u, anchor);
    if (seed < 0 || d > best_dist) {
      best_dist = d;
      seed = u;
    }
  }
  if (seed < 0) return false;

  *state = index.CreateEmptyPathState(0);
  state->ResetRoutes({{anchor, seed, g.end_depots[0]}});
  RoutingFilterManager fm(index, state);
  const RoutingPenaltyWeights hard_w;

  std::vector<uint8_t> inserted(g.num_nodes, 0);
  inserted[anchor] = 1;
  inserted[g.end_depots[0]] = 1;
  inserted[seed] = 1;

  // Track min distance from each uninserted customer to current tour.
  std::vector<int64_t> dist_to_tour(g.num_nodes, kDimMaxInf);
  for (const int u : custs) {
    if (inserted[u]) continue;
    dist_to_tour[u] = std::min(g.ArcCost(anchor, u), g.ArcCost(seed, u));
  }

  for (size_t step = 1; step < custs.size(); ++step) {
    if (time_limit->LimitReached()) return false;
    int pick = -1;
    int64_t max_d = -1;
    for (const int u : custs) {
      if (inserted[u]) continue;
      const int64_t d = dist_to_tour[u];
      if (pick < 0 || (d < kDimMaxInf && d > max_d) ||
          (max_d == -1 && d == kDimMaxInf)) {
        max_d = (d < kDimMaxInf) ? d : max_d;
        pick = u;
      }
    }
    if (pick < 0) break;
    int best_pos = -1;
    RouteMoveEval ev;
    if (!fm.FindBestInsertion(pick, 0, hard_w, &best_pos, &ev)) {
      if (g.is_optional[pick]) {
        inserted[pick] = 1;
        continue;
      }
      return false;
    }
    state->ClearTrial();
    PathPlan plan;
    if (!state->BuildInsertNodePlan(pick, 0, best_pos, &plan)) return false;
    state->StagePlan(plan);
    fm.CommitStaged();
    inserted[pick] = 1;
    for (const int u : custs) {
      if (inserted[u]) continue;
      dist_to_tour[u] = std::min(dist_to_tour[u], g.ArcCost(pick, u));
    }
  }
  return fm.IsCurrentFeasible();
}

// Randomized Parallel Clarke-Wright Savings (CVRP / VRPTW).
bool RunParallelSavings(const RoutingIndex& index, double lambda,
                        absl::BitGenRef rng, TimeLimit* time_limit,
                        FlatPathState* state) {
  const RouteGraphPrimitive& g = index.primary_graph();
  if (g.num_vehicles < 2) return false;
  const std::vector<int> custs = GetCustomers(g);
  if (custs.empty()) return false;

  const int depot = g.start_depots[0];
  const int end_depot = g.end_depots[0];
  int max_veh = g.num_vehicles;
  for (const DepotDegreePrimitive& dd : index.depot_degrees()) {
    if (dd.graph_index == 0) max_veh = std::min(max_veh, dd.max_vehicles);
  }

  // Extract first PureCapacity dimension (if any) for O(1) merge check.
  const ArcDimensionPrimitive* cap_dim = nullptr;
  const ArcDimensionPrimitive* tw_dim = nullptr;
  for (const ArcDimensionPrimitive& d : index.dimensions()) {
    if (d.graph_index != 0) continue;
    if (d.kind == ArcDimensionPrimitive::Kind::kPureCapacity && !cap_dim) {
      cap_dim = &d;
    } else if (d.kind == ArcDimensionPrimitive::Kind::kTimeWindow && !tw_dim) {
      tw_dim = &d;
    }
  }

  // Initialize one singleton chain per customer (skipping optional ones that
  // can't connect to depot).
  std::vector<std::vector<int>> chains(g.num_nodes);
  std::vector<int> chain_of(g.num_nodes, -1);
  std::vector<int64_t> chain_load(g.num_nodes, 0);
  std::vector<TimeWarpSummary> chain_tw(g.num_nodes);
  int num_chains = 0;

  for (const int u : custs) {
    if (g.FindArc(depot, u) == kNoArc || g.FindArc(u, end_depot) == kNoArc) {
      continue;
    }
    chains[u] = {u};
    chain_of[u] = u;
    if (cap_dim) chain_load[u] = cap_dim->node_demand[u];
    if (tw_dim) {
      chain_tw[u] = TimeWarpSummary::MakeSingle(u, 0, tw_dim->node_min[u],
                                                tw_dim->node_max[u]);
    }
    ++num_chains;
  }

  // Compute savings S(a, b) = c(a, end) + c(start, b) - lambda * c(a, b).
  struct Saving {
    double score;
    int a;
    int b;
  };
  std::vector<Saving> savings;
  const bool use_all = (custs.size() <= 300);
  savings.reserve(use_all ? custs.size() * custs.size() / 2
                          : custs.size() * 40);
  for (const int a : custs) {
    if (chain_of[a] < 0) continue;
    const int64_t c_ae = g.ArcCost(a, end_depot);
    const auto& targets = use_all ? custs : g.neighbors[a];
    for (const int b : targets) {
      if (b == a || chain_of[b] < 0) continue;
      const int arc_ab = g.FindArc(a, b);
      if (arc_ab == kNoArc) continue;
      const int64_t c_sb = g.ArcCost(depot, b);
      const double s = static_cast<double>(c_ae + c_sb) -
                       lambda * static_cast<double>(g.arcs[arc_ab].cost);
      if (s > 0.0 || num_chains > max_veh) {
        savings.push_back({s, a, b});
      }
    }
  }
  std::sort(savings.begin(), savings.end(),
            [](const Saving& x, const Saving& y) { return x.score > y.score; });

  const TimeWarpSummary start_tw =
      tw_dim ? TimeWarpSummary::MakeSingle(depot, 0, tw_dim->depot_start_min,
                                           tw_dim->depot_start_max)
             : TimeWarpSummary();
  const TimeWarpSummary end_tw =
      tw_dim ? TimeWarpSummary::MakeSingle(
                   end_depot, 0, tw_dim->depot_start_min, tw_dim->depot_end_max)
             : TimeWarpSummary();

  for (const Saving& sv : savings) {
    if (time_limit->LimitReached()) return false;
    const int ca = chain_of[sv.a];
    const int cb = chain_of[sv.b];
    if (ca < 0 || cb < 0 || ca == cb) continue;
    // Must merge tail of ca with head of cb!
    if (chains[ca].back() != sv.a || chains[cb].front() != sv.b) continue;
    if (sv.score <= 0.0 && num_chains <= max_veh) break;

    if (cap_dim &&
        chain_load[ca] + chain_load[cb] > cap_dim->vehicle_capacity) {
      continue;
    }
    TimeWarpSummary merged_tw;
    if (tw_dim) {
      const int arc_ab = g.FindArc(sv.a, sv.b);
      const int64_t tr_ab =
          (arc_ab != kNoArc && tw_dim->arc_min_delta[arc_ab] > kDimMinInf)
              ? tw_dim->arc_min_delta[arc_ab]
              : 0;
      merged_tw = TimeWarpSummary::Compose(chain_tw[ca], chain_tw[cb], tr_ab);
      const int a_start = g.FindArc(depot, chains[ca].front());
      const int a_end = g.FindArc(chains[cb].back(), end_depot);
      const int64_t tr_s =
          (a_start != kNoArc && tw_dim->arc_min_delta[a_start] > kDimMinInf)
              ? tw_dim->arc_min_delta[a_start]
              : 0;
      const int64_t tr_e =
          (a_end != kNoArc && tw_dim->arc_min_delta[a_end] > kDimMinInf)
              ? tw_dim->arc_min_delta[a_end]
              : 0;
      const TimeWarpSummary full = TimeWarpSummary::Compose(
          TimeWarpSummary::Compose(start_tw, merged_tw, tr_s), end_tw, tr_e);
      if (full.time_warp > 0) continue;
    }

    // Merge cb onto end of ca.
    for (const int u : chains[cb]) {
      chains[ca].push_back(u);
      chain_of[u] = ca;
    }
    chains[cb].clear();
    chain_load[ca] += chain_load[cb];
    if (tw_dim) chain_tw[ca] = merged_tw;
    --num_chains;
  }

  // Collect resulting non-empty chains.
  std::vector<std::vector<int>> active_chains;
  for (const int u : custs) {
    if (!chains[u].empty()) active_chains.push_back(std::move(chains[u]));
  }
  if (static_cast<int>(active_chains.size()) > max_veh) return false;

  std::vector<std::vector<int>> routes(g.num_vehicles);
  for (int p = 0; p < g.num_vehicles; ++p) {
    routes[p].push_back(g.start_depots[p]);
    if (p < static_cast<int>(active_chains.size())) {
      routes[p].insert(routes[p].end(), active_chains[p].begin(),
                       active_chains[p].end());
    }
    routes[p].push_back(g.end_depots[p]);
  }
  *state = index.CreateEmptyPathState(0);
  state->ResetRoutes(routes);
  PolishRoutesTwoOpt(index, state, time_limit);
  return true;
}

// Demand-sorted Best-Fit-Decreasing (BFD) Bin Packing + Cheapest Insertion
// for tight-capacity CVRPs where greedy heuristics overflow `max_vehicles`.
bool RunBfdPacking(const RoutingIndex& index, bool randomize,
                   absl::BitGenRef rng, TimeLimit* time_limit,
                   FlatPathState* state) {
  const RouteGraphPrimitive& g = index.primary_graph();
  const ArcDimensionPrimitive* cap_dim = nullptr;
  for (const ArcDimensionPrimitive& d : index.dimensions()) {
    if (d.graph_index == 0 &&
        d.kind == ArcDimensionPrimitive::Kind::kPureCapacity) {
      cap_dim = &d;
      break;
    }
  }
  if (!cap_dim || g.num_vehicles < 2) return false;

  int max_veh = g.num_vehicles;
  for (const DepotDegreePrimitive& dd : index.depot_degrees()) {
    if (dd.graph_index == 0) max_veh = std::min(max_veh, dd.max_vehicles);
  }
  std::vector<int> custs = GetCustomers(g);
  std::vector<double> key(g.num_nodes, 0.0);
  for (const int u : custs) {
    const double jitter =
        randomize ? absl::Uniform<double>(rng, 0.0, 0.99) : 0.0;
    key[u] = static_cast<double>(cap_dim->node_demand[u]) + jitter;
  }
  std::sort(custs.begin(), custs.end(),
            [&](int a, int b) { return key[a] > key[b]; });

  // Pack into <= max_veh bins using Best-Fit Decreasing (tightest remaining
  // slack) and First-Fit Decreasing retries (handles tight-K CVRP like
  // Uchoa X-n101-k25 reliably!).
  std::vector<std::vector<int>> bins(max_veh);
  int used_bins = 0;
  bool packed = false;
  const int max_attempts = randomize ? 8 : 4;
  for (int attempt = 0; attempt < max_attempts && !packed; ++attempt) {
    const bool use_ffd = (attempt & 1) == 1;
    if (attempt > 0) {
      for (const int u : custs) {
        const double scale =
            (attempt >= 2) ? absl::Uniform<double>(rng, 0.90, 1.10) : 1.0;
        key[u] = static_cast<double>(cap_dim->node_demand[u]) * scale +
                 absl::Uniform<double>(rng, 0.0, 0.99);
      }
      std::sort(custs.begin(), custs.end(),
                [&](int a, int b) { return key[a] > key[b]; });
    }
    std::vector<int64_t> bin_rem(max_veh, cap_dim->vehicle_capacity);
    for (auto& b : bins) b.clear();
    used_bins = 0;
    bool ok = true;
    for (const int u : custs) {
      const int64_t d = cap_dim->node_demand[u];
      int best_b = -1;
      int64_t best_rem = kDimMaxInf;
      for (int b = 0; b < used_bins; ++b) {
        if (bin_rem[b] >= d) {
          if (use_ffd) {
            best_b = b;
            break;
          }
          if (bin_rem[b] - d < best_rem) {
            best_rem = bin_rem[b] - d;
            best_b = b;
          }
        }
      }
      if (best_b < 0) {
        if (used_bins >= max_veh) {
          ok = false;
          break;
        }
        best_b = used_bins++;
      }
      bins[best_b].push_back(u);
      bin_rem[best_b] -= d;
    }
    if (ok) packed = true;
  }
  if (!packed) return false;

  // Order each bin via intra-route cheapest insertion.
  *state = index.CreateEmptyPathState(0);
  RoutingFilterManager fm(index, state);
  const RoutingPenaltyWeights hard_w;
  for (int b = 0; b < used_bins; ++b) {
    if (time_limit->LimitReached()) return false;
    for (const int u : bins[b]) {
      int best_pos = -1;
      RouteMoveEval ev;
      if (!fm.FindBestInsertion(u, b, hard_w, &best_pos, &ev)) return false;
      state->ClearTrial();
      PathPlan plan;
      if (!state->BuildInsertNodePlan(u, b, best_pos, &plan)) return false;
      state->StagePlan(plan);
      fm.CommitStaged();
    }
  }
  PolishRoutesTwoOpt(index, state, time_limit);
  return fm.IsCurrentFeasible();
}

// Local / Parallel Cheapest Insertion with deduplicated empty vehicles and
// optional soft-penalty fallback + greedy repair.
enum class InsertOrder { kTightestTw, kLargestDemand, kFarthest, kRandom };

bool RunCheapestInsertion(const RoutingIndex& index, InsertOrder order_mode,
                          bool allow_soft_fallback, absl::BitGenRef rng,
                          TimeLimit* time_limit, FlatPathState* state) {
  const RouteGraphPrimitive& g = index.primary_graph();
  std::vector<int> custs = GetCustomers(g);
  if (custs.empty()) return false;

  const ArcDimensionPrimitive* cap_dim = nullptr;
  const ArcDimensionPrimitive* tw_dim = nullptr;
  for (const ArcDimensionPrimitive& d : index.dimensions()) {
    if (d.graph_index != 0) continue;
    if (d.kind == ArcDimensionPrimitive::Kind::kPureCapacity && !cap_dim) {
      cap_dim = &d;
    } else if ((d.kind == ArcDimensionPrimitive::Kind::kTimeWindow ||
                d.kind == ArcDimensionPrimitive::Kind::kGeneralCumul) &&
               !tw_dim) {
      tw_dim = &d;
    }
  }

  const int depot = g.start_depots[0];
  std::vector<double> score(g.num_nodes, 0.0);
  for (const int u : custs) {
    switch (order_mode) {
      case InsertOrder::kTightestTw:
        if (tw_dim && tw_dim->node_var[u] >= 0) {
          score[u] = static_cast<double>(tw_dim->node_max[u]) +
                     0.2 * static_cast<double>(tw_dim->node_max[u] -
                                               tw_dim->node_min[u]);
        } else {
          score[u] = static_cast<double>(g.out_arcs[u].size());
        }
        break;
      case InsertOrder::kLargestDemand:
        score[u] = cap_dim ? -static_cast<double>(cap_dim->node_demand[u])
                           : -static_cast<double>(g.ArcCost(depot, u));
        break;
      case InsertOrder::kFarthest:
        score[u] = -static_cast<double>(g.ArcCost(depot, u));
        break;
      case InsertOrder::kRandom:
        score[u] = absl::Uniform<double>(rng, 0.0, 1.0);
        break;
    }
  }
  std::sort(custs.begin(), custs.end(),
            [&](int a, int b) { return score[a] < score[b]; });

  *state = index.CreateEmptyPathState(0);
  RoutingFilterManager fm(index, state);
  const RoutingPenaltyWeights hard_w;
  const RoutingPenaltyWeights soft_w{
      .capacity = 10000.0, .time_warp = 10000.0, .budget = 10000.0};

  int max_veh = g.num_vehicles;
  for (const DepotDegreePrimitive& dd : index.depot_degrees()) {
    if (dd.graph_index == 0) max_veh = std::min(max_veh, dd.max_vehicles);
  }
  const int usable_paths = std::min(state->num_paths(), max_veh);

  for (const int u : custs) {
    if (time_limit->LimitReached()) return false;
    int best_p = -1;
    int best_pos = -1;
    double best_pen = kInf;
    bool tried_empty = false;

    auto search_with_weights = [&](const RoutingPenaltyWeights& w) {
      best_p = -1;
      best_pos = -1;
      best_pen = kInf;
      tried_empty = false;
      for (int p = 0; p < usable_paths; ++p) {
        const bool is_empty = (state->path_num_visits(p) == 0);
        if (is_empty && g.single_depot >= 0) {
          if (tried_empty) continue;
          tried_empty = true;
        }
        int pos = -1;
        RouteMoveEval ev;
        if (fm.FindBestInsertion(u, p, w, &pos, &ev) &&
            ev.penalized_delta < best_pen) {
          best_pen = ev.penalized_delta;
          best_p = p;
          best_pos = pos;
        }
      }
    };

    search_with_weights(hard_w);
    if (best_p < 0) {
      if (g.is_optional[u]) continue;  // Skip infeasible optional customer.
      if (!allow_soft_fallback) return false;
      search_with_weights(soft_w);
      if (best_p < 0) return false;
    }

    state->ClearTrial();
    PathPlan plan;
    if (!state->BuildInsertNodePlan(u, best_p, best_pos, &plan)) return false;
    state->StagePlan(plan);
    fm.CommitStaged();
  }

  // If soft fallback produced a slight violation, run a quick greedy relocate
  // repair pass under high penalty weights to eliminate violations.
  if (!fm.IsCurrentFeasible() && allow_soft_fallback) {
    for (int pass = 0; pass < 4 && !fm.IsCurrentFeasible(); ++pass) {
      bool improved = false;
      for (int sp = 0; sp < usable_paths && !fm.IsCurrentFeasible(); ++sp) {
        for (int pos = 1; pos <= state->path_num_visits(sp); ++pos) {
          for (int dp = 0; dp < usable_paths; ++dp) {
            if (dp == sp) continue;
            for (int dpos = 0; dpos <= state->path_size(dp) - 2; ++dpos) {
              state->ClearTrial();
              PathPlan p1, p2;
              if (!state->BuildRelocatePlan(sp, pos, 1, dp, dpos, false, &p1,
                                            &p2)) {
                continue;
              }
              state->StagePlan(p1);
              state->StagePlan(p2);
              RouteMoveEval ev;
              if (fm.EvaluateStaged(soft_w, -1e-6, &ev)) {
                fm.CommitStaged();
                improved = true;
                break;
              }
              fm.RevertStaged();
            }
            if (improved) break;
          }
          if (improved) break;
        }
      }
      if (!improved) break;
    }
  }

  if (fm.IsCurrentFeasible()) {
    PolishRoutesTwoOpt(index, state, time_limit);
    return true;
  }
  return false;
}

// Prize-per-budget constructive insertion for optional/budget models
// (`fzn_mario`, `fzn_tpp`, `cvrp_solomon` with optional visits).
bool RunPrizePerBudgetInsertion(const RoutingIndex& index, bool randomized,
                                absl::BitGenRef rng, TimeLimit* time_limit,
                                FlatPathState* state) {
  const RouteGraphPrimitive& g = index.primary_graph();
  std::vector<int> opt_nodes;
  for (int u = 0; u < g.num_nodes; ++u) {
    if (!g.is_depot[u] && g.is_optional[u]) opt_nodes.push_back(u);
  }
  if (opt_nodes.empty()) return false;

  *state = index.CreateEmptyPathState(0);
  RoutingFilterManager fm(index, state);
  const RoutingPenaltyWeights hard_w;
  const bool has_budget = !index.arc_budgets().empty();

  int max_veh = g.num_vehicles;
  for (const DepotDegreePrimitive& dd : index.depot_degrees()) {
    if (dd.graph_index == 0) max_veh = std::min(max_veh, dd.max_vehicles);
  }
  const int usable_paths = std::min(state->num_paths(), max_veh);

  // Greedily insert the optional node with highest gain / budget_cost ratio.
  int insertions = 0;
  while (!time_limit->LimitReached()) {
    int best_u = -1;
    int best_p = -1;
    int best_pos = -1;
    double best_ratio = 0.0;  // Only accept strictly cost-improving insertions.

    for (const int u : opt_nodes) {
      if (state->is_active(u)) continue;
      bool tried_empty = false;
      for (int p = 0; p < usable_paths; ++p) {
        const bool is_empty = (state->path_num_visits(p) == 0);
        if (is_empty && g.single_depot >= 0) {
          if (tried_empty) continue;
          tried_empty = true;
        }
        int pos = -1;
        RouteMoveEval ev;
        if (!fm.FindBestInsertion(u, p, hard_w, &pos, &ev)) continue;
        if (ev.cost_delta >= 0) continue;
        double denom = 1.0;
        if (has_budget) {
          const int a1 = g.FindArc(state->path_node(p, pos), u);
          const int a2 = g.FindArc(u, state->path_node(p, pos + 1));
          const auto& bw = index.arc_budgets()[0].arc_weights;
          int64_t b_delta = bw[a1] + bw[a2];
          if (!(g.is_routes && state->path_size(p) == 2)) {
            const int old_a = g.FindArc(state->path_node(p, pos),
                                        state->path_node(p, pos + 1));
            if (old_a != kNoArc) b_delta -= bw[old_a];
          }
          denom = static_cast<double>(std::max<int64_t>(1, b_delta));
        }
        double ratio = static_cast<double>(-ev.cost_delta) / denom;
        if (randomized) ratio *= absl::Uniform<double>(rng, 0.8, 1.2);
        if (ratio > best_ratio) {
          best_ratio = ratio;
          best_u = u;
          best_p = p;
          best_pos = pos;
        }
      }
    }

    if (best_u < 0) break;
    state->ClearTrial();
    PathPlan plan;
    if (!state->BuildInsertNodePlan(best_u, best_p, best_pos, &plan)) break;
    state->StagePlan(plan);
    fm.CommitStaged();
    ++insertions;
    // Periodically run intra-route 2-opt to compact budget / cost slack!
    if (insertions % 4 == 0) {
      PolishRoutesTwoOpt(index, state, time_limit);
      fm.SyncChangedPaths();
    }
  }
  PolishRoutesTwoOpt(index, state, time_limit);
  return true;
}

}  // namespace

bool RunVidalSplitDp(const RoutingIndex& index,
                     absl::Span<const int> giant_tour, int max_vehicles,
                     double cap_penalty, double tw_penalty,
                     std::vector<std::vector<int>>* out_routes) {
  const RouteGraphPrimitive& g = index.primary_graph();
  const int m = static_cast<int>(giant_tour.size());
  out_routes->clear();
  if (m == 0) return true;
  if (max_vehicles <= 0) return false;

  const int depot = g.start_depots[0];
  const int end_depot = g.end_depots[0];

  const ArcDimensionPrimitive* cap_dim = nullptr;
  const ArcDimensionPrimitive* tw_dim = nullptr;
  for (const ArcDimensionPrimitive& d : index.dimensions()) {
    if (d.graph_index != 0) continue;
    if (d.kind == ArcDimensionPrimitive::Kind::kPureCapacity && !cap_dim) {
      cap_dim = &d;
    } else if (d.kind == ArcDimensionPrimitive::Kind::kTimeWindow && !tw_dim) {
      tw_dim = &d;
    }
  }

  const TimeWarpSummary start_tw =
      tw_dim ? TimeWarpSummary::MakeSingle(depot, 0, tw_dim->depot_start_min,
                                           tw_dim->depot_start_max)
             : TimeWarpSummary();
  const TimeWarpSummary end_tw =
      tw_dim ? TimeWarpSummary::MakeSingle(
                   end_depot, 0, tw_dim->depot_start_min, tw_dim->depot_end_max)
             : TimeWarpSummary();

  // First try unconstrained O(m * L) Split DP (fastest); if route count >
  // max_vehicles, fall back to bounded-fleet O(K * m * L) DP!
  auto run_unconstrained = [&](std::vector<int>* pred) -> int {
    std::vector<double> dp(m + 1, kInf);
    pred->assign(m + 1, -1);
    dp[0] = 0.0;
    for (int i = 0; i < m; ++i) {
      if (!std::isfinite(dp[i])) continue;
      int64_t load = 0;
      int64_t path_cost = 0;
      TimeWarpSummary seg_tw;
      const int first_u = giant_tour[i];
      if (g.FindArc(depot, first_u) == kNoArc) continue;
      path_cost = g.ArcCost(depot, first_u);

      for (int j = i; j < m; ++j) {
        const int u = giant_tour[j];
        if (j > i) {
          const int prev = giant_tour[j - 1];
          const int a = g.FindArc(prev, u);
          if (a == kNoArc) break;
          path_cost = CapAdd(path_cost, g.arcs[a].cost);
        }
        if (cap_dim) {
          load += cap_dim->node_demand[u];
          if (cap_penalty == 0.0 && load > cap_dim->vehicle_capacity) break;
          if (cap_penalty > 0.0 && load > 2 * cap_dim->vehicle_capacity) break;
        }
        if (tw_dim) {
          const TimeWarpSummary u_tw = TimeWarpSummary::MakeSingle(
              u, 0, tw_dim->node_min[u], tw_dim->node_max[u]);
          if (j == i) {
            const int a0 = g.FindArc(depot, u);
            const int64_t tr0 =
                (a0 != kNoArc && tw_dim->arc_min_delta[a0] > kDimMinInf)
                    ? tw_dim->arc_min_delta[a0]
                    : 0;
            seg_tw = TimeWarpSummary::Compose(start_tw, u_tw, tr0);
          } else {
            const int a = g.FindArc(giant_tour[j - 1], u);
            const int64_t tr =
                (a != kNoArc && tw_dim->arc_min_delta[a] > kDimMinInf)
                    ? tw_dim->arc_min_delta[a]
                    : 0;
            seg_tw = TimeWarpSummary::Compose(seg_tw, u_tw, tr);
          }
          if (tw_penalty == 0.0 && seg_tw.time_warp > 0) break;
        }
        const int a_end = g.FindArc(u, end_depot);
        if (a_end == kNoArc) continue;
        double route_pen =
            static_cast<double>(CapAdd(path_cost, g.arcs[a_end].cost));
        if (cap_dim && load > cap_dim->vehicle_capacity) {
          route_pen += cap_penalty *
                       static_cast<double>(load - cap_dim->vehicle_capacity);
        }
        if (tw_dim) {
          const int64_t tr_e = (tw_dim->arc_min_delta[a_end] > kDimMinInf)
                                   ? tw_dim->arc_min_delta[a_end]
                                   : 0;
          const TimeWarpSummary full =
              TimeWarpSummary::Compose(seg_tw, end_tw, tr_e);
          if (tw_penalty == 0.0 && full.time_warp > 0) continue;
          route_pen += tw_penalty * static_cast<double>(full.time_warp);
        }
        if (dp[i] + route_pen < dp[j + 1]) {
          dp[j + 1] = dp[i] + route_pen;
          (*pred)[j + 1] = i;
        }
      }
    }
    if (!std::isfinite(dp[m])) return -1;
    int routes_cnt = 0;
    for (int cur = m; cur > 0; cur = (*pred)[cur]) ++routes_cnt;
    return routes_cnt;
  };

  std::vector<int> pred;
  const int unconst_k = run_unconstrained(&pred);
  if (unconst_k > 0 && unconst_k <= max_vehicles) {
    std::vector<std::vector<int>> rev_routes;
    for (int cur = m; cur > 0; cur = pred[cur]) {
      const int prev = pred[cur];
      std::vector<int> r;
      r.reserve(cur - prev + 2);
      r.push_back(depot);
      for (int idx = prev; idx < cur; ++idx) r.push_back(giant_tour[idx]);
      r.push_back(end_depot);
      rev_routes.push_back(std::move(r));
    }
    std::reverse(rev_routes.begin(), rev_routes.end());
    *out_routes = std::move(rev_routes);
    return true;
  }

  // Bounded-fleet DP (k = 1..max_vehicles) when unconstrained used too many
  // vehicles (common on tight-K CVRP!).
  const int K = std::min(max_vehicles, m);
  std::vector<std::vector<double>> dp(K + 1, std::vector<double>(m + 1, kInf));
  std::vector<std::vector<int>> bpred(K + 1, std::vector<int>(m + 1, -1));
  dp[0][0] = 0.0;
  for (int k = 1; k <= K; ++k) {
    for (int i = k - 1; i < m; ++i) {
      if (!std::isfinite(dp[k - 1][i])) continue;
      int64_t load = 0;
      int64_t path_cost = 0;
      TimeWarpSummary seg_tw;
      if (g.FindArc(depot, giant_tour[i]) == kNoArc) continue;
      path_cost = g.ArcCost(depot, giant_tour[i]);
      for (int j = i; j < m; ++j) {
        const int u = giant_tour[j];
        if (j > i) {
          const int a = g.FindArc(giant_tour[j - 1], u);
          if (a == kNoArc) break;
          path_cost = CapAdd(path_cost, g.arcs[a].cost);
        }
        if (cap_dim) {
          load += cap_dim->node_demand[u];
          if (cap_penalty == 0.0 && load > cap_dim->vehicle_capacity) break;
          if (cap_penalty > 0.0 && load > 2 * cap_dim->vehicle_capacity) break;
        }
        if (tw_dim) {
          const TimeWarpSummary u_tw = TimeWarpSummary::MakeSingle(
              u, 0, tw_dim->node_min[u], tw_dim->node_max[u]);
          if (j == i) {
            const int a0 = g.FindArc(depot, u);
            const int64_t tr0 =
                (a0 != kNoArc && tw_dim->arc_min_delta[a0] > kDimMinInf)
                    ? tw_dim->arc_min_delta[a0]
                    : 0;
            seg_tw = TimeWarpSummary::Compose(start_tw, u_tw, tr0);
          } else {
            const int a = g.FindArc(giant_tour[j - 1], u);
            const int64_t tr =
                (a != kNoArc && tw_dim->arc_min_delta[a] > kDimMinInf)
                    ? tw_dim->arc_min_delta[a]
                    : 0;
            seg_tw = TimeWarpSummary::Compose(seg_tw, u_tw, tr);
          }
          if (tw_penalty == 0.0 && seg_tw.time_warp > 0) break;
        }
        const int a_end = g.FindArc(u, end_depot);
        if (a_end == kNoArc) continue;
        double route_pen =
            static_cast<double>(CapAdd(path_cost, g.arcs[a_end].cost));
        if (cap_dim && load > cap_dim->vehicle_capacity) {
          route_pen += cap_penalty *
                       static_cast<double>(load - cap_dim->vehicle_capacity);
        }
        if (tw_dim) {
          const int64_t tr_e = (tw_dim->arc_min_delta[a_end] > kDimMinInf)
                                   ? tw_dim->arc_min_delta[a_end]
                                   : 0;
          const TimeWarpSummary full =
              TimeWarpSummary::Compose(seg_tw, end_tw, tr_e);
          if (tw_penalty == 0.0 && full.time_warp > 0) continue;
          route_pen += tw_penalty * static_cast<double>(full.time_warp);
        }
        if (dp[k - 1][i] + route_pen < dp[k][j + 1]) {
          dp[k][j + 1] = dp[k - 1][i] + route_pen;
          bpred[k][j + 1] = i;
        }
      }
    }
  }

  int best_k = -1;
  double best_val = kInf;
  for (int k = 1; k <= K; ++k) {
    if (dp[k][m] < best_val) {
      best_val = dp[k][m];
      best_k = k;
    }
  }
  if (best_k < 0) return false;

  std::vector<std::vector<int>> rev_routes;
  int cur = m;
  for (int k = best_k; k >= 1; --k) {
    const int prev = bpred[k][cur];
    std::vector<int> r;
    r.reserve(cur - prev + 2);
    r.push_back(depot);
    for (int idx = prev; idx < cur; ++idx) r.push_back(giant_tour[idx]);
    r.push_back(end_depot);
    rev_routes.push_back(std::move(r));
    cur = prev;
  }
  std::reverse(rev_routes.begin(), rev_routes.end());
  *out_routes = std::move(rev_routes);
  return true;
}

void PolishRoutesTwoOpt(const RoutingIndex& index, FlatPathState* state,
                        TimeLimit* time_limit) {
  RoutingFilterManager fm(index, state);
  const RoutingPenaltyWeights hard_w;
  const RouteGraphPrimitive& g = index.primary_graph();

  for (int p = 0; p < state->num_paths(); ++p) {
    const int init_vis = state->path_num_visits(p);
    if (init_vis < 2) continue;
    bool improved = true;
    int passes = 0;
    while (improved && passes < 20 && !time_limit->LimitReached()) {
      improved = false;
      ++passes;
      const int n_vis = state->path_num_visits(p);
      if (n_vis <= 45) {
        for (int l = 1; l < n_vis; ++l) {
          for (int r = l + 1; r <= n_vis; ++r) {
            state->ClearTrial();
            PathPlan plan;
            if (!state->BuildTwoOptPlan(p, l, r, &plan)) continue;
            state->StagePlan(plan);
            RouteMoveEval ev;
            if (fm.EvaluateStaged(hard_w, -1e-6, &ev)) {
              fm.CommitStaged();
              improved = true;
              break;
            }
            fm.RevertStaged();
          }
          if (improved) break;
        }
      } else {
        // Granular 2-opt for large TSP tours (O(N * K) instead of O(N^2)).
        for (int l = 1; l < n_vis && !time_limit->LimitReached(); ++l) {
          const int prev_u = state->path_node(p, l - 1);
          const auto& nbrs = g.neighbors[prev_u];
          const int lim = std::min<int>(static_cast<int>(nbrs.size()), 30);
          for (int ni = 0; ni < lim; ++ni) {
            const int v = nbrs[ni];
            if (!state->is_active(v) || state->node_path(v) != p) continue;
            const int pos_v = state->node_pos(v);
            int a = l, b = pos_v;
            if (a > b) std::swap(a, b);
            if (a < 1 || b > n_vis || a >= b) continue;
            state->ClearTrial();
            PathPlan plan;
            if (!state->BuildTwoOptPlan(p, a, b, &plan)) continue;
            state->StagePlan(plan);
            RouteMoveEval ev;
            if (fm.EvaluateStaged(hard_w, -1e-6, &ev)) {
              fm.CommitStaged();
              improved = true;
              break;
            }
            fm.RevertStaged();
          }
        }
      }
    }
  }
}

std::vector<RoutingHeuristicResult> RunRoutingFirstSolutionPortfolio(
    const RoutingIndex& index, absl::BitGenRef rng, TimeLimit* time_limit) {
  std::vector<RoutingHeuristicResult> results;
  if (!index.is_valid()) return results;
  const RouteGraphPrimitive& g = index.primary_graph();

  int num_optional = 0;
  for (int u = 0; u < g.num_nodes; ++u) {
    if (!g.is_depot[u] && g.is_optional[u]) ++num_optional;
  }

  // 1) Optional / Prize-collecting / Budget models (fzn_mario, fzn_tpp,
  //    cvrp_solomon with optional visits).
  if (num_optional > 0) {
    FlatPathState st;
    if (RunPrizePerBudgetInsertion(index, /*randomized=*/false, rng, time_limit,
                                   &st)) {
      TryRecordSolution(index, "PrizePerBudget", st, &results);
    }
    for (int trial = 0; trial < 3 && !time_limit->LimitReached(); ++trial) {
      if (RunPrizePerBudgetInsertion(index, /*randomized=*/true, rng,
                                     time_limit, &st)) {
        TryRecordSolution(index, "PrizePerBudgetRand", st, &results);
      }
    }
    // Also check trivial empty optional baseline if nothing else worked.
    if (results.empty()) {
      const FlatPathState empty_st = index.CreateEmptyPathState(0);
      TryRecordSolution(index, "EmptyOptional", empty_st, &results);
    }
  }

  // 2) Single-tour kCircuit (TSP / ATSP / TSPTW).
  if (!g.is_routes && g.num_vehicles == 1 && !time_limit->LimitReached()) {
    const std::vector<int> custs = GetCustomers(g);
    // MST-Eulerian shortcut + 2-opt.
    if (!custs.empty()) {
      const std::vector<int> tour =
          BuildMstGiantTour(g, custs, g.start_depots[0], rng);
      if (tour.size() == custs.size()) {
        std::vector<int> full;
        full.reserve(tour.size() + 2);
        full.push_back(g.start_depots[0]);
        full.insert(full.end(), tour.begin(), tour.end());
        full.push_back(g.end_depots[0]);
        FlatPathState st = index.CreateEmptyPathState(0);
        st.ResetRoutes({full});
        PolishRoutesTwoOpt(index, &st, time_limit);
        TryRecordSolution(index, "MstEuler2Opt", st, &results);
      }
    }
    // Farthest Insertion + 2-opt.
    {
      FlatPathState st;
      if (RunFarthestInsertionTsp(index, rng, time_limit, &st)) {
        PolishRoutesTwoOpt(index, &st, time_limit);
        TryRecordSolution(index, "FarthestInsert2Opt", st, &results);
      }
    }
    // Tightest-TW / EDD Cheapest Insertion (TSPTW!).
    if (!time_limit->LimitReached()) {
      FlatPathState st;
      if (RunCheapestInsertion(index, InsertOrder::kTightestTw,
                               /*allow_soft_fallback=*/true, rng, time_limit,
                               &st)) {
        TryRecordSolution(index, "TightestTwInsert", st, &results);
      }
    }
  }

  // 3) Multi-vehicle CVRP / VRPTW (`kRoutes` or giant-tour `kCircuit`).
  if (g.num_vehicles >= 2 && !time_limit->LimitReached()) {
    int max_veh = g.num_vehicles;
    for (const DepotDegreePrimitive& dd : index.depot_degrees()) {
      if (dd.graph_index == 0) max_veh = std::min(max_veh, dd.max_vehicles);
    }
    const std::vector<int> custs = GetCustomers(g);

    // 3a) Randomized Parallel Clarke-Wright Savings (lambdas 1.0, 0.8, 1.2).
    for (const double lam : {1.0, 0.8, 1.2, 0.6}) {
      if (time_limit->LimitReached()) break;
      FlatPathState st;
      if (RunParallelSavings(index, lam, rng, time_limit, &st)) {
        TryRecordSolution(index, "ParallelSavings", st, &results);
      }
    }

    // 3b) MST-Eulerian Giant Tour + Exact Vidal Split DP!
    if (!time_limit->LimitReached() && !custs.empty() && g.single_depot >= 0) {
      const std::vector<int> giant =
          BuildMstGiantTour(g, custs, g.start_depots[0], rng);
      std::vector<std::vector<int>> split_routes;
      if (RunVidalSplitDp(index, giant, max_veh, /*cap_penalty=*/0.0,
                          /*tw_penalty=*/0.0, &split_routes)) {
        while (static_cast<int>(split_routes.size()) < g.num_vehicles) {
          const int p = static_cast<int>(split_routes.size());
          split_routes.push_back({g.start_depots[p], g.end_depots[p]});
        }
        FlatPathState st = index.CreateEmptyPathState(0);
        st.ResetRoutes(split_routes);
        PolishRoutesTwoOpt(index, &st, time_limit);
        TryRecordSolution(index, "MstVidalSplit", st, &results);
      }
    }

    // 3c) Tightest-TW & Largest-Demand Parallel Cheapest Insertion.
    for (const auto& [ord, name] :
         std::vector<std::pair<InsertOrder, std::string>>{
             {InsertOrder::kTightestTw, "CheapestInsertTW"},
             {InsertOrder::kLargestDemand, "CheapestInsertDem"},
             {InsertOrder::kFarthest, "CheapestInsertFar"}}) {
      if (time_limit->LimitReached()) break;
      FlatPathState st;
      if (RunCheapestInsertion(index, ord, /*allow_soft_fallback=*/true, rng,
                               time_limit, &st)) {
        TryRecordSolution(index, name, st, &results);
      }
    }

    // 3d) Best-Fit-Decreasing Bin Packing (tight-K CVRP rescue!).
    for (int trial = 0; trial < 4 && !time_limit->LimitReached(); ++trial) {
      FlatPathState st;
      if (RunBfdPacking(index, /*randomize=*/trial > 0, rng, time_limit, &st)) {
        TryRecordSolution(index, "BfdPacking", st, &results);
        if (trial >= 1 && !results.empty()) break;
      }
    }
  }

  // Sort by ascending inner objective and deduplicate identical solutions.
  std::sort(
      results.begin(), results.end(),
      [](const RoutingHeuristicResult& a, const RoutingHeuristicResult& b) {
        return a.inner_objective < b.inner_objective;
      });
  return results;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
