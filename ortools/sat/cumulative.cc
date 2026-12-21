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

#include "ortools/sat/cumulative.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_join.h"
#include "absl/types/span.h"
#include "ortools/sat/cumulative_energy.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/disjunctive.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/pb_constraint.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/scheduling_model.h"
#include "ortools/sat/timetable.h"
#include "ortools/sat/timetable_edgefinding.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// Shares `transitive_precedences_work_limit` across all AddCumulative() calls
// on the same Model.
struct CumulativeDisjunctiveWorkLimit {
  explicit CumulativeDisjunctiveWorkLimit(Model* model)
      : remaining(model->GetOrCreate<SatParameters>()
                      ->transitive_precedences_work_limit()) {}
  int64_t remaining;
};

bool IsBeforeAtLevelZero(IntervalVariable a, IntervalVariable b,
                         const IntervalsRepository& intervals,
                         const RootLevelLinear2Bounds& root_bounds) {
  const auto [expr, ub] = EncodeDifferenceLowerThan(
      intervals.End(a), intervals.Start(b), IntegerValue(0));
  return root_bounds.GetLevelZeroStatus(expr, kMinIntegerValue, ub) ==
         RelationStatus::IS_TRUE;
}

// Extracts a clique of pairwise non-overlapping intervals (all with
// min_size > 0) starting from `core = {i : 2 * demand_min(i) > capa_max}`, then
// greedily lifting a chain of mutually level-zero-ordered intervals (by
// decreasing size_min) that each conflict by demand with every interval in
// `core` and remain unordered with at least one of them. Returns empty when no
// clique of size >= 2 exists or when the time limit is reached.
std::vector<IntervalVariable> ExtractDisjunctiveFromCumulative(
    absl::Span<const IntervalVariable> vars,
    absl::Span<const AffineExpression> demands, IntegerValue capa_max,
    Model* model) {
  TimeLimit* const time_limit = model->GetOrCreate<TimeLimit>();
  if (time_limit->LimitReached()) return {};

  auto* const intervals = model->GetOrCreate<IntervalsRepository>();
  auto* const integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* const root_bounds = model->GetOrCreate<RootLevelLinear2Bounds>();

  // Exclude intervals that can be of size zero because the disjunctive does not
  // "ignore" them like the cumulative does (e.g., [2, 2) is treated as disjoint
  // from [1, 3)).
  // TODO(user): Uniformize the handling of intervals with size zero.
  std::vector<int> core;
  IntegerValue min_core_demand = kMaxIntegerValue;
  const int num_vars = vars.size();
  for (int i = 0; i < num_vars; ++i) {
    if (intervals->MinSize(vars[i]) <= 0) continue;
    const IntegerValue demand_min = integer_trail->LowerBound(demands[i]);
    if (2 * demand_min > capa_max) {
      core.push_back(i);
      min_core_demand = std::min(min_core_demand, demand_min);
    }
  }
  if (core.empty()) return {};

  struct LiftCandidate {
    int index;
    IntegerValue size_min;
  };
  std::vector<LiftCandidate> lift_candidates;
  for (int i = 0; i < num_vars; ++i) {
    const IntegerValue size_min = intervals->MinSize(vars[i]);
    if (size_min <= 0) continue;
    const IntegerValue demand_min = integer_trail->LowerBound(demands[i]);
    // TODO(user): Consider relaxing this pre-filter to check per core task
    // `is_ordered(c, k) || demand_min(c) + demand_min(k) > capa_max` (allowing
    // candidates ordered with, rather than demand-disjoint from, some core
    // tasks).
    if (2 * demand_min <= capa_max && min_core_demand + demand_min > capa_max) {
      lift_candidates.push_back({i, size_min});
    }
  }
  absl::c_sort(lift_candidates,
               [](const LiftCandidate& a, const LiftCandidate& b) {
                 if (a.size_min != b.size_min) return a.size_min > b.size_min;
                 return a.index < b.index;
               });

  int64_t& work_remaining =
      model->GetOrCreate<CumulativeDisjunctiveWorkLimit>()->remaining;
  // TODO(user): Calibrate scale.
  DeterministicTimer<{.scale = 5.0e-08}> timer(time_limit);
  uint64_t unrecorded_work = 0;
  bool time_limit_reached = false;
  const auto flush_work = [&]() {
    if (unrecorded_work == 0) return;
    timer.Advance(unrecorded_work);
    unrecorded_work = 0;
  };
  const auto cleanup = absl::MakeCleanup(flush_work);
  // Conservatively returns false on duplicate intervals (so AddDisjunctive()
  // still enforces them) and once the lookup budget or time limit is reached.
  const auto is_ordered = [&](int a_idx, int b_idx) {
    const IntervalVariable a = vars[a_idx];
    const IntervalVariable b = vars[b_idx];
    if (a == b || time_limit_reached || work_remaining <= 0) return false;
    --work_remaining;
    if (++unrecorded_work >= 1000) {
      flush_work();
      if (time_limit->LimitReached()) {
        time_limit_reached = true;
        return false;
      }
    }
    return IsBeforeAtLevelZero(a, b, *intervals, *root_bounds) ||
           IsBeforeAtLevelZero(b, a, *intervals, *root_bounds);
  };

  std::vector<IntervalVariable> in_disjunction;
  in_disjunction.reserve(core.size() + 1);
  for (const int i : core) in_disjunction.push_back(vars[i]);

  std::vector<int> lifted;
  for (const LiftCandidate& candidate : lift_candidates) {
    if (time_limit_reached) return {};
    if (work_remaining <= 0) {
      // Preserve single-interval lifting when precedence lookups are disabled
      // or exhausted.
      if (lifted.empty()) {
        lifted.push_back(candidate.index);
        in_disjunction.push_back(vars[candidate.index]);
      }
      break;
    }
    bool has_unordered_core = false;
    for (const int c : core) {
      if (!is_ordered(candidate.index, c)) {
        has_unordered_core = true;
        break;
      }
    }
    if (time_limit_reached) return {};
    if (!has_unordered_core) continue;
    bool ordered_with_lifted = true;
    for (const int v : lifted) {
      if (!is_ordered(candidate.index, v)) {
        ordered_with_lifted = false;
        break;
      }
    }
    if (time_limit_reached) return {};
    if (!ordered_with_lifted) continue;
    lifted.push_back(candidate.index);
    in_disjunction.push_back(vars[candidate.index]);
  }

  if (in_disjunction.size() <= 1) return {};
  return in_disjunction;
}

