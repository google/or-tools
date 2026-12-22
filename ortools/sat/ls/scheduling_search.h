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

#ifndef ORTOOLS_SAT_LS_SCHEDULING_SEARCH_H_
#define ORTOOLS_SAT_LS_SCHEDULING_SEARCH_H_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/scheduling_heuristics.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

// Verified scheduling incumbent emitted by `SchedulingLocalSearchEngine`.
// `verified_solution` is GUARANTEED to have passed
// `sat::SolutionIsFeasible(index.model(), verified_solution)`.
struct SchedulingIncumbent {
  std::vector<int64_t> task_starts;
  std::vector<int> task_modes;
  std::vector<uint8_t> task_active;
  std::vector<int64_t> verified_solution;
  int64_t inner_objective = kint64max;
  int64_t makespan = kint64max;
  int64_t iterations = 0;
  std::string source;
};

// Runtime statistics for logging, benchmarking, and Web UI trace streaming.
struct SchedulingSearchStats {
  std::string engine_name;
  int64_t iterations = 0;
  int64_t moves_evaluated = 0;
  int64_t moves_accepted = 0;
  int64_t improvements = 0;
  int64_t restarts_or_kicks = 0;
  int64_t path_relinks = 0;
  int64_t verified_solutions = 0;
  int64_t rejected_unverified = 0;
  int64_t best_inner_objective = kint64max;
};

// Options controlling scheduling local search execution.
struct SchedulingSearchOptions {
  // Maximum LS iterations (0 = run until `time_limit` is reached).
  int64_t max_iterations = 0;
  // Interval (in iterations) for calling `pull_external_incumbent` and
  // `on_progress` callbacks.
  int64_t sync_interval = 256;
  // Maximum elite solutions stored for Path Relinking / Memetic crossover.
  int max_elite_pool = 12;
  // Memetic population size for cumulative RCPSP / MRCPSP search.
  int memetic_population_size = 24;
  // Maximum N8 external leap radius outside critical blocks.
  int n8_leap_radius = 6;
  // Top-K pre-ranked candidates verified exactly on WT-JSSP.
  int wt_verify_top_k = 32;
  // Number of initial heuristic solutions to request at startup.
  int max_init_solutions = 8;
  // Time fraction (of remaining budget, capped at `max_init_seconds`) devoted
  // to initial first-solution heuristics.
  double max_init_seconds = 1.5;
  // When true (CP-SAT `interleave_search`), avoids wall-clock sub-limits so
  // chunked runs depend strictly on deterministic time and iteration budgets.
  bool deterministic_mode = false;
};

// Optional callbacks connecting `SchedulingLocalSearchEngine` to CP-SAT's
// `SharedResponseManager` / `SharedBoundsManager` or the Web UI SSE streamer.
struct SchedulingSearchCallbacks {
  // Invoked immediately whenever a strictly improving, `SolutionIsFeasible`-
  // verified solution is discovered (from heuristics OR local search).
  std::function<void(const SchedulingIncumbent&)> on_solution;

  // Optional periodic progress callback for UI trace / logging.
  std::function<void(const SchedulingSearchStats&)> on_progress;

  // Optional external-incumbent pull hook (e.g., from CP-SAT's shared response
  // pool). Returns true if a newer/better solution was written into
  // `out_solution` and `out_inner_obj`.
  std::function<bool(std::vector<int64_t>* out_solution,
                     int64_t* out_inner_obj)>
      pull_external_incumbent;

  // Optional pull of level-zero variable bounds shared by sibling CP-SAT
  // workers since the last call. These bounds are only valid for solutions
  // strictly better than the current best, so the engine uses them solely to
  // prune goal-directed choices (never as hard DAG constraints). Returns true
  // if at least one bound was written.
  std::function<bool(std::vector<int>* vars, std::vector<int64_t>* lbs,
                     std::vector<int64_t>* ubs)>
      pull_shared_bounds;
};

// Constraint-up Adaptive Scheduling Local Search Engine.
//
// Operates directly on `SchedulingIndex` (built from presolved `CpModelProto`
// constraints without any `SchedulingModel` / `SchedulingRelaxation` layer)
// and dispatches automatically to the sharpest SOTA meta-heuristic matching
// the model's constraint structure:
//   - Engine A (Disjunctive Tabu + GLS + Path Relinking + N5/N6/N7/N8 + O(n_m)
//     Mastrolilli-Gambardella NA + SDST Setup-Guided Relocate + multi-slot
//     OpenShop + Kuhpfahl-Bierwirth Phase-Adaptive WT-JSSP)
//   - Engine B (Memetic RCPSP / MRCPSP + Hartmann 2-Point Crossover + Unified
//     NoOverlap+Cumulative Serial SGS + Double Justification FBI + NR-Safe
//     ModeFlip/ModeExchange + Capacity-Reduction + Earliness-Tardiness Shift)
//   - Engine C (Max-Lag Iterative Makespan-Tightening + Partial-Unscheduling
//     Franck-Neumann-Schwindt LNS)
//   - Semi-Pure Augmented Lagrangian `ResidualEvaluator` over R when R != {}.
//
// EVERY emitted solution passes `index.WriteSolution()` and strict
// `sat::SolutionIsFeasible(index.model(), sol)`.
class SchedulingLocalSearchEngine {
 public:
  explicit SchedulingLocalSearchEngine(const SchedulingIndex& index,
                                       SchedulingSearchOptions options = {});
  ~SchedulingLocalSearchEngine();

