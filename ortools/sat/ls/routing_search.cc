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

#include "ortools/sat/ls/routing_search.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_filters.h"
#include "ortools/sat/ls/routing_heuristics.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

constexpr double kEps = -1e-6;
constexpr double kInf = std::numeric_limits<double>::infinity();

// Broken-pairs distance between two HGS individuals (fraction of distinct
// customer successor arcs).
double BrokenPairsDistance(const std::vector<int>& succ_a,
                           const std::vector<int>& succ_b,
                           absl::Span<const int> customers) {
  if (customers.empty()) return 0.0;
  int diff = 0;
  for (const int u : customers) {
    if (succ_a[u] != succ_b[u]) ++diff;
  }
  return static_cast<double>(diff) / static_cast<double>(customers.size());
}

}  // namespace

RoutingLocalSearchEngine::RoutingLocalSearchEngine(const RoutingIndex& index,
                                                   RoutingSearchConfig config)
    : index_(index), graph_(index.primary_graph()), config_(config) {
  neighbors_ = graph_.neighbors;
  max_vehicles_ = graph_.num_vehicles;
  for (const DepotDegreePrimitive& dd : index_.depot_degrees()) {
    if (dd.graph_index == 0) {
      max_vehicles_ = std::min(max_vehicles_, dd.max_vehicles);
    }
  }
  for (int u = 0; u < graph_.num_nodes; ++u) {
    if (!graph_.is_depot[u]) {
      customers_.push_back(u);
      if (graph_.is_optional[u]) has_optional_ = true;
    }
  }
  has_budget_ = !index_.arc_budgets().empty();
  bool has_tw_monoid = false;
  for (const ArcDimensionPrimitive& dim : index_.dimensions()) {
    if (dim.graph_index != 0) continue;
    if (dim.kind == ArcDimensionPrimitive::Kind::kPureCapacity) has_cap_ = true;
    if (dim.kind == ArcDimensionPrimitive::Kind::kTimeWindow) {
      has_tw_ = true;
      has_tw_monoid = true;
    }
    if (dim.kind == ArcDimensionPrimitive::Kind::kGeneralCumul) has_tw_ = true;
  }
  split_handles_tw_ = !has_tw_ || has_tw_monoid;

  // Initialize adaptive HGS penalty scales from median/max customer arc cost.
  double cost_sum = 0.0;
  double max_arc_cost = 100.0;
  int cost_cnt = 0;
  for (const RouteArc& a : graph_.arcs) {
    if (a.tail != a.head && a.cost > 0) {
      const double c = static_cast<double>(a.cost);
      cost_sum += c;
      max_arc_cost = std::max(max_arc_cost, c);
      ++cost_cnt;
      if (cost_cnt >= 500) break;
    }
  }
  const double avg_arc = cost_cnt > 0 ? (cost_sum / cost_cnt) : 100.0;
  avg_arc_cost_ = avg_arc;
  // Compute average customer demand & TW transit so initial HGS penalties match
  // Vidal (2022) scale: 1 average customer overload ~ 1 average arc cost!
  double avg_demand = 1.0;
  double avg_tw_transit = 1.0;
  for (const ArcDimensionPrimitive& dim : index_.dimensions()) {
    if (dim.graph_index != 0) continue;
    if (dim.kind == ArcDimensionPrimitive::Kind::kPureCapacity) {
      double dsum = 0.0;
      int dcnt = 0;
      for (const int u : customers_) {
        if (dim.node_demand[u] > 0) {
          dsum += static_cast<double>(dim.node_demand[u]);
          ++dcnt;
        }
      }
      if (dcnt > 0) avg_demand = std::max(1.0, dsum / dcnt);
    } else if (dim.kind == ArcDimensionPrimitive::Kind::kTimeWindow) {
      double tsum = 0.0;
      int tcnt = 0;
      for (int a = 0; a < static_cast<int>(graph_.arcs.size()) && tcnt < 500;
           ++a) {
        if (dim.arc_min_delta[a] > 0) {
          tsum += static_cast<double>(dim.arc_min_delta[a]);
          ++tcnt;
        }
      }
      if (tcnt > 0) avg_tw_transit = std::max(1.0, tsum / tcnt);
    }
  }
  max_penalty_cap_ = std::max(1e8, max_arc_cost * 100.0);
  hgs_weights_.capacity = has_cap_ ? std::max(0.5, avg_arc / avg_demand) : 0.0;
  hgs_weights_.time_warp =
      has_tw_ ? std::max(0.5, avg_arc / avg_tw_transit) : 0.0;
  hgs_weights_.budget = has_budget_ ? std::max(1.0, avg_arc) : 0.0;
  hgs_weights_.residual =
      index_.is_pure() ? 0.0 : std::max(50.0, avg_arc * 2.0);
}

int RoutingLocalSearchEngine::ApplySharedBounds(absl::Span<const int> vars,
                                                absl::Span<const int64_t> lbs,
                                                absl::Span<const int64_t> ubs) {
  DCHECK_EQ(vars.size(), lbs.size());
  DCHECK_EQ(vars.size(), ubs.size());
  const int num_arcs = static_cast<int>(graph_.arcs.size());
  if (arc_banned_.empty()) {
    arc_banned_.assign(num_arcs, 0);
    for (int a = 0; a < num_arcs; ++a) {
      const RouteArc& arc = graph_.arcs[a];
      if (arc.lit == kNoRouteLit || arc.fixed_true) continue;
      lit_var_to_arcs_[PositiveRef(arc.lit)].push_back(a);
    }
  }
  std::vector<int> touched_nodes;
  int newly_banned = 0;
  for (size_t i = 0; i < vars.size(); ++i) {
    const auto it = lit_var_to_arcs_.find(vars[i]);
    if (it == lit_var_to_arcs_.end()) continue;
    for (const int a : it->second) {
      if (arc_banned_[a]) continue;
      const int lit = graph_.arcs[a].lit;
      const bool fixed_false =
          RefIsPositive(lit) ? (ubs[i] <= 0) : (lbs[i] >= 1);
      if (!fixed_false) continue;
      arc_banned_[a] = 1;
      ++newly_banned;
      touched_nodes.push_back(graph_.arcs[a].tail);
      touched_nodes.push_back(graph_.arcs[a].head);
    }
  }
  if (newly_banned == 0) return 0;
  num_banned_arcs_ += newly_banned;
  // A pair (u, v) stays a granular neighbor pair iff at least one of the arcs
  // u -> v or v -> u can still appear in an improving solution.
  auto usable = [&](int t, int h) {
    const int a = graph_.FindArc(t, h);
    return a != kNoArc && !arc_banned_[a];
  };
  std::sort(touched_nodes.begin(), touched_nodes.end());
  touched_nodes.erase(std::unique(touched_nodes.begin(), touched_nodes.end()),
                      touched_nodes.end());
  for (const int u : touched_nodes) {
    auto& nbrs = neighbors_[u];
    int new_size = 0;
    for (const int v : nbrs) {
      if (usable(u, v) || usable(v, u)) nbrs[new_size++] = v;
    }
    nbrs.resize(new_size);
  }
  return newly_banned;
}

void RoutingLocalSearchEngine::PullSharedBounds(
    const RoutingSearchCallbacks& callbacks) {
  if (!callbacks.pull_shared_bounds) return;
  std::vector<int> vars;
  std::vector<int64_t> lbs;
  std::vector<int64_t> ubs;
  if (callbacks.pull_shared_bounds(&vars, &lbs, &ubs)) {
    ApplySharedBounds(vars, lbs, ubs);
  }
}

bool RoutingLocalSearchEngine::VerifyAndRecord(
    const FlatPathState& state, const std::string& source,
    const RoutingSearchCallbacks& callbacks,
    std::optional<int64_t> believed_cost) {
  // Writing + checking a solution is O(model): skip candidates whose filter
  // cost cannot improve the incumbent, once that cost has repeatedly matched
  // the verified objective (any mismatch disables the shortcut for good).
  // The 1st, 2nd, 4th, 8th... skip candidates are verified anyway so that a
  // filter/objective divergence appearing later is still detected.
  const bool trusted = !believed_cost_mismatch_ &&
                       believed_cost_matches_ >= kMinBelievedCostMatches;
  if (believed_cost.has_value() && has_incumbent_ && trusted &&
      *believed_cost >= best_incumbent_.inner_objective) {
    ++num_skips_;
    if (num_skips_ != next_skip_sample_) {
      ++stats_.skipped_verifications;
      return false;
    }
    next_skip_sample_ *= 2;
  }
  std::vector<int64_t> sol;
  if (!index_.WriteSolution(state, &sol, best_incumbent_.verified_solution) ||
      !SolutionIsFeasible(index_.model(), sol)) {
    ++stats_.rejected_unverified;
    return false;
  }
  ++stats_.verified_solutions;
  const int64_t obj =
      index_.model().has_objective()
          ? ComputeInnerObjective(index_.model().objective(), sol)
          : 0;
  if (believed_cost.has_value()) {
    if (*believed_cost == obj) {
      ++believed_cost_matches_;
    } else {
      believed_cost_mismatch_ = true;
    }
  }
  if (has_incumbent_ && obj >= best_incumbent_.inner_objective) return false;

  has_incumbent_ = true;
  best_incumbent_.inner_objective = obj;
  best_incumbent_.iterations = stats_.iterations;
  best_incumbent_.source = source;
  best_incumbent_.state = state;
  best_incumbent_.verified_solution = std::move(sol);
  ++stats_.improvements;
  if (callbacks.on_solution) callbacks.on_solution(best_incumbent_);
  return true;
}

bool RoutingLocalSearchEngine::InjectExternalSolution(
    const std::vector<int64_t>& sol, const std::string& source) {
  if (static_cast<int>(sol.size()) != index_.num_variables()) return false;
  if (!SolutionIsFeasible(index_.model(), sol)) return false;
  FlatPathState st;
  if (!index_.ExtractStateFromSolution(0, sol, &st)) return false;
  const int64_t obj =
      index_.model().has_objective()
          ? ComputeInnerObjective(index_.model().objective(), sol)
          : 0;
  const bool improved_best =
      !has_incumbent_ || obj < best_incumbent_.inner_objective;
  if (improved_best) {
    has_incumbent_ = true;
    best_incumbent_.inner_objective = obj;
    best_incumbent_.iterations = stats_.iterations;
    best_incumbent_.source = source;
    best_incumbent_.state = st;
    best_incumbent_.verified_solution = sol;
    // `WriteSolution()` copies non-route variables from the incumbent, so a
    // new external base may change how filter costs map to objectives.
    believed_cost_matches_ = 0;
  }
  RoutingFilterManager fm(index_, &st, sol);
  InsertIntoPopulation(MakeIndividual(fm));
  if (!work_state_initialized_ || improved_best) {
    work_state_ = st;
    work_state_initialized_ = true;
  }
  return true;
}

bool RoutingLocalSearchEngine::RunInitialHeuristics(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const RoutingSearchCallbacks& callbacks) {
  if (heuristics_done_) return has_incumbent_;
  heuristics_done_ = true;
  const std::vector<RoutingHeuristicResult> starts =
      RunRoutingFirstSolutionPortfolio(index_, rng, time_limit);
  // TODO(user): calibrate DeterministicTimer specs for routing_search.
  DeterministicTimer<{.scale = 2.0e-06, .offset = 1.0e-04}> init_timer(
      time_limit, customers_.size() * std::max<size_t>(1, starts.size()));
  for (const RoutingHeuristicResult& r : starts) {
    VerifyAndRecord(r.state, r.heuristic_name, callbacks,
                    /*believed_cost=*/std::nullopt);
    FlatPathState st = r.state;
    RoutingFilterManager fm(index_, &st, best_incumbent_.verified_solution);
    InsertIntoPopulation(MakeIndividual(fm));
    if (!work_state_initialized_) {
      work_state_ = st;
      work_state_initialized_ = true;
    }
  }
  return has_incumbent_;
}

void RoutingLocalSearchEngine::FlushDeterministicTime(
    TimeLimit* time_limit, const RoutingSearchCallbacks& callbacks) {
  if (stats_.moves_evaluated > last_flushed_evals_) {
    // TODO(user): calibrate DeterministicTimer specs for routing_search.
    DeterministicTimer<{.scale = 3.0e-07}> timer(time_limit);
    const uint64_t delta =
        static_cast<uint64_t>(stats_.moves_evaluated - last_flushed_evals_);
    timer.Advance(delta);
    last_flushed_evals_ = stats_.moves_evaluated;
    if (callbacks.on_dtime_flush) {
      callbacks.on_dtime_flush(timer.dtime(delta));
    }
  } else if (callbacks.on_dtime_flush) {
    callbacks.on_dtime_flush(0.0);
  }
}

void RoutingLocalSearchEngine::RunSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const RoutingSearchCallbacks& callbacks) {
  if (!index_.is_valid()) return;
  if (!heuristics_done_) {
    RunInitialHeuristics(rng, time_limit, callbacks);
  }
  if (time_limit->LimitReached()) return;

  // Dispatch constraint-up meta-heuristic based on detected primitives:
  //   1. Optional + Budget (fzn_mario, fzn_tpp) -> Engine R3 (Optional/Budget
  //   ILS)
  //   2. Multi-vehicle CVRP / VRPTW (kRoutes + single depot + pure/semi-pure)
  //   ->
  //      Engine R1 (Vidal HGS-CVRP/VRPTW with SWAP* & adaptive penalties)
  //   3. Single-tour kCircuit (TSP / ATSP / TSPTW) or giant-tour -> Engine R2
  //      (Granular RVND + Binary GLS + Double-Bridge + SISR)
  if (has_optional_ && (has_budget_ || graph_.num_vehicles == 1)) {
    stats_.engine_name = "OptionalBudgetILS";
    RunOptionalBudgetEngine(rng, time_limit, callbacks);
  } else if (graph_.is_routes && graph_.single_depot >= 0 &&
             graph_.num_vehicles >= 2 && (has_cap_ || has_tw_) &&
             !has_budget_) {
    stats_.engine_name = "HGS_CVRP_VRPTW";
    RunHgsEngine(rng, time_limit, callbacks);
  } else if (graph_.is_routes && graph_.num_vehicles >= 2) {
    stats_.engine_name = "OptionalHGS_ILS";
    RunOptionalBudgetEngine(rng, time_limit, callbacks);
  } else {
    stats_.engine_name = "TSP_ILS_GLS";
    RunTspIlsGlsEngine(rng, time_limit, callbacks);
  }

  FlushDeterministicTime(time_limit, callbacks);
}

// ============================================================================
// Granular RVND Educate (Relocate, Or-opt(2,3), Swap(1,1/2,1/2,2), 2-opt,
// 2-opt*, Vidal O(1) SWAP*, Optional MakeActive/SwapActive)
// ============================================================================