// Collects direct level-zero unit-coefficient precedences `end(i) <= start(j)`
// among distinct `IntervalVariable`s in `clique` in
// O(sum_i min(degree(i), clique.size())) time. Domain-only precedences
// `EndMax(i) <= StartMin(j)` are handled by IntervalsNonOverlappingComponents()
// directly, and skipping coeff != 1 matches DisjunctivePrecedences (which
// cannot propagate across those cuts). Returns false if the shared lookup
// budget or time limit is exhausted.
bool CollectUnitCoeffCliquePrecedences(
    absl::Span<const IntervalVariable> clique,
    const IntervalsRepository& intervals,
    const RootLevelLinear2Bounds& root_bounds,
    const absl::flat_hash_map<IntegerVariable, int>& first_index_by_start_var,
    absl::Span<const int> next_index_with_same_start, TimeLimit* time_limit,
    int64_t* work_remaining, std::vector<std::pair<int, int>>* precedences) {
  // TODO(user): Calibrate scale.
  DeterministicTimer<{.scale = 5.0e-08}> timer(time_limit);
  uint64_t unrecorded_work = 0;
  const auto flush_work = [&]() {
    if (unrecorded_work == 0) return;
    timer.Advance(unrecorded_work);
    unrecorded_work = 0;
  };
  const auto cleanup = absl::MakeCleanup(flush_work);
  const auto consume_work = [&]() {
    if (*work_remaining <= 0) return false;
    --(*work_remaining);
    if (++unrecorded_work >= 1000) {
      flush_work();
      if (time_limit->LimitReached()) return false;
    }
    return true;
  };

  if (first_index_by_start_var.empty()) return true;
  const int num_intervals = clique.size();
  for (int i = 0; i < num_intervals; ++i) {
    const AffineExpression end_i = intervals.End(clique[i]);
    if (end_i.var == kNoIntegerVariable || end_i.coeff != 1) continue;
    const auto rels = root_bounds.GetVariablesInSimpleRelation(end_i.var);
    if (rels.size() < clique.size()) {
      if (const auto it = first_index_by_start_var.find(end_i.var);
          it != first_index_by_start_var.end()) {
        for (int j = it->second; j != -1; j = next_index_with_same_start[j]) {
          if (!consume_work()) return false;
          if (clique[i] != clique[j] &&
              end_i.constant <= intervals.Start(clique[j]).constant) {
            precedences->push_back({i, j});
          }
        }
      }
      for (const auto [other_var, index] : rels) {
        if (!consume_work()) return false;
        const auto it = first_index_by_start_var.find(NegationOf(other_var));
        if (it == first_index_by_start_var.end()) continue;
        const IntegerValue ub = root_bounds.GetUpperBoundNoTrail(index);
        if (ub == kMaxIntegerValue) continue;
        for (int j = it->second; j != -1; j = next_index_with_same_start[j]) {
          if (!consume_work()) return false;
          if (clique[i] != clique[j] &&
              ub <= intervals.Start(clique[j]).constant - end_i.constant) {
            precedences->push_back({i, j});
          }
        }
      }
      continue;
    }
    for (int j = 0; j < num_intervals; ++j) {
      if (!consume_work()) return false;
      const AffineExpression start_j = intervals.Start(clique[j]);
      if (clique[i] == clique[j] || start_j.var == kNoIntegerVariable ||
          start_j.coeff != 1) {
        continue;
      }
      if (IsBeforeAtLevelZero(clique[i], clique[j], intervals, root_bounds)) {
        precedences->push_back({i, j});
      }
    }
  }
  return true;
}