  // Runs the first-solution heuristic portfolio at `t = 0`, records the best
  // verified incumbent, seeds the elite pool, and invokes `on_solution`.
  // Returns true if at least one verified feasible solution was found.
  bool InitializeFromHeuristics(
      absl::BitGenRef rng, TimeLimit* time_limit,
      const SchedulingSearchCallbacks& callbacks = {});

  // Imports an external verified CP-SAT solution (e.g., from another worker),
  // extracting its scheduling state into the elite pool / current incumbent.
  // Returns true if it improved `best_incumbent_`.
  bool ImportSolution(absl::Span<const int64_t> full_solution,
                      const std::string& source = "external");

  // Runs the adaptive local search loop until `time_limit` or
  // `options_.max_iterations` is reached. If no initial solution exists yet,
  // automatically runs `InitializeFromHeuristics()` first.
  void RunSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                 const SchedulingSearchCallbacks& callbacks = {});

  bool has_incumbent() const { return has_incumbent_; }
  const SchedulingIncumbent& best_incumbent() const { return best_incumbent_; }
  const SchedulingSearchStats& stats() const { return stats_; }

  // Applies level-zero bounds shared by sibling workers. A mode whose literal
  // is fixed to false (or whose task has another mode literal fixed to true)
  // cannot appear in any strictly improving solution, so it is excluded from
  // machine reassignment moves and random restarts. Returns the number of
  // newly banned modes. Never bans every mode of a task.
  int ApplySharedBounds(absl::Span<const int> vars,
                        absl::Span<const int64_t> lbs,
                        absl::Span<const int64_t> ubs);
  bool IsModeBanned(int task, int mode) const {
    return !mode_banned_.empty() && mode_banned_[task][mode] != 0;
  }
  int64_t num_banned_modes() const { return num_banned_modes_; }

 private:
  struct EliteEntry {
    std::vector<int64_t> starts;
    std::vector<int> modes;
    std::vector<uint8_t> active;
    int64_t inner_objective = kint64max;
    int64_t makespan = kint64max;
  };

  // Validates `(starts, modes, active)` through `index_.WriteSolution()` and
  // `sat::SolutionIsFeasible(index_.model(), sol)`. Updates `best_incumbent_`
  // and fires `callbacks.on_solution` iff strictly improving.
  bool VerifyAndRecord(absl::Span<const int64_t> starts,
                       absl::Span<const int> modes,
                       absl::Span<const uint8_t> active,
                       const std::string& source,
                       const SchedulingSearchCallbacks& callbacks,
                       int64_t* verified_inner_obj = nullptr);

  // Inserts a verified solution into the diversity-filtered elite pool.
  void AddToElitePool(absl::Span<const int64_t> starts,
                      absl::Span<const int> modes,
                      absl::Span<const uint8_t> active, int64_t inner_obj,
                      int64_t makespan);

  // Engine A: Disjunctive Tabu + GLS + Path Relinking + N5/N6/N7/N8/NA/SDST/WT.
  // First reason (a short tag) why the multi-mode FJSP MAE engine does not
  // apply to `index_`, or nullptr if it does.
  const char* MaeIneligibilityReason() const;
  void RunDisjunctiveTabuSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                                const SchedulingSearchCallbacks& callbacks);

  // Engine A-FJSP: Master-Apprentice Evolutionary Algorithm (Ding et al.,
  // AAAI 2019) combining a 2-individual delayed-master cycle, unified
  // position-based distance non-critical feasible Path Relinking, and fast
  // BV/MG N6/N7/N8 + NA Tabu Search bursts for pure makespan FJSP.
  void RunMaeFjspSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                        const SchedulingSearchCallbacks& callbacks);

  // Engine B: Memetic RCPSP / MRCPSP + Unified NoOverlap/Cumulative SGS + FBI.
  void RunMemeticCumulativeSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                                  const SchedulingSearchCallbacks& callbacks);

  // Engine C: Max-Lag Makespan-Tightening + Partial-Unscheduling LNS.
  void RunMaxLagSearch(absl::BitGenRef rng, TimeLimit* time_limit,
                       const SchedulingSearchCallbacks& callbacks);

  const SchedulingIndex& index_;
  const SchedulingSearchOptions options_;
  ResidualEvaluator residual_eval_;

  bool has_incumbent_ = false;
  SchedulingIncumbent best_incumbent_;
  SchedulingSearchStats stats_;
  std::vector<EliteEntry> elite_pool_;
  std::vector<int64_t> base_solution_;
  // Shared-bounds mode pruning state (lazily built on first application).
  std::vector<std::vector<uint8_t>> mode_banned_;
  int64_t num_banned_modes_ = 0;
  // Mode-literal variable -> list of `(task, mode)` using it.
  absl::flat_hash_map<int, std::vector<std::pair<int, int>>> lit_var_to_modes_;
  // Pulls staged shared bounds through `callbacks.pull_shared_bounds`.
  void PullSharedBounds(const SchedulingSearchCallbacks& callbacks);
  // Persistent MAE state across chunked `interleave_search` calls.
  struct MaeFjspState;
  std::unique_ptr<MaeFjspState> mae_state_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_SCHEDULING_SEARCH_H_
