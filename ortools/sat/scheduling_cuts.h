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

#ifndef ORTOOLS_SAT_SCHEDULING_CUTS_H_
#define ORTOOLS_SAT_SCHEDULING_CUTS_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/util.h"

namespace operations_research {
namespace sat {

// For a given set of intervals and demands, we compute the energy of
// each task and make sure their sum fits in the span of the intervals * its
// capacity.
//
// If an interval is optional, it contributes
//    min_demand * min_size * presence_literal
// amount of total energy.
//
// If an interval is performed, we use the linear energy formulation (if
// defined, that is if different from a constant -1), or the McCormick
// relaxation of the product size * demand if not defined.
//
// The maximum energy is capacity * span of intervals at level 0.
CutGenerator CreateCumulativeEnergyCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity,
    const std::optional<AffineExpression>& makespan, Model* model);

// For a given set of intervals and demands, we first compute the mandatory part
// of the interval as [start_max , end_min]. We use this to calculate mandatory
// demands for each start_max time point for eligible intervals.
// Since the sum of these mandatory demands must be smaller or equal to the
// capacity, we create a cut representing that.
//
// If an interval is optional, it contributes min_demand * presence_literal
// amount of demand to the mandatory demands sum. So the final cut is generated
// as follows:
//   sum(demands of always present intervals)
//   + sum(presence_literal * min_of_demand) <= capacity.
CutGenerator CreateCumulativeTimeTableCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model);

// Completion time cuts for the cumulative constraint. It is a simple relaxation
// where we replace a cumulative task with demand k and duration d by a
// no_overlap task with duration d * k / capacity_max.
CutGenerator CreateCumulativeCompletionTimeCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model);

// For a given set of intervals in a cumulative constraint, we detect violated
// mandatory precedences and create a cut for these.
CutGenerator CreateCumulativePrecedenceCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model);

// For a given set of intervals, we first compute the min and max of all
// intervals. Then we create a cut that indicates that all intervals must fit
// in that span.
//
// If an interval is optional, it contributes min_size * presence_literal
// amount of demand to the mandatory demands sum. So the final cut is generated
// as follows:
//   sum(sizes of always present intervals)
//   + sum(presence_literal * min_of_size) <= span of all intervals.
CutGenerator CreateNoOverlapEnergyCutGenerator(
    SchedulingConstraintHelper* helper,
    const std::optional<AffineExpression>& makespan, Model* model);

// For a given set of intervals in a no_overlap constraint, we detect violated
// mandatory precedences and create a cut for these.
CutGenerator CreateNoOverlapPrecedenceCutGenerator(
    SchedulingConstraintHelper* helper, Model* model);

// For a given set of intervals in a no_overlap constraint, we detect violated
// area-based cuts from Queyranne 93 [see note in the code] and create a cut for
// these.
CutGenerator CreateNoOverlapCompletionTimeCutGenerator(
    SchedulingConstraintHelper* helper, Model* model);

// Time-table cuts for the reservoir constraint using level-zero bounds.
// For each level-zero time breakpoint t, bounds the optimistic lower bound of
// sum_{e: t_e <= t} z_e * d_e <= max_level (and symmetrically >= min_level).
CutGenerator CreateReservoirTimeTableCutGenerator(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, int64_t min_level, int64_t max_level,
    Model* model);

// Sub-window integral (area) cuts for the reservoir constraint.
// For any integer window [a, b] of width W = b - a + 1:
//   min_level * W <= sum_e z_e * d_e * clamp(b + 1 - t_e, 0, W)
//                 <= max_level * W.
// Uses exact piecewise-linear envelopes over each event's level-zero time
// domain combined with McCormick relaxations for variable demands and optional
// events.
CutGenerator CreateReservoirIntegralCutGenerator(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, int64_t min_level, int64_t max_level,
    Model* model);

// Internal methods and data structures, useful for testing.