// Splits `clique` into pairwise level-zero-ordered components via
// IntervalsNonOverlappingComponents() and adds a disjunctive constraint for
// each component of size >= 2 (singletons are redundant). Falls back to a
// single AddDisjunctive(clique) when an optional interval lacks an
// unconditional start <= end or when the shared work/time limit is reached.
void AddDisjunctiveForNonOverlappingComponents(
    const std::vector<Literal>& enforcement_literals,
    const std::vector<IntervalVariable>& clique, Model* model) {
  const int num_intervals = clique.size();
  DCHECK_GT(num_intervals, 1);

  auto* const intervals = model->GetOrCreate<IntervalsRepository>();
  auto* const integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* const root_bounds = model->GetOrCreate<RootLevelLinear2Bounds>();
  TimeLimit* const time_limit = model->GetOrCreate<TimeLimit>();
  int64_t& work_remaining =
      model->GetOrCreate<CumulativeDisjunctiveWorkLimit>()->remaining;
  if (work_remaining <= 0 || time_limit->LimitReached()) {
    AddDisjunctive(enforcement_literals, clique, model);
    return;
  }

  // IntervalsNonOverlappingComponents() collapses each interval into one graph
  // node, implicitly assuming start <= end unconditionally. For a variable-size
  // optional interval that can fail when absent, so bail out unless every
  // optional interval guarantees start <= end at level zero (matching
  // cp_model_presolve.cc).
  std::vector<IndexedInterval> indexed_intervals;
  indexed_intervals.reserve(num_intervals);
  absl::flat_hash_map<IntegerVariable, int> first_index_by_start_var;
  std::vector<int> next_index_with_same_start(num_intervals, -1);
  for (int i = 0; i < num_intervals; ++i) {
    const IntervalVariable var = clique[i];
    const AffineExpression start = intervals->Start(var);
    const AffineExpression end = intervals->End(var);
    if (intervals->IsOptional(var)) {
      const auto [expr, ub] =
          EncodeDifferenceLowerThan(start, end, IntegerValue(0));
      if (root_bounds->GetLevelZeroStatus(expr, kMinIntegerValue, ub) !=
          RelationStatus::IS_TRUE) {
        AddDisjunctive(enforcement_literals, clique, model);
        return;
      }
    }
    indexed_intervals.push_back(IndexedInterval{
        .index = i,
        .start = integer_trail->LevelZeroLowerBound(start),
        .end = integer_trail->LevelZeroUpperBound(end),
    });
    if (start.var != kNoIntegerVariable && start.coeff == 1) {
      auto [it, inserted] = first_index_by_start_var.emplace(start.var, i);
      if (!inserted) {
        next_index_with_same_start[i] = it->second;
        it->second = i;
      }
    }
  }

  std::vector<std::pair<int, int>> precedences;
  if (!CollectUnitCoeffCliquePrecedences(clique, *intervals, *root_bounds,
                                         first_index_by_start_var,
                                         next_index_with_same_start, time_limit,
                                         &work_remaining, &precedences)) {
    AddDisjunctive(enforcement_literals, clique, model);
    return;
  }

  const int64_t split_work =
      num_intervals + static_cast<int64_t>(precedences.size());
  if (work_remaining < split_work) {
    work_remaining = 0;
    AddDisjunctive(enforcement_literals, clique, model);
    return;
  }
  work_remaining -= split_work;
  // TODO(user): Calibrate scale (IntervalsNonOverlappingComponents() does
  // not account for deterministic time internally).
  DeterministicTimer<{.scale = 5.0e-08}> timer(time_limit);
  timer.Advance(split_work);
  if (time_limit->LimitReached()) {
    AddDisjunctive(enforcement_literals, clique, model);
    return;
  }

  const CompactVectorVector<int> components = IntervalsNonOverlappingComponents(
      indexed_intervals, precedences, time_limit);
  if (components.size() == 1 && components[0].size() == clique.size()) {
    AddDisjunctive(enforcement_literals, clique, model);
    return;
  }
  std::vector<IntervalVariable> component_vars;
  for (const absl::Span<const int> component : components) {
    if (component.size() <= 1) continue;
    component_vars.clear();
    component_vars.reserve(component.size());
    for (const int idx : component) {
      component_vars.push_back(clique[idx]);
    }
    AddDisjunctive(enforcement_literals, component_vars, model);
  }
}

}  // namespace

