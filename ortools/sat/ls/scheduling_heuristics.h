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

#ifndef ORTOOLS_SAT_LS_SCHEDULING_HEURISTICS_H_
#define ORTOOLS_SAT_LS_SCHEDULING_HEURISTICS_H_

#include <cstdint>
#include <string>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/sat/ls/step_profile.h"
#include "ortools/sat/ls/temporal_network.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

// A single verified scheduling solution produced by a constructive heuristic.
// `verified_solution` is GUARANTEED to have passed
// `sat::SolutionIsFeasible(index.model(), verified_solution)`.
struct SchedulingHeuristicResult {
  std::vector<int64_t> task_starts;
  std::vector<int> task_modes;
  std::vector<uint8_t> task_active;
  std::vector<int64_t> verified_solution;
  int64_t inner_objective = kint64max;
  int64_t makespan = kint64max;
  std::string heuristic_name;
};

// Mode selection strategy for multi-mode tasks (`jssp_fjssp`, `rcpsp_mm`,
// `fzn_mrcpsp`).
enum class ModeSelectionStrategy : uint8_t {
  kShortestDuration = 0,
  kMinNonRenewable = 1,
  kMinResourceLoad = 2,
  kRandomized = 3,
};

// Selects a mode vector `modes` (length `index.num_tasks()`) using `strategy`,
// and repairs any violated `NonRenewablePrimitive` budgets via 1-swap / 2-swap
// excess minimization. Returns false only if no non-renewable-feasible mode
// vector was found.
// Stops early (returning false) when `time_limit` (may be null) is reached.
bool SelectFeasibleModes(const SchedulingIndex& index,
                         ModeSelectionStrategy strategy, absl::BitGenRef rng,
                         TimeLimit* time_limit, std::vector<int>* modes);

// Decodes a topological `activity_list` into earliest feasible start times
// using Serial SGS over all `NoOverlapPrimitive`s (including SDST setups),
// active `CumulativePrimitive`s (`StepProfile`), positive `TaskPrecedence`s,
// and holey start domains. Returns false if any task violates its `lst` or
// domain.
bool DecodeSerialSgs(const SchedulingIndex& index,
                     absl::Span<const int> activity_list,
                     absl::Span<const int> modes,
                     absl::Span<const uint8_t> active,
                     std::vector<int64_t>* task_starts);

// Decodes task priorities (smaller value = higher priority) using Parallel
// (non-delay) SGS over `NoOverlapPrimitive`s and active `CumulativePrimitive`s.
bool DecodeParallelSgs(const SchedulingIndex& index,
                       absl::Span<const double> priorities,
                       absl::Span<const int> modes,
                       absl::Span<const uint8_t> active,
                       std::vector<int64_t>* task_starts);

// Li & Willis (1992) / Valls et al. (2005) Double Justification (Forward-
// Backward Improvement) in-place on `task_starts`. Right-justifies within
// `[est, makespan]` then left-justifies, never increasing makespan.
void ApplyDoubleJustificationFbi(const SchedulingIndex& index,
                                 absl::Span<const int> modes,
                                 absl::Span<const uint8_t> active,
                                 std::vector<int64_t>* task_starts);

// Shifts tasks within their precedence- and resource-feasible windows to
// minimize piecewise earliness + tardiness objectives (`fzn_rcpsp-wet`).
void ApplyOptimalEarlinessTardinessShift(const SchedulingIndex& index,
                                         absl::Span<const int> modes,
                                         absl::Span<const uint8_t> active,
                                         std::vector<int64_t>* task_starts);

// Appends the rigid links between active tasks whose starts are translations
// of the same variable (presolve merges such starts): for t_a = x + o_a and
// t_b = x + o_b, arcs (a, b, o_b - o_a) and (b, a, o_a - o_b), where arc
// (u, v, w) means start_v - start_u >= w. Returns false if two starts share a
// variable with different coefficients (not a translation).
bool AppendSharedStartArcs(const SchedulingIndex& index,
                           absl::Span<const uint8_t> active,
                           std::vector<int>* tails, std::vector<int>* heads,
                           std::vector<int64_t>* weights);