bool RoutingLocalSearchEngine::PassRelocateAndOrOpt(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl, int max_chain_len,
    absl::Span<const uint64_t> tested_epoch) {
  FlatPathState* state = fm->state();
  bool any_improved = false;
  const int usable_paths = std::min(state->num_paths(), max_vehicles_);
  const int k_cap = (customers_.size() >= 180)
                        ? std::min(config_.granular_k, 20)
                        : config_.granular_k;

  // Find one empty route (if allowed by max_vehicles and not eliminating).
  int empty_path = -1;
  if (graph_.is_routes && !forbid_reopen_empty_routes_) {
    for (int p = 0; p < usable_paths; ++p) {
      if (state->path_num_visits(p) == 0) {
        empty_path = p;
        break;
      }
    }
  }

  const bool fast_relocate = fm->supports_fast_relocate();
  std::vector<int> order = customers_;
  std::shuffle(order.begin(), order.end(), rng);

  for (const int u : order) {
    if (tl->LimitReached()) break;
    if (!state->is_active(u)) continue;
    const int sp = state->node_path(u);
    const int pos = state->node_pos(u);
    const int n_vis = state->path_num_visits(sp);
    if (pos < 1 || pos > n_vis) continue;

    bool moved = false;
    const int max_len = std::min(max_chain_len, n_vis - pos + 1);
    for (int clen = 1; clen <= max_len && !moved; ++clen) {
      // Check granular neighbors of u as destination predecessors.
      const auto& nbrs = neighbors_[u];
      const int n_nbrs = std::min<int>(static_cast<int>(nbrs.size()), k_cap);
      for (int ni = 0; ni < n_nbrs && !moved; ++ni) {
        const int v = nbrs[ni];
        if (!state->is_active(v)) continue;
        const int dp = state->node_path(v);
        if (state->path_epoch(sp) == tested_epoch[sp] &&
            state->path_epoch(dp) == tested_epoch[dp]) {
          continue;
        }
        const int vpos = state->node_pos(v);
        if (dp == sp && vpos >= pos - 1 && vpos < pos + clen) continue;

        const int num_revs = clen > 1 ? 2 : 1;
        for (int ri = 0; ri < num_revs; ++ri) {
          const bool rev = (ri == 1);
          // Exact O(1) pre-screen on pure CVRP: only build, stage and verify
          // moves that already improve the penalized objective.
          if (fast_relocate) {
            ++stats_.moves_evaluated;
            double pen = 0.0;
            const auto fe =
                fm->FastRelocateDelta(sp, pos, clen, dp, vpos, rev, w, &pen);
            if (fe == RoutingFilterManager::FastEval::kReject) continue;
            if (fe == RoutingFilterManager::FastEval::kComputed &&
                pen >= kEps) {
              continue;
            }
          }
          state->ClearTrial();
          PathPlan p1, p2;
          if (!state->BuildRelocatePlan(sp, pos, clen, dp, vpos, rev, &p1,
                                        &p2)) {
            continue;
          }
          state->StagePlan(p1);
          if (sp != dp) state->StagePlan(p2);
          ++stats_.moves_evaluated;
          RouteMoveEval ev;
          if (fm->EvaluateStaged(w, kEps, &ev)) {
            fm->CommitStaged();
            ++stats_.moves_accepted;
            any_improved = true;
            moved = true;
            break;
          }
          fm->RevertStaged();
        }
      }
      // Also try inserting directly after start depot (pos 0) on active routes
      // whose first customer is a granular neighbor of u, and onto an empty
      // route when moving out of a multi-visit route.
      if (!moved) {
        for (int dp = 0; dp < usable_paths && !moved; ++dp) {
          if (state->path_num_visits(dp) == 0) continue;
          if (dp == sp && pos == 1) continue;
          if (state->path_epoch(sp) == tested_epoch[sp] &&
              state->path_epoch(dp) == tested_epoch[dp]) {
            continue;
          }
          if (graph_.FindArc(state->start_depot(dp), u) == kNoArc) continue;
          if (fast_relocate) {
            ++stats_.moves_evaluated;
            double pen = 0.0;
            const auto fe =
                fm->FastRelocateDelta(sp, pos, clen, dp, 0, false, w, &pen);
            if (fe == RoutingFilterManager::FastEval::kReject) continue;
            if (fe == RoutingFilterManager::FastEval::kComputed &&
                pen >= kEps) {
              continue;
            }
          }
          state->ClearTrial();
          PathPlan p1, p2;
          if (!state->BuildRelocatePlan(sp, pos, clen, dp, 0, false, &p1,
                                        &p2)) {
            continue;
          }
          state->StagePlan(p1);
          if (sp != dp) state->StagePlan(p2);
          ++stats_.moves_evaluated;
          RouteMoveEval ev;
          if (fm->EvaluateStaged(w, kEps, &ev)) {
            fm->CommitStaged();
            ++stats_.moves_accepted;
            any_improved = true;
            moved = true;
          } else {
            fm->RevertStaged();
          }
        }
      }
      if (!moved && empty_path >= 0 && empty_path != sp && n_vis > clen) {
        state->ClearTrial();
        PathPlan p1, p2;
        if (state->BuildRelocatePlan(sp, pos, clen, empty_path, 0, false, &p1,
                                     &p2)) {
          state->StagePlan(p1);
          state->StagePlan(p2);
          ++stats_.moves_evaluated;
          RouteMoveEval ev;
          if (fm->EvaluateStaged(w, kEps, &ev)) {
            fm->CommitStaged();
            ++stats_.moves_accepted;
            any_improved = true;
            moved = true;
            empty_path = -1;
            if (!forbid_reopen_empty_routes_) {
              for (int p = 0; p < usable_paths; ++p) {
                if (state->path_num_visits(p) == 0) {
                  empty_path = p;
                  break;
                }
              }
            }
          } else {
            fm->RevertStaged();
          }
        }
      }
    }
  }
  return any_improved;
}

bool RoutingLocalSearchEngine::PassSwap(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl,
    absl::Span<const uint64_t> tested_epoch) {
  FlatPathState* state = fm->state();
  bool any_improved = false;
  const int k_cap = (customers_.size() >= 180)
                        ? std::min(config_.granular_k, 20)
                        : config_.granular_k;
  const bool fast_swap = fm->supports_fast_relocate();
  std::vector<int> order = customers_;
  std::shuffle(order.begin(), order.end(), rng);

  for (const int u : order) {
    if (tl->LimitReached()) break;
    if (!state->is_active(u)) continue;
    const int p1_idx = state->node_path(u);
    const int pos1 = state->node_pos(u);
    const int vis1 = state->path_num_visits(p1_idx);
    if (pos1 < 1 || pos1 > vis1) continue;

    bool moved = false;
    const auto& nbrs = neighbors_[u];
    const int n_nbrs = std::min<int>(static_cast<int>(nbrs.size()), k_cap);
    for (int ni = 0; ni < n_nbrs && !moved; ++ni) {
      const int v = nbrs[ni];
      if (!state->is_active(v)) continue;
      const int p2_idx = state->node_path(v);
      if (state->path_epoch(p1_idx) == tested_epoch[p1_idx] &&
          state->path_epoch(p2_idx) == tested_epoch[p2_idx]) {
        continue;
      }
      const int pos2 = state->node_pos(v);
      const int vis2 = state->path_num_visits(p2_idx);
      if (pos2 < 1 || pos2 > vis2) continue;
      if (p1_idx == p2_idx && pos2 <= pos1) continue;

      // Try Swap(1,1), and for inter-route also Swap(2,1) and Swap(2,2).
      static constexpr std::array<std::pair<int, int>, 3> kPairs = {
          {{1, 1}, {2, 1}, {2, 2}}};
      const int max_k = (p1_idx == p2_idx) ? 1 : 3;
      for (int ki = 0; ki < max_k && !moved; ++ki) {
        const int l1 = kPairs[ki].first;
        const int l2 = kPairs[ki].second;
        if (pos1 + l1 - 1 > vis1 || pos2 + l2 - 1 > vis2) continue;
        if (fast_swap) {
          ++stats_.moves_evaluated;
          double pen = 0.0;
          const auto fe =
              fm->FastSwapDelta(p1_idx, pos1, l1, p2_idx, pos2, l2, w, &pen);
          if (fe == RoutingFilterManager::FastEval::kReject) continue;
          if (fe == RoutingFilterManager::FastEval::kComputed && pen >= kEps) {
            continue;
          }
        }
        state->ClearTrial();
        PathPlan pl1, pl2;
        if (!state->BuildSwapPlan(p1_idx, pos1, l1, p2_idx, pos2, l2, &pl1,
                                  &pl2)) {
          continue;
        }
        state->StagePlan(pl1);
        if (p1_idx != p2_idx) state->StagePlan(pl2);
        ++stats_.moves_evaluated;
        RouteMoveEval ev;
        if (fm->EvaluateStaged(w, kEps, &ev)) {
          fm->CommitStaged();
          ++stats_.moves_accepted;
          any_improved = true;
          moved = true;
        } else {
          fm->RevertStaged();
        }
      }
    }
  }
  return any_improved;
}

bool RoutingLocalSearchEngine::PassTwoOpt(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w, TimeLimit* tl,
    bool allow_budget_compaction, absl::Span<const uint64_t> tested_epoch) {
  FlatPathState* state = fm->state();
  bool any_improved = false;
  const int k_cap = (customers_.size() >= 180)
                        ? std::min(config_.granular_k, 20)
                        : config_.granular_k;

  for (int p = 0; p < state->num_paths(); ++p) {
    if (tl->LimitReached()) break;
    if (state->path_epoch(p) == tested_epoch[p]) continue;
    const int n_vis = state->path_num_visits(p);
    if (n_vis < 2) continue;

    // For short routes (<= 45 visits), scan all (l, r); for long TSP tours,
    // restrict r to granular neighbors of path_node(p, l - 1) -> O(N * K)!
    if (n_vis <= 45) {
      bool path_impr = true;
      while (path_impr && !tl->LimitReached()) {
        path_impr = false;
        const int cur_vis = state->path_num_visits(p);
        for (int l = 1; l < cur_vis && !path_impr; ++l) {
          for (int r = l + 1; r <= cur_vis; ++r) {
            state->ClearTrial();
            PathPlan plan;
            if (!state->BuildTwoOptPlan(p, l, r, &plan)) continue;
            state->StagePlan(plan);
            ++stats_.moves_evaluated;
            RouteMoveEval ev;
            const double cutoff = allow_budget_compaction ? 1e-6 : kEps;
            if (fm->EvaluateStaged(w, cutoff, &ev) &&
                (ev.penalized_delta < kEps ||
                 (allow_budget_compaction && ev.cost_delta == 0 &&
                  ev.budget_used_delta < 0))) {
              fm->CommitStaged();
              ++stats_.moves_accepted;
              any_improved = true;
              path_impr = true;
              break;
            }
            fm->RevertStaged();
          }
        }
      }
    } else {
      bool path_impr = true;
      int passes = 0;
      while (path_impr && passes < 15 && !tl->LimitReached()) {
        path_impr = false;
        ++passes;
        const int cur_vis = state->path_num_visits(p);
        for (int l = 1; l < cur_vis && !tl->LimitReached(); ++l) {
          const int prev_u = state->path_node(p, l - 1);
          const auto& nbrs = neighbors_[prev_u];
          const int n_nbrs =
              std::min<int>(static_cast<int>(nbrs.size()), k_cap);
          for (int ni = 0; ni < n_nbrs; ++ni) {
            const int v = nbrs[ni];
            if (!state->is_active(v) || state->node_path(v) != p) continue;
            const int pos_v = state->node_pos(v);
            // To create edge (prev_u -> v):
            //   if pos_v > l: reverse [l .. pos_v]
            //   if pos_v < l - 1: reverse [pos_v + 1 .. l - 1]
            int a = -1;
            int b = -1;
            if (pos_v > l) {
              a = l;
              b = pos_v;
            } else if (pos_v + 1 < l - 1) {
              a = pos_v + 1;
              b = l - 1;
            } else {
              continue;
            }
            if (a < 1 || b > cur_vis || a >= b) continue;
            state->ClearTrial();
            PathPlan plan;
            if (!state->BuildTwoOptPlan(p, a, b, &plan)) continue;
            state->StagePlan(plan);
            ++stats_.moves_evaluated;
            RouteMoveEval ev;
            if (fm->EvaluateStaged(w, kEps, &ev)) {
              fm->CommitStaged();
              ++stats_.moves_accepted;
              any_improved = true;
              path_impr = true;
              break;
            }
            fm->RevertStaged();
          }
          if (path_impr) break;
        }
      }
    }
  }
  return any_improved;
}

bool RoutingLocalSearchEngine::PassTwoOptStar(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl,
    absl::Span<const uint64_t> tested_epoch) {
  FlatPathState* state = fm->state();
  if (state->num_active_paths() < 2) return false;
  bool any_improved = false;
  const int k_cap = (customers_.size() >= 180)
                        ? std::min(config_.granular_k, 20)
                        : config_.granular_k;
  std::vector<int> order = customers_;
  std::shuffle(order.begin(), order.end(), rng);

  for (const int u : order) {
    if (tl->LimitReached()) break;
    if (!state->is_active(u)) continue;
    const int p1 = state->node_path(u);
    const int pos1 = state->node_pos(u);
    const auto& nbrs = neighbors_[u];
    const int n_nbrs = std::min<int>(static_cast<int>(nbrs.size()), k_cap);
    for (int ni = 0; ni < n_nbrs; ++ni) {
      const int v = nbrs[ni];
      if (!state->is_active(v)) continue;
      const int p2 = state->node_path(v);
      if (p2 == p1) continue;
      if (state->path_epoch(p1) == tested_epoch[p1] &&
          state->path_epoch(p2) == tested_epoch[p2]) {
        continue;
      }
      const int pos2 = state->node_pos(v);
      if (fm->supports_fast_relocate()) {
        double pen = 0.0;
        const RoutingFilterManager::FastEval fe =
            fm->FastTwoOptStarDelta(p1, pos1, p2, pos2 - 1, w, &pen);
        if (fe == RoutingFilterManager::FastEval::kReject) continue;
        if (fe == RoutingFilterManager::FastEval::kComputed && pen >= kEps) {
          ++stats_.moves_evaluated;
          continue;
        }
      }
      // Exchange tails after pos1 (on p1) and after pos2 - 1 (on p2) so u -> v
      // becomes a new inter-route edge!
      state->ClearTrial();
      PathPlan pl1, pl2;
      if (!state->BuildTwoOptStarPlan(p1, pos1, p2, pos2 - 1, &pl1, &pl2)) {
        continue;
      }
      state->StagePlan(pl1);
      state->StagePlan(pl2);
      ++stats_.moves_evaluated;
      RouteMoveEval ev;
      if (fm->EvaluateStaged(w, kEps, &ev)) {
        fm->CommitStaged();
        ++stats_.moves_accepted;
        any_improved = true;
        break;
      }
      fm->RevertStaged();
    }
  }
  return any_improved;
}