void AddCumulative(const std::vector<Literal>& enforcement_literals,
                   const std::vector<IntervalVariable>& vars,
                   absl::Span<const AffineExpression> demands,
                   AffineExpression capacity, Model* model,
                   SchedulingConstraintHelper* helper) {
  auto* intervals = model->GetOrCreate<IntervalsRepository>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* watcher = model->GetOrCreate<GenericLiteralWatcher>();
  SatSolver* sat_solver = model->GetOrCreate<SatSolver>();

  if (enforcement_literals.empty()) {
    if (!integer_trail->SafeEnqueue(capacity.GreaterOrEqual(0), {})) {
      sat_solver->NotifyThatModelIsUnsat();
    }
  } else {
    LinearConstraintBuilder builder(model, IntegerValue(0), kMaxIntegerValue);
    builder.AddTerm(capacity, IntegerValue(1));
    LoadConditionalLinearConstraint(enforcement_literals, builder.Build(),
                                    model);
  }
  if (demands.empty()) {
    // If there is no demand, since we already added a constraint that the
    // capacity is not negative above, we can stop here.
    return;
  }

  // Redundant constraints to ensure that the resource capacity is high enough
  // for each task. Also ensure that no task consumes more resource than what
  // is available. This is useful because the subsequent propagators do not
  // filter the capacity variable very well.
  for (int i = 0; i < demands.size(); ++i) {
    if (intervals->MaxSize(vars[i]) == 0) continue;

    LinearConstraintBuilder builder(model, kMinIntegerValue, IntegerValue(0));
    builder.AddTerm(demands[i], IntegerValue(1));
    builder.AddTerm(capacity, IntegerValue(-1));
    LinearConstraint ct = builder.Build();

    std::vector<Literal> task_enforcement_literals = enforcement_literals;
    if (intervals->IsOptional(vars[i])) {
      task_enforcement_literals.push_back(intervals->PresenceLiteral(vars[i]));
    }

    // If the interval can be of size zero, it currently does not count towards
    // the capacity. TODO(user): Change that since we have optional intervals
    // for this.
    if (intervals->MinSize(vars[i]) <= 0) {
      task_enforcement_literals.push_back(encoder->GetOrCreateAssociatedLiteral(
          intervals->Size(vars[i]).GreaterOrEqual(IntegerValue(1))));
    }

    if (task_enforcement_literals.empty()) {
      LoadLinearConstraint(ct, model);
    } else {
      LoadConditionalLinearConstraint(task_enforcement_literals, ct, model);
    }
  }

  if (vars.size() == 1) return;

  const SatParameters& parameters = *(model->GetOrCreate<SatParameters>());

  // Detect a subset of intervals that needs to be in disjunction and add a
  // Disjunctive() constraint over them.
  if (parameters.use_disjunctive_constraint_in_cumulative()) {
    const std::vector<IntervalVariable> in_disjunction =
        ExtractDisjunctiveFromCumulative(
            vars, demands, integer_trail->UpperBound(capacity), model);

    // Add a disjunctive constraint on the intervals in in_disjunction. Do not
    // create the cumulative at all when all intervals must be in disjunction.
    //
    // TODO(user): Do proper experiments to see how beneficial this is, the
    // disjunctive will propagate more but is also using slower algorithms.
    // That said, this is more a question of optimizing the disjunctive
    // propagation code.
    //
    // TODO(user): Another "known" idea is to detect pairs of tasks that must
    // be in disjunction and to create a Boolean to indicate which one is
    // before the other. It shouldn't change the propagation, but may result
    // in a faster one with smaller explanations, and the solver can also make
    // decisions on such Booleans.
    //
    // TODO(user): A better place for stuff like this could be in the
    // presolver so that it is easier to disable and play with alternatives.
    if (in_disjunction.size() > 1) {
      AddDisjunctiveForNonOverlappingComponents(enforcement_literals,
                                                in_disjunction, model);
      if (in_disjunction.size() == vars.size()) return;
    }
  }

  if (helper == nullptr) {
    helper = intervals->GetOrCreateHelper(enforcement_literals, vars);
  }
  SchedulingDemandHelper* demands_helper =
      intervals->GetOrCreateDemandHelper(helper, demands);
  intervals->RegisterCumulative({capacity, helper, demands_helper});

  // For each variable that is after a subset of task ends (i.e. like a
  // makespan objective), we detect it and add a special constraint to
  // propagate it.
  //
  // TODO(user): Models that include the makespan as a special interval might
  // be better, but then not everyone does that. In particular this code
  // allows to have decent lower bound on the large cumulative minizinc
  // instances.
  //
  // TODO(user): this requires the precedence constraints to be already loaded,
  // and there is no guarantee of that currently. Find a more robust way.
  //
  // TODO(user): There is a bit of code duplication with the disjunctive
  // precedence propagator. Abstract more?
  if (parameters.use_hard_precedences_in_cumulative()) {
    // The CumulativeIsAfterSubsetConstraint() always resets the helper to the
    // forward time direction, so it is important to also precompute the
    // precedence relation using the same direction! This is needed in case
    // the helper has already been used and set in the other direction.
    if (!helper->SynchronizeAndSetTimeDirection(true)) {
      model->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
      return;
    }

    std::vector<IntegerVariable> index_to_end_vars;
    std::vector<int> index_to_task;
    index_to_end_vars.clear();
    for (int t = 0; t < helper->NumTasks(); ++t) {
      const AffineExpression& end_exp = helper->Ends()[t];

      // TODO(user): Handle generic affine relation?
      if (end_exp.var == kNoIntegerVariable || end_exp.coeff != 1) continue;
      index_to_end_vars.push_back(end_exp.var);
      index_to_task.push_back(t);
    }

    // TODO(user): This can lead to many constraints. By analyzing a bit more
    // the precedences, we could restrict that. In particular for cases where
    // the cumulative is always (bunch of tasks B), T, (bunch of tasks A) and
    // task T always in the middle, we never need to explicitly list the
    // precedence of a task in B with a task in A.
    //
    // TODO(user): If more than one variable is after the same set of
    // intervals, we should regroup them in a single constraint rather than
    // having two independent constraints doing the same propagation.
    std::vector<FullIntegerPrecedence> full_precedences;
    if (parameters.exploit_all_precedences()) {
      model->GetOrCreate<TransitivePrecedencesEvaluator>()
          ->ComputeFullPrecedences(index_to_end_vars, &full_precedences);
    }
    for (const FullIntegerPrecedence& data : full_precedences) {
      const int size = data.indices.size();
      if (size <= 1) continue;

      const IntegerVariable var = data.var;
      std::vector<int> subtasks;
      std::vector<IntegerValue> offsets;
      IntegerValue sum_of_demand_max(0);
      for (int i = 0; i < size; ++i) {
        const int t = index_to_task[data.indices[i]];
        subtasks.push_back(t);
        sum_of_demand_max += integer_trail->LevelZeroUpperBound(demands[t]);

        // We have var >= end_exp.var + offset, so
        // var >= (end_exp.var + end_exp.cte) + (offset - end_exp.cte)
        // var >= task end + new_offset.
        const AffineExpression& end_exp = helper->Ends()[t];
        offsets.push_back(data.offsets[i] - end_exp.constant);
      }
      if (sum_of_demand_max > integer_trail->LevelZeroLowerBound(capacity)) {
        VLOG(2) << "Cumulative precedence constraint! var= " << var
                << " #task: " << absl::StrJoin(subtasks, ",");
        CumulativeIsAfterSubsetConstraint* constraint =
            new CumulativeIsAfterSubsetConstraint(var, capacity, subtasks,
                                                  offsets, helper,
                                                  demands_helper, model);
        constraint->RegisterWith(watcher);
        model->TakeOwnership(constraint);
      }
    }
  }

  // Propagator responsible for applying the Timetabling filtering rule. It
  // increases the minimum of the start variables, decreases the maximum of the
  // end variables, and increases the minimum of the capacity variable.
  TimeTablingPerTask* time_tabling =
      new TimeTablingPerTask(capacity, helper, demands_helper, model);
  time_tabling->RegisterWith(watcher);
  model->TakeOwnership(time_tabling);

  // Propagator responsible for applying the Overload Checking filtering rule.
  // It increases the minimum of the capacity variable.
  if (parameters.use_overload_checker_in_cumulative()) {
    AddCumulativeOverloadChecker(capacity, helper, demands_helper, model);
  }
  if (parameters.use_conservative_scale_overload_checker()) {
    // Since we use the potential DFF conflict on demands to apply the
    // heuristic, only do so if any demand is greater than 1.
    bool any_demand_greater_than_one = false;
    for (int i = 0; i < vars.size(); ++i) {
      const IntegerValue demand_min = integer_trail->LowerBound(demands[i]);
      if (demand_min > 1) {
        any_demand_greater_than_one = true;
        break;
      }
    }
    if (any_demand_greater_than_one) {
      AddCumulativeOverloadCheckerDff(capacity, helper, demands_helper, model);
    }
  }

  // Propagator responsible for applying the Timetable Edge finding filtering
  // rule. It increases the minimum of the start variables and decreases the
  // maximum of the end variables.
  if (parameters.use_timetable_edge_finding_in_cumulative() &&
      helper->NumTasks() <=
          parameters.max_num_intervals_for_timetable_edge_finding()) {
    TimeTableEdgeFinding* time_table_edge_finding =
        new TimeTableEdgeFinding(capacity, helper, demands_helper, model);
    time_table_edge_finding->RegisterWith(watcher);
    model->TakeOwnership(time_table_edge_finding);
  }
}