// Stores the event for a task (interval, demand).
// For a no_overlap constraint, demand is always between 0 and 1.
// For a cumulative constraint, demand must be between 0 and capacity_max.
struct CompletionTimeEvent {
  CompletionTimeEvent(int t, SchedulingConstraintHelper* x_helper,
                      SchedulingDemandHelper* demands_helper);

  // Local index of the task (initialized from helper; remapped to
  // 0..events.size()-1 by CtExhaustiveHelper::Init).
  int task_index;

  // Cache of the bounds of the interval (note `start_min`/`end_min` may be
  // tightened by cluster precedences or lifting; `orig_*` and
  // `untrimmed_size_min` retain pre-tightening/pre-trimming values for
  // cut-tag attribution and transitive precedence shift calculations).
  IntegerValue start_min;
  IntegerValue start_max;
  IntegerValue end_min;
  IntegerValue end_max;
  IntegerValue orig_start_min;
  IntegerValue orig_end_min;
  IntegerValue size_min;
  IntegerValue untrimmed_size_min;

  // Start and end affine expressions and lp value of the end of the interval.
  AffineExpression start;
  AffineExpression end;
  double lp_end = 0.0;

  // Cache of the bounds of the demand.
  IntegerValue demand_min;

  // If we know that the size on y is fixed, we can use some heuristic to
  // compute the maximum subset sums under the capacity and use that instead
  // of the full capacity.
  bool demand_is_fixed = false;

  // The energy min of this event.
  IntegerValue energy_min;

  // If non-empty, a decomposed view of the energy of this event.
  // First value in each pair is x_size, second is y_size.
  std::vector<LiteralValueValue> decomposed_energy;

  // Indicates if the event used the optional energy information from the
  // model.
  bool use_decomposed_energy_min = false;

  // Indicates if the cut is lifted, that is if it includes tasks that are not
  // strictly contained in the current time window.
  bool lifted = false;

  // Indicates if lifting used end_min > start_min + size_min to get a stronger
  // residual size/energy.
  bool lifted_plus = false;

  // Indicates if the event bounds were tightened using precedences.
  bool use_precedences = false;

  std::string DebugString() const;
};

class CtExhaustiveHelper {
 public:
  CtExhaustiveHelper() = default;

  int max_task_index() const { return max_task_index_; }
  // For each `task_index`, `predecessors_[task_index]` is sorted by
  // predecessor task index and `predecessor_min_delays_[task_index]` stores
  // the parallel longest-path non-negative minimum delay `d` satisfying
  // `end(pred) + d <= start(succ)` at root level.
  const CompactVectorVector<int>& predecessors() const { return predecessors_; }
  const CompactVectorVector<int, IntegerValue>& predecessor_min_delays() const {
    return predecessor_min_delays_;
  }
  bool IsPredecessor(int pred_task, int succ_task) const;
  IntegerValue MinDelay(int pred_task, int succ_task) const;

  // Temporary data.
  std::vector<std::pair<IntegerValue, IntegerValue>> profile_;
  std::vector<std::pair<IntegerValue, IntegerValue>> new_profile_;
  std::vector<IntegerValue> assigned_starts_;
  std::vector<IntegerValue> assigned_ends_;
  std::vector<int> task_to_index_;
  DagTopologicalSortIterator valid_permutation_iterator_;
  std::vector<CompletionTimeEvent*> residual_events_;

  // Collect precedences and transitive longest-path delays; set max_task_index.
  void Init(absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
            Model* model);

  bool PermutationIsCompatibleWithPrecedences(
      absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
      absl::Span<const int> permutation);

 private:
  void BuildPredecessors(
      absl::Span<std::unique_ptr<CompletionTimeEvent>> events, Model* model);

  CompactVectorVector<int> predecessors_;
  CompactVectorVector<int, IntegerValue> predecessor_min_delays_;
  int max_task_index_ = 0;
  std::vector<bool> visited_;
};

enum class CompletionTimeExplorationStatus {
  FINISHED,
  ABORTED,
  NO_VALID_PERMUTATION,
};