// Vidal's O(1) SWAP*: for every pair of active routes (p1, p2), precompute
// top-3 insertion positions of every node u in p1 into p2 and vice-versa,
// then evaluate every cross-route pair (u, v) in O(1) using top-3 cached slots!
bool RoutingLocalSearchEngine::PassSwapStar(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl,
    absl::Span<const uint64_t> tested_epoch) {
  FlatPathState* state = fm->state();
  if (!config_.enable_swap_star || state->num_active_paths() < 2) return false;
  bool any_improved = false;

  std::vector<int> active_paths;
  for (int p = 0; p < state->num_paths(); ++p) {
    if (state->path_num_visits(p) >= 2) active_paths.push_back(p);
  }
  if (active_paths.size() < 2) return false;
  std::shuffle(active_paths.begin(), active_paths.end(), rng);

  // Only run SWAP* on route pairs (p1, p2) that share a granular neighbor edge
  // (eliminates distant route pairs on 10-30 vehicle CVRPs!).
  const int n_paths = state->num_paths();
  std::vector<uint8_t> pair_adjacent(n_paths * n_paths, 0);
  const int k_adj = std::min(config_.granular_k, 15);
  for (const int p : active_paths) {
    const int vis = state->path_num_visits(p);
    for (int pos = 1; pos <= vis; ++pos) {
      const int u = state->path_node(p, pos);
      const auto& nbrs = neighbors_[u];
      const int lim = std::min<int>(static_cast<int>(nbrs.size()), k_adj);
      for (int ni = 0; ni < lim; ++ni) {
        const int v = nbrs[ni];
        if (!state->is_active(v)) continue;
        const int q = state->node_path(v);
        if (q >= 0 && q != p) {
          pair_adjacent[p * n_paths + q] = 1;
          pair_adjacent[q * n_paths + p] = 1;
        }
      }
    }
  }

  const int n_act = static_cast<int>(active_paths.size());
  std::vector<std::array<InsertionSlot, 3>> top3_u_in_p2;
  std::vector<std::array<InsertionSlot, 3>> top3_v_in_p1;

  for (int i = 0; i < n_act && !tl->LimitReached(); ++i) {
    const int p1 = active_paths[i];
    if (state->path_num_visits(p1) < 2) continue;
    for (int j = i + 1; j < n_act && !tl->LimitReached(); ++j) {
      const int p2 = active_paths[j];
      if (!pair_adjacent[p1 * n_paths + p2]) continue;
      if (state->path_epoch(p1) == tested_epoch[p1] &&
          state->path_epoch(p2) == tested_epoch[p2]) {
        continue;
      }
      const int vis1 = state->path_num_visits(p1);
      const int vis2 = state->path_num_visits(p2);
      if (vis1 < 2 || vis2 < 2) continue;

      // Precompute removal deltas for every customer on p1 and p2 (O(L1+L2)) so
      // we can prune non-improving SWAP* pairs in O(1) before staging!
      const auto nodes1 = state->PathNodes(p1);
      const auto nodes2 = state->PathNodes(p2);
      std::vector<int64_t> rem_cost1(vis1);
      std::vector<int64_t> rem_cost2(vis2);
      for (int a = 0; a < vis1; ++a) {
        const int prev = nodes1[a], u = nodes1[a + 1], nxt = nodes1[a + 2];
        const int64_t skip_c = (vis1 == 1 && !graph_.is_giant_tour)
                                   ? 0
                                   : graph_.ArcCost(prev, nxt);
        rem_cost1[a] =
            skip_c - graph_.ArcCost(prev, u) - graph_.ArcCost(u, nxt);
      }
      for (int b = 0; b < vis2; ++b) {
        const int prev = nodes2[b], v = nodes2[b + 1], nxt = nodes2[b + 2];
        const int64_t skip_c = (vis2 == 1 && !graph_.is_giant_tour)
                                   ? 0
                                   : graph_.ArcCost(prev, nxt);
        rem_cost2[b] =
            skip_c - graph_.ArcCost(prev, v) - graph_.ArcCost(v, nxt);
      }
      const bool both_feas_pure =
          fm->path_is_feasible(p1) && fm->path_is_feasible(p2) &&
          !fm->has_residual() && index_.objective().is_pure_arc_cost &&
          fm->total_budget_excess() == 0;

      // Precompute top-3 geometric insertions of p1's nodes into p2 and p2's
      // into p1 using soft epsilon weights (Vidal 2022 SWAP*): capacity/TW
      // feasibility must NOT be checked before removing the swapped partner!
      const RoutingPenaltyWeights geom_w{.capacity = 1e-9,
                                         .time_warp = 1e-9,
                                         .budget = 1e-9,
                                         .residual = 1e-9};
      top3_u_in_p2.resize(vis1);
      top3_v_in_p1.resize(vis2);
      for (int a = 0; a < vis1; ++a) {
        fm->FindTop3Insertions(nodes1[a + 1], p2, geom_w, &top3_u_in_p2[a]);
      }
      for (int b = 0; b < vis2; ++b) {
        fm->FindTop3Insertions(nodes2[b + 1], p1, geom_w, &top3_v_in_p1[b]);
      }

      // Scan pairs (u in p1, v in p2) in O(1) per pair using top-3 cached
      // slots!
      bool pair_improved = false;
      for (int a = 0; a < vis1 && !pair_improved; ++a) {
        const int pos1 = a + 1;
        for (int b = 0; b < vis2 && !pair_improved; ++b) {
          const int pos2 = b + 1;
          // Choose best insertion position of v into p1 (not adjacent to
          // removed pos1, mapped to reduced index after removing pos1).
          int best_ins1 = -1;
          int64_t est_ins1_cost = 0;
          for (int k = 0; k < 3; ++k) {
            if (!top3_v_in_p1[b][k].valid) break;
            const int ap = top3_v_in_p1[b][k].after_pos;
            if (ap == pos1 || ap == pos1 - 1) continue;
            best_ins1 = (ap > pos1) ? (ap - 1) : ap;
            est_ins1_cost = top3_v_in_p1[b][k].cost_delta;
            break;
          }
          if (best_ins1 < 0) {
            best_ins1 = pos1 - 1;  // In-place fallback.
            est_ins1_cost = graph_.ArcCost(nodes1[pos1 - 1], nodes2[pos2]) +
                            graph_.ArcCost(nodes2[pos2], nodes1[pos1 + 1]) -
                            graph_.ArcCost(nodes1[pos1 - 1], nodes1[pos1 + 1]);
          }

          int best_ins2 = -1;
          int64_t est_ins2_cost = 0;
          for (int k = 0; k < 3; ++k) {
            if (!top3_u_in_p2[a][k].valid) break;
            const int ap = top3_u_in_p2[a][k].after_pos;
            if (ap == pos2 || ap == pos2 - 1) continue;
            best_ins2 = (ap > pos2) ? (ap - 1) : ap;
            est_ins2_cost = top3_u_in_p2[a][k].cost_delta;
            break;
          }
          if (best_ins2 < 0) {
            best_ins2 = pos2 - 1;
            est_ins2_cost = graph_.ArcCost(nodes2[pos2 - 1], nodes1[pos1]) +
                            graph_.ArcCost(nodes1[pos1], nodes2[pos2 + 1]) -
                            graph_.ArcCost(nodes2[pos2 - 1], nodes2[pos2 + 1]);
          }

          // Skip pure in-place Swap(1,1) (already covered by PassSwap).
          if (best_ins1 == pos1 - 1 && best_ins2 == pos2 - 1) continue;
          // O(1) cost pre-filter when both routes are already feasible and no
          // optional-node self-arc offsets apply!
          if (both_feas_pure && !has_optional_ &&
              rem_cost1[a] + rem_cost2[b] + est_ins1_cost + est_ins2_cost >=
                  0) {
            continue;
          }

          state->ClearTrial();
          PathPlan pl1, pl2;
          if (!state->BuildSwapStarPlan(p1, pos1, best_ins1, p2, pos2,
                                        best_ins2, &pl1, &pl2)) {
            continue;
          }
          state->StagePlan(pl1);
          state->StagePlan(pl2);
          ++stats_.moves_evaluated;
          RouteMoveEval ev;
          if (fm->EvaluateStaged(w, kEps, &ev)) {
            fm->CommitStaged();
            ++stats_.moves_accepted;
            any_improved = true;
            pair_improved = true;
          } else {
            fm->RevertStaged();
          }
        }
      }
    }
  }
  return any_improved;
}

bool RoutingLocalSearchEngine::PassThreeOpt(RoutingFilterManager* fm,
                                            const RoutingPenaltyWeights& w,
                                            TimeLimit* tl) {
  FlatPathState* state = fm->state();
  bool any_improved = false;
  const int k_cap = std::min(config_.granular_k, 24);

  for (int p = 0; p < state->num_paths(); ++p) {
    if (tl->LimitReached()) break;
    bool path_improved = true;
    int pass_count = 0;
    while (path_improved && pass_count < 8 && !tl->LimitReached()) {
      path_improved = false;
      ++pass_count;
      const int len = state->path_size(p);
      if (len < 6) break;
      const int base = state->path_begin(p);

      auto try_3opt = [&](int i, int j, int k, int mode) -> bool {
        // Cuts 0 <= i < j < k <= len - 2 split [0..len-1] into:
        //   S0=[0..i], S1=[i+1..j], S2=[j+1..k], S3=[k+1..len-1].
        if (!(0 <= i && i < j && j < k && k <= len - 2)) return false;
        const auto nodes = state->PathNodes(p);
        const int a = nodes[i], b = nodes[i + 1];
        const int c = nodes[j], d = nodes[j + 1];
        const int e = nodes[k], f = nodes[k + 1];
        // Quick arc existence & O(1) cost pre-filter (for strict hard pure TSP
        // without TW, skips non-improving moves without building PathPlan).
        int n1 = kNoArc, n2 = kNoArc, n3 = kNoArc;
        if (mode == 0) {
          // Asymmetric block shift: S0 + S2 + S1 + S3
          n1 = graph_.FindArc(a, d);
          n2 = graph_.FindArc(e, b);
          n3 = graph_.FindArc(c, f);
        } else if (mode == 1) {
          // S0 + S2 + rev(S1) + S3
          n1 = graph_.FindArc(a, d);
          n2 = graph_.FindArc(e, c);
          n3 = graph_.FindArc(b, f);
        } else if (mode == 2) {
          // S0 + rev(S2) + S1 + S3
          n1 = graph_.FindArc(a, e);
          n2 = graph_.FindArc(d, b);
          n3 = graph_.FindArc(c, f);
        } else {
          // S0 + rev(S1) + rev(S2) + S3
          n1 = graph_.FindArc(a, c);
          n2 = graph_.FindArc(b, e);
          n3 = graph_.FindArc(d, f);
        }
        if (n1 == kNoArc || n2 == kNoArc || n3 == kNoArc) return false;
        ++stats_.moves_evaluated;
        if (mode == 0 && w.IsStrictlyHard() && !fm->has_residual()) {
          const int64_t old_c = graph_.ArcCost(a, b) + graph_.ArcCost(c, d) +
                                graph_.ArcCost(e, f);
          const int64_t new_c = graph_.arcs[n1].cost + graph_.arcs[n2].cost +
                                graph_.arcs[n3].cost;
          if (new_c >= old_c) return false;
        }
        PathPlan plan;
        plan.Clear(p);
        plan.AddSlice(base, base + i + 1, false);
        if (mode == 0) {
          plan.AddSlice(base + j + 1, base + k + 1, false);
          plan.AddSlice(base + i + 1, base + j + 1, false);
        } else if (mode == 1) {
          plan.AddSlice(base + j + 1, base + k + 1, false);
          plan.AddSlice(base + i + 1, base + j + 1, true);
        } else if (mode == 2) {
          plan.AddSlice(base + j + 1, base + k + 1, true);
          plan.AddSlice(base + i + 1, base + j + 1, false);
        } else {
          plan.AddSlice(base + i + 1, base + j + 1, true);
          plan.AddSlice(base + j + 1, base + k + 1, true);
        }
        plan.AddSlice(base + k + 1, base + len, false);
        state->ClearTrial();
        state->StagePlan(plan);
        RouteMoveEval ev;
        if (fm->EvaluateStaged(w, kEps, &ev)) {
          fm->CommitStaged();
          ++stats_.moves_accepted;
          return true;
        }
        fm->RevertStaged();
        return false;
      };

      for (int i = 0; i <= len - 4 && !path_improved; ++i) {
        if ((i & 31) == 0 && tl->LimitReached()) break;
        const auto nodes = state->PathNodes(p);
        const int a = nodes[i];
        const int b = nodes[i + 1];
        const auto& nbs_a = neighbors_[a];
        const int lim1 = std::min<int>(nbs_a.size(), k_cap);
        for (int m1 = 0; m1 < lim1 && !path_improved; ++m1) {
          const int nb1 = nbs_a[m1];
          if (!state->is_active(nb1) || state->node_path(nb1) != p) continue;
          const int pos1 = state->node_pos(nb1);

          // Case A: new edge a -> d (d = nb1, j = pos1 - 1 > i).
          if (pos1 >= i + 2 && pos1 <= len - 2) {
            const int j = pos1 - 1;
            const int c = nodes[j];
            // Mode 0 (asymmetric): new edge c -> f (f = nb2, k = pos2 - 1).
            const auto& nbs_c = neighbors_[c];
            const int lim2 = std::min<int>(nbs_c.size(), k_cap);
            for (int m2 = 0; m2 < lim2; ++m2) {
              const int nb2 = nbs_c[m2];
              if (!state->is_active(nb2) || state->node_path(nb2) != p)
                continue;
              const int pos2 = state->node_pos(nb2);
              if (pos2 > j + 1 && pos2 <= len - 1) {
                if (try_3opt(i, j, pos2 - 1, /*mode=*/0)) {
                  path_improved = any_improved = true;
                  break;
                }
              }
            }
            if (path_improved) break;
            // Mode 1 (rev S1): new edge b -> f (f = nb2, k = pos2 - 1).
            const auto& nbs_b = neighbors_[b];
            const int lim2b = std::min<int>(nbs_b.size(), k_cap);
            for (int m2 = 0; m2 < lim2b; ++m2) {
              const int nb2 = nbs_b[m2];
              if (!state->is_active(nb2) || state->node_path(nb2) != p)
                continue;
              const int pos2 = state->node_pos(nb2);
              if (pos2 > j + 1 && pos2 <= len - 1) {
                if (try_3opt(i, j, pos2 - 1, /*mode=*/1)) {
                  path_improved = any_improved = true;
                  break;
                }
              }
            }
          }
          if (path_improved) break;

          // Case B: new edge a -> e (e = nb1, k = pos1 >= i + 2).
          if (pos1 >= i + 2 && pos1 <= len - 2) {
            const int k = pos1;
            const auto& nbs_b = neighbors_[b];
            const int lim2 = std::min<int>(nbs_b.size(), k_cap);
            for (int m2 = 0; m2 < lim2; ++m2) {
              const int nb2 = nbs_b[m2];
              if (!state->is_active(nb2) || state->node_path(nb2) != p)
                continue;
              const int pos2 = state->node_pos(nb2);
              // Mode 2 (rev S2): new edge d -> b (d = nb2, j = pos2 - 1).
              if (pos2 > i + 1 && pos2 <= k) {
                if (try_3opt(i, pos2 - 1, k, /*mode=*/2)) {
                  path_improved = any_improved = true;
                  break;
                }
              }
            }
          }
          if (path_improved) break;

          // Case C: new edge a -> c (c = nb1, j = pos1 > i + 1).
          if (pos1 >= i + 2 && pos1 <= len - 3) {
            const int j = pos1;
            const auto& nbs_b = neighbors_[b];
            const int lim2 = std::min<int>(nbs_b.size(), k_cap);
            for (int m2 = 0; m2 < lim2; ++m2) {
              const int nb2 = nbs_b[m2];
              if (!state->is_active(nb2) || state->node_path(nb2) != p)
                continue;
              const int pos2 = state->node_pos(nb2);
              // Mode 3 (rev S1 & rev S2): new edge b -> e (e = nb2, k = pos2).
              if (pos2 > j && pos2 <= len - 2) {
                if (try_3opt(i, j, pos2, /*mode=*/3)) {
                  path_improved = any_improved = true;
                  break;
                }
              }
            }
          }
        }
      }
    }
  }
  return any_improved;
}