void AddCumulativeTimeDecomposition(
    absl::Span<const Literal> enforcement_literals,
    absl::Span<const IntervalVariable> vars,
    absl::Span<const AffineExpression> demands, AffineExpression capacity,
    Model* model, SchedulingConstraintHelper* /*helper*/) {
  CHECK(enforcement_literals.empty());
  if (vars.empty()) return;

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  CHECK(integer_trail->IsFixed(capacity));
  const Coefficient fixed_capacity(integer_trail->UpperBound(capacity).value());

  const int num_tasks = vars.size();
  SatSolver* sat_solver = model->GetOrCreate<SatSolver>();
  IntegerEncoder* encoder = model->GetOrCreate<IntegerEncoder>();
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();

  std::vector<AffineExpression> start_exprs;
  std::vector<AffineExpression> end_exprs;
  std::vector<IntegerValue> fixed_demands;

  for (int t = 0; t < num_tasks; ++t) {
    start_exprs.push_back(repository->Start(vars[t]));
    end_exprs.push_back(repository->End(vars[t]));
    CHECK(integer_trail->IsFixed(demands[t]));
    fixed_demands.push_back(integer_trail->LowerBound(demands[t]));
  }

  // Compute time range.
  IntegerValue min_start = kMaxIntegerValue;
  IntegerValue max_end = kMinIntegerValue;
  for (int t = 0; t < num_tasks; ++t) {
    min_start = std::min(min_start, integer_trail->LowerBound(start_exprs[t]));
    max_end = std::max(max_end, integer_trail->UpperBound(end_exprs[t]));
  }

  for (IntegerValue time = min_start; time < max_end; ++time) {
    std::vector<LiteralWithCoeff> literals_with_coeff;
    for (int t = 0; t < num_tasks; ++t) {
      if (!sat_solver->Propagate()) return;
      const IntegerValue start_min = integer_trail->LowerBound(start_exprs[t]);
      const IntegerValue end_max = integer_trail->UpperBound(end_exprs[t]);
      if (end_max <= time || time < start_min || fixed_demands[t] == 0) {
        continue;
      }

      // Task t consumes the resource at time if consume_condition is true.
      std::vector<Literal> consume_condition;
      const Literal consume = Literal(model->Add(NewBooleanVariable()), true);

      // Task t consumes the resource at time if it is present.
      if (repository->IsOptional(vars[t])) {
        consume_condition.push_back(repository->PresenceLiteral(vars[t]));
      }

      // Task t overlaps time.
      consume_condition.push_back(encoder->GetOrCreateAssociatedLiteral(
          start_exprs[t].LowerOrEqual(IntegerValue(time))));
      consume_condition.push_back(encoder->GetOrCreateAssociatedLiteral(
          end_exprs[t].GreaterOrEqual(IntegerValue(time + 1))));

      AddReifiedBoolAnd(consume_condition, consume, model);

      // This is needed because we currently can't create a boolean variable
      // if the model is unsat.
      if (sat_solver->ModelIsUnsat()) return;

      literals_with_coeff.push_back(
          LiteralWithCoeff(consume, Coefficient(fixed_demands[t].value())));
    }
    // The profile cannot exceed the capacity at time.
    sat_solver->AddLinearConstraint(false, Coefficient(0), true, fixed_capacity,
                                    &literals_with_coeff);

    // Abort if UNSAT.
    if (sat_solver->ModelIsUnsat()) return;
  }
}