// Max-lag serial SGS with unscheduling for RCPSP/max (after Franck, Neumann
// and Schwindt, 2001), on an exact `TemporalNetwork` (see its Lemmas 1-2).
//
// Cycle structures: the strongly connected components (SCCs) of the arc graph
// are scheduled one at a time, in a topological order of the condensation
// (choosing, among the ready SCCs, the one holding the task with the smallest
// key). Arcs between SCCs only point forward, so a scheduled SCC never bounds
// the latest start of a later one: unscheduling stays inside the current SCC
// (Franck et al.; Neumann and Zhan). Within an SCC, each step:
// 1. Selects its free task j with the smallest key among the tasks whose
//    non-negative-lag predecessors are all scheduled (any free task if none
//    qualifies, e.g. on zero-lag cycles).
// 2. t = earliest start >= est(j) at which j fits every resource profile.
// 3. If t <= lst(j), fixes j at t: by Lemma 1 the free tasks stay temporally
//    schedulable.
// 4. Otherwise lst(j) is bounded by a scheduled task r of the SCC (Lemma 2):
//    delays r by t - lst(j) (raises its release), unschedules r and every task
//    of the SCC scheduled at or after r's start, and recomputes the windows.
//    If r itself cannot move that far, its own bounding task is delayed
//    instead (cascade).
// A pass fails on an inconsistent network, on a bound coming from a static
// deadline (no task to delay), or when the unscheduling budget of an SCC
// ((its number of tasks + internal arcs) x its number of tasks) is exhausted.
class MaxLagSgs {
 public:
  // Priority key of a free task t: rule value + `noise[t]` (smaller first).
  enum class Rule : uint8_t {
    kLatestStart = 0,    // lst(t).
    kMinSlack = 1,       // lst(t) - est(t).
    kEarliestStart = 2,  // est(t).
  };
  static constexpr int kNumRules = 3;

  // Builds the network for `modes` / `active`: one arc per active precedence,
  // plus rigid equality arcs between tasks whose starts are translations of
  // the same variable (presolve merges such starts). Returns false if two
  // starts share a variable with different coefficients.
  bool Init(const SchedulingIndex& index, absl::Span<const int> modes,
            absl::Span<const uint8_t> active);

  // One SGS pass. `noise` is empty or has one entry per task. On success
  // fills `starts` (inactive tasks at their est) and `makespan` (max over
  // active tasks of start + max(duration, min_makespan_lag)).
  bool Run(Rule rule, absl::Span<const int64_t> noise,
           std::vector<int64_t>* starts, int64_t* makespan);

  int64_t mean_duration() const { return mean_duration_; }

  // Work units (task scans and network recomputations, in nodes) spent by
  // the last `Run()`, to be charged to the deterministic time.
  int64_t last_run_work() const { return last_run_work_; }

 private:
  int64_t EarliestFit(int t, int64_t lo) const;
  void UpdateProfiles(int t, int64_t s, int sign);

  const SchedulingIndex* index_ = nullptr;
  std::vector<int> modes_;
  std::vector<uint8_t> active_;
  int num_active_ = 0;
  int64_t mean_duration_ = 1;
  TemporalNetwork net_;
  std::vector<int64_t> est0_;
  std::vector<int64_t> lst0_;
  // Tails of the non-negative arcs entering each task (step 1).
  std::vector<std::vector<int>> nonneg_preds_;
  // Cycle structures: members, internal arc counts and condensation arcs.
  std::vector<std::vector<int>> comps_;
  std::vector<int> comp_of_;
  std::vector<int> comp_internal_arcs_;
  std::vector<std::vector<int>> comp_succs_;
  std::vector<int> comp_num_preds_;
  int64_t horizon_hint_ = 0;
  std::vector<StepProfile> cum_profiles_;
  std::vector<StepProfile> mach_profiles_;
  int64_t last_run_work_ = 0;
};

// Runs the full constraint-up Scheduling First-Solution Heuristic Portfolio
// (Giffler-Thompson PDR + RBRS, NEH/Taillard Best-Position Insertion,
// Serial & Parallel SGS + FBI / Earliness-Tardiness Shift, and Franck-Neumann-
// Schwindt Max-Lag Unscheduling SGS).
//
// Every candidate is materialized through `index.WriteSolution()` and strictly
// checked with `sat::SolutionIsFeasible(index.model(), sol)`. Verified
// solutions are returned sorted by ascending `inner_objective` (deduplicated
// up to `max_returned_solutions`).
std::vector<SchedulingHeuristicResult> RunSchedulingFirstSolutionPortfolio(
    const SchedulingIndex& index, absl::BitGenRef rng, TimeLimit* time_limit,
    int max_returned_solutions = 8);

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_SCHEDULING_HEURISTICS_H_