bool RoutingLocalSearchEngine::PassOptionalPrizeMoves(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl) {
  FlatPathState* state = fm->state();
  bool any_improved = false;
  const int usable_paths = std::min(state->num_paths(), max_vehicles_);
  const bool check_res = fm->has_residual();

  // 1) MakeActive: insert any inactive optional node that improves objective
  //    (randomized customer order so repeated ILS passes diversify cleanly).
  std::vector<int> opt_order;
  opt_order.reserve(customers_.size());
  for (const int u : customers_) {
    if (graph_.is_optional[u] && !state->is_active(u)) opt_order.push_back(u);
  }
  std::shuffle(opt_order.begin(), opt_order.end(), rng);

  for (const int u : opt_order) {
    if (tl->LimitReached()) break;
    if (state->is_active(u)) continue;
    int best_p = -1;
    int best_pos = -1;
    double best_pen = kEps;
    bool tried_empty = false;
    for (int p = 0; p < usable_paths; ++p) {
      if (state->path_num_visits(p) == 0 && graph_.single_depot >= 0) {
        if (tried_empty) continue;
        tried_empty = true;
      }
      int pos = -1;
      RouteMoveEval ev;
      if (!fm->FindBestInsertion(u, p, w, &pos, &ev) ||
          ev.penalized_delta >= best_pen) {
        continue;
      }
      if (check_res) {
        // Verify semi-pure residual constraints (e.g. solomon 2-lit bounds).
        state->ClearTrial();
        PathPlan plan;
        if (!state->BuildInsertNodePlan(u, p, pos, &plan)) continue;
        state->StagePlan(plan);
        RouteMoveEval sev;
        const bool ok = fm->EvaluateStaged(w, best_pen, &sev);
        fm->RevertStaged();
        if (!ok) continue;
        ev = sev;
      }
      best_pen = ev.penalized_delta;
      best_p = p;
      best_pos = pos;
    }
    if (best_p >= 0) {
      state->ClearTrial();
      PathPlan plan;
      if (state->BuildInsertNodePlan(u, best_p, best_pos, &plan)) {
        state->StagePlan(plan);
        fm->CommitStaged();
        ++stats_.moves_accepted;
        any_improved = true;
      }
    }
  }

  // 2) SwapActive (remove 1 active optional node, insert 1 better inactive
  //    optional node at its best position — key move for tight-budget Mario!).
  std::vector<int> active_opt;
  std::vector<int> inactive_opt;
  for (const int u : customers_) {
    if (!graph_.is_optional[u]) continue;
    if (state->is_active(u))
      active_opt.push_back(u);
    else
      inactive_opt.push_back(u);
  }
  if (!active_opt.empty() && !inactive_opt.empty() &&
      active_opt.size() <= 120) {
    for (const int rem : active_opt) {
      if (tl->LimitReached()) break;
      if (!state->is_active(rem)) continue;
      const int64_t base_cost = fm->total_cost();
      const int rem_p = state->node_path(rem);
      const int rem_pos = state->node_pos(rem);

      // Temporarily remove `rem` to test best insertion of every inactive node.
      state->ClearTrial();
      PathPlan rplan;
      if (!state->BuildRemoveNodePlan(rem, &rplan)) continue;
      state->StagePlan(rplan);
      RouteMoveEval rev;
      if (!fm->EvaluateStaged(w, kInf, &rev)) {
        fm->RevertStaged();
        continue;
      }
      fm->CommitStaged();

      int best_add = -1;
      int best_p = -1;
      int best_pos = -1;
      int64_t best_new_cost = base_cost;
      for (const int add : inactive_opt) {
        if (state->is_active(add)) continue;
        for (int p = 0; p < usable_paths; ++p) {
          int pos = -1;
          RouteMoveEval iev;
          if (fm->FindBestInsertion(add, p, w, &pos, &iev) &&
              iev.hard_feasible &&
              fm->total_cost() + iev.cost_delta < best_new_cost) {
            if (fm->has_residual()) {
              state->ClearTrial();
              PathPlan cplan;
              RouteMoveEval cev;
              if (!state->BuildInsertNodePlan(add, p, pos, &cplan)) continue;
              state->StagePlan(cplan);
              const bool ok = fm->EvaluateStaged(w, kInf, &cev) &&
                              cev.hard_feasible &&
                              fm->total_cost() + cev.cost_delta < best_new_cost;
              fm->RevertStaged();
              if (!ok) continue;
              iev = cev;
            }
            best_new_cost = fm->total_cost() + iev.cost_delta;
            best_add = add;
            best_p = p;
            best_pos = pos;
          }
        }
      }

      if (best_add >= 0) {
        state->ClearTrial();
        PathPlan iplan;
        if (state->BuildInsertNodePlan(best_add, best_p, best_pos, &iplan)) {
          state->StagePlan(iplan);
          fm->CommitStaged();
          ++stats_.moves_accepted;
          any_improved = true;
          continue;
        }
      }
      // Restore `rem` back to its exact previous slot.
      state->ClearTrial();
      PathPlan restore;
      if (state->BuildInsertNodePlan(rem, rem_p, rem_pos - 1, &restore)) {
        state->StagePlan(restore);
        fm->CommitStaged();
      }
    }
  }
  return any_improved;
}

void RoutingLocalSearchEngine::EducateRoutes(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& weights,
    absl::BitGenRef rng, TimeLimit* time_limit, bool allow_optional_moves,
    bool allow_budget_compaction) {
  std::array<int, 5> ops = {0, 1, 2, 3, 4};
  bool improved = true;
  int rounds = 0;
  const bool run_three_opt = (graph_.num_vehicles == 1 && !has_optional_);
  if (allow_optional_moves && !time_limit->LimitReached()) {
    PassOptionalPrizeMoves(fm, weights, rng, time_limit);
  }
  FlatPathState* state = fm->state();
  const int n_paths = state->num_paths();
  std::vector<uint64_t> tested_epoch(n_paths, 0);
  std::vector<uint64_t> round_start_epoch(n_paths, 0);

  const bool can_use_active_paths = !has_budget_ && !fm->has_residual();
  while (improved && rounds < 25 && !time_limit->LimitReached()) {
    improved = false;
    ++rounds;
    if (can_use_active_paths) {
      for (int p = 0; p < n_paths; ++p) {
        round_start_epoch[p] = state->path_epoch(p);
      }
    } else {
      absl::c_fill(tested_epoch, 0);
    }
    std::shuffle(ops.begin(), ops.end(), rng);
    for (const int op : ops) {
      if (time_limit->LimitReached()) break;
      bool r = false;
      switch (op) {
        case 0:
          r = PassRelocateAndOrOpt(fm, weights, rng, time_limit,
                                   /*max_chain_len=*/3, tested_epoch);
          break;
        case 1:
          r = PassSwap(fm, weights, rng, time_limit, tested_epoch);
          break;
        case 2:
          r = PassTwoOpt(fm, weights, time_limit, allow_budget_compaction,
                         tested_epoch);
          break;
        case 3:
          r = PassTwoOptStar(fm, weights, rng, time_limit, tested_epoch);
          break;
        case 4:
          r = PassSwapStar(fm, weights, rng, time_limit, tested_epoch);
          break;
      }
      if (r) improved = true;
    }
    if (can_use_active_paths) {
      tested_epoch = round_start_epoch;
    }
    if (!improved && run_three_opt && !time_limit->LimitReached()) {
      if (PassThreeOpt(fm, weights, time_limit)) improved = true;
    }
    if (allow_optional_moves && !time_limit->LimitReached()) {
      if (PassOptionalPrizeMoves(fm, weights, rng, time_limit)) improved = true;
    }
  }
}

// ============================================================================
// Engine R1: Vidal HGS-CVRP / HGS-VRPTW
// ============================================================================

RoutingLocalSearchEngine::HgsIndividual
RoutingLocalSearchEngine::MakeIndividual(const RoutingFilterManager& fm) const {
  HgsIndividual ind;
  const FlatPathState& st = fm.state();
  ind.cost = fm.total_cost();
  ind.cap_excess = fm.total_cap_excess();
  ind.tw_excess = fm.total_tw_excess();
  ind.feasible = fm.IsCurrentFeasible();
  ind.succ.assign(graph_.num_nodes, -1);
  ind.giant_tour.reserve(customers_.size());
  ind.routes.resize(st.num_paths());
  for (int p = 0; p < st.num_paths(); ++p) {
    const auto nodes = st.PathNodes(p);
    ind.routes[p].assign(nodes.begin(), nodes.end());
    for (size_t i = 1; i + 1 < nodes.size(); ++i) {
      const int u = nodes[i];
      ind.giant_tour.push_back(u);
      ind.succ[u] = nodes[i + 1];
    }
  }
  return ind;
}

void RoutingLocalSearchEngine::UpdateBiasedFitness(
    std::vector<HgsIndividual>* pop) const {
  const int n = static_cast<int>(pop->size());
  if (n == 0) return;

  // Compute penalized cost ranking.
  std::vector<int> cost_order(n);
  std::iota(cost_order.begin(), cost_order.end(), 0);
  std::sort(cost_order.begin(), cost_order.end(), [&](int a, int b) {
    const double pa = static_cast<double>((*pop)[a].cost) +
                      hgs_weights_.capacity * (*pop)[a].cap_excess +
                      hgs_weights_.time_warp * (*pop)[a].tw_excess;
    const double pb = static_cast<double>((*pop)[b].cost) +
                      hgs_weights_.capacity * (*pop)[b].cap_excess +
                      hgs_weights_.time_warp * (*pop)[b].tw_excess;
    return pa < pb;
  });
  std::vector<int> cost_rank(n, 0);
  for (int r = 0; r < n; ++r) cost_rank[cost_order[r]] = r;

  // Compute average broken-pairs diversity to top nb_close neighbors.
  std::vector<double> div(n, 0.0);
  const int nb_close = std::min(config_.hgs_nb_close, std::max(1, n - 1));
  std::vector<double> dists;
  dists.reserve(n);
  for (int i = 0; i < n; ++i) {
    dists.clear();
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      dists.push_back(
          BrokenPairsDistance((*pop)[i].succ, (*pop)[j].succ, customers_));
    }
    if (!dists.empty()) {
      std::nth_element(dists.begin(), dists.begin() + nb_close - 1,
                       dists.end());
      double sum = 0.0;
      for (int k = 0; k < nb_close; ++k) sum += dists[k];
      div[i] = sum / nb_close;
    }
  }

  std::vector<int> div_order(n);
  std::iota(div_order.begin(), div_order.end(), 0);
  std::sort(div_order.begin(), div_order.end(),
            [&](int a, int b) { return div[a] > div[b]; });
  std::vector<int> div_rank(n, 0);
  for (int r = 0; r < n; ++r) div_rank[div_order[r]] = r;

  const double denom = std::max(1.0, static_cast<double>(n));
  const double n_elite = std::max(1.0, 0.25 * denom);
  const double div_weight = 1.0 - n_elite / denom;
  for (int i = 0; i < n; ++i) {
    // Normalize ranks to [0, 1) so feasible & infeasible subpopulations of
    // different sizes compete fairly in binary tournament selection!
    (*pop)[i].biased_fitness =
        (static_cast<double>(cost_rank[i]) + div_weight * div_rank[i]) / denom;
  }
}

void RoutingLocalSearchEngine::TrimPopulation(std::vector<HgsIndividual>* pop) {
  while (static_cast<int>(pop->size()) > config_.hgs_min_pop) {
    UpdateBiasedFitness(pop);
    // Drop worst biased-fitness individual (preferring clones first).
    int worst = 0;
    for (int i = 1; i < static_cast<int>(pop->size()); ++i) {
      if ((*pop)[i].biased_fitness > (*pop)[worst].biased_fitness) worst = i;
    }
    pop->erase(pop->begin() + worst);
  }
}

void RoutingLocalSearchEngine::InsertIntoPopulation(HgsIndividual ind) {
  if (ind.giant_tour.size() != customers_.size()) return;
  auto& pop = ind.feasible ? feas_pop_ : infeas_pop_;
  // Skip exact cost + edge clone.
  for (const auto& ex : pop) {
    if (ex.cost == ind.cost && ex.cap_excess == ind.cap_excess &&
        ex.tw_excess == ind.tw_excess &&
        BrokenPairsDistance(ex.succ, ind.succ, customers_) < 1e-6) {
      return;
    }
  }
  pop.push_back(std::move(ind));
  if (static_cast<int>(pop.size()) > config_.hgs_max_pop) {
    TrimPopulation(&pop);
  }
}

const RoutingLocalSearchEngine::HgsIndividual&
RoutingLocalSearchEngine::SelectParent(absl::BitGenRef rng) const {
  const int nf = static_cast<int>(feas_pop_.size());
  const int ni = static_cast<int>(infeas_pop_.size());
  const int tot = nf + ni;
  auto get = [&](int idx) -> const HgsIndividual& {
    return (idx < nf) ? feas_pop_[idx] : infeas_pop_[idx - nf];
  };
  const int a = absl::Uniform<int>(rng, 0, tot);
  const int b = absl::Uniform<int>(rng, 0, tot);
  return (get(a).biased_fitness <= get(b).biased_fitness) ? get(a) : get(b);
}

std::vector<int> RoutingLocalSearchEngine::OrderCrossover(
    const std::vector<int>& p1, const std::vector<int>& p2,
    absl::BitGenRef rng) const {
  const int m = static_cast<int>(customers_.size());
  if (m <= 2 || static_cast<int>(p1.size()) != m ||
      static_cast<int>(p2.size()) != m) {
    // Fallback when optional customers caused variable giant-tour lengths:
    // take p1's prefix + p2's remaining + any unvisited customers.
    std::vector<int> child;
    child.reserve(m);
    std::vector<uint8_t> used(graph_.num_nodes, 0);
    if (!p1.empty()) {
      const int l = absl::Uniform<int>(rng, 0, static_cast<int>(p1.size()));
      const int r = absl::Uniform<int>(rng, l, static_cast<int>(p1.size()));
      for (int i = l; i <= r; ++i) {
        if (!used[p1[i]]) {
          used[p1[i]] = 1;
          child.push_back(p1[i]);
        }
      }
    }
    for (const int u : p2) {
      if (!used[u]) {
        used[u] = 1;
        child.push_back(u);
      }
    }
    for (const int u : customers_) {
      if (!used[u]) {
        used[u] = 1;
        child.push_back(u);
      }
    }
    return child;
  }
  int l = absl::Uniform<int>(rng, 0, m);
  int r = absl::Uniform<int>(rng, 0, m);
  if (l > r) std::swap(l, r);

  std::vector<int> child(m, -1);
  std::vector<uint8_t> used(graph_.num_nodes, 0);
  for (int i = l; i <= r; ++i) {
    child[i] = p1[i];
    used[p1[i]] = 1;
  }
  int write = (r + 1) % m;
  for (int k = 0; k < m; ++k) {
    const int u = p2[(r + 1 + k) % m];
    if (used[u]) continue;
    child[write] = u;
    write = (write + 1) % m;
  }
  return child;
}

