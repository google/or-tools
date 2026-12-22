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

#ifndef ORTOOLS_SAT_LS_ROUTING_SEARCH_H_
#define ORTOOLS_SAT_LS_ROUTING_SEARCH_H_

#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_filters.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

// A verified routing incumbent solution (always passes `SolutionIsFeasible`).
struct RoutingIncumbent {
  int64_t inner_objective = std::numeric_limits<int64_t>::max();
  int64_t iterations = 0;
  std::string source;
  FlatPathState state;
  std::vector<int64_t> verified_solution;
};

struct RoutingSearchCallbacks {
  // Called every time a strictly improving verified incumbent is found.
  std::function<void(const RoutingIncumbent&)> on_solution;
  // Optional periodic deterministic-time flush (for CP-SAT synchronization).
  std::function<void(double)> on_dtime_flush;
  // Optional periodic pull of an improving solution found by sibling CP-SAT
  // workers (returns true if `*out_sol` was populated with a strictly better
  // objective `*out_obj`).
  std::function<bool(std::vector<int64_t>*, int64_t*)> pull_external_incumbent;
  // Optional pull of level-zero variable bounds shared by sibling workers
  // (valid only for strictly improving solutions; used to prune granular
  // neighbor lists, never as hard constraints).
  std::function<bool(std::vector<int>*, std::vector<int64_t>*,
                     std::vector<int64_t>*)>
      pull_shared_bounds;
};

struct RoutingSearchConfig {
  int max_iterations = 0;  // 0 = unlimited until time_limit.
  int hgs_min_pop = 16;    // Minimum HGS subpopulation size.
  int hgs_max_pop = 32;    // Survivor selection trigger size.
  int hgs_nb_close = 3;    // Closest neighbors for broken-pairs diversity.
  int granular_k = 30;     // Granular neighbor list size cap.
  double gls_lambda_scale = 0.15;  // Binary GLS penalty weight scale.
  bool enable_swap_star = true;    // Vidal O(1) SWAP* inter-route operator.
};

struct RoutingSearchStats {
  std::string engine_name;
  int64_t iterations = 0;
  int64_t moves_evaluated = 0;
  int64_t moves_accepted = 0;
  int64_t improvements = 0;
  int64_t skipped_verifications = 0;
  // Written solutions accepted / rejected by `SolutionIsFeasible`.
  int64_t verified_solutions = 0;
  int64_t rejected_unverified = 0;
  int64_t hgs_generations = 0;
  int64_t gls_penalties = 0;
};

// SOTA constraint-up Routing Local Search Engine over `RoutingIndex` +
// `FlatPathState` + `RoutingFilterManager`:
//   - Engine R1 (Multi-vehicle CVRP / VRPTW): Vidal HGS-CVRP/VRPTW with
//     Feasible + Infeasible subpopulations, Biased Fitness (broken-pairs
//     diversity), adaptive capacity/TW penalty weights, Order Crossover (OX) +
//     exact `RunVidalSplitDp`, granular RVND (`Relocate`, `Or-opt(2,3)`,
//     `Swap(1,1)`, `Swap(2,1)`, `Swap(2,2)`, `2-opt`, `2-opt*`, O(1) `SWAP*`),
//     and 10x-penalty Repair Educate.
//   - Engine R2 (Single-tour TSP / ATSP / TSPTW): Granular RVND (`2-opt`,
//     `Or-opt(1..3)`, `Swap(1,1)`) + Binary GLS(3) + Double-Bridge 4-opt kicks
//     + SISR string removal/reinsertion.
//   - Engine R3 (Optional / Budget Orienteering, e.g. `fzn_mario`): Granular
//     RVND with `MakeActive`, `SwapActive`, lexicographic budget-compacting
//     `2-opt`/`Or-opt`, and SISR ruin-and-recreate.
//
// Every single incumbent emitted is verified with `sat::SolutionIsFeasible`.
class RoutingLocalSearchEngine {
 public:
  explicit RoutingLocalSearchEngine(
      const RoutingIndex& index,
      RoutingSearchConfig config = RoutingSearchConfig());