void AddCumulativeUsingReservoir(absl::Span<const Literal> enforcement_literals,
                                 absl::Span<const IntervalVariable> vars,
                                 absl::Span<const AffineExpression> demands,
                                 AffineExpression capacity, Model* model,
                                 SchedulingConstraintHelper* /*helper*/) {
  if (vars.empty()) return;

  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* repository = model->GetOrCreate<IntervalsRepository>();
  auto* trivial_literals = model->GetOrCreate<TrivialLiterals>();

  CHECK(integer_trail->IsFixed(capacity));
  const IntegerValue fixed_capacity(
      integer_trail->UpperBound(capacity).value());

  std::vector<AffineExpression> times;
  std::vector<AffineExpression> deltas;
  std::vector<Literal> presences;

  const int num_tasks = vars.size();
  for (int t = 0; t < num_tasks; ++t) {
    CHECK(integer_trail->IsFixed(demands[t]));
    times.push_back(repository->Start(vars[t]));
    deltas.push_back(demands[t]);
    times.push_back(repository->End(vars[t]));
    deltas.push_back(demands[t].Negated());
    if (repository->IsOptional(vars[t])) {
      presences.push_back(repository->PresenceLiteral(vars[t]));
      presences.push_back(repository->PresenceLiteral(vars[t]));
    } else {
      presences.push_back(trivial_literals->TrueLiteral());
      presences.push_back(trivial_literals->TrueLiteral());
    }
  }
  AddReservoirConstraint(enforcement_literals, times, deltas, presences, 0,
                         fixed_capacity.value(), model);
}

}  // namespace sat
}  // namespace operations_research