bool RoutingLocalSearchEngine::SelectiveRouteExchangeCrossover(
    const HgsIndividual& p1, const HgsIndividual& p2,
    const RoutingPenaltyWeights& w, absl::BitGenRef rng,
    FlatPathState* child_state, RoutingFilterManager* fm) const {
  // Coordinate-free Selective Route Exchange Crossover (SREX, Nagata &
  // Kobayashi 2010): inherit a spatially contiguous cluster of routes from p1
  // (grown via granular neighbor overlap), copy non-overlapping remainders from
  // p2, and reinsert leftover customers via cheapest soft-penalty insertion.
  std::vector<int> p1_nonempty;
  for (size_t i = 0; i < p1.routes.size(); ++i) {
    if (p1.routes[i].size() > 2) p1_nonempty.push_back(static_cast<int>(i));
  }
  std::vector<int> p2_nonempty;
  for (size_t i = 0; i < p2.routes.size(); ++i) {
    if (p2.routes[i].size() > 2) p2_nonempty.push_back(static_cast<int>(i));
  }
  if (p1_nonempty.size() < 2 || p2_nonempty.empty()) return false;

  const int n1 = static_cast<int>(p1_nonempty.size());
  const int k_take = absl::Uniform<int>(rng, 1, std::max(2, n1 / 2 + 1));

  // Map customer -> p1 route slot for O(1) route-adjacency growth.
  std::vector<int> cust_to_r1(graph_.num_nodes, -1);
  for (int ri = 0; ri < n1; ++ri) {
    const auto& rt = p1.routes[p1_nonempty[ri]];
    for (size_t k = 1; k + 1 < rt.size(); ++k) {
      cust_to_r1[rt[k]] = ri;
    }
  }
  std::vector<uint8_t> taken_r1(n1, 0);
  std::vector<int> adj_score(n1, 0);
  const int seed_ri = absl::Uniform<int>(rng, 0, n1);
  auto select_r1 = [&](int ri) {
    taken_r1[ri] = 1;
    const auto& rt = p1.routes[p1_nonempty[ri]];
    for (size_t k = 1; k + 1 < rt.size(); ++k) {
      const auto& nbrs = neighbors_[rt[k]];
      const int lim = std::min<int>(static_cast<int>(nbrs.size()), 12);
      for (int ni = 0; ni < lim; ++ni) {
        const int r_other = cust_to_r1[nbrs[ni]];
        if (r_other >= 0 && !taken_r1[r_other]) ++adj_score[r_other];
      }
    }
  };
  select_r1(seed_ri);
  for (int step = 1; step < k_take; ++step) {
    int best_ri = -1;
    int best_sc = -1;
    for (int ri = 0; ri < n1; ++ri) {
      if (taken_r1[ri]) continue;
      if (adj_score[ri] > best_sc) {
        best_sc = adj_score[ri];
        best_ri = ri;
      }
    }
    if (best_ri < 0) break;
    select_r1(best_ri);
  }

  std::vector<uint8_t> used(graph_.num_nodes, 0);
  std::vector<std::vector<int>> child_routes;
  child_routes.reserve(graph_.num_vehicles);
  for (int ri = 0; ri < n1; ++ri) {
    if (!taken_r1[ri]) continue;
    const auto& rt = p1.routes[p1_nonempty[ri]];
    child_routes.push_back(rt);
    for (size_t k = 1; k + 1 < rt.size(); ++k) used[rt[k]] = 1;
  }

  // Copy surviving route skeletons from p2 (verifying valid bypass arcs!).
  std::shuffle(p2_nonempty.begin(), p2_nonempty.end(), rng);
  const int depot = graph_.single_depot;
  for (const int idx2 : p2_nonempty) {
    if (static_cast<int>(child_routes.size()) >= max_vehicles_) break;
    const auto& rt = p2.routes[idx2];
    std::vector<int> filtered;
    filtered.reserve(rt.size());
    filtered.push_back(depot);
    bool valid = true;
    for (size_t k = 1; k + 1 < rt.size(); ++k) {
      const int u = rt[k];
      if (used[u]) continue;
      if (graph_.FindArc(filtered.back(), u) == kNoArc) {
        valid = false;
        break;
      }
      filtered.push_back(u);
    }
    if (!valid || filtered.size() <= 1 ||
        graph_.FindArc(filtered.back(), depot) == kNoArc) {
      continue;
    }
    filtered.push_back(depot);
    for (size_t k = 1; k + 1 < filtered.size(); ++k) used[filtered[k]] = 1;
    child_routes.push_back(std::move(filtered));
  }

  while (static_cast<int>(child_routes.size()) < graph_.num_vehicles) {
    const int p = static_cast<int>(child_routes.size());
    child_routes.push_back({graph_.start_depots[p], graph_.end_depots[p]});
  }
  child_state->ResetRoutes(child_routes);
  fm->SyncAll();

  // Insert remaining customers greedily via O(1) FindBestInsertion!
  std::vector<int> leftovers;
  for (const int u : customers_) {
    if (!used[u]) leftovers.push_back(u);
  }
  std::shuffle(leftovers.begin(), leftovers.end(), rng);
  const int usable_paths = std::min(child_state->num_paths(), max_vehicles_);
  for (const int u : leftovers) {
    int best_p = -1;
    int best_pos = -1;
    double best_pen = kInf;
    bool tried_empty = false;
    for (int p = 0; p < usable_paths; ++p) {
      if (child_state->path_num_visits(p) == 0) {
        if (tried_empty) continue;
        tried_empty = true;
      }
      int pos = -1;
      RouteMoveEval ev;
      if (fm->FindBestInsertion(u, p, w, &pos, &ev) &&
          ev.penalized_delta < best_pen) {
        best_pen = ev.penalized_delta;
        best_p = p;
        best_pos = pos;
      }
    }
    if (best_p >= 0) {
      child_state->ClearTrial();
      PathPlan plan;
      if (child_state->BuildInsertNodePlan(u, best_p, best_pos, &plan)) {
        child_state->StagePlan(plan);
        fm->CommitStaged();
      }
    } else if (!has_optional_) {
      return false;
    }
  }
  return true;
}

bool RoutingLocalSearchEngine::TryGuidedEjectionEliminateRoute(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl) {
  // Nagata & Braysy (2009) Guided Ejection Search (GES) for VRPTW fleet
  // minimization: empty one small route into an ejection pool `ep`, keep all
  // other active routes strictly hard-feasible, and repeatedly insert from `ep`
  // via (1) direct feasible insertion, (2) bounded squeeze, or (3) minimum-
  // penalty feasible ejection of 1..3 customers + random feasible perturbation.
  FlatPathState* state = fm->state();
  std::vector<std::pair<int, int>> active_by_size;
  for (int p = 0; p < state->num_paths(); ++p) {
    const int vis = state->path_num_visits(p);
    if (vis > 0) active_by_size.push_back({vis, p});
  }
  if (static_cast<int>(active_by_size.size()) <=
      std::max(1, fm->min_vehicles())) {
    return false;
  }
  std::sort(active_by_size.begin(), active_by_size.end());
  const int pick_lim =
      std::min<int>(3, static_cast<int>(active_by_size.size()));
  const int victim_p =
      active_by_size[absl::Uniform<int>(rng, 0, pick_lim)].second;

  std::vector<int> ep;
  {
    const auto nodes = state->PathNodes(victim_p);
    ep.assign(nodes.begin() + 1, nodes.end() - 1);
  }
  std::shuffle(ep.begin(), ep.end(), rng);

  std::vector<std::vector<int>> routes(state->num_paths());
  for (int p = 0; p < state->num_paths(); ++p) {
    if (p == victim_p) {
      routes[p] = {graph_.start_depots[p], graph_.end_depots[p]};
    } else {
      const auto nodes = state->PathNodes(p);
      routes[p].assign(nodes.begin(), nodes.end());
    }
  }
  state->ResetRoutes(routes);
  fm->SyncAll();

  std::vector<int> penalty(graph_.num_nodes, 1);
  std::vector<int> cand;
  cand.reserve(graph_.num_nodes);
  std::vector<int> reduced;
  reduced.reserve(graph_.num_nodes);

  // Helper: find lowest-cost hard-feasible insertion of `u` into any active
  // route `p != victim_p`.
  auto find_feasible_insert = [&](int u, int* out_p, int* out_pos) -> bool {
    int64_t best_delta = kDimMaxInf;
    int best_p = -1;
    int best_pos = -1;
    for (int p = 0; p < state->num_paths(); ++p) {
      if (p == victim_p || state->path_num_visits(p) == 0) continue;
      const auto pnodes = state->PathNodes(p);
      const int len = static_cast<int>(pnodes.size());
      const int64_t old_cost = fm->path_cost(p);
      for (int pos = 1; pos < len; ++pos) {
        if (graph_.FindArc(pnodes[pos - 1], u) == kNoArc ||
            graph_.FindArc(u, pnodes[pos]) == kNoArc) {
          continue;
        }
        cand.clear();
        cand.insert(cand.end(), pnodes.begin(), pnodes.begin() + pos);
        cand.push_back(u);
        cand.insert(cand.end(), pnodes.begin() + pos, pnodes.end());
        int64_t new_cost = 0;
        if (!fm->IsRouteNodesFeasible(cand, &new_cost)) continue;
        const int64_t delta = new_cost - old_cost;
        if (delta < best_delta) {
          best_delta = delta;
          best_p = p;
          best_pos = pos;
        }
      }
    }
    if (best_p < 0) return false;
    *out_p = best_p;
    *out_pos = best_pos;
    return true;
  };

  // Helper: apply up to `num_moves` random hard-feasible inter-route relocate
  // or swap moves among active routes (excluding `victim_p`).
  std::vector<int> active_paths;
  auto perturb_feasible = [&](int num_moves) {
    active_paths.clear();
    for (int p = 0; p < state->num_paths(); ++p) {
      if (p != victim_p && state->path_num_visits(p) > 0) {
        active_paths.push_back(p);
      }
    }
    if (active_paths.size() < 2) return;
    int applied = 0;
    for (int trial = 0; trial < num_moves * 6 && applied < num_moves; ++trial) {
      const int p1 =
          active_paths[absl::Uniform<int>(rng, 0, active_paths.size())];
      const int p2 =
          active_paths[absl::Uniform<int>(rng, 0, active_paths.size())];
      if (p1 == p2) continue;
      const auto n1 = state->PathNodes(p1);
      const auto n2 = state->PathNodes(p2);
      const int len1 = static_cast<int>(n1.size());
      const int len2 = static_cast<int>(n2.size());
      if (len1 <= 3) continue;  // Keep route p1 non-empty.
      const int i1 = absl::Uniform<int>(rng, 1, len1 - 1);
      const int u1 = n1[i1];
      if (absl::Bernoulli(rng, 0.5)) {
        // Random feasible relocate u1 from p1 -> p2.
        if (graph_.FindArc(n1[i1 - 1], n1[i1 + 1]) == kNoArc) continue;
        reduced.assign(n1.begin(), n1.begin() + i1);
        reduced.insert(reduced.end(), n1.begin() + i1 + 1, n1.end());
        if (!fm->IsRouteNodesFeasible(reduced)) continue;
        const int ins = absl::Uniform<int>(rng, 1, len2);
        if (graph_.FindArc(n2[ins - 1], u1) == kNoArc ||
            graph_.FindArc(u1, n2[ins]) == kNoArc) {
          continue;
        }
        cand.assign(n2.begin(), n2.begin() + ins);
        cand.push_back(u1);
        cand.insert(cand.end(), n2.begin() + ins, n2.end());
        if (!fm->IsRouteNodesFeasible(cand)) continue;
        state->ClearTrial();
        PathPlan pl1, pl2;
        if (state->BuildRelocatePlan(p1, i1, 1, p2, ins - 1,
                                     /*reverse_chain=*/false, &pl1, &pl2)) {
          state->StagePlan(pl1);
          state->StagePlan(pl2);
          fm->CommitStaged();
          ++applied;
        }
      } else if (len2 >= 3) {
        // Random feasible 1-1 swap between p1 and p2.
        const int i2 = absl::Uniform<int>(rng, 1, len2 - 1);
        const int u2 = n2[i2];
        if (graph_.FindArc(n1[i1 - 1], u2) == kNoArc ||
            graph_.FindArc(u2, n1[i1 + 1]) == kNoArc ||
            graph_.FindArc(n2[i2 - 1], u1) == kNoArc ||
            graph_.FindArc(u1, n2[i2 + 1]) == kNoArc) {
          continue;
        }
        reduced.assign(n1.begin(), n1.end());
        reduced[i1] = u2;
        if (!fm->IsRouteNodesFeasible(reduced)) continue;
        cand.assign(n2.begin(), n2.end());
        cand[i2] = u1;
        if (!fm->IsRouteNodesFeasible(cand)) continue;
        state->ClearTrial();
        PathPlan pl1, pl2;
        if (state->BuildSwapPlan(p1, i1, 1, p2, i2, 1, &pl1, &pl2)) {
          state->StagePlan(pl1);
          state->StagePlan(pl2);
          fm->CommitStaged();
          ++applied;
        }
      }
    }
  };

  RoutingPenaltyWeights repair_w = w;
  repair_w.capacity =
      has_cap_ ? std::max(w.capacity * 10.0, avg_arc_cost_ * 20.0) : 0.0;
  repair_w.time_warp =
      has_tw_ ? std::max(w.time_warp * 10.0, avg_arc_cost_ * 20.0) : 0.0;
  if (fm->has_residual()) {
    repair_w.residual = std::max(w.residual * 10.0, avg_arc_cost_ * 20.0);
  }

  const int max_steps = std::max(100, 4 * static_cast<int>(customers_.size()));
  int squeeze_left = 10;
  for (int step = 0; step < max_steps && !ep.empty() && !tl->LimitReached();
       ++step) {
    const int u = ep.back();
    ep.pop_back();

    // 1) Direct feasible insertion.
    int ins_p = -1;
    int ins_pos = -1;
    if (find_feasible_insert(u, &ins_p, &ins_pos)) {
      state->ClearTrial();
      PathPlan plan;
      if (state->BuildInsertNodePlan(u, ins_p, ins_pos - 1, &plan)) {
        state->StagePlan(plan);
        fm->CommitStaged();
        continue;
      }
    }

    // 2) Squeeze: when only 1..2 customers remain in `ep` (or periodically),
    // try inserting `u` at minimum violation and repairing with VND.
    if (squeeze_left > 0 && ep.size() <= 2) {
      --squeeze_left;
      int sq_p = -1;
      int sq_pos = -1;
      double sq_pen = kInf;
      for (int p = 0; p < state->num_paths(); ++p) {
        if (p == victim_p || state->path_num_visits(p) == 0) continue;
        int pos = -1;
        RouteMoveEval ev;
        if (fm->FindBestInsertion(u, p, repair_w, &pos, &ev) &&
            ev.penalized_delta < sq_pen) {
          sq_pen = ev.penalized_delta;
          sq_p = p;
          sq_pos = pos;
        }
      }
      if (sq_p >= 0) {
        std::vector<std::vector<int>> backup(state->num_paths());
        for (int p = 0; p < state->num_paths(); ++p) {
          const auto pn = state->PathNodes(p);
          backup[p].assign(pn.begin(), pn.end());
        }
        state->ClearTrial();
        PathPlan plan;
        if (state->BuildInsertNodePlan(u, sq_p, sq_pos, &plan)) {
          state->StagePlan(plan);
          fm->CommitStaged();
          forbid_reopen_empty_routes_ = true;
          EducateRoutes(fm, repair_w, rng, tl,
                        /*allow_optional_moves=*/false);
          forbid_reopen_empty_routes_ = false;
          if (fm->IsCurrentFeasible()) {
            continue;
          }
        }
        state->ResetRoutes(backup);
        fm->SyncAll();
      }
    }

    // 3) Minimum-penalty feasible ejection of k in {1, 2, 3} customers from a
    // single active route `p` so `u` fits feasibly on `p`.
    ++penalty[u];
    int best_pen = std::numeric_limits<int>::max();
    int best_ties = 0;
    int best_p = -1;
    int best_ins_after = -1;
    absl::InlinedVector<int, 3> best_ejected;
    absl::InlinedVector<int, 3> cur_ejected;

    auto try_reduced = [&](int p, int sum_pen) {
      if (sum_pen > best_pen) return;
      const int rlen = static_cast<int>(reduced.size());
      for (int pos = 1; pos < rlen; ++pos) {
        if (graph_.FindArc(reduced[pos - 1], u) == kNoArc ||
            graph_.FindArc(u, reduced[pos]) == kNoArc) {
          continue;
        }
        cand.assign(reduced.begin(), reduced.begin() + pos);
        cand.push_back(u);
        cand.insert(cand.end(), reduced.begin() + pos, reduced.end());
        if (!fm->IsRouteNodesFeasible(cand)) continue;
        if (sum_pen < best_pen) {
          best_pen = sum_pen;
          best_ties = 1;
          best_p = p;
          best_ins_after = pos - 1;
          best_ejected = cur_ejected;
        } else if (sum_pen == best_pen) {
          ++best_ties;
          if (absl::Uniform<int>(rng, 0, best_ties) == 0) {
            best_p = p;
            best_ins_after = pos - 1;
            best_ejected = cur_ejected;
          }
        }
      }
    };

    for (int p = 0; p < state->num_paths() && !tl->LimitReached(); ++p) {
      if (p == victim_p || state->path_num_visits(p) == 0) continue;
      const auto pnodes = state->PathNodes(p);
      const int len = static_cast<int>(pnodes.size());
      // k = 1: single customer ejection.
      for (int i = 1; i < len - 1; ++i) {
        const int pen1 = penalty[pnodes[i]];
        if (pen1 > best_pen) continue;
        reduced.assign(pnodes.begin(), pnodes.begin() + i);
        reduced.insert(reduced.end(), pnodes.begin() + i + 1, pnodes.end());
        cur_ejected = {pnodes[i]};
        try_reduced(p, pen1);
      }
      // k = 2: pair ejection (skipped if a single-customer ejection with
      // penalty <= 2 was already found).
      if (best_pen > 2) {
        for (int i = 1; i < len - 1 && !tl->LimitReached(); ++i) {
          const int pen1 = penalty[pnodes[i]];
          if (pen1 >= best_pen) continue;
          for (int j = i + 1; j < len - 1; ++j) {
            const int pen2 = pen1 + penalty[pnodes[j]];
            if (pen2 > best_pen) continue;
            reduced.clear();
            for (int k = 0; k < len; ++k) {
              if (k != i && k != j) reduced.push_back(pnodes[k]);
            }
            cur_ejected = {pnodes[i], pnodes[j]};
            try_reduced(p, pen2);
          }
        }
      }
      // k = 3: contiguous triple (skipped if penalty <= 3 was already found).
      if (best_pen > 3) {
        for (int i = 1; i < len - 3; ++i) {
          const int pen3 = penalty[pnodes[i]] + penalty[pnodes[i + 1]] +
                           penalty[pnodes[i + 2]];
          if (pen3 > best_pen) continue;
          reduced.assign(pnodes.begin(), pnodes.begin() + i);
          reduced.insert(reduced.end(), pnodes.begin() + i + 3, pnodes.end());
          cur_ejected = {pnodes[i], pnodes[i + 1], pnodes[i + 2]};
          try_reduced(p, pen3);
        }
      }
    }

    if (best_p >= 0) {
      for (const int v : best_ejected) {
        state->ClearTrial();
        PathPlan pl;
        if (!state->BuildRemoveNodePlan(v, &pl)) return false;
        state->StagePlan(pl);
        fm->CommitStaged();
      }
      state->ClearTrial();
      PathPlan pl;
      if (!state->BuildInsertNodePlan(u, best_p, best_ins_after, &pl)) {
        return false;
      }
      state->StagePlan(pl);
      fm->CommitStaged();
      for (const int v : best_ejected) ep.push_back(v);
    } else {
      // No feasible ejection found: re-queue `u` at a random position.
      const int pos =
          absl::Uniform<int>(rng, 0, static_cast<int>(ep.size()) + 1);
      ep.insert(ep.begin() + pos, u);
    }

    // 4) Random feasible inter-route perturbation to open new slack.
    perturb_feasible(5);
  }

  if (!ep.empty()) return false;

  // Polish distance without reopening empty routes; keep pre-polish backup so
  // soft-penalty moves cannot discard the hard-feasible eliminated-route state.
  std::vector<std::vector<int>> pre_polish(state->num_paths());
  for (int p = 0; p < state->num_paths(); ++p) {
    const auto pn = state->PathNodes(p);
    pre_polish[p].assign(pn.begin(), pn.end());
  }
  forbid_reopen_empty_routes_ = true;
  EducateRoutes(fm, repair_w, rng, tl, /*allow_optional_moves=*/has_optional_);
  forbid_reopen_empty_routes_ = false;
  if (!fm->IsCurrentFeasible()) {
    state->ResetRoutes(pre_polish);
    fm->SyncAll();
  }
  return fm->IsCurrentFeasible();
}