template <typename Sink>
void AbslStringify(Sink& sink, const CompletionTimeExplorationStatus& status) {
  switch (status) {
    case CompletionTimeExplorationStatus::FINISHED:
      sink.Append("FINISHED");
      break;
    case CompletionTimeExplorationStatus::ABORTED:
      sink.Append("ABORTED");
      break;
    case CompletionTimeExplorationStatus::NO_VALID_PERMUTATION:
      sink.Append("NO_VALID_PERMUTATION");
      break;
  }
}

// Computes the minimum sum of the end min and the minimum sum of the end min
// weighted by weight of all events. It returns false if no permutation is
// valid w.r.t. the range of starts.
//
// Note that this is an exhaustive algorithm, so the number of events should be
// small, like <= 10. They should also start in index order.
//
// Optim: If both sums are proven <= to the corresponding threshold, we abort.
CompletionTimeExplorationStatus ComputeMinSumOfWeightedEndMins(
    absl::Span<CompletionTimeEvent*> events, IntegerValue capacity_max,
    double unweighted_threshold, double weighted_threshold,
    CtExhaustiveHelper& helper, IntegerValue& min_sum_of_ends,
    IntegerValue& min_sum_of_weighted_ends, bool& cut_use_precedences,
    int& exploration_credit);

// Returns a copy of the event with the start time increased to time.
// Energy (min and decomposed) are updated accordingly.
void CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
    const CompletionTimeEvent* old_event, IntegerValue time,
    const VariablesAssignment& assignment,
    std::vector<CompletionTimeEvent>& events);

// Generates Queyranne-Schulz completion-time cuts strengthened with:
// - `_lifted` / `_lifted_plus`: end_min-based residual duration trimming when
//   tasks cross a candidate window start.
// - `_jackson`: Jackson's preemptive fluid release-date backlog bound over
//   distinct `start_min` buckets.
// - `_prec_tighten`: root-level transitive delay and disjunctive/energetic
//   precedence tightening plus effective-LP ordering.
// - `_prec_chains`: TaskChain capacity subset-sum tightening across
//   non-overlapping/precedence-linked residual tasks.
// - `_prec_transfer`: multi-hop weight transfer `e_u <= e_v - shift(u, v)`
//   along violated prefix precedences.
void GenerateCompletionTimeCutsWithEnergy(
    absl::string_view cut_name,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
    IntegerValue capacity_max, const CtExhaustiveHelper& helper, Model* model,
    TopNCuts& top_n_cuts,
    std::vector<CompletionTimeEvent>& residual_event_storage);

// Splits the list of events into connected components. Two intervals are
// connected if they overlap. It expects the events to have the start_min and
// end_max fields. Note that events are semi-open intervals [start_min,
// end_max). This will filter out components of size one.
template <class E>
std::vector<absl::Span<std::unique_ptr<E>>> SplitEventsInIndendentSets(
    std::vector<std::unique_ptr<E>>& events) {
  if (events.empty()) return {};

  std::stable_sort(
      events.begin(), events.end(),
      [](const std::unique_ptr<E>& a, const std::unique_ptr<E>& b) {
        return std::tie(a->start_min, a->end_max) <
               std::tie(b->start_min, b->end_max);
      });
  const int size = events.size();
  std::vector<absl::Span<std::unique_ptr<E>>> result;
  IntegerValue max_end_max = events[0]->end_max;
  int start = 0;
  for (int i = 1; i < size; ++i) {
    const E& event = *events[i];
    if (event.start_min >= max_end_max) {
      if (i - start > 1) {
        result.push_back(absl::MakeSpan(events.data() + start, i - start));
      }
      start = i;
    }
    max_end_max = std::max(max_end_max, event.end_max);
  }
  if (size - start > 1) {
    result.push_back(absl::MakeSpan(events.data() + start, size - start));
  }
  return result;
}

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_SCHEDULING_CUTS_H_