  // Runs t = 0 first-solution heuristics if not yet initialized, then executes
  // adaptive routing local search until `time_limit` or
  // `config_.max_iterations`.
  void RunSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                 const RoutingSearchCallbacks& callbacks = {});

  // Runs only the t = 0 constructive portfolio to seed the incumbent / HGS
  // pool.
  bool RunInitialHeuristics(absl::BitGenRef rng, TimeLimit* time_limit,
                            const RoutingSearchCallbacks& callbacks = {});

  // Injects a verified external solution (e.g. from CP-SAT's
  // SharedResponseManager) into the engine's incumbent and elite/HGS
  // population.
  bool InjectExternalSolution(const std::vector<int64_t>& sol,
                              const std::string& source = "external");

  bool has_incumbent() const { return has_incumbent_; }
  const RoutingIncumbent& best_incumbent() const { return best_incumbent_; }
  const RoutingSearchStats& stats() const { return stats_; }
  const RoutingIndex& index() const { return index_; }

  // Public granular RVND educate pass (exposed for unit testing & benchmarks).
  void EducateRoutes(RoutingFilterManager* fm,
                     const RoutingPenaltyWeights& weights, absl::BitGenRef rng,
                     TimeLimit* time_limit, bool allow_optional_moves = false,
                     bool allow_budget_compaction = false);

 private:
  struct HgsIndividual {
    std::vector<int> giant_tour;
    std::vector<std::vector<int>> routes;
    int64_t cost = 0;
    int64_t cap_excess = 0;
    int64_t tw_excess = 0;
    bool feasible = false;
    double biased_fitness = 0.0;
    // Outgoing successor per customer (for O(N) broken-pairs diversity).
    std::vector<int> succ;
  };

  // Writes, checks and records `state` if it improves the incumbent.
  // `believed_cost` is the filter cost of `state` (if known), used to skip
  // non-improving candidates once it has proven exact on this model.
  bool VerifyAndRecord(const FlatPathState& state, const std::string& source,
                       const RoutingSearchCallbacks& callbacks,
                       std::optional<int64_t> believed_cost);

  void RunHgsEngine(absl::BitGenRef rng, TimeLimit* time_limit,
                    const RoutingSearchCallbacks& callbacks);
  void RunTspIlsGlsEngine(absl::BitGenRef rng, TimeLimit* time_limit,
                          const RoutingSearchCallbacks& callbacks);
  void RunOptionalBudgetEngine(absl::BitGenRef rng, TimeLimit* time_limit,
                               const RoutingSearchCallbacks& callbacks);

  // HGS helpers.
  HgsIndividual MakeIndividual(const RoutingFilterManager& fm) const;
  void InsertIntoPopulation(HgsIndividual ind);
  void UpdateBiasedFitness(std::vector<HgsIndividual>* pop) const;
  void TrimPopulation(std::vector<HgsIndividual>* pop);
  const HgsIndividual& SelectParent(absl::BitGenRef rng) const;
  std::vector<int> OrderCrossover(const std::vector<int>& p1,
                                  const std::vector<int>& p2,
                                  absl::BitGenRef rng) const;
  bool SelectiveRouteExchangeCrossover(const HgsIndividual& p1,
                                       const HgsIndividual& p2,
                                       const RoutingPenaltyWeights& w,
                                       absl::BitGenRef rng,
                                       FlatPathState* child_state,
                                       RoutingFilterManager* fm) const;
  bool TryEliminateRoute(RoutingFilterManager* fm,
                         const RoutingPenaltyWeights& w, absl::BitGenRef rng,
                         TimeLimit* tl);
  bool TryGuidedEjectionEliminateRoute(RoutingFilterManager* fm,
                                       const RoutingPenaltyWeights& w,
                                       absl::BitGenRef rng, TimeLimit* tl);

  // Individual RVND neighborhood passes (return true if any move committed).
  // `tested_epoch` records each path's `path_epoch` at the start of the
  // previous round so untouched routes/pairs are skipped losslessly!
  bool PassRelocateAndOrOpt(RoutingFilterManager* fm,
                            const RoutingPenaltyWeights& w, absl::BitGenRef rng,
                            TimeLimit* tl, int max_chain_len,
                            absl::Span<const uint64_t> tested_epoch);
  bool PassSwap(RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
                absl::BitGenRef rng, TimeLimit* tl,
                absl::Span<const uint64_t> tested_epoch);
  bool PassTwoOpt(RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
                  TimeLimit* tl, bool allow_budget_compaction,
                  absl::Span<const uint64_t> tested_epoch);
  bool PassThreeOpt(RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
                    TimeLimit* tl);
  bool PassTwoOptStar(RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
                      absl::BitGenRef rng, TimeLimit* tl,
                      absl::Span<const uint64_t> tested_epoch);
  bool PassSwapStar(RoutingFilterManager* fm, const RoutingPenaltyWeights& w,
                    absl::BitGenRef rng, TimeLimit* tl,
                    absl::Span<const uint64_t> tested_epoch);
  bool PassOptionalPrizeMoves(RoutingFilterManager* fm,
                              const RoutingPenaltyWeights& w,
                              absl::BitGenRef rng, TimeLimit* tl);

  // Perturbations & Binary GLS(3) escape.
  bool ApplyDoubleBridgeKick(FlatPathState* state, absl::BitGenRef rng) const;
  bool ApplyGlsGuidedPass(RoutingFilterManager* fm,
                          const RoutingPenaltyWeights& w,
                          std::vector<int>* arc_penalties, double lambda,
                          TimeLimit* tl);
  bool ApplySisrPerturbation(RoutingFilterManager* fm,
                             const RoutingPenaltyWeights& w,
                             absl::BitGenRef rng, TimeLimit* tl);

  const RoutingIndex& index_;
  const RouteGraphPrimitive& graph_;
  RoutingSearchConfig config_;
  RoutingSearchStats stats_;

  // Granular neighbor lists (initialized from `graph_.neighbors`), pruned of
  // node pairs whose connecting arcs are banned by shared bounds.
  std::vector<std::vector<int>> neighbors_;
  std::vector<uint8_t> arc_banned_;
  absl::flat_hash_map<int, std::vector<int>> lit_var_to_arcs_;
  int64_t num_banned_arcs_ = 0;
  void PullSharedBounds(const RoutingSearchCallbacks& callbacks);
  void FlushDeterministicTime(TimeLimit* time_limit,
                              const RoutingSearchCallbacks& callbacks);

 public:
  // Applies level-zero shared bounds: arcs whose literal is fixed to false
  // cannot appear in any strictly improving solution, so node pairs connected
  // only by banned arcs are removed from the granular neighbor lists. Returns
  // the number of newly banned arcs.
  int ApplySharedBounds(absl::Span<const int> vars,
                        absl::Span<const int64_t> lbs,
                        absl::Span<const int64_t> ubs);
  int64_t num_banned_arcs() const { return num_banned_arcs_; }
  const std::vector<std::vector<int>>& neighbors() const { return neighbors_; }

 private:
  bool heuristics_done_ = false;
  // Filter-cost trust (see `VerifyAndRecord()`): trusted after
  // `kMinBelievedCostMatches` consecutive matches with a verified objective,
  // never again after a mismatch. Skipped candidates are still verified at
  // geometrically spaced counts (`next_skip_sample_`) to keep checking.
  static constexpr int kMinBelievedCostMatches = 2;
  int believed_cost_matches_ = 0;
  bool believed_cost_mismatch_ = false;
  int64_t num_skips_ = 0;
  int64_t next_skip_sample_ = 1;
  bool has_incumbent_ = false;
  RoutingIncumbent best_incumbent_;

  // Persistent HGS state across multi-chunk calls.
  std::vector<HgsIndividual> feas_pop_;
  std::vector<HgsIndividual> infeas_pop_;
  RoutingPenaltyWeights hgs_weights_;
  int hgs_feas_window_ = 0;
  int hgs_total_window_ = 0;
  int elim_stall_fleet_ = -1;
  int elim_stall_count_ = 0;
  int64_t elim_next_gen_ = 2;

  // Persistent working state for ILS / Optional engines.
  FlatPathState work_state_;
  bool work_state_initialized_ = false;
  int max_vehicles_ = 1;
  bool has_optional_ = false;
  bool has_budget_ = false;
  bool has_cap_ = false;
  bool has_tw_ = false;
  bool split_handles_tw_ = true;
  bool forbid_reopen_empty_routes_ = false;
  std::vector<int> customers_;
  double avg_arc_cost_ = 100.0;
  double max_penalty_cap_ = 1e8;

  int64_t last_flushed_evals_ = 0;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_ROUTING_SEARCH_H_