bool RoutingLocalSearchEngine::TryEliminateRoute(RoutingFilterManager* fm,
                                                 const RoutingPenaltyWeights& w,
                                                 absl::BitGenRef rng,
                                                 TimeLimit* tl) {
  FlatPathState* state = fm->state();
  std::vector<std::pair<int, int>> active_by_size;
  for (int p = 0; p < state->num_paths(); ++p) {
    const int vis = state->path_num_visits(p);
    if (vis > 0) active_by_size.push_back({vis, p});
  }
  if (static_cast<int>(active_by_size.size()) <=
      std::max(1, fm->min_vehicles())) {
    return false;
  }
  std::sort(active_by_size.begin(), active_by_size.end());
  const int pick_lim =
      std::min<int>(3, static_cast<int>(active_by_size.size()));
  const int victim_p =
      active_by_size[absl::Uniform<int>(rng, 0, pick_lim)].second;

  std::vector<int> displaced;
  {
    const auto nodes = state->PathNodes(victim_p);
    displaced.assign(nodes.begin() + 1, nodes.end() - 1);
  }
  // Empty `victim_p` and reinsert its customers ONLY into other active routes!
  std::vector<std::vector<int>> routes(state->num_paths());
  for (int p = 0; p < state->num_paths(); ++p) {
    if (p == victim_p) {
      routes[p] = {graph_.start_depots[p], graph_.end_depots[p]};
    } else {
      const auto nodes = state->PathNodes(p);
      routes[p].assign(nodes.begin(), nodes.end());
    }
  }
  state->ResetRoutes(routes);
  fm->SyncAll();

  std::shuffle(displaced.begin(), displaced.end(), rng);
  RoutingPenaltyWeights soft_w = w;
  soft_w.capacity = std::max(soft_w.capacity, avg_arc_cost_ * 2.0);
  soft_w.time_warp = std::max(soft_w.time_warp, avg_arc_cost_ * 2.0);
  if (fm->has_residual()) {
    soft_w.residual = std::max(soft_w.residual, avg_arc_cost_ * 2.0);
  }
  for (const int u : displaced) {
    int best_p = -1;
    int best_pos = -1;
    double best_pen = kInf;
    for (int p = 0; p < state->num_paths(); ++p) {
      if (p == victim_p || state->path_num_visits(p) == 0) continue;
      int pos = -1;
      RouteMoveEval ev;
      if (fm->FindBestInsertion(u, p, soft_w, &pos, &ev) &&
          ev.penalized_delta < best_pen) {
        best_pen = ev.penalized_delta;
        best_p = p;
        best_pos = pos;
      }
    }
    if (best_p < 0) return false;
    state->ClearTrial();
    PathPlan plan;
    if (!state->BuildInsertNodePlan(u, best_p, best_pos, &plan)) return false;
    state->StagePlan(plan);
    fm->CommitStaged();
  }

  // Prevent `PassRelocate` from reopening an empty route while keeping all
  // active routes searchable during 10x-penalty Repair Educate!
  forbid_reopen_empty_routes_ = true;
  RoutingPenaltyWeights repair_w = soft_w;
  repair_w.capacity = has_cap_ ? std::max(repair_w.capacity * 10.0, 1e4) : 0.0;
  repair_w.time_warp = has_tw_ ? std::max(repair_w.time_warp * 10.0, 1e4) : 0.0;
  if (fm->has_residual()) {
    repair_w.residual = std::max(repair_w.residual * 10.0, 1e4);
  }
  EducateRoutes(fm, repair_w, rng, tl, /*allow_optional_moves=*/has_optional_);
  forbid_reopen_empty_routes_ = false;
  return fm->IsCurrentFeasible();
}

void RoutingLocalSearchEngine::RunHgsEngine(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const RoutingSearchCallbacks& callbacks) {
  // Allocate a single reusable FlatPathState + RoutingFilterManager across all
  // HGS generations (avoids rebuilding ResidualEvaluator & caches every gen!).
  FlatPathState st = index_.CreateEmptyPathState(0);
  RoutingFilterManager fm(index_, &st, best_incumbent_.verified_solution);

  // Seed initial HGS population with educated starts + random perturbations.
  if (feas_pop_.empty() && infeas_pop_.empty()) {
    std::vector<int> perm = customers_;
    std::shuffle(perm.begin(), perm.end(), rng);
    std::vector<std::vector<int>> split_routes;
    if (RunVidalSplitDp(index_, perm, max_vehicles_, hgs_weights_.capacity,
                        hgs_weights_.time_warp, &split_routes)) {
      while (static_cast<int>(split_routes.size()) < graph_.num_vehicles) {
        const int p = static_cast<int>(split_routes.size());
        split_routes.push_back({graph_.start_depots[p], graph_.end_depots[p]});
      }
      st.ResetRoutes(split_routes);
      fm.SyncAll();
      EducateRoutes(&fm, hgs_weights_, rng, time_limit,
                    /*allow_optional_moves=*/has_optional_);
      if (fm.IsCurrentFeasible())
        VerifyAndRecord(st, "HGS_Init", callbacks, fm.total_cost());
      InsertIntoPopulation(MakeIndividual(fm));
    }
  } else if (stats_.hgs_generations == 0 && !feas_pop_.empty()) {
    // Educate initial heuristic seed(s) immediately!
    st.ResetRoutes(feas_pop_[0].routes);
    fm.SyncAll();
    const RoutingPenaltyWeights hard_w;
    EducateRoutes(&fm, hard_w, rng, time_limit,
                  /*allow_optional_moves=*/has_optional_);
    if (fm.IsCurrentFeasible())
      VerifyAndRecord(st, "HGS_EducateInit", callbacks, fm.total_cost());
    InsertIntoPopulation(MakeIndividual(fm));
  }

  // Ensure at least 4 diverse individuals before starting crossover (mixing
  // SISR perturbations of the initial elite with random Split seeds when
  // SplitDp models all dimensions).
  int seed_tries = 0;
  while (static_cast<int>(feas_pop_.size() + infeas_pop_.size()) < 4 &&
         seed_tries < 8 && !time_limit->LimitReached()) {
    ++seed_tries;
    if (!feas_pop_.empty() && (!split_handles_tw_ || (seed_tries & 1) == 1)) {
      st.ResetRoutes(feas_pop_[0].routes);
      fm.SyncAll();
      ApplySisrPerturbation(&fm, hgs_weights_, rng, time_limit);
      EducateRoutes(&fm, hgs_weights_, rng, time_limit,
                    /*allow_optional_moves=*/has_optional_);
      if (fm.IsCurrentFeasible())
        VerifyAndRecord(st, "HGS_SeedSisr", callbacks, fm.total_cost());
      InsertIntoPopulation(MakeIndividual(fm));
      continue;
    }
    if (!split_handles_tw_) break;
    std::vector<int> perm = customers_;
    std::shuffle(perm.begin(), perm.end(), rng);
    std::vector<std::vector<int>> split_routes;
    if (!RunVidalSplitDp(index_, perm, max_vehicles_, hgs_weights_.capacity,
                         hgs_weights_.time_warp, &split_routes)) {
      continue;
    }
    while (static_cast<int>(split_routes.size()) < graph_.num_vehicles) {
      const int p = static_cast<int>(split_routes.size());
      split_routes.push_back({graph_.start_depots[p], graph_.end_depots[p]});
    }
    st.ResetRoutes(split_routes);
    fm.SyncAll();
    EducateRoutes(&fm, hgs_weights_, rng, time_limit,
                  /*allow_optional_moves=*/has_optional_);
    if (fm.IsCurrentFeasible())
      VerifyAndRecord(st, "HGS_Seed", callbacks, fm.total_cost());
    InsertIntoPopulation(MakeIndividual(fm));
  }

  if (feas_pop_.empty() && infeas_pop_.empty()) return;

  const int iter_limit =
      config_.max_iterations > 0 ? config_.max_iterations : 1000000000;
  int chunk_iters = 0;
  int no_improve = 0;

  while (chunk_iters < iter_limit && !time_limit->LimitReached()) {
    // TODO(user): calibrate DeterministicTimer specs for routing_search.
    DeterministicTimer<{.scale = 2.0e-06, .offset = 5.0e-05}> gen_timer(
        time_limit, customers_.size() + feas_pop_.size() + infeas_pop_.size());
    ++chunk_iters;
    ++stats_.iterations;
    ++stats_.hgs_generations;

    UpdateBiasedFitness(&feas_pop_);
    UpdateBiasedFitness(&infeas_pop_);

    const HgsIndividual& p1 = SelectParent(rng);
    const HgsIndividual& p2 = SelectParent(rng);
    // Mix Selective Route Exchange Crossover (SREX, preserving spatial routes)
    // with either Order Crossover + SplitDp (when SplitDp models TW) or SISR
    // ruin-and-recreate on elite parents (for kGeneralCumul VRPTW like
    // Solomon).
    bool built_child = false;
    if (!split_handles_tw_) {
      if (absl::Bernoulli(rng, 0.50)) {
        built_child = SelectiveRouteExchangeCrossover(p1, p2, hgs_weights_, rng,
                                                      &st, &fm);
      }
      if (!built_child) {
        const HgsIndividual& base =
            (!feas_pop_.empty() && absl::Bernoulli(rng, 0.70))
                ? feas_pop_[absl::Uniform<size_t>(
                      rng, 0, std::min<size_t>(feas_pop_.size(), 3))]
                : p1;
        st.ResetRoutes(base.routes);
        fm.SyncAll();
        ApplySisrPerturbation(&fm, hgs_weights_, rng, time_limit);
        built_child = true;
      }
    } else {
      const double srex_prob = (has_tw_ || max_vehicles_ >= 12) ? 0.70 : 0.50;
      if (absl::Bernoulli(rng, srex_prob)) {
        built_child = SelectiveRouteExchangeCrossover(p1, p2, hgs_weights_, rng,
                                                      &st, &fm);
      }
      if (!built_child) {
        std::vector<int> child_tour =
            OrderCrossover(p1.giant_tour, p2.giant_tour, rng);
        std::vector<std::vector<int>> split_routes;
        if (!RunVidalSplitDp(index_, child_tour, max_vehicles_,
                             hgs_weights_.capacity, hgs_weights_.time_warp,
                             &split_routes)) {
          continue;
        }
        while (static_cast<int>(split_routes.size()) < graph_.num_vehicles) {
          const int p = static_cast<int>(split_routes.size());
          split_routes.push_back(
              {graph_.start_depots[p], graph_.end_depots[p]});
        }
        st.ResetRoutes(split_routes);
        fm.SyncAll();
      }
    }
    EducateRoutes(&fm, hgs_weights_, rng, time_limit,
                  /*allow_optional_moves=*/has_optional_);

    const bool feas = fm.IsCurrentFeasible();
    ++hgs_total_window_;
    if (feas) {
      ++hgs_feas_window_;
      if (VerifyAndRecord(st, "HGS", callbacks, fm.total_cost())) {
        no_improve = 0;
      } else {
        ++no_improve;
      }
      InsertIntoPopulation(MakeIndividual(fm));
    } else {
      ++no_improve;
      InsertIntoPopulation(MakeIndividual(fm));
      // 50% chance (100% while feas_pop_ < 4) of 10x-penalty Repair Educate to
      // pull offspring into feasible subpopulation (Vidal 2022).
      if ((feas_pop_.size() < 4 || absl::Bernoulli(rng, 0.5)) &&
          !time_limit->LimitReached()) {
        RoutingPenaltyWeights repair_w = hgs_weights_;
        repair_w.capacity =
            has_cap_ ? std::max(repair_w.capacity * 10.0, avg_arc_cost_ * 5.0)
                     : 0.0;
        repair_w.time_warp =
            has_tw_ ? std::max(repair_w.time_warp * 10.0, avg_arc_cost_ * 5.0)
                    : 0.0;
        EducateRoutes(&fm, repair_w, rng, time_limit,
                      /*allow_optional_moves=*/has_optional_);
        if (fm.IsCurrentFeasible()) {
          if (VerifyAndRecord(st, "HGS_Repair", callbacks, fm.total_cost()))
            no_improve = 0;
          InsertIntoPopulation(MakeIndividual(fm));
        }
      }
    }

    // Fast ramp-up if first 10 offspring are all infeasible (tight-K CVRP).
    if (hgs_total_window_ == 10 && hgs_feas_window_ == 0) {
      if (has_cap_) {
        hgs_weights_.capacity =
            std::clamp(hgs_weights_.capacity * 2.0, 1.0, max_penalty_cap_);
      }
      if (has_tw_) {
        hgs_weights_.time_warp =
            std::clamp(hgs_weights_.time_warp * 2.0, 1.0, max_penalty_cap_);
      }
    }

    // Adaptive penalty weight adjustment every 25 generations (target ~20%
    // feasible offspring rate).
    if (hgs_total_window_ >= 25) {
      const double ratio =
          static_cast<double>(hgs_feas_window_) / hgs_total_window_;
      const double factor =
          (ratio < 0.15) ? 1.25 : ((ratio > 0.30) ? 0.85 : 1.0);
      if (has_cap_) {
        hgs_weights_.capacity =
            std::clamp(hgs_weights_.capacity * factor, 0.1, max_penalty_cap_);
      }
      if (has_tw_) {
        hgs_weights_.time_warp =
            std::clamp(hgs_weights_.time_warp * factor, 0.1, max_penalty_cap_);
      }
      hgs_feas_window_ = 0;
      hgs_total_window_ = 0;
    }

    // Periodic fleet minimization (route elimination) on VRPTW / fixed-vehicle-
    // cost models (e.g. Solomon VRPTW where -1 vehicle saves 10,000!), with
    // exponential backoff when stalled at the current fleet size.
    if (!feas_pop_.empty() && has_tw_ && !time_limit->LimitReached()) {
      int cur_fleet = 0;
      for (const auto& r : feas_pop_[0].routes) {
        if (r.size() > 2) ++cur_fleet;
      }
      if (cur_fleet != elim_stall_fleet_) {
        elim_stall_fleet_ = cur_fleet;
        elim_stall_count_ = 0;
        elim_next_gen_ = stats_.hgs_generations;
      }
      if (stats_.hgs_generations >= elim_next_gen_) {
        st.ResetRoutes(feas_pop_[0].routes);
        fm.SyncAll();
        // Alternate Guided Ejection Search (hard-feasible chains, strong on
        // tight TW) with soft-penalty route elimination (strong on wide TW).
        // Allow GES on semi-pure models whose current state has 0 residual
        // violation (e.g. Solomon VRPTW with implied-clique residuals); GES
        // still checks `fm->IsCurrentFeasible()` before returning true.
        const bool use_ges =
            index_.pickup_deliveries().empty() && !has_budget_ &&
            fm.total_residual_violation() == 0 && (elim_stall_count_ % 2 == 0);
        const bool eliminated =
            use_ges ? TryGuidedEjectionEliminateRoute(&fm, hgs_weights_, rng,
                                                      time_limit)
                    : TryEliminateRoute(&fm, hgs_weights_, rng, time_limit);
        bool improved_best = false;
        if (eliminated) {
          if (VerifyAndRecord(st, "HGS_RouteElim", callbacks,
                              fm.total_cost())) {
            no_improve = 0;
            improved_best = true;
          }
          InsertIntoPopulation(MakeIndividual(fm));
        }
        if (improved_best) {
          elim_stall_count_ = 0;
          elim_next_gen_ = stats_.hgs_generations + 2;
        } else {
          ++elim_stall_count_;
          const int backoff =
              std::min(64, 4 << std::min(4, elim_stall_count_ / 2));
          elim_next_gen_ = stats_.hgs_generations + backoff;
        }
      }
    }

    // Diversification kick on prolonged stagnation: keep top elites and inject
    // SISR-perturbed offspring.
    if (no_improve >= 150 && !feas_pop_.empty()) {
      no_improve = 0;
      st.ResetRoutes(feas_pop_[0].routes);
      fm.SyncAll();
      ApplySisrPerturbation(&fm, hgs_weights_, rng, time_limit);
      EducateRoutes(&fm, hgs_weights_, rng, time_limit,
                    /*allow_optional_moves=*/has_optional_);
      if (fm.IsCurrentFeasible()) {
        VerifyAndRecord(st, "HGS_SISR", callbacks, fm.total_cost());
      }
      InsertIntoPopulation(MakeIndividual(fm));
    }

    // Periodic external incumbent import & deterministic time flush.
    if ((chunk_iters & 15) == 0) PullSharedBounds(callbacks);
    if ((chunk_iters & 15) == 0 && callbacks.pull_external_incumbent) {
      std::vector<int64_t> ext_sol;
      int64_t ext_obj = kint64max;
      if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
          InjectExternalSolution(ext_sol, "external_sync")) {
        st = best_incumbent_.state;
        fm.ResetState(&st);
        InsertIntoPopulation(MakeIndividual(fm));
        no_improve = 0;
      }
    }
    if ((chunk_iters & 7) == 0) {
      FlushDeterministicTime(time_limit, callbacks);
    }
  }
}

// ============================================================================
// Perturbations: Double-Bridge 4-opt Kick & SISR String Removal/Reinsertion
// ============================================================================

bool RoutingLocalSearchEngine::ApplyDoubleBridgeKick(
    FlatPathState* state, absl::BitGenRef rng) const {
  if (state->num_paths() < 1) return false;
  const int p = 0;
  const int n_vis = state->path_num_visits(p);
  if (n_vis < 8) return false;

  // Pick 3 sorted cut points splitting visits [1..n_vis] into 4 non-empty
  // segments A, B, C, D and reassemble as A, D, C, B (classic 4-opt bridge!).
  std::array<int, 3> cuts;
  for (int i = 0; i < 3; ++i) cuts[i] = absl::Uniform<int>(rng, 1, n_vis);
  std::sort(cuts.begin(), cuts.end());
  if (cuts[0] == cuts[1] || cuts[1] == cuts[2]) return false;

  const auto old_nodes = state->PathNodes(p);
  std::vector<int> next_route;
  next_route.reserve(old_nodes.size());
  next_route.push_back(old_nodes[0]);
  // A: [1 .. cuts[0]]
  for (int i = 1; i <= cuts[0]; ++i) next_route.push_back(old_nodes[i]);
  // D: [cuts[2]+1 .. n_vis]
  for (int i = cuts[2] + 1; i <= n_vis; ++i) next_route.push_back(old_nodes[i]);
  // C: [cuts[1]+1 .. cuts[2]]
  for (int i = cuts[1] + 1; i <= cuts[2]; ++i)
    next_route.push_back(old_nodes[i]);
  // B: [cuts[0]+1 .. cuts[1]]
  for (int i = cuts[0] + 1; i <= cuts[1]; ++i)
    next_route.push_back(old_nodes[i]);
  next_route.push_back(old_nodes.back());

  // Verify all 4 bridge arcs exist in graph.
  for (size_t i = 0; i + 1 < next_route.size(); ++i) {
    if (graph_.FindArc(next_route[i], next_route[i + 1]) == kNoArc)
      return false;
  }
  state->ResetRoutes({next_route});
  return true;
}

bool RoutingLocalSearchEngine::ApplySisrPerturbation(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    absl::BitGenRef rng, TimeLimit* tl) {
  FlatPathState* state = fm->state();
  std::vector<int> active_custs;
  for (const int u : customers_) {
    if (state->is_active(u)) active_custs.push_back(u);
  }
  if (active_custs.size() < 4) return false;

  const int target_remove =
      std::clamp<int>(static_cast<int>(active_custs.size()) / 5, 2, 18);
  const int seed_u = active_custs[absl::Uniform<int>(
      rng, 0, static_cast<int>(active_custs.size()))];

  // Collect spatially adjacent nodes around `seed_u` to remove (SISR).
  std::vector<int> to_remove;
  to_remove.push_back(seed_u);
  for (const int v : neighbors_[seed_u]) {
    if (static_cast<int>(to_remove.size()) >= target_remove) break;
    if (state->is_active(v) && !graph_.is_depot[v]) {
      to_remove.push_back(v);
    }
  }

  // Remove selected nodes directly from FlatPathState (bypassing
  // EvaluateStaged's mandatory-visit guard so SISR ruin works on mandatory
  // TSP/CVRP/VRPTW too!).
  std::vector<int> removed;
  for (const int u : to_remove) {
    if (!state->is_active(u)) continue;
    const int p = state->node_path(u);
    // Keep at least 1 visit on single-tour circuit so anchor stays valid.
    if (state->num_paths() == 1 && state->path_num_visits(p) <= 2) break;
    state->ClearTrial();
    PathPlan plan;
    if (!state->BuildRemoveNodePlan(u, &plan)) continue;
    state->StagePlan(plan);
    fm->CommitStaged();
    removed.push_back(u);
  }
  if (removed.empty()) return false;

  // Blinking cheapest reinsertion in randomized order; for mandatory nodes,
  // guarantee reinsertion via unblinked & soft-penalty fallback so we never
  // drop a mandatory customer!
  std::shuffle(removed.begin(), removed.end(), rng);
  const int usable_paths = std::min(state->num_paths(), max_vehicles_);
  const RoutingPenaltyWeights soft_w{
      .capacity = std::max(1000.0, hgs_weights_.capacity),
      .time_warp = std::max(1000.0, hgs_weights_.time_warp),
      .budget = std::max(1000.0, hgs_weights_.budget),
      .residual = w.residual};

  for (const int u : removed) {
    if (tl->LimitReached() && graph_.is_optional[u]) break;
    auto find_best = [&](const RoutingPenaltyWeights& use_w, bool allow_blink,
                         int* out_p, int* out_pos) -> bool {
      *out_p = -1;
      *out_pos = -1;
      double best_pen = kInf;
      bool tried_empty = false;
      for (int p = 0; p < usable_paths; ++p) {
        if (state->path_num_visits(p) == 0 && graph_.single_depot >= 0) {
          if (tried_empty) continue;
          tried_empty = true;
        }
        if (allow_blink && usable_paths > 1 && absl::Bernoulli(rng, 0.05)) {
          continue;
        }
        int pos = -1;
        RouteMoveEval ev;
        if (fm->FindBestInsertion(u, p, use_w, &pos, &ev) &&
            ev.penalized_delta < best_pen) {
          best_pen = ev.penalized_delta;
          *out_p = p;
          *out_pos = pos;
        }
      }
      return *out_p >= 0;
    };

    int best_p = -1;
    int best_pos = -1;
    if (!find_best(w, /*allow_blink=*/true, &best_p, &best_pos)) {
      if (!graph_.is_optional[u]) {
        if (!find_best(w, /*allow_blink=*/false, &best_p, &best_pos)) {
          find_best(soft_w, /*allow_blink=*/false, &best_p, &best_pos);
        }
      }
    }
    if (best_p >= 0) {
      state->ClearTrial();
      PathPlan plan;
      if (state->BuildInsertNodePlan(u, best_p, best_pos, &plan)) {
        state->StagePlan(plan);
        fm->CommitStaged();
      }
    }
  }
  return true;
}

bool RoutingLocalSearchEngine::ApplyGlsGuidedPass(
    RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
    std::vector<int>* arc_penalties, double lambda, TimeLimit* tl) {
  FlatPathState* state = fm->state();
  if (state->num_paths() < 1) return false;
  const int p = 0;
  const auto nodes = state->PathNodes(p);
  const int len = static_cast<int>(nodes.size());
  if (len < 5) return false;

  // Pick the active arc maximizing GLS utility `cost(a) / (1 + pen[a])`
  // (Voudouris & Tsang 1999) and penalize it.
  int best_arc = -1;
  double best_util = -1.0;
  for (int i = 0; i + 1 < len; ++i) {
    const int a = graph_.FindArc(nodes[i], nodes[i + 1]);
    if (a == kNoArc) continue;
    const double util =
        static_cast<double>(graph_.arcs[a].cost) / (1.0 + (*arc_penalties)[a]);
    if (util > best_util) {
      best_util = util;
      best_arc = a;
    }
  }
  if (best_arc < 0) return false;
  ++(*arc_penalties)[best_arc];
  ++stats_.gls_penalties;

  // Run fast guided 2-opt around penalized arcs to force escape from the
  // current local basin (using exact `EvaluateStaged` cost delta so ATSP
  // reversed segments are accounted for accurately).
  auto arc_pen = [&](int u, int v) -> double {
    const int a = graph_.FindArc(u, v);
    if (a == kNoArc) return kInf;
    return lambda * static_cast<double>((*arc_penalties)[a]);
  };
  bool moved = false;
  for (int pass = 0; pass < 3 && !tl->LimitReached(); ++pass) {
    bool pass_moved = false;
    const auto cur = state->PathNodes(p);
    const int cur_len = static_cast<int>(cur.size());
    for (int i = 0; i + 3 < cur_len; ++i) {
      const int u = cur[i];
      const int u_next = cur[i + 1];
      const int a_out = graph_.FindArc(u, u_next);
      if (a_out == kNoArc || (*arc_penalties)[a_out] == 0) continue;
      for (const int v : neighbors_[u]) {
        if (!state->is_active(v) || state->node_path(v) != p) continue;
        const int j = state->node_pos(v);
        if (j <= i + 1 || j >= cur_len - 1) continue;
        const int v_next = cur[j + 1];
        const double pen_delta = (arc_pen(u, v) + arc_pen(u_next, v_next)) -
                                 (arc_pen(u, u_next) + arc_pen(v, v_next));
        if (pen_delta >= 0.0) continue;
        state->ClearTrial();
        PathPlan plan;
        if (!state->BuildTwoOptPlan(p, i + 1, j, &plan)) continue;
        state->StagePlan(plan);
        ++stats_.moves_evaluated;
        RouteMoveEval ev;
        if (fm->EvaluateStaged(w, kInf, &ev) && ev.hard_feasible &&
            static_cast<double>(ev.cost_delta) + pen_delta < -1e-6) {
          fm->CommitStaged();
          ++stats_.moves_accepted;
          moved = pass_moved = true;
          break;
        }
        fm->RevertStaged();
      }
      if (pass_moved) break;
    }
    if (!pass_moved) break;
  }
  return moved;
}

// ============================================================================
// Engine R2: Single-Tour TSP / ATSP / TSPTW ILS + Binary GLS(3) + 3-opt + SISR
// ============================================================================

void RoutingLocalSearchEngine::RunTspIlsGlsEngine(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const RoutingSearchCallbacks& callbacks) {
  const RoutingPenaltyWeights hard_w;
  const bool has_any_tw = has_tw_ || !index_.dimensions().empty();

  // If no hard-feasible initial tour was found (e.g., tight TSPTW), build a
  // valid-arc tour via soft-TW cheapest insertion so ILS can repair time warp
  // to 0 using O(1) TimeWarpSummary RVND + SISR!
  if (!work_state_initialized_ && graph_.num_vehicles == 1 && !has_optional_ &&
      !customers_.empty() && has_any_tw) {
    RoutingPenaltyWeights soft_init;
    soft_init.time_warp = std::max(100.0, avg_arc_cost_ * 10.0);
    soft_init.capacity = std::max(100.0, avg_arc_cost_ * 10.0);
    soft_init.residual = std::max(100.0, avg_arc_cost_ * 10.0);

    const int depot = graph_.start_depots[0];
    const ArcDimensionPrimitive* primary_dim = nullptr;
    for (const ArcDimensionPrimitive& dim : index_.dimensions()) {
      if (dim.graph_index == 0 &&
          (dim.kind == ArcDimensionPrimitive::Kind::kTimeWindow ||
           dim.kind == ArcDimensionPrimitive::Kind::kGeneralCumul)) {
        primary_dim = &dim;
        break;
      }
    }

    int64_t best_excess = kint64max;
    for (int trial_idx = 0; trial_idx < 12 && !time_limit->LimitReached();
         ++trial_idx) {
      std::vector<int> order = customers_;
      if (primary_dim != nullptr && trial_idx < 4) {
        std::sort(order.begin(), order.end(), [&](int a, int b) {
          const int64_t ka =
              (trial_idx == 0)
                  ? primary_dim->node_min[a]
                  : ((trial_idx == 1)
                         ? primary_dim->node_max[a]
                         : ((trial_idx == 2) ? (primary_dim->node_min[a] +
                                                primary_dim->node_max[a])
                                             : (primary_dim->node_max[a] -
                                                primary_dim->node_min[a])));
          const int64_t kb =
              (trial_idx == 0)
                  ? primary_dim->node_min[b]
                  : ((trial_idx == 1)
                         ? primary_dim->node_max[b]
                         : ((trial_idx == 2) ? (primary_dim->node_min[b] +
                                                primary_dim->node_max[b])
                                             : (primary_dim->node_max[b] -
                                                primary_dim->node_min[b])));
          return ka != kb ? ka < kb : a < b;
        });
      } else {
        std::shuffle(order.begin(), order.end(), rng);
      }

      // Seed tour with 1 customer having valid depot->c->depot arcs (or any
      // valid 2-customer cycle if direct depot->c->depot is pruned).
      FlatPathState cand = index_.CreateEmptyPathState(0);
      std::vector<int> remaining;
      bool seeded = false;
      for (size_t i = 0; i < order.size(); ++i) {
        const int u = order[i];
        if (!seeded && graph_.FindArc(depot, u) != kNoArc &&
            graph_.FindArc(u, depot) != kNoArc) {
          cand.ResetRoutes({{depot, u, depot}});
          seeded = true;
        } else {
          remaining.push_back(u);
        }
      }
      if (!seeded) {
        // Find any depot -> u -> v -> depot 2-node seed.
        for (size_t i = 0; i < order.size() && !seeded; ++i) {
          const int u = order[i];
          if (graph_.FindArc(depot, u) == kNoArc) continue;
          for (size_t j = 0; j < order.size() && !seeded; ++j) {
            if (i == j) continue;
            const int v = order[j];
            if (graph_.FindArc(u, v) != kNoArc &&
                graph_.FindArc(v, depot) != kNoArc) {
              cand.ResetRoutes({{depot, u, v, depot}});
              remaining.clear();
              for (size_t k = 0; k < order.size(); ++k) {
                if (k != i && k != j) remaining.push_back(order[k]);
              }
              seeded = true;
            }
          }
        }
      }
      if (!seeded) continue;

      RoutingFilterManager cfm(index_, &cand,
                               best_incumbent_.verified_solution);
      bool all_inserted = true;
      // Multi-pass greedy insertion (handles sparse pruned graphs where
      // inserting u unlocks arcs needed for v!).
      while (!remaining.empty()) {
        bool progress = false;
        std::vector<int> next_rem;
        for (const int u : remaining) {
          int best_pos = -1;
          RouteMoveEval best_ev;
          if (cfm.FindBestInsertion(u, 0, soft_init, &best_pos, &best_ev)) {
            cand.ClearTrial();
            PathPlan plan;
            if (cand.BuildInsertNodePlan(u, 0, best_pos, &plan)) {
              cand.StagePlan(plan);
              cfm.CommitStaged();
              progress = true;
              continue;
            }
          }
          next_rem.push_back(u);
        }
        remaining = std::move(next_rem);
        if (!progress) {
          all_inserted = false;
          break;
        }
      }
      if (!all_inserted) continue;

      EducateRoutes(&cfm, soft_init, rng, time_limit);
      const int64_t excess = cfm.total_tw_excess() + cfm.total_cap_excess() +
                             cfm.total_residual_violation();
      if (cfm.IsCurrentFeasible() &&
          VerifyAndRecord(cand, "TSPTW_SoftRepair", callbacks,
                          cfm.total_cost())) {
        work_state_ = cand;
        work_state_initialized_ = true;
        break;
      }
      if (excess < best_excess) {
        best_excess = excess;
        work_state_ = cand;
        work_state_initialized_ = true;
      }
    }
  }

  if (!work_state_initialized_) return;

  RoutingPenaltyWeights soft_w;
  soft_w.time_warp = std::max(50.0, avg_arc_cost_ * 5.0);
  soft_w.capacity = std::max(50.0, avg_arc_cost_ * 5.0);
  soft_w.residual = std::max(50.0, avg_arc_cost_ * 5.0);

  RoutingFilterManager fm(index_, &work_state_,
                          best_incumbent_.verified_solution);
  EducateRoutes(&fm, has_incumbent_ ? hard_w : soft_w, rng, time_limit);
  if (fm.IsCurrentFeasible())
    VerifyAndRecord(work_state_, "TSP_RVND", callbacks, fm.total_cost());

  // Reusable trial state & filter manager (avoids rebuilding
  // ResidualEvaluator).
  FlatPathState cur_state =
      has_incumbent_ ? best_incumbent_.state : work_state_;
  FlatPathState trial = cur_state;
  RoutingFilterManager tfm(index_, &trial, best_incumbent_.verified_solution);
  int64_t cur_ex = tfm.total_tw_excess() + tfm.total_cap_excess() +
                   tfm.total_residual_violation();
  std::vector<int> arc_penalties(graph_.arcs.size(), 0);
  const double gls_lambda =
      config_.gls_lambda_scale *
      std::max(1.0, static_cast<double>(std::abs(fm.total_cost())) /
                        std::max<size_t>(1, customers_.size()));

  const int iter_limit =
      config_.max_iterations > 0 ? config_.max_iterations : 1000000000;
  int chunk_iters = 0;
  int stagnate = 0;

  while (chunk_iters < iter_limit && !time_limit->LimitReached()) {
    // TODO(user): calibrate DeterministicTimer specs for routing_search.
    DeterministicTimer<{.scale = 2.0e-06, .offset = 5.0e-05}> iter_timer(
        time_limit, customers_.size());
    ++chunk_iters;
    ++stats_.iterations;

    if ((chunk_iters & 15) == 0) PullSharedBounds(callbacks);
    if ((chunk_iters & 15) == 0 && callbacks.pull_external_incumbent) {
      std::vector<int64_t> ext_sol;
      int64_t ext_obj = kint64max;
      if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
          InjectExternalSolution(ext_sol, "external_sync")) {
        cur_state = best_incumbent_.state;
        stagnate = 0;
      }
    }

    const bool use_soft_tw =
        has_any_tw &&
        (!has_incumbent_ || (stagnate >= 3 && (stagnate % 2 == 1)));
    const RoutingPenaltyWeights& iter_w = use_soft_tw ? soft_w : hard_w;
    const bool use_gls = (stagnate >= 8 && (stagnate % 2 == 0) &&
                          graph_.num_vehicles == 1 && !has_tw_);
    if (use_gls && (stagnate % 8 == 0) && has_incumbent_) {
      cur_state = best_incumbent_.state;
    }
    trial = (use_gls || !has_incumbent_) ? cur_state : best_incumbent_.state;
    tfm.ResetState(&trial);

    bool kicked = false;
    if (use_gls) {
      kicked = ApplyGlsGuidedPass(&tfm, hard_w, &arc_penalties, gls_lambda,
                                  time_limit);
    }
    if (!kicked && graph_.num_vehicles == 1 && !has_tw_ &&
        absl::Bernoulli(rng, 0.65)) {
      kicked = ApplyDoubleBridgeKick(&trial, rng);
      if (kicked) tfm.SyncAll();
    }
    if (!kicked) {
      kicked = ApplySisrPerturbation(&tfm, iter_w, rng, time_limit);
    }
    if (!kicked) {
      if (use_soft_tw) {
        soft_w.time_warp = std::min(soft_w.time_warp * 1.5, 1e6);
        continue;
      }
      break;
    }

    EducateRoutes(&tfm, iter_w, rng, time_limit);
    if (use_soft_tw && !tfm.IsCurrentFeasible()) {
      RoutingPenaltyWeights repair_w = soft_w;
      repair_w.time_warp = std::min(repair_w.time_warp * 20.0, 1e7);
      repair_w.capacity = std::min(repair_w.capacity * 20.0, 1e7);
      EducateRoutes(&tfm, repair_w, rng, time_limit);
    }
    if (tfm.IsCurrentFeasible()) {
      if (use_gls) cur_state = trial;
      if (VerifyAndRecord(trial, "TSP_ILS_GLS", callbacks, tfm.total_cost())) {
        work_state_ = trial;
        cur_state = trial;
        stagnate = 0;
      } else {
        ++stagnate;
      }
    } else {
      if (!has_incumbent_) {
        const int64_t new_ex = tfm.total_tw_excess() + tfm.total_cap_excess() +
                               tfm.total_residual_violation();
        if (new_ex < cur_ex ||
            (new_ex == cur_ex && absl::Bernoulli(rng, 0.3))) {
          cur_state = trial;
          cur_ex = new_ex;
        }
        soft_w.time_warp = std::clamp(soft_w.time_warp * 1.15, 10.0, 1e6);
      }
      ++stagnate;
    }

    if ((chunk_iters & 7) == 0) {
      FlushDeterministicTime(time_limit, callbacks);
    }
  }
}

// ============================================================================
// Engine R3: Optional / Budget Orienteering ILS-SISR (`fzn_mario`, `solomon`)
// ============================================================================

void RoutingLocalSearchEngine::RunOptionalBudgetEngine(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const RoutingSearchCallbacks& callbacks) {
  if (!work_state_initialized_) return;
  const RoutingPenaltyWeights hard_w;

  RoutingFilterManager fm(index_, &work_state_,
                          best_incumbent_.verified_solution);
  EducateRoutes(&fm, hard_w, rng, time_limit, /*allow_optional_moves=*/true,
                /*allow_budget_compaction=*/has_budget_);
  if (fm.IsCurrentFeasible()) {
    VerifyAndRecord(work_state_, "OptBudget_RVND", callbacks, fm.total_cost());
  }

  FlatPathState trial = has_incumbent_ ? best_incumbent_.state : work_state_;
  RoutingFilterManager tfm(index_, &trial, best_incumbent_.verified_solution);

  const int iter_limit =
      config_.max_iterations > 0 ? config_.max_iterations : 1000000000;
  int chunk_iters = 0;

  while (chunk_iters < iter_limit && !time_limit->LimitReached()) {
    // TODO(user): calibrate DeterministicTimer specs for routing_search.
    DeterministicTimer<{.scale = 2.0e-06, .offset = 5.0e-05}> iter_timer(
        time_limit, customers_.size());
    ++chunk_iters;
    ++stats_.iterations;

    trial = has_incumbent_ ? best_incumbent_.state : work_state_;
    tfm.ResetState(&trial);
    ApplySisrPerturbation(&tfm, hard_w, rng, time_limit);
    EducateRoutes(&tfm, hard_w, rng, time_limit, /*allow_optional_moves=*/true,
                  /*allow_budget_compaction=*/has_budget_);
    if (tfm.IsCurrentFeasible()) {
      if (VerifyAndRecord(trial, "OptBudget_ILS", callbacks,
                          tfm.total_cost())) {
        work_state_ = trial;
      }
    }

    if ((chunk_iters & 7) == 0) {
      FlushDeterministicTime(time_limit, callbacks);
    }
  }
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
