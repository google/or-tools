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

#include "ortools/sat/scheduling_cuts.h"

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/util.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {
// Minimum amount of violation of the cut constraint by the solution. This
// is needed to avoid numerical issues and adding cuts with minor effect.
const double kMinCutViolation = 1e-4;

// Checks that the literals of the decomposed energy (if present) and the size
// and demand of a cumulative task are in sync.
// In some rare instances, this is not the case. In that case, it is better not
// to try to generate cuts.
bool DecomposedEnergyIsPropagated(const VariablesAssignment& assignment, int t,
                                  SchedulingConstraintHelper* helper,
                                  SchedulingDemandHelper* demands_helper) {
  const std::vector<LiteralValueValue>& decomposed_energy =
      demands_helper->DecomposedEnergies()[t];
  if (decomposed_energy.empty()) return true;

  // Checks the propagation of the exactly_one constraint on literals.
  int num_false_literals = 0;
  int num_true_literals = 0;
  for (const auto [lit, fixed_size, fixed_demand] : decomposed_energy) {
    if (assignment.LiteralIsFalse(lit)) ++num_false_literals;
    if (assignment.LiteralIsTrue(lit)) ++num_true_literals;
  }
  if (num_true_literals > 1) return false;
  if (num_true_literals == 1 &&
      num_false_literals < decomposed_energy.size() - 1) {
    return false;
  }
  if (num_false_literals == decomposed_energy.size()) return false;
  if (decomposed_energy.size() == 1 && num_true_literals != 1) return false;

  // Checks the propagations of the bounds of the size and the demand.
  IntegerValue propagated_size_min = kMaxIntegerValue;
  IntegerValue propagated_size_max = kMinIntegerValue;
  IntegerValue propagated_demand_min = kMaxIntegerValue;
  IntegerValue propagated_demand_max = kMinIntegerValue;
  for (const auto [lit, fixed_size, fixed_demand] : decomposed_energy) {
    if (assignment.LiteralIsFalse(lit)) continue;

    if (assignment.LiteralIsTrue(lit)) {
      if (fixed_size != helper->SizeMin(t) ||
          fixed_size != helper->SizeMax(t) ||
          fixed_demand != demands_helper->DemandMin(t) ||
          fixed_demand != demands_helper->DemandMax(t)) {
        return false;
      }
      return true;
    }

    if (fixed_size < helper->SizeMin(t) || fixed_size > helper->SizeMax(t) ||
        fixed_demand < demands_helper->DemandMin(t) ||
        fixed_demand > demands_helper->DemandMax(t)) {
      return false;
    }
    propagated_size_min = std::min(propagated_size_min, fixed_size);
    propagated_size_max = std::max(propagated_size_max, fixed_size);
    propagated_demand_min = std::min(propagated_demand_min, fixed_demand);
    propagated_demand_max = std::max(propagated_demand_max, fixed_demand);
  }

  if (propagated_size_min != helper->SizeMin(t) ||
      propagated_size_max != helper->SizeMax(t) ||
      propagated_demand_min != demands_helper->DemandMin(t) ||
      propagated_demand_max != demands_helper->DemandMax(t)) {
    return false;
  }

  return true;
}

}  // namespace

struct EnergyEvent {
  EnergyEvent(int t, SchedulingConstraintHelper* x_helper)
      : start_min(x_helper->StartMin(t)),
        start_max(x_helper->StartMax(t)),
        end_min(x_helper->EndMin(t)),
        end_max(x_helper->EndMax(t)),
        size_min(x_helper->SizeMin(t)) {}

  // Cache of the bounds of the interval
  IntegerValue start_min;
  IntegerValue start_max;
  IntegerValue end_min;
  IntegerValue end_max;
  IntegerValue size_min;

  // Cache of the bounds of the demand.
  IntegerValue demand_min;

  // The energy min of this event.
  IntegerValue energy_min;

  // If non empty, a decomposed view of the energy of this event.
  // First value in each pair is size, second is demand.
  std::vector<LiteralValueValue> decomposed_energy;
  bool use_decomposed_energy = false;

  // We need this for linearizing the energy in some cases.
  AffineExpression demand;

  // If set, this event is optional and its presence is controlled by this.
  LiteralIndex presence_literal_index = kNoLiteralIndex;

  // A linear expression which is a valid lower bound on the total energy of
  // this event. We also cache the activity of the expression to not recompute
  // it all the time.
  LinearExpression linearized_energy;
  double linearized_energy_lp_value = 0.0;

  // True if linearized_energy is not exact and a McCormick relaxation.
  bool energy_is_quadratic = false;

  // The actual value of the presence literal of the interval(s) is checked
  // when the event is created. A value of kNoLiteralIndex indicates that either
  // the interval was not optional, or that its presence literal is true at
  // level zero.
  bool IsPresent() const { return presence_literal_index == kNoLiteralIndex; }

  // Computes the mandatory minimal overlap of the interval with the time window
  // [start, end]. Model validation guarantees start_min, start_max, end_min,
  // end_max, start, end are in [-kint64max / 2, kint64max / 2], so none of the
  // differences below can overflow int64_t.
  IntegerValue GetMinOverlap(IntegerValue start, IntegerValue end) const {
    return std::max(
        std::min({end_min - start, end - start_max, size_min, end - start}),
        IntegerValue(0));
  }

  // This method expects all the other fields to have been filled before.
  // It must be called before the EnergyEvent is used.
  [[nodiscard]] bool FillEnergyLp(
      AffineExpression size,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values,
      Model* model) {
    LinearConstraintBuilder tmp_energy(model);
    if (IsPresent()) {
      if (!decomposed_energy.empty()) {
        if (!tmp_energy.AddDecomposedProduct(decomposed_energy)) return false;
      } else {
        tmp_energy.AddQuadraticLowerBound(size, demand,
                                          model->GetOrCreate<IntegerTrail>(),
                                          &energy_is_quadratic);
      }
    } else {
      if (!tmp_energy.AddLiteralTerm(Literal(presence_literal_index),
                                     energy_min)) {
        return false;
      }
    }
    if (!tmp_energy.BuildIntoExpressionAndCheckOverflow(&linearized_energy)) {
      return false;
    }
    linearized_energy_lp_value = linearized_energy.LpValue(lp_values);
    return true;
  }

  std::string DebugString() const {
    return absl::StrCat(
        "EnergyEvent(start_min = ", start_min, ", start_max = ", start_max,
        ", end_min = ", end_min, ", end_max = ", end_max, ", demand = ", demand,
        ", energy = ",
        decomposed_energy.empty()
            ? "{}"
            : absl::StrCat(decomposed_energy.size(), " terms"),
        ", presence_literal_index = ", presence_literal_index, ")");
  }
};

namespace {

// Compute the energetic contribution of a task in a given time window, and
// add it to the cut. It returns false if it tried to generate the cut, and
// failed.
[[nodiscard]] bool AddOneEvent(
    const EnergyEvent& event, IntegerValue window_start,
    IntegerValue window_end, LinearConstraintBuilder& cut,
    bool* add_energy_to_name = nullptr, bool* add_quadratic_to_name = nullptr,
    bool* add_opt_to_name = nullptr, bool* add_lifted_to_name = nullptr) {
  if (event.end_min <= window_start || event.start_max >= window_end) {
    return true;  // Event can move outside the time window.
  }

  if (event.start_min >= window_start && event.end_max <= window_end) {
    // Event is always contained by the time window.
    cut.AddLinearExpression(event.linearized_energy);

    if (event.energy_is_quadratic && add_quadratic_to_name != nullptr) {
      *add_quadratic_to_name = true;
    }
    if (add_energy_to_name != nullptr &&
        event.energy_min > event.size_min * event.demand_min) {
      *add_energy_to_name = true;
    }
    if (!event.IsPresent() && add_opt_to_name != nullptr) {
      *add_opt_to_name = true;
    }
  } else {  // The event has a mandatory overlap with the time window.
    const IntegerValue min_overlap =
        event.GetMinOverlap(window_start, window_end);
    if (min_overlap <= 0) return true;
    if (add_lifted_to_name != nullptr) *add_lifted_to_name = true;

    if (event.IsPresent()) {
      const std::vector<LiteralValueValue>& energy = event.decomposed_energy;
      if (energy.empty()) {
        cut.AddTerm(event.demand, min_overlap);
      } else {
        const IntegerValue window_size = window_end - window_start;
        for (const auto [lit, fixed_size, fixed_demand] : energy) {
          const IntegerValue alt_end_min =
              std::max(event.end_min, event.start_min + fixed_size);
          const IntegerValue alt_start_max =
              std::min(event.start_max, event.end_max - fixed_size);
          const IntegerValue energy_min =
              fixed_demand *
              std::min({alt_end_min - window_start, window_end - alt_start_max,
                        fixed_size, window_size});
          if (energy_min <= 0) continue;
          if (!cut.AddLiteralTerm(lit, energy_min)) return false;
        }
        if (add_energy_to_name != nullptr) *add_energy_to_name = true;
      }
    } else {
      if (add_opt_to_name != nullptr) *add_opt_to_name = true;
      const IntegerValue min_energy = ComputeEnergyMinInWindow(
          event.start_min, event.start_max, event.end_min, event.end_max,
          event.size_min, event.demand_min, event.decomposed_energy,
          window_start, window_end);
      if (min_energy > event.size_min * event.demand_min &&
          add_energy_to_name != nullptr) {
        *add_energy_to_name = true;
      }
      if (!cut.AddLiteralTerm(Literal(event.presence_literal_index),
                              min_energy)) {
        return false;
      }
    }
  }
  return true;
}

// Returns the list of all possible demand values for the given event.
// It returns an empty vector is the number of values is too large.
std::vector<int64_t> FindPossibleDemands(const EnergyEvent& event,
                                         const VariablesAssignment& assignment,
                                         IntegerTrail* integer_trail) {
  std::vector<int64_t> possible_demands;
  if (event.decomposed_energy.empty()) {
    if (integer_trail->IsFixed(event.demand)) {
      possible_demands.push_back(
          integer_trail->FixedValue(event.demand).value());
    } else {
      if (integer_trail->LevelZeroDomain(event.demand.var).Size() > 1000000) {
        return {};
      }
      for (const int64_t var_value :
           integer_trail->LevelZeroDomain(event.demand.var).Values()) {
        possible_demands.push_back(event.demand.ValueAt(var_value).value());
      }
    }
  } else {
    for (const auto [lit, fixed_size, fixed_demand] : event.decomposed_energy) {
      if (assignment.LiteralIsFalse(lit)) continue;
      possible_demands.push_back(fixed_demand.value());
    }
  }
  return possible_demands;
}

}  // namespace

// This cumulative energetic cut generator will split the cumulative span in 2
// regions.
//
// In the region before the min of the makespan, we will compute a more
// precise reachable profile and have a better estimation of the energy
// available between two time points. The improvement can come from two sources:
//   - subset sum indicates that the max capacity cannot be reached.
//   - sum of demands < max capacity.
//
// In the region after the min of the makespan, we will use
//    fixed_capacity * (makespan - makespan_min)
// as the available energy.
namespace {
void GenerateCumulativeEnergeticCutsWithMakespanAndFixedCapacity(
    absl::string_view cut_name,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<EnergyEvent>> events, IntegerValue capacity,
    AffineExpression makespan, TimeLimit* time_limit, Model* model,
    TopNCuts& top_n_cuts) {
  // Checks the precondition of the code.
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  DCHECK(integer_trail->IsFixed(capacity));

  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();

  // Compute relevant time points.
  // TODO(user): We could reduce this set.
  // TODO(user): we can compute the max usage between makespan_min and
  //    makespan_max.
  double max_possible_energy_lp = 0.0;
  std::vector<IntegerValue> time_points;
  std::vector<std::vector<int64_t>> possible_demands(events.size());
  const IntegerValue makespan_min = integer_trail->LowerBound(makespan);
  IntegerValue max_end_min = kMinIntegerValue;  // Used to abort early.
  IntegerValue max_end_max = kMinIntegerValue;  // Used as a sentinel.
  for (int i = 0; i < events.size(); ++i) {
    const EnergyEvent& event = *events[i];
    max_possible_energy_lp += event.linearized_energy_lp_value;
    time_points.push_back(event.start_min);
    time_points.push_back(event.start_max);
    time_points.push_back(event.end_min);
    time_points.push_back(event.end_max);
    max_end_min = std::max(max_end_min, event.end_min);
    max_end_max = std::max(max_end_max, event.end_max);
    possible_demands[i] = FindPossibleDemands(event, assignment, integer_trail);
  }
  if (makespan_min < max_end_max) {
    time_points.push_back(makespan_min);
  }
  gtl::STLSortAndRemoveDuplicates(&time_points);

  const int num_time_points = time_points.size();
  absl::flat_hash_map<IntegerValue, IntegerValue> reachable_capacity_ending_at;

  MaxBoundedSubsetSum reachable_capacity_subset_sum(capacity.value());
  for (int i = 1; i < num_time_points; ++i) {
    const IntegerValue window_start = time_points[i - 1];
    const IntegerValue window_end = time_points[i];
    reachable_capacity_subset_sum.Reset(capacity.value());
    for (int i = 0; i < events.size(); ++i) {
      const EnergyEvent& event = *events[i];
      if (event.start_min >= window_end || event.end_max <= window_start) {
        continue;
      }
      if (possible_demands[i].empty()) {  // Number of values was too large.
        // In practice, it stops the DP as the upper bound is reached.
        reachable_capacity_subset_sum.Add(capacity.value());
      } else {
        reachable_capacity_subset_sum.AddChoices(possible_demands[i]);
      }
      if (reachable_capacity_subset_sum.CurrentMax() == capacity.value()) break;
    }
    reachable_capacity_ending_at[window_end] =
        reachable_capacity_subset_sum.CurrentMax();
  }

  const double capacity_lp = ToDouble(capacity);
  const double makespan_lp = makespan.LpValue(lp_values);
  const double makespan_min_lp = ToDouble(makespan_min);
  LinearConstraintBuilder temp_builder(model);
  for (int i = 0; i + 1 < num_time_points; ++i) {
    // Checks the time limit if the problem is too big.
    if (events.size() > 50 && time_limit->LimitReached()) return;

    const IntegerValue window_start = time_points[i];
    // After max_end_min, all tasks can fit before window_start.
    if (window_start >= max_end_min) break;

    IntegerValue cumulated_max_energy = 0;
    IntegerValue cumulated_max_energy_before_makespan_min = 0;
    bool use_subset_sum = false;
    bool use_subset_sum_before_makespan_min = false;

    for (int j = i + 1; j < num_time_points; ++j) {
      const IntegerValue strip_start = time_points[j - 1];
      const IntegerValue window_end = time_points[j];
      const IntegerValue max_reachable_capacity_in_current_strip =
          reachable_capacity_ending_at[window_end];
      DCHECK_LE(max_reachable_capacity_in_current_strip, capacity);

      // Update states for the name of the generated cut.
      if (max_reachable_capacity_in_current_strip < capacity) {
        use_subset_sum = true;
        if (window_end <= makespan_min) {
          use_subset_sum_before_makespan_min = true;
        }
      }

      const IntegerValue strip_size = window_end - strip_start;
      if (!AddProductTo(strip_size, max_reachable_capacity_in_current_strip,
                        &cumulated_max_energy)) {
        break;
      }
      if (window_end <= makespan_min) {
        if (!AddProductTo(strip_size, max_reachable_capacity_in_current_strip,
                          &cumulated_max_energy_before_makespan_min)) {
          break;
        }
      }

      if (window_start >= makespan_min) {
        DCHECK_EQ(cumulated_max_energy_before_makespan_min, 0);
      }
      DCHECK_LE(cumulated_max_energy,
                CapProdI(capacity, window_end - window_start));
      const double max_energy_up_to_makespan_lp =
          (window_start <= makespan_min && window_end == max_end_max)
              ? ToDouble(cumulated_max_energy_before_makespan_min) +
                    (makespan_lp - makespan_min_lp) * capacity_lp
              : std::numeric_limits<double>::infinity();

      // We prefer using the makespan as the cut will tighten itself when the
      // objective value is improved.
      //
      // We reuse the min cut violation to allow some slack in the comparison
      // between the two computed energy values.
      const bool use_makespan =
          max_energy_up_to_makespan_lp <=
          ToDouble(cumulated_max_energy) + kMinCutViolation;
      const double available_energy_lp = use_makespan
                                             ? max_energy_up_to_makespan_lp
                                             : ToDouble(cumulated_max_energy);
      if (available_energy_lp >= max_possible_energy_lp) continue;

      bool cut_generated = true;
      bool add_opt_to_name = false;
      bool add_lifted_to_name = false;
      bool add_quadratic_to_name = false;
      bool add_energy_to_name = false;

      temp_builder.Clear();
      const bool use_subset_sum_in_cut =
          use_makespan ? use_subset_sum_before_makespan_min : use_subset_sum;

      if (use_makespan) {  // Add the energy from makespan_min to makespan.
        temp_builder.AddConstant(CapProdI(makespan_min, capacity));
        temp_builder.AddTerm(makespan, -capacity);
      }

      // Add contributions from all events.
      for (const std::unique_ptr<EnergyEvent>& event : events) {
        if (!AddOneEvent(*event, window_start, window_end, temp_builder,
                         &add_energy_to_name, &add_quadratic_to_name,
                         &add_opt_to_name, &add_lifted_to_name)) {
          cut_generated = false;
          break;  // Exit the event loop.
        }
      }

      // We can break here as any further iteration on j will hit the same
      // issue.
      if (!cut_generated) break;

      // Build the cut to evaluate its efficacy.
      const IntegerValue energy_rhs =
          use_makespan ? cumulated_max_energy_before_makespan_min
                       : cumulated_max_energy;
      LinearConstraint potential_cut;
      if (!temp_builder.BuildIntoConstraintAndCheckOverflow(
              kMinIntegerValue, energy_rhs, &potential_cut)) {
        continue;
      }

      if (potential_cut.NormalizedViolation(lp_values) >= kMinCutViolation) {
        std::string full_name(cut_name);
        if (add_energy_to_name) full_name.append("_energy");
        if (add_lifted_to_name) full_name.append("_lifted");
        if (use_makespan) full_name.append("_makespan");
        if (add_opt_to_name) full_name.append("_optional");
        if (add_quadratic_to_name) full_name.append("_quadratic");
        if (use_subset_sum_in_cut) full_name.append("_subsetsum");
        top_n_cuts.AddCut(std::move(potential_cut), full_name, lp_values);
      }
    }
  }
}

void GenerateCumulativeEnergeticCuts(
    absl::string_view cut_name,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<EnergyEvent>> events,
    const AffineExpression& capacity, TimeLimit* time_limit, Model* model,
    TopNCuts& top_n_cuts) {
  double max_possible_energy_lp = 0.0;
  for (const std::unique_ptr<EnergyEvent>& event : events) {
    max_possible_energy_lp += event->linearized_energy_lp_value;
  }

  // Currently, we look at all the possible time windows, and will push all cuts
  // in the TopNCuts object. From our observations, this generator creates only
  // a few cuts for a given run.
  //
  // The complexity of this loop is n^3. if we follow the latest research, we
  // could implement this in n log^2(n). Still, this is not visible in the
  // profile as we only call this method at the root node.
  const double capacity_lp = capacity.LpValue(lp_values);

  // Compute relevant time points.
  // TODO(user): We could reduce this set.
  absl::btree_set<IntegerValue> time_points_set;
  IntegerValue max_end_min = kMinIntegerValue;
  for (const std::unique_ptr<EnergyEvent>& event : events) {
    time_points_set.insert(event->start_min);
    time_points_set.insert(event->start_max);
    time_points_set.insert(event->end_min);
    time_points_set.insert(event->end_max);
    max_end_min = std::max(max_end_min, event->end_min);
  }
  const std::vector<IntegerValue> time_points(time_points_set.begin(),
                                              time_points_set.end());
  const int num_time_points = time_points.size();

  LinearConstraintBuilder temp_builder(model);
  for (int i = 0; i + 1 < num_time_points; ++i) {
    // Checks the time limit if the problem is too big.
    if (events.size() > 50 && time_limit->LimitReached()) return;

    const IntegerValue window_start = time_points[i];
    // After max_end_min, all tasks can fit before window_start.
    if (window_start >= max_end_min) break;

    for (int j = i + 1; j < num_time_points; ++j) {
      const IntegerValue window_end = time_points[j];
      const double available_energy_lp =
          ToDouble(window_end - window_start) * capacity_lp;
      if (available_energy_lp >= max_possible_energy_lp) break;

      bool cut_generated = true;
      bool add_opt_to_name = false;
      bool add_lifted_to_name = false;
      bool add_quadratic_to_name = false;
      bool add_energy_to_name = false;
      temp_builder.Clear();

      // Compute the max energy available for the tasks.
      temp_builder.AddTerm(capacity, window_start - window_end);

      // Add all contributions.
      for (const std::unique_ptr<EnergyEvent>& event : events) {
        if (!AddOneEvent(*event, window_start, window_end, temp_builder,
                         &add_energy_to_name, &add_quadratic_to_name,
                         &add_opt_to_name, &add_lifted_to_name)) {
          cut_generated = false;
          break;  // Exit the event loop.
        }
      }

      // We can break here as any further iteration on j will hit the same
      // issue.
      if (!cut_generated) break;

      // Build the cut to evaluate its efficacy.
      LinearConstraint potential_cut;
      if (!temp_builder.BuildIntoConstraintAndCheckOverflow(
              kMinIntegerValue, IntegerValue(0), &potential_cut)) {
        continue;
      }

      if (potential_cut.NormalizedViolation(lp_values) >= kMinCutViolation) {
        std::string full_name(cut_name);
        if (add_energy_to_name) full_name.append("_energy");
        if (add_lifted_to_name) full_name.append("_lifted");
        if (add_opt_to_name) full_name.append("_optional");
        if (add_quadratic_to_name) full_name.append("_quadratic");
        top_n_cuts.AddCut(std::move(potential_cut), full_name, lp_values);
      }
    }
  }
}
}  // namespace

CutGenerator CreateCumulativeEnergyCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity,
    const std::optional<AffineExpression>& makespan, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AppendVariablesFromCapacityAndDemands(capacity, demands_helper, model,
                                        &result.vars);
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kSize | IntegerVariablesToAddMask::kPresence);
  if (makespan.has_value() && !makespan.value().IsConstant()) {
    result.vars.push_back(makespan.value().var);
  }
  gtl::STLSortAndRemoveDuplicates(&result.vars);
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  TimeLimit* time_limit = model->GetOrCreate<TimeLimit>();
  SatSolver* sat_solver = model->GetOrCreate<SatSolver>();

  result.generate_cuts = [makespan, capacity, demands_helper, helper,
                          integer_trail, time_limit, sat_solver,
                          model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;
    if (!demands_helper->CacheAllEnergyValues()) return true;

    const auto& lp_values = manager->LpValues();
    const VariablesAssignment& assignment = sat_solver->Assignment();

    std::vector<std::unique_ptr<EnergyEvent>> events;
    for (int i = 0; i < helper->NumTasks(); ++i) {
      if (helper->IsAbsent(i)) continue;
      // TODO(user): use level 0 bounds ?
      if (demands_helper->DemandMax(i) == 0 || helper->SizeMin(i) == 0) {
        continue;
      }
      if (!DecomposedEnergyIsPropagated(assignment, i, helper,
                                        demands_helper)) {
        return true;  // Propagation did not reach a fixed point. Abort.
      }

      auto e = std::make_unique<EnergyEvent>(i, helper);
      e->demand = demands_helper->Demands()[i];
      e->demand_min = demands_helper->DemandMin(i);
      e->decomposed_energy = demands_helper->DecomposedEnergies()[i];
      if (e->decomposed_energy.size() == 1) {
        // We know it was propagated correctly. We can remove this field.
        e->decomposed_energy.clear();
      }
      e->energy_min = demands_helper->EnergyMin(i);
      e->energy_is_quadratic = demands_helper->EnergyIsQuadratic(i);
      if (!helper->IsPresent(i)) {
        e->presence_literal_index = helper->PresenceLiteral(i).Index();
      }
      // We can always skip events.
      if (!e->FillEnergyLp(helper->Sizes()[i], lp_values, model)) continue;
      events.push_back(std::move(e));
    }

    TopNCuts top_n_cuts(5);
    std::vector<absl::Span<std::unique_ptr<EnergyEvent>>> disjoint_events =
        SplitEventsInIndendentSets(events);
    // Can we pass cluster as const? It would mean sorting before.
    for (const absl::Span<std::unique_ptr<EnergyEvent>> cluster :
         disjoint_events) {
      if (makespan.has_value() && integer_trail->IsFixed(capacity)) {
        GenerateCumulativeEnergeticCutsWithMakespanAndFixedCapacity(
            "CumulativeEnergyM", lp_values, cluster,
            integer_trail->FixedValue(capacity), makespan.value(), time_limit,
            model, top_n_cuts);

      } else {
        GenerateCumulativeEnergeticCuts("CumulativeEnergy", lp_values, cluster,
                                        capacity, time_limit, model,
                                        top_n_cuts);
      }
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };

  return result;
}

CutGenerator CreateNoOverlapEnergyCutGenerator(
    SchedulingConstraintHelper* helper,
    const std::optional<AffineExpression>& makespan, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kSize | IntegerVariablesToAddMask::kPresence);
  if (makespan.has_value() && !makespan.value().IsConstant()) {
    result.vars.push_back(makespan.value().var);
  }
  gtl::STLSortAndRemoveDuplicates(&result.vars);
  TimeLimit* time_limit = model->GetOrCreate<TimeLimit>();

  result.generate_cuts = [makespan, helper, time_limit,
                          model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;

    const auto& lp_values = manager->LpValues();
    std::vector<std::unique_ptr<EnergyEvent>> events;
    for (int i = 0; i < helper->NumTasks(); ++i) {
      if (helper->IsAbsent(i)) continue;
      if (helper->SizeMin(i) == 0) continue;

      auto e = std::make_unique<EnergyEvent>(i, helper);
      e->demand = IntegerValue(1);
      e->demand_min = IntegerValue(1);
      e->energy_min = e->size_min;
      if (!helper->IsPresent(i)) {
        e->presence_literal_index = helper->PresenceLiteral(i).Index();
      }
      // We can always skip events.
      if (!e->FillEnergyLp(helper->Sizes()[i], lp_values, model)) continue;
      events.push_back(std::move(e));
    }

    TopNCuts top_n_cuts(5);
    std::vector<absl::Span<std::unique_ptr<EnergyEvent>>> disjoint_events =
        SplitEventsInIndendentSets(events);
    for (const absl::Span<std::unique_ptr<EnergyEvent>> cluster :
         disjoint_events) {
      if (makespan.has_value()) {
        GenerateCumulativeEnergeticCutsWithMakespanAndFixedCapacity(
            "NoOverlapEnergyM", lp_values, cluster,
            /*capacity=*/IntegerValue(1), makespan.value(), time_limit, model,
            top_n_cuts);
      } else {
        GenerateCumulativeEnergeticCuts("NoOverlapEnergy", lp_values, cluster,
                                        /*capacity=*/IntegerValue(1),
                                        time_limit, model, top_n_cuts);
      }
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };
  return result;
}

CutGenerator CreateCumulativeTimeTableCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AppendVariablesFromCapacityAndDemands(capacity, demands_helper, model,
                                        &result.vars);
  AddIntegerVariableFromIntervals(helper, model, &result.vars,
                                  IntegerVariablesToAddMask::kPresence);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  struct TimeTableEvent {
    int interval_index;
    IntegerValue time;
    LinearExpression demand;
    double demand_lp = 0.0;
    bool is_positive = false;
    bool use_decomposed_energy_min = false;
    bool is_optional = false;
  };

  SatSolver* sat_solver = model->GetOrCreate<SatSolver>();
  result.generate_cuts = [helper, capacity, demands_helper, sat_solver,
                          model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;
    if (!demands_helper->CacheAllEnergyValues()) return true;

    TopNCuts top_n_cuts(5);
    std::vector<std::unique_ptr<TimeTableEvent>> events;
    const auto& lp_values = manager->LpValues();
    if (lp_values.empty()) return true;  // No linear relaxation.
    const double capacity_lp = capacity.LpValue(lp_values);
    const VariablesAssignment& assignment = sat_solver->Assignment();

    // Iterate through the intervals. If start_max < end_min, the demand
    // is mandatory.
    for (int i = 0; i < helper->NumTasks(); ++i) {
      if (helper->IsAbsent(i)) continue;
      if (!DecomposedEnergyIsPropagated(assignment, i, helper,
                                        demands_helper)) {
        return true;  // Propagation did not reach a fixed point. Abort.
      }

      const IntegerValue start_max = helper->StartMax(i);
      const IntegerValue end_min = helper->EndMin(i);

      if (start_max >= end_min) continue;

      auto e1 = std::make_unique<TimeTableEvent>();
      e1->interval_index = i;
      e1->time = start_max;
      {
        LinearConstraintBuilder builder(model);
        // Ignore the interval if the linearized demand fails.
        if (!demands_helper->AddLinearizedDemand(i, &builder)) continue;
        if (!builder.BuildIntoExpressionAndCheckOverflow(&e1->demand)) continue;
      }
      e1->demand_lp = e1->demand.LpValue(lp_values);
      e1->is_positive = true;
      e1->is_optional = !helper->IsPresent(i);
      e1->use_decomposed_energy_min =
          !e1->is_optional && !demands_helper->DecomposedEnergies()[i].empty();

      auto e2 = std::make_unique<TimeTableEvent>(*e1);
      e2->time = end_min;
      e2->is_positive = false;

      events.push_back(std::move(e1));
      events.push_back(std::move(e2));
    }

    // Sort events by time.
    // It is also important that all positive events with the same time as
    // negative events appear after for the correctness of the algo below.
    absl::c_stable_sort(events, [](const std::unique_ptr<TimeTableEvent>& i,
                                   const std::unique_ptr<TimeTableEvent>& j) {
      return std::tie(i->time, i->is_positive) <
             std::tie(j->time, j->is_positive);
    });

    double sum_of_demand_lp = 0.0;
    bool positive_event_added_since_last_check = false;
    for (int i = 0; i < events.size(); ++i) {
      const TimeTableEvent* e = events[i].get();
      if (e->is_positive) {
        positive_event_added_since_last_check = true;
        sum_of_demand_lp += e->demand_lp;
        continue;
      }

      if (positive_event_added_since_last_check) {
        // Reset positive event added. We do not want to create cuts for
        // each negative event in sequence.
        positive_event_added_since_last_check = false;

        if (sum_of_demand_lp >= capacity_lp + kMinCutViolation) {
          // Create cut.
          bool use_decomposed_energy_min = false;
          bool use_optional = false;
          LinearConstraintBuilder cut(model, kMinIntegerValue, IntegerValue(0));
          cut.AddTerm(capacity, IntegerValue(-1));
          // The i-th event, which is a negative event, follows a positive
          // event. We must ignore it in our cut generation.
          DCHECK(!events[i]->is_positive);
          const IntegerValue time_point = events[i - 1]->time;

          for (int j = 0; j < i; ++j) {
            const TimeTableEvent* cut_event = events[j].get();
            const int t = cut_event->interval_index;
            DCHECK_LE(helper->StartMax(t), time_point);
            if (!cut_event->is_positive || helper->EndMin(t) <= time_point) {
              continue;
            }

            cut.AddLinearExpression(cut_event->demand, IntegerValue(1));
            use_decomposed_energy_min |= cut_event->use_decomposed_energy_min;
            use_optional |= cut_event->is_optional;
          }

          std::string cut_name = "CumulativeTimeTable";
          if (use_optional) cut_name += "_optional";
          if (use_decomposed_energy_min) cut_name += "_energy";
          LinearConstraint built_cut;
          if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
            top_n_cuts.AddCut(std::move(built_cut), cut_name, lp_values);
          }
        }
      }

      // The demand_lp was added in case of a positive event. We need to
      // remove it for a negative event.
      sum_of_demand_lp -= e->demand_lp;
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };
  return result;
}

// Cached Information about one interval.
// Note that everything must correspond to level zero bounds, otherwise the
// generated cuts are not valid.

struct CachedIntervalData {
  CachedIntervalData(int t, SchedulingConstraintHelper* helper)
      : start_min(helper->StartMin(t)),
        start_max(helper->StartMax(t)),
        start(helper->Starts()[t]),
        end_min(helper->EndMin(t)),
        end_max(helper->EndMax(t)),
        end(helper->Ends()[t]),
        size_min(helper->SizeMin(t)) {}

  IntegerValue start_min;
  IntegerValue start_max;
  AffineExpression start;
  IntegerValue end_min;
  IntegerValue end_max;
  AffineExpression end;
  IntegerValue size_min;

  IntegerValue demand_min;
};

namespace {
void GenerateCutsBetweenPairOfNonOverlappingTasks(
    absl::string_view cut_name, bool ignore_zero_size_intervals,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<CachedIntervalData>> events,
    IntegerValue capacity_max, Model* model, TopNCuts& top_n_cuts) {
  const int num_events = events.size();
  if (num_events <= 1) return;

  absl::c_stable_sort(events,
                      [](const std::unique_ptr<CachedIntervalData>& e1,
                         const std::unique_ptr<CachedIntervalData>& e2) {
                        return std::tie(e1->start_min, e1->end_max) <
                               std::tie(e2->start_min, e2->end_max);
                      });

  // Balas disjunctive cuts on 2 tasks a and b:
  //   start_1 * (duration_1 + start_min_1 - start_min_2) +
  //   start_2 * (duration_2 + start_min_2 - start_min_1) >=
  //       duration_1 * duration_2 +
  //       start_min_1 * duration_2 +
  //       start_min_2 * duration_1
  // From: David L. Applegate, William J. Cook:
  //   A Computational Study of the Job-Shop Scheduling Problem. 149-156
  //   INFORMS Journal on Computing, Volume 3, Number 1, Winter 1991
  const auto add_balas_disjunctive_cut =
      [&](absl::string_view local_cut_name, IntegerValue start_min_1,
          IntegerValue duration_min_1, AffineExpression start_1,
          IntegerValue start_min_2, IntegerValue duration_min_2,
          AffineExpression start_2) {
        // Checks hypothesis from the cut.
        if (start_min_2 >= start_min_1 + duration_min_1 ||
            start_min_1 >= start_min_2 + duration_min_2) {
          return;
        }
        const IntegerValue coeff_1 = duration_min_1 + start_min_1 - start_min_2;
        const IntegerValue coeff_2 = duration_min_2 + start_min_2 - start_min_1;
        IntegerValue rhs(0);
        if (!AddProductTo(duration_min_1, duration_min_2, &rhs) ||
            !AddProductTo(duration_min_1, start_min_2, &rhs) ||
            !AddProductTo(duration_min_2, start_min_1, &rhs)) {
          return;
        }

        if (ToDouble(coeff_1) * start_1.LpValue(lp_values) +
                ToDouble(coeff_2) * start_2.LpValue(lp_values) <=
            ToDouble(rhs) - kMinCutViolation) {
          LinearConstraintBuilder cut(model, rhs, kMaxIntegerValue);
          cut.AddTerm(start_1, coeff_1);
          cut.AddTerm(start_2, coeff_2);
          LinearConstraint built_cut;
          if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
            top_n_cuts.AddCut(std::move(built_cut), local_cut_name, lp_values);
          }
        }
      };

  for (int i = 0; i + 1 < num_events; ++i) {
    const CachedIntervalData* e1 = events[i].get();
    for (int j = i + 1; j < num_events; ++j) {
      const CachedIntervalData* e2 = events[j].get();
      if (e2->start_min >= e1->end_max) break;  // Break out of the index2 loop.

      // Encode only the interesting pairs.
      if (e1->demand_min + e2->demand_min <= capacity_max) continue;

      if (ignore_zero_size_intervals &&
          (e1->size_min <= 0 || e2->size_min <= 0)) {
        continue;
      }

      const bool interval_1_can_precede_2 = e1->end_min <= e2->start_max;
      const bool interval_2_can_precede_1 = e2->end_min <= e1->start_max;

      if (!interval_2_can_precede_1) {
        if (e1->end.LpValue(lp_values) >=
            e2->start.LpValue(lp_values) + kMinCutViolation) {
          // interval_1.end <= interval_2.start
          LinearConstraintBuilder cut(model, kMinIntegerValue, IntegerValue(0));
          cut.AddTerm(e1->end, IntegerValue(1));
          cut.AddTerm(e2->start, IntegerValue(-1));
          LinearConstraint built_cut;
          if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
            top_n_cuts.AddCut(std::move(built_cut),
                              absl::StrCat(cut_name, "DetectedPrecedence"),
                              lp_values);
          }
        }
      } else if (!interval_1_can_precede_2) {
        if (e2->end.LpValue(lp_values) >=
            e1->start.LpValue(lp_values) + kMinCutViolation) {
          // interval_2.end <= interval_1.start
          LinearConstraintBuilder cut(model, kMinIntegerValue, IntegerValue(0));
          cut.AddTerm(e2->end, IntegerValue(1));
          cut.AddTerm(e1->start, IntegerValue(-1));
          LinearConstraint built_cut;
          if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
            top_n_cuts.AddCut(std::move(built_cut),
                              absl::StrCat(cut_name, "DetectedPrecedence"),
                              lp_values);
          }
        }
      } else {
        add_balas_disjunctive_cut(absl::StrCat(cut_name, "DisjunctionOnStart"),
                                  e1->start_min, e1->size_min, e1->start,
                                  e2->start_min, e2->size_min, e2->start);
        add_balas_disjunctive_cut(absl::StrCat(cut_name, "DisjunctionOnEnd"),
                                  -e1->end_max, e1->size_min, e1->end.Negated(),
                                  -e2->end_max, e2->size_min,
                                  e2->end.Negated());
      }
    }
  }
}
}  // namespace

CutGenerator CreateCumulativePrecedenceCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AppendVariablesFromCapacityAndDemands(capacity, demands_helper, model,
                                        &result.vars);
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kEnd | IntegerVariablesToAddMask::kStart);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  result.generate_cuts = [integer_trail, helper, demands_helper, capacity,
                          model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;

    std::vector<std::unique_ptr<CachedIntervalData>> events;
    for (int t = 0; t < helper->NumTasks(); ++t) {
      if (!helper->IsPresent(t)) continue;
      auto event = std::make_unique<CachedIntervalData>(t, helper);
      event->demand_min = demands_helper->DemandMin(t);
      events.push_back(std::move(event));
    }

    const IntegerValue capacity_max = integer_trail->UpperBound(capacity);

    TopNCuts top_n_cuts(5);
    std::vector<absl::Span<std::unique_ptr<CachedIntervalData>>>
        disjoint_events = SplitEventsInIndendentSets(events);
    for (absl::Span<std::unique_ptr<CachedIntervalData>> cluster :
         disjoint_events) {
      GenerateCutsBetweenPairOfNonOverlappingTasks(
          "Cumulative", /* ignore_zero_size_intervals= */ true,
          manager->LpValues(), cluster, capacity_max, model, top_n_cuts);
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };
  return result;
}

CutGenerator CreateNoOverlapPrecedenceCutGenerator(
    SchedulingConstraintHelper* helper, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kEnd | IntegerVariablesToAddMask::kStart);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  result.generate_cuts = [helper, model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;

    std::vector<std::unique_ptr<CachedIntervalData>> events;
    for (int t = 0; t < helper->NumTasks(); ++t) {
      if (!helper->IsPresent(t)) continue;
      auto event = std::make_unique<CachedIntervalData>(t, helper);
      event->demand_min = IntegerValue(1);
      events.push_back(std::move(event));
    }

    TopNCuts top_n_cuts(5);
    std::vector<absl::Span<std::unique_ptr<CachedIntervalData>>>
        disjoint_events = SplitEventsInIndendentSets(events);
    for (absl::Span<std::unique_ptr<CachedIntervalData>> cluster :
         disjoint_events) {
      GenerateCutsBetweenPairOfNonOverlappingTasks(
          "NoOverlap", /* ignore_zero_size_intervals= */ false,
          manager->LpValues(), cluster, IntegerValue(1), model, top_n_cuts);
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };

  return result;
}

CompletionTimeEvent::CompletionTimeEvent(int t,
                                         SchedulingConstraintHelper* helper,
                                         SchedulingDemandHelper* demands_helper)
    : task_index(t),
      start_min(helper->StartMin(t)),
      start_max(helper->StartMax(t)),
      end_min(helper->EndMin(t)),
      end_max(helper->EndMax(t)),
      orig_start_min(helper->StartMin(t)),
      orig_end_min(helper->EndMin(t)),
      size_min(helper->SizeMin(t)),
      untrimmed_size_min(helper->SizeMin(t)),
      start(helper->Starts()[t]),
      end(helper->Ends()[t]) {
  if (demands_helper == nullptr) {
    demand_min = 1;
    demand_is_fixed = true;
    energy_min = size_min;
    use_decomposed_energy_min = false;
  } else {
    demand_min = demands_helper->DemandMin(t);
    demand_is_fixed = demands_helper->DemandIsFixed(t);
    const IntegerValue base_energy_min = CapProdI(demand_min, size_min);
    energy_min = std::max(base_energy_min, demands_helper->EnergyMin(t));
    use_decomposed_energy_min = energy_min > base_energy_min;
    decomposed_energy = demands_helper->DecomposedEnergies()[t];
    if (decomposed_energy.size() == 1) {
      // We know everything is propagated, we can remove this field.
      decomposed_energy.clear();
    }
  }
}

std::string CompletionTimeEvent::DebugString() const {
  return absl::StrCat(
      "CompletionTimeEvent(task_index = ", task_index,
      ", start_min = ", start_min, ", start_max = ", start_max,
      ", size_min = ", size_min, ", end = ", end, ", lp_end = ", lp_end,
      ", size_min = ", size_min, " demand_min = ", demand_min,
      ", demand_is_fixed = ", demand_is_fixed, ", energy_min = ", energy_min,
      ", use_decomposed_energy_min = ", use_decomposed_energy_min,
      ", lifted = ", lifted, ", decomposed_energy = [",
      absl::StrJoin(decomposed_energy, ", ",
                    [](std::string* out, const LiteralValueValue& e) {
                      absl::StrAppend(out, e.left_value, " * ", e.right_value);
                    }),
      "]");
}

void CtExhaustiveHelper::Init(
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events, Model* model) {
  max_task_index_ = 0;
  if (events.empty()) return;

  // Remap events to dense cluster-local indices `0..events.size() - 1` so
  // `predecessors_` and scratch buffers stay O(|cluster|) across disjoint
  // clusters instead of O(num_tasks) per cluster.
  for (int i = 0; i < events.size(); ++i) {
    events[i]->task_index = i;
  }
  max_task_index_ = static_cast<int>(events.size()) - 1;
  BuildPredecessors(events, model);
  VLOG(2) << "num_tasks:" << max_task_index_ + 1
          << " num_precedences:" << predecessors_.num_entries()
          << " predecessors size:" << predecessors_.size();
}

void CtExhaustiveHelper::BuildPredecessors(
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events, Model* model) {
  predecessors_.clear();
  predecessor_min_delays_.clear();
  if (events.size() <= 1 || events.size() > 100) return;

  RootLevelLinear2Bounds* root_level_bounds =
      model->GetOrCreate<RootLevelLinear2Bounds>();

  std::vector<const CompletionTimeEvent*> sorted_events;
  sorted_events.reserve(events.size());
  for (const auto& event : events) {
    sorted_events.push_back(event.get());
  }
  std::sort(sorted_events.begin(), sorted_events.end(),
            [](const CompletionTimeEvent* a, const CompletionTimeEvent* b) {
              return a->task_index < b->task_index;
            });

  const int n = sorted_events.size();
  std::vector<std::vector<bool>> reach(n, std::vector<bool>(n, false));
  std::vector<std::vector<IntegerValue>> min_delay(
      n, std::vector<IntegerValue>(n, IntegerValue(0)));
  bool has_any_pred = false;
  for (int i = 0; i < n; ++i) {
    const CompletionTimeEvent* e1 = sorted_events[i];
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      const CompletionTimeEvent* e2 = sorted_events[j];
      // Extract `end(e2) + delay <= start(e1)` at root level. In canonical
      // form `gcd * expr <= rhs`, `expr <= expr_ub` gives exact residual delay
      // `rhs - gcd * expr_ub >= 0`.
      LinearExpression2 expr(e2->end.var, e1->start.var, e2->end.coeff,
                             -e1->start.coeff);
      const IntegerValue rhs = e1->start.constant - e2->end.constant;
      expr.SimpleCanonicalization();
      const IntegerValue gcd = expr.DivideByGcd();
      const IntegerValue ub = FloorRatio(rhs, gcd);
      if (root_level_bounds->GetLevelZeroStatus(expr, kMinIntegerValue, ub) ==
          RelationStatus::IS_TRUE) {
        reach[j][i] = true;
        has_any_pred = true;
        const IntegerValue expr_ub =
            root_level_bounds->LevelZeroUpperBound(expr);
        const IntegerValue scaled_ub = CapProdI(gcd, expr_ub);
        if (!AtMinOrMaxInt64I(scaled_ub)) {
          const IntegerValue delay = CapSubI(rhs, scaled_ub);
          if (!AtMinOrMaxInt64I(delay) && delay > 0) {
            min_delay[j][i] = delay;
          }
        }
      }
    }
  }
  if (!has_any_pred) return;

  // Compute transitive closure and longest-path delays: `u -> k -> v` implies
  // `end(u) + d(u, k) + size_min(k) + d(k, v) <= start(v)` along DAG paths.
  for (int k = 0; k < n; ++k) {
    const IntegerValue size_k = sorted_events[k]->untrimmed_size_min;
    for (int u = 0; u < n; ++u) {
      if (u == k || !reach[u][k]) continue;
      for (int v = 0; v < n; ++v) {
        if (v == u || v == k || !reach[k][v]) continue;
        reach[u][v] = true;
        if (reach[v][u]) continue;  // Do not inflate delays on cycles.
        const IntegerValue transitive_delay =
            CapAddI(CapAddI(min_delay[u][k], size_k), min_delay[k][v]);
        if (!AtMinOrMaxInt64I(transitive_delay)) {
          min_delay[u][v] = std::max(min_delay[u][v], transitive_delay);
        }
      }
    }
  }

  predecessors_.reserve(max_task_index_ + 1);
  predecessor_min_delays_.reserve(max_task_index_ + 1);
  for (int i = 0; i < n; ++i) {
    const int t = sorted_events[i]->task_index;
    bool has_pred = false;
    for (int j = 0; j < n; ++j) {
      if (reach[j][i]) {
        has_pred = true;
        break;
      }
    }
    if (!has_pred) continue;
    while (predecessors_.size() <= t) {
      predecessors_.Add({});
      predecessor_min_delays_.Add({});
    }
    // `sorted_events` is sorted by `task_index`, keeping each
    // `predecessors_[t]` sorted for binary search in
    // `IsPredecessor`/`MinDelay`.
    for (int j = 0; j < n; ++j) {
      if (reach[j][i]) {
        predecessors_.AppendToLastVector(sorted_events[j]->task_index);
        predecessor_min_delays_.AppendToLastVector(min_delay[j][i]);
      }
    }
  }
}

bool CtExhaustiveHelper::IsPredecessor(int pred_task, int succ_task) const {
  if (succ_task < 0 || succ_task >= predecessors_.size()) return false;
  const absl::Span<const int> preds = predecessors_[succ_task];
  return std::binary_search(preds.begin(), preds.end(), pred_task);
}

IntegerValue CtExhaustiveHelper::MinDelay(int pred_task, int succ_task) const {
  if (succ_task < 0 || succ_task >= predecessors_.size()) {
    return IntegerValue(0);
  }
  const absl::Span<const int> preds = predecessors_[succ_task];
  const auto it = std::lower_bound(preds.begin(), preds.end(), pred_task);
  if (it == preds.end() || *it != pred_task) return IntegerValue(0);
  return predecessor_min_delays_[succ_task][it - preds.begin()];
}

bool CtExhaustiveHelper::PermutationIsCompatibleWithPrecedences(
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
    absl::Span<const int> permutation) {
  if (predecessors_.num_entries() == 0) return true;
  visited_.assign(max_task_index_ + 1, false);
  for (int i = permutation.size() - 1; i >= 0; --i) {
    const CompletionTimeEvent* event = events[permutation[i]].get();
    if (event->task_index >= predecessors_.size()) continue;
    for (const int predecessor : predecessors_[event->task_index]) {
      if (visited_[predecessor]) return false;
    }
    visited_[event->task_index] = true;
  }
  return true;
}

namespace {

// Returns false and sets overflow to true if one of the sums overflows.
bool ComputeWeightedSumOfEndMinsOfOnePermutationForNoOverlap(
    absl::Span<CompletionTimeEvent*> events, absl::Span<const int> permutation,
    CtExhaustiveHelper& helper, IntegerValue& sum_of_ends,
    IntegerValue& sum_of_weighted_ends, bool& overflow,
    bool& unweighted_use_prec, bool& weighted_use_prec) {
  // Reset the two sums.
  sum_of_ends = 0;
  sum_of_weighted_ends = 0;
  unweighted_use_prec = false;
  weighted_use_prec = false;

  const bool has_precedences = helper.predecessors().num_entries() > 0;
  if (has_precedences) {
    helper.assigned_starts_.assign(helper.max_task_index() + 1,
                                   kMinIntegerValue);
    helper.assigned_ends_.assign(helper.max_task_index() + 1, kMinIntegerValue);
  }

  // Loop over the permutation.
  IntegerValue end_min_of_previous_task = kMinIntegerValue;
  for (const int index : permutation) {
    const CompletionTimeEvent* event = events[index];
    IntegerValue task_start_min =
        std::max(event->start_min, end_min_of_previous_task);
    const IntegerValue unforced_start_min = task_start_min;
    if (has_precedences && event->task_index < helper.predecessors().size()) {
      const absl::Span<const int> preds =
          helper.predecessors()[event->task_index];
      const absl::Span<const IntegerValue> delays =
          helper.predecessor_min_delays()[event->task_index];
      for (int k = 0; k < preds.size(); ++k) {
        const int predecessor = preds[k];
        if (helper.assigned_ends_[predecessor] == kMinIntegerValue) continue;
        const IntegerValue min_start =
            CapAddI(helper.assigned_ends_[predecessor], delays[k]);
        if (!AtMinOrMaxInt64I(min_start) && min_start > task_start_min) {
          task_start_min = min_start;
          unweighted_use_prec = true;
          weighted_use_prec = true;
        } else if (helper.assigned_ends_[predecessor] > event->start_min) {
          // Even when the delay itself did not push `task_start_min`,
          // forbidding `event` before `predecessor` could only tighten the
          // optimal bound if putting `event` earlier would improve its
          // objective term (broader window, shorter duration, or smaller Smith
          // ratio `size / energy`).
          const CompletionTimeEvent* pred_event =
              events[helper.task_to_index_[predecessor]];
          if (pred_event->start_max >= event->start_min + event->size_min) {
            if (event->start_min < helper.assigned_starts_[predecessor] ||
                pred_event->start_max > event->start_max ||
                event->size_min < pred_event->size_min) {
              unweighted_use_prec = true;
            }
            if (event->start_min < helper.assigned_starts_[predecessor] ||
                pred_event->start_max > event->start_max ||
                CapProdI(event->size_min, pred_event->energy_min) <
                    CapProdI(pred_event->size_min, event->energy_min)) {
              weighted_use_prec = true;
            }
          }
        }
      }
    }
    if (event->start_max < task_start_min) {
      if (unforced_start_min <= event->start_max) {
        unweighted_use_prec = true;
        weighted_use_prec = true;
      }
      return false;  // Infeasible.
    }

    end_min_of_previous_task = task_start_min + event->size_min;
    if (has_precedences) {
      helper.assigned_starts_[event->task_index] = task_start_min;
      helper.assigned_ends_[event->task_index] = end_min_of_previous_task;
    }
    if (!AddTo(end_min_of_previous_task, &sum_of_ends) ||
        !AddProductTo(event->energy_min, end_min_of_previous_task,
                      &sum_of_weighted_ends) ||
        AtMinOrMaxInt64I(sum_of_ends) ||
        AtMinOrMaxInt64I(sum_of_weighted_ends)) {
      overflow = true;
      return false;
    }
  }
  return true;
}

// This function packs all events in a cumulative of capacity 'capacity_max'
// following the given permutation. It returns the sum of end mins and the sum
// of end mins weighted by event->energy_min.
//
// It ensures that if event_j is after event_i in the permutation, then
// event_j starts exactly at the same time or after event_i.
//
// It returns false if one event cannot start before event->start_max, or if
// one of the sums overflows (in which case overflow is set to true).
bool ComputeWeightedSumOfEndMinsOfOnePermutation(
    absl::Span<CompletionTimeEvent*> events, absl::Span<const int> permutation,
    IntegerValue capacity_max, CtExhaustiveHelper& helper,
    IntegerValue& sum_of_ends, IntegerValue& sum_of_weighted_ends,
    bool& overflow, bool& unweighted_use_prec, bool& weighted_use_prec) {
  DCHECK_EQ(permutation.size(), events.size());

  // Reject infeasible demands before scanning `helper.profile_` (whose
  // sentinel carries `capacity_max`) or entering the NoOverlap fast path.
  for (const int index : permutation) {
    if (events[index]->demand_min > capacity_max) return false;
  }

  if (capacity_max == 1) {
    return ComputeWeightedSumOfEndMinsOfOnePermutationForNoOverlap(
        events, permutation, helper, sum_of_ends, sum_of_weighted_ends,
        overflow, unweighted_use_prec, weighted_use_prec);
  }

  // Reset the two sums.
  sum_of_ends = 0;
  sum_of_weighted_ends = 0;
  unweighted_use_prec = false;
  weighted_use_prec = false;

  // Quick check to see if the permutation is feasible:
  // ei = events[permutation[i]], ej = events[permutation[j]], i < j
  // - start_max(ej) >= start_min(ei)
  IntegerValue demand_min_of_previous_task = 0;
  IntegerValue start_min_of_previous_task = kMinIntegerValue;
  IntegerValue end_min_of_previous_task = kMinIntegerValue;
  for (const int index : permutation) {
    const CompletionTimeEvent* event = events[index];
    const IntegerValue threshold = std::max(
        event->start_min,
        (event->demand_min + demand_min_of_previous_task > capacity_max)
            ? end_min_of_previous_task
            : start_min_of_previous_task);
    if (event->start_max < threshold) {
      return false;
    }

    start_min_of_previous_task = threshold;
    end_min_of_previous_task = threshold + event->size_min;
    demand_min_of_previous_task = event->demand_min;
  }

  // The profile (and new profile) is a set of (time, capa_left) pairs,
  // ordered by increasing time and capa_left.
  helper.profile_.clear();
  helper.profile_.emplace_back(kMinIntegerValue, capacity_max);
  helper.profile_.emplace_back(kMaxIntegerValue, capacity_max);

  // Loop over the permutation.
  helper.assigned_starts_.assign(helper.max_task_index() + 1, kMinIntegerValue);
  helper.assigned_ends_.assign(helper.max_task_index() + 1, kMinIntegerValue);
  IntegerValue start_of_previous_task = kMinIntegerValue;
  for (const int index : permutation) {
    const CompletionTimeEvent* event = events[index];
    const IntegerValue start_min =
        std::max(event->start_min, start_of_previous_task);

    // Iterate on the profile to find the step that contains start_min.
    // Then push until we find a step with enough capacity.
    auto profile_it = helper.profile_.begin();
    while ((profile_it + 1)->first <= start_min ||
           profile_it->second < event->demand_min) {
      ++profile_it;
    }

    IntegerValue actual_start = std::max(start_min, profile_it->first);
    const IntegerValue initial_start_min = actual_start;

    // Propagate precedences.
    //
    // helper.predecessors() can be truncated. We need to be careful here.
    if (event->task_index < helper.predecessors().size()) {
      const absl::Span<const int> preds =
          helper.predecessors()[event->task_index];
      const absl::Span<const IntegerValue> delays =
          helper.predecessor_min_delays()[event->task_index];
      for (int k = 0; k < preds.size(); ++k) {
        const int predecessor = preds[k];
        if (helper.assigned_ends_[predecessor] == kMinIntegerValue) continue;
        const IntegerValue min_start =
            CapAddI(helper.assigned_ends_[predecessor], delays[k]);
        if (!AtMinOrMaxInt64I(min_start) && min_start > actual_start) {
          actual_start = min_start;
        } else if (actual_start > event->start_min &&
                   helper.assigned_ends_[predecessor] > event->start_min) {
          // Track whether disallowing `event` before `predecessor` affected the
          // optimal schedule even without a direct delay push.
          const CompletionTimeEvent* pred_event =
              events[helper.task_to_index_[predecessor]];
          if (pred_event->start_max >= event->start_min) {
            if (event->start_min < helper.assigned_starts_[predecessor] ||
                pred_event->start_max > event->start_max ||
                event->size_min < pred_event->size_min) {
              unweighted_use_prec = true;
            }
            if (event->start_min < helper.assigned_starts_[predecessor] ||
                pred_event->start_max > event->start_max ||
                CapProdI(event->size_min, pred_event->energy_min) <
                    CapProdI(pred_event->size_min, event->energy_min)) {
              weighted_use_prec = true;
            }
          }
        }
      }
    }

    if (actual_start > initial_start_min) {
      unweighted_use_prec = true;
      weighted_use_prec = true;
    }

    // Check against event->start_max before advancing profile_it so an
    // out-of-range precedence push cannot walk past the kMaxIntegerValue
    // sentinel.
    if (actual_start > event->start_max) {
      return false;
    }

    if (actual_start > initial_start_min) {
      // Catch up the position on the profile w.r.t. the actual start, and
      // keep advancing if a later step does not have enough capacity.
      while ((profile_it + 1)->first <= actual_start ||
             profile_it->second < event->demand_min) {
        ++profile_it;
      }
      actual_start = std::max(actual_start, profile_it->first);
      if (actual_start > event->start_max) {
        return false;
      }
      VLOG(3) << "push from " << initial_start_min << " to " << actual_start;
    }

    const IntegerValue actual_end = actual_start + event->size_min;

    // Bookkeeping.
    helper.assigned_starts_[event->task_index] = actual_start;
    helper.assigned_ends_[event->task_index] = actual_end;
    if (!AddTo(actual_end, &sum_of_ends) ||
        !AddProductTo(event->energy_min, actual_end, &sum_of_weighted_ends) ||
        AtMinOrMaxInt64I(sum_of_ends) ||
        AtMinOrMaxInt64I(sum_of_weighted_ends)) {
      overflow = true;
      return false;
    }
    start_of_previous_task = actual_start;

    // No need to update the profile on the last loop.
    if (event->task_index == events[permutation.back()]->task_index) break;

    // Update the profile.
    helper.new_profile_.clear();
    const IntegerValue demand_min = event->demand_min;

    // Insert the start of the shifted profile.
    helper.new_profile_.push_back(
        {actual_start, profile_it->second - demand_min});
    ++profile_it;

    // Copy and modify the part of the profile impacted by the current event.
    while (profile_it->first < actual_end) {
      helper.new_profile_.push_back(
          {profile_it->first, profile_it->second - demand_min});
      ++profile_it;
    }

    // Insert a new event in the profile at the end of the task if needed.
    if (profile_it->first > actual_end) {
      helper.new_profile_.push_back({actual_end, (profile_it - 1)->second});
    }

    // Insert the tail of the current profile.
    helper.new_profile_.insert(helper.new_profile_.end(), profile_it,
                               helper.profile_.end());

    helper.profile_.swap(helper.new_profile_);
  }
  return true;
}

const int kCtExhaustiveTargetSize = 6;
// This corresponds to the number of permutations the system will explore when
// fully exploring all possible sizes and all possible permutations for up to 6
// tasks, without any precedence.
const int kExplorationLimit = 873;  // 1! + 2! + 3! + 4! + 5! + 6!

CompletionTimeExplorationStatus ComputeMinSumOfWeightedEndMinsInternal(
    absl::Span<CompletionTimeEvent*> events, IntegerValue capacity_max,
    double unweighted_threshold, double weighted_threshold,
    CtExhaustiveHelper& helper, IntegerValue& min_sum_of_ends,
    IntegerValue& min_sum_of_weighted_ends, bool& unweighted_use_prec,
    bool& weighted_use_prec, int& exploration_credit) {
  // Reset the events based sums.
  min_sum_of_ends = kMaxIntegerValue;
  min_sum_of_weighted_ends = kMaxIntegerValue;
  unweighted_use_prec = false;
  weighted_use_prec = false;
  helper.task_to_index_.assign(helper.max_task_index() + 1, -1);
  for (int i = 0; i < events.size(); ++i) {
    helper.task_to_index_[events[i]->task_index] = i;
  }
  helper.valid_permutation_iterator_.Reset(events.size());
  const auto& predecessors = helper.predecessors();
  for (int i = 0; i < events.size(); ++i) {
    const int task_i = events[i]->task_index;
    if (task_i >= predecessors.size()) continue;
    for (const int task_j : predecessors[task_i]) {
      const int j = helper.task_to_index_[task_j];
      if (j != -1) {
        helper.valid_permutation_iterator_.AddArc(j, i);
      }
    }
  }

  bool is_dag = false;
  bool any_perm_pruned_by_precedences = false;
  int num_valid_permutations = 0;
  for (const auto& permutation : helper.valid_permutation_iterator_) {
    is_dag = true;
    if (--exploration_credit < 0) break;

    IntegerValue sum_of_ends = 0;
    IntegerValue sum_of_weighted_ends = 0;
    bool overflow = false;
    bool perm_unweighted_use_prec = false;
    bool perm_weighted_use_prec = false;
    if (ComputeWeightedSumOfEndMinsOfOnePermutation(
            events, permutation, capacity_max, helper, sum_of_ends,
            sum_of_weighted_ends, overflow, perm_unweighted_use_prec,
            perm_weighted_use_prec)) {
      // Precedences matter only if every tied optimal permutation relied on
      // them (plus any precedence-pruned permutation flagged below).
      if (sum_of_ends < min_sum_of_ends) {
        min_sum_of_ends = sum_of_ends;
        unweighted_use_prec = perm_unweighted_use_prec;
      } else if (sum_of_ends == min_sum_of_ends) {
        unweighted_use_prec &= perm_unweighted_use_prec;
      }
      if (sum_of_weighted_ends < min_sum_of_weighted_ends) {
        min_sum_of_weighted_ends = sum_of_weighted_ends;
        weighted_use_prec = perm_weighted_use_prec;
      } else if (sum_of_weighted_ends == min_sum_of_weighted_ends) {
        weighted_use_prec &= perm_weighted_use_prec;
      }
      ++num_valid_permutations;

      if (ToDouble(min_sum_of_ends) <= unweighted_threshold &&
          ToDouble(min_sum_of_weighted_ends) <= weighted_threshold) {
        break;
      }
    } else if (overflow) {
      // We cannot compute valid bounds, so we just abort the exploration.
      return CompletionTimeExplorationStatus::ABORTED;
    } else if (perm_unweighted_use_prec || perm_weighted_use_prec) {
      any_perm_pruned_by_precedences = true;
    }
  }
  if (any_perm_pruned_by_precedences) {
    unweighted_use_prec = true;
    weighted_use_prec = true;
  }
  if (!is_dag) {
    return CompletionTimeExplorationStatus::NO_VALID_PERMUTATION;
  }
  const CompletionTimeExplorationStatus status =
      exploration_credit < 0 ? CompletionTimeExplorationStatus::ABORTED
      : num_valid_permutations > 0
          ? CompletionTimeExplorationStatus::FINISHED
          : CompletionTimeExplorationStatus::NO_VALID_PERMUTATION;
  VLOG(2) << "DP: size:" << events.size()
          << ", num_valid_permutations:" << num_valid_permutations
          << ", min_sum_of_end_mins:" << min_sum_of_ends
          << ", min_sum_of_weighted_end_mins:" << min_sum_of_weighted_ends
          << ", unweighted_threshold:" << unweighted_threshold
          << ", weighted_threshold:" << weighted_threshold
          << ", exploration_credit:" << exploration_credit
          << ", status:" << status;
  return status;
}

}  // namespace

CompletionTimeExplorationStatus ComputeMinSumOfWeightedEndMins(
    absl::Span<CompletionTimeEvent*> events, IntegerValue capacity_max,
    double unweighted_threshold, double weighted_threshold,
    CtExhaustiveHelper& helper, IntegerValue& min_sum_of_ends,
    IntegerValue& min_sum_of_weighted_ends, bool& cut_use_precedences,
    int& exploration_credit) {
  bool unweighted_use_prec = false;
  bool weighted_use_prec = false;
  const CompletionTimeExplorationStatus status =
      ComputeMinSumOfWeightedEndMinsInternal(
          events, capacity_max, unweighted_threshold, weighted_threshold,
          helper, min_sum_of_ends, min_sum_of_weighted_ends,
          unweighted_use_prec, weighted_use_prec, exploration_credit);
  cut_use_precedences = unweighted_use_prec || weighted_use_prec;
  return status;
}

// TODO(user): Improve performance
//   - detect disjoint tasks (no need to crossover to the second part)
//   - better caching of explored states
namespace {
[[nodiscard]] bool GenerateShortCompletionTimeCutsWithExactBound(
    absl::string_view cut_name,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
    IntegerValue capacity_max, CtExhaustiveHelper& helper, Model* model,
    TopNCuts& top_n_cuts,
    std::vector<CompletionTimeEvent>& residual_event_storage) {
  // Sort by start min to bucketize by start_min.
  std::sort(events.begin(), events.end(),
            [](const std::unique_ptr<CompletionTimeEvent>& e1,
               const std::unique_ptr<CompletionTimeEvent>& e2) {
              return std::tie(e1->start_min, e1->energy_min, e1->lp_end,
                              e1->task_index) <
                     std::tie(e2->start_min, e2->energy_min, e2->lp_end,
                              e2->task_index);
            });
  for (int start = 0; start + 1 < events.size(); ++start) {
    // Skip to the next start_min value.
    if (start > 0 && events[start]->start_min == events[start - 1]->start_min) {
      continue;
    }

    const IntegerValue sequence_start_min = events[start]->start_min;

    // We look at events that start before sequence_start_min, but are forced
    // to cross this time point.
    residual_event_storage.clear();
    helper.residual_events_.clear();
    for (int before = 0; before < start; ++before) {
      if (events[before]->start_min + events[before]->size_min >
          sequence_start_min) {
        residual_event_storage.push_back(*events[before]);  // Copy.
        residual_event_storage.back().lifted = true;
      }
    }
    for (int i = 0; i < residual_event_storage.size(); ++i) {
      helper.residual_events_.push_back(&residual_event_storage[i]);
    }

    // Then we add the event after sequence_start_min.
    for (int i = start; i < events.size(); ++i) {
      helper.residual_events_.push_back(events[i].get());
    }

    std::sort(helper.residual_events_.begin(), helper.residual_events_.end(),
              [](const CompletionTimeEvent* e1, const CompletionTimeEvent* e2) {
                return std::tie(e1->lp_end, e1->task_index) <
                       std::tie(e2->lp_end, e2->task_index);
              });

    double sum_of_ends_lp = 0.0;
    double sum_of_weighted_ends_lp = 0.0;
    IntegerValue sum_of_demands = 0;
    double sum_of_square_energies = 0;
    IntegerValue min_sum_of_ends = kMaxIntegerValue;
    IntegerValue min_sum_of_weighted_ends = kMaxIntegerValue;
    int exploration_limit = kExplorationLimit;
    const int kMaxSize = std::min<int>(helper.residual_events_.size(), 12);

    for (int i = 0; i < kMaxSize; ++i) {
      const CompletionTimeEvent* event = helper.residual_events_[i];
      const double energy = ToDouble(event->energy_min);
      sum_of_ends_lp += event->lp_end;
      sum_of_weighted_ends_lp += event->lp_end * energy;
      sum_of_demands += event->demand_min;
      sum_of_square_energies += energy * energy;

      // Both cases with 1 or 2 tasks are trivial and independent of the order.
      // Also, if the sum of demands is less than or equal to the capacity,
      // pushing all ends left is a valid LP assignment. And this assignment
      // should be propagated by the lp model.
      if (i <= 1 || sum_of_demands <= capacity_max) continue;

      bool unweighted_use_prec = false;
      bool weighted_use_prec = false;
      absl::Span<CompletionTimeEvent*> tasks_to_explore =
          absl::MakeSpan(helper.residual_events_).first(i + 1);
      const CompletionTimeExplorationStatus status =
          ComputeMinSumOfWeightedEndMinsInternal(
              tasks_to_explore, capacity_max,
              /* unweighted_threshold= */ sum_of_ends_lp + kMinCutViolation,
              /* weighted_threshold= */ sum_of_weighted_ends_lp +
                  kMinCutViolation,
              helper, min_sum_of_ends, min_sum_of_weighted_ends,
              unweighted_use_prec, weighted_use_prec, exploration_limit);
      if (status == CompletionTimeExplorationStatus::NO_VALID_PERMUTATION) {
        // TODO(user): We should return false here but there is a bug.
        break;
      } else if (status == CompletionTimeExplorationStatus::ABORTED) {
        break;
      }

      const double unweighted_violation =
          (ToDouble(min_sum_of_ends) - sum_of_ends_lp) /
          std::sqrt(ToDouble(i + 1));
      const double weighted_violation =
          (ToDouble(min_sum_of_weighted_ends) - sum_of_weighted_ends_lp) /
          std::sqrt(sum_of_square_energies);

      // Unweighted cuts.
      if (unweighted_violation > weighted_violation &&
          unweighted_violation > kMinCutViolation) {
        LinearConstraintBuilder cut(model, min_sum_of_ends, kMaxIntegerValue);
        bool is_lifted = false;
        const bool use_prec = unweighted_use_prec;
        for (int j = 0; j <= i; ++j) {
          const CompletionTimeEvent* event = helper.residual_events_[j];
          is_lifted |= event->lifted;
          cut.AddTerm(event->end, IntegerValue(1));
        }
        std::string full_name(cut_name);
        if (use_prec) full_name.append("_prec");
        if (is_lifted) full_name.append("_lifted");
        LinearConstraint built_cut;
        if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
          top_n_cuts.AddCut(std::move(built_cut), full_name, lp_values);
        }
      }

      // Weighted cuts.
      if (weighted_violation >= unweighted_violation &&
          weighted_violation > kMinCutViolation) {
        LinearConstraintBuilder cut(model, min_sum_of_weighted_ends,
                                    kMaxIntegerValue);
        bool is_lifted = false;
        bool use_energy = false;
        const bool use_prec = weighted_use_prec;
        for (int j = 0; j <= i; ++j) {
          const CompletionTimeEvent* event = helper.residual_events_[j];
          is_lifted |= event->lifted;
          use_energy |= event->use_decomposed_energy_min;
          cut.AddTerm(event->end, event->energy_min);
        }
        std::string full_name(cut_name);
        if (use_energy) full_name.append("_energy");
        if (is_lifted) full_name.append("_lifted");
        if (use_prec) full_name.append("_prec");
        full_name.append("_weighted");
        LinearConstraint built_cut;
        if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
          top_n_cuts.AddCut(std::move(built_cut), full_name, lp_values);
        }
      }
    }
  }
  return true;
}

}  // namespace

// Returns a copy of the event with the start time increased to time.
// Energy (min and decomposed) are updated accordingly.
void CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
    const CompletionTimeEvent* old_event, IntegerValue time,
    const VariablesAssignment& assignment,
    std::vector<CompletionTimeEvent>& events) {
  CHECK_GT(time, old_event->start_min);
  CHECK_GT(old_event->end_min, time);
  CompletionTimeEvent event(*old_event);
  event.lifted = true;
  event.lifted_plus = false;
  event.use_precedences = false;

  // Trim the decomposed energy and compute the energy min in the window.
  // Model validation guarantees all interval start/end bounds and `time` lie in
  // [-kint64max / 2, kint64max / 2], start + size <= kint64max / 2, and
  // single-task demand * size < kint64max. A task trimmed at `time` must
  // execute for at least `min(end_min - time, size_min)` units on `[time,
  // +inf)`. We also compute unenhanced (orig_start_min + size_min) and
  // untightened (orig_end_min) baselines solely to attribute `_lifted_plus` vs
  // `_prec`.
  const IntegerValue orig_end_lb =
      old_event->orig_start_min + old_event->size_min;
  const IntegerValue unenhanced_lifted_size =
      std::max(IntegerValue(0), orig_end_lb - time);
  const IntegerValue untightened_lifted_size =
      old_event->orig_end_min > time
          ? std::min(old_event->orig_end_min - time, old_event->size_min)
          : IntegerValue(0);
  event.size_min = std::min(old_event->end_min - time, old_event->size_min);
  if (event.size_min <= 0) return;
  if (untightened_lifted_size > unenhanced_lifted_size) {
    event.lifted_plus = true;
  }
  if (event.size_min > untightened_lifted_size) {
    event.use_precedences = true;
  }
  event.energy_min = event.size_min * event.demand_min;
  if (!event.decomposed_energy.empty()) {
    // Trim fixed sizes using `max(end_min, start_min + fixed_size)` and
    // recompute the decomposed energy min across non-false alternatives.
    IntegerValue propagated_energy_min = kMaxIntegerValue;
    IntegerValue untightened_propagated_energy_min = kMaxIntegerValue;
    IntegerValue unenhanced_propagated_energy_min = kMaxIntegerValue;
    int new_size = 0;
    for (auto [literal, fixed_size, fixed_demand] : event.decomposed_energy) {
      if (assignment.LiteralIsFalse(literal)) continue;
      const IntegerValue orig_branch_end_lb =
          old_event->orig_start_min + fixed_size;
      const IntegerValue unenhanced_branch_size =
          std::max(IntegerValue(0), orig_branch_end_lb - time);
      unenhanced_propagated_energy_min =
          std::min(unenhanced_propagated_energy_min,
                   fixed_demand * unenhanced_branch_size);
      const IntegerValue untightened_branch_end_min =
          std::max(old_event->orig_end_min, orig_branch_end_lb);
      const IntegerValue untightened_branch_size =
          untightened_branch_end_min > time
              ? std::min(untightened_branch_end_min - time, fixed_size)
              : IntegerValue(0);
      untightened_propagated_energy_min =
          std::min(untightened_propagated_energy_min,
                   fixed_demand * untightened_branch_size);
      const IntegerValue branch_end_min =
          std::max(old_event->end_min, old_event->start_min + fixed_size);
      fixed_size = std::min(branch_end_min - time, fixed_size);
      if (fixed_size <= 0) {
        return;
      }
      const IntegerValue branch_energy = fixed_demand * fixed_size;
      propagated_energy_min = std::min(propagated_energy_min, branch_energy);
      event.decomposed_energy[new_size++] = {literal, fixed_size, fixed_demand};
    }
    event.decomposed_energy.resize(new_size);

    if (propagated_energy_min < kMaxIntegerValue &&
        propagated_energy_min > event.energy_min) {
      event.use_decomposed_energy_min = true;
      event.energy_min = propagated_energy_min;
      if (untightened_propagated_energy_min >
          unenhanced_propagated_energy_min) {
        event.lifted_plus = true;
      }
      if (propagated_energy_min > untightened_propagated_energy_min) {
        event.use_precedences = true;
      }
    } else {
      event.use_decomposed_energy_min = false;
    }
  }
  event.start_min = time;
  if (event.energy_min > 0) {
    events.push_back(std::move(event));
  }
}

namespace {

// Populates `out_demands` with the possible demand values of `event` (the fixed
// demand, all non-false branches of `decomposed_energy`, or `capacity_max` as
// a conservative fallback when demand is unknown).
void ExtractEventPossibleDemands(const CompletionTimeEvent* event,
                                 const VariablesAssignment& assignment,
                                 IntegerValue capacity_max,
                                 std::vector<int64_t>& out_demands) {
  out_demands.clear();
  if (event->demand_is_fixed) {
    out_demands.push_back(event->demand_min.value());
  } else if (!event->decomposed_energy.empty()) {
    for (const auto& [literal, size, demand] : event->decomposed_energy) {
      if (assignment.LiteralIsFalse(literal)) continue;
      if (assignment.LiteralIsTrue(literal)) {
        out_demands.assign({demand.value()});
        break;
      }
      out_demands.push_back(demand.value());
    }
  } else {
    out_demands.push_back(capacity_max.value());
  }
}

// Collects all possible demand values for the event, and adds them to the
// subset sum of the reachable capacity of the cumulative constraint.
void AddEventDemandsToCapacitySubsetSum(
    const CompletionTimeEvent* event, const VariablesAssignment& assignment,
    IntegerValue capacity_max, std::vector<int64_t>& tmp_possible_demands,
    MaxBoundedSubsetSum& dp) {
  if (dp.CurrentMax() != capacity_max) {
    if (event->demand_is_fixed) {
      dp.Add(event->demand_min.value());
    } else if (!event->decomposed_energy.empty()) {
      ExtractEventPossibleDemands(event, assignment, capacity_max,
                                  tmp_possible_demands);
      dp.AddChoices(tmp_possible_demands);
    } else {  // event->demand_min is not fixed, we abort.
      // TODO(user): We could still add all events in the range if the range
      // is small.
      dp.Add(capacity_max.value());
    }
  }
}

// Stores the transitive acyclic precedence graph (combining explicit root-level
// precedences and disjunctive precedences) and longest-path minimum delays for
// a cluster of tasks.
// Invariants: `reach` is transitively closed and acyclic (`!(reach[u][v] ∧
// reach[v][u])`), `min_delay[u][v] >= 0`, and `task_to_local` maps every
// cluster `task_index` to `[0, reach.size())`.
struct ClusterPrecedences {
  std::vector<int> task_to_local;
  std::vector<std::vector<bool>> reach;
  std::vector<std::vector<IntegerValue>> min_delay;
  bool has_any_precedence = false;

  bool FirstMustFinishBeforeSecondStarts(
      const CompletionTimeEvent* first,
      const CompletionTimeEvent* second) const {
    if (!has_any_precedence) return false;
    const int u = task_to_local[first->task_index];
    const int v = task_to_local[second->task_index];
    return reach[u][v];
  }

  IntegerValue MinDelay(const CompletionTimeEvent* first,
                        const CompletionTimeEvent* second) const {
    if (!has_any_precedence) return IntegerValue(0);
    const int u = task_to_local[first->task_index];
    const int v = task_to_local[second->task_index];
    return min_delay[u][v];
  }
};

// Tightens start_min and end_min of events using explicit and disjunctive
// precedences, including minimum delays and the energetic bound over all
// predecessors of a task, and returns the resulting acyclic transitive
// ClusterPrecedences graph.
ClusterPrecedences TightenEventsWithPrecedences(
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
    IntegerValue capacity_max, const VariablesAssignment& assignment,
    const CtExhaustiveHelper& helper) {
  ClusterPrecedences graph;
  if (events.size() <= 1 || events.size() > 100) return graph;
  const int n = events.size();
  int max_task_index = helper.max_task_index();
  for (const auto& e : events) {
    max_task_index = std::max(max_task_index, e->task_index);
  }
  graph.task_to_local.assign(max_task_index + 1, -1);
  for (int i = 0; i < n; ++i) {
    graph.task_to_local[events[i]->task_index] = i;
  }
  graph.reach.assign(n, std::vector<bool>(n, false));
  graph.min_delay.assign(n, std::vector<IntegerValue>(n, IntegerValue(0)));

  // Step 1: Seed with explicit acyclic precedences and root-level delays from
  // `helper`.
  for (int i = 0; i < n; ++i) {
    const int succ_task = events[i]->task_index;
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      const int pred_task = events[j]->task_index;
      if (helper.IsPredecessor(pred_task, succ_task) &&
          !helper.IsPredecessor(succ_task, pred_task)) {
        graph.reach[j][i] = true;
        graph.min_delay[j][i] = helper.MinDelay(pred_task, succ_task);
        graph.has_any_precedence = true;
      }
    }
  }

  // Step 2: Add disjunctive precedences (`demand_u + demand_v > capacity_max ∧
  // end_min(v) > start_max(u) ∧ end_min(u) <= start_max(v) => u ≺ v`) while
  // immediately closing reachability to preserve acyclicity, then relax
  // longest-path transitive delays.
  auto update_disjunctive_edges_and_closure = [&]() -> bool {
    bool added_edge = false;
    for (int u = 0; u < n; ++u) {
      const CompletionTimeEvent* eu = events[u].get();
      for (int v = 0; v < n; ++v) {
        if (u == v || graph.reach[u][v] || graph.reach[v][u]) continue;
        const CompletionTimeEvent* ev = events[v].get();
        if (eu->demand_min + ev->demand_min > capacity_max &&
            ev->end_min > eu->start_max && eu->end_min <= ev->start_max) {
          graph.reach[u][v] = true;
          graph.has_any_precedence = true;
          added_edge = true;
          // Maintain transitive reachability immediately so no subsequent
          // disjunctive edge can form a cycle.
          for (int a = 0; a < n; ++a) {
            if (a != u && !graph.reach[a][u]) continue;
            for (int b = 0; b < n; ++b) {
              if (b != v && !graph.reach[v][b]) continue;
              if (a != b) graph.reach[a][b] = true;
            }
          }
        }
      }
    }
    if (!graph.has_any_precedence) return false;
    for (int k = 0; k < n; ++k) {
      const IntegerValue size_k = events[k]->untrimmed_size_min;
      for (int u = 0; u < n; ++u) {
        if (u == k || !graph.reach[u][k]) continue;
        for (int v = 0; v < n; ++v) {
          if (v == u || v == k || !graph.reach[k][v] || graph.reach[v][u]) {
            continue;
          }
          graph.reach[u][v] = true;
          const IntegerValue d = CapAddI(CapAddI(graph.min_delay[u][k], size_k),
                                         graph.min_delay[k][v]);
          if (!AtMinOrMaxInt64I(d) && d > graph.min_delay[u][v]) {
            graph.min_delay[u][v] = d;
            added_edge = true;
          }
        }
      }
    }
    return added_edge;
  };

  update_disjunctive_edges_and_closure();
  if (!graph.has_any_precedence) return graph;

  // Step 3: Iteratively tighten `start_min`/`end_min` using predecessor delays
  // and energetic bounds over predecessor suffixes (`iter <= n` caps rounds).
  MaxBoundedSubsetSum pred_dp;
  std::vector<int64_t> tmp_demands;
  std::vector<const CompletionTimeEvent*> sorted_preds;
  bool changed = true;
  int iter = 0;
  while (changed && iter++ < n) {
    changed = false;
    for (int i = 0; i < n; ++i) {
      CompletionTimeEvent* e = events[i].get();
      IntegerValue new_start_min = e->start_min;

      sorted_preds.clear();
      for (int j = 0; j < n; ++j) {
        if (!graph.reach[j][i]) continue;
        const CompletionTimeEvent* p = events[j].get();
        const IntegerValue delayed_end =
            CapAddI(p->end_min, graph.min_delay[j][i]);
        if (!AtMinOrMaxInt64I(delayed_end)) {
          new_start_min = std::max(new_start_min, delayed_end);
        }
        sorted_preds.push_back(p);
      }
      if (sorted_preds.empty()) continue;

      // Energetic bound over all predecessors: any subset of predecessors
      // starting at or after r_0 must complete before e->start_min.
      absl::c_stable_sort(sorted_preds, [](const CompletionTimeEvent* a,
                                           const CompletionTimeEvent* b) {
        return a->start_min > b->start_min;
      });
      pred_dp.Reset(capacity_max.value());
      IntegerValue energy_sum = 0;
      for (const CompletionTimeEvent* p : sorted_preds) {
        if (!AddTo(p->energy_min, &energy_sum)) break;
        AddEventDemandsToCapacitySubsetSum(p, assignment, capacity_max,
                                           tmp_demands, pred_dp);
        const IntegerValue reach_cap = pred_dp.CurrentMax();
        if (reach_cap > 0) {
          const IntegerValue min_span = CeilRatio(energy_sum, reach_cap);
          const IntegerValue bound = CapAddI(p->start_min, min_span);
          if (!AtMinOrMaxInt64I(bound)) {
            new_start_min = std::max(new_start_min, bound);
          }
        }
      }

      if (new_start_min > e->start_min && new_start_min <= e->start_max) {
        e->start_min = new_start_min;
        e->end_min = std::max(e->end_min, new_start_min + e->size_min);
        e->use_precedences = true;
        changed = true;
      }
    }
    if (changed) {
      update_disjunctive_edges_and_closure();
    }
  }
  return graph;
}

// Accumulates `(start_min, energy_min)` into sorted `start_min` release
// buckets, merging equal `start_min` keys via `CapAddI`.
void InsertIntoStartMinBuckets(
    IntegerValue start_min, IntegerValue energy_min,
    std::vector<std::pair<IntegerValue, IntegerValue>>& buckets) {
  const auto it =
      std::lower_bound(buckets.begin(), buckets.end(), start_min,
                       [](const std::pair<IntegerValue, IntegerValue>& b,
                          IntegerValue t) { return b.first < t; });
  if (it != buckets.end() && it->first == start_min) {
    it->second = CapAddI(it->second, energy_min);
  } else {
    buckets.insert(it, {start_min, energy_min});
  }
}

// Computes Jackson's preemptive fluid release-date completion-time RHS:
// Across sorted release buckets `r_k` with released energy `E_k`, the queued
// energy backlog evolves as `B_k = max(0, B_{k-1} - C * (r_k - r_{k-1}))`,
// giving squared-load term `large_rectangle_contrib = sum_k E_k * (2 * B_k +
// E_k)` and final RHS
// `sum_i e_i * r_i + ceil((sum_i e_i * s_i + ceil(large_rectangle_contrib / C))
// / 2)`. Returns false if `reachable_capacity <= 0` or any intermediate
// overflows.
bool ComputeFluidMinContrib(
    absl::Span<const std::pair<IntegerValue, IntegerValue>> start_min_buckets,
    IntegerValue sum_energy, IntegerValue sum_event_contributions,
    IntegerValue sum_start_min_contributions, IntegerValue reachable_capacity,
    IntegerValue& min_contrib) {
  if (reachable_capacity <= 0 || start_min_buckets.empty()) return false;
  IntegerValue large_rectangle_contrib = 0;
  if (start_min_buckets.size() == 1) {
    large_rectangle_contrib = CapProdI(sum_energy, sum_energy);
    if (AtMinOrMaxInt64I(large_rectangle_contrib)) return false;
  } else {
    IntegerValue scaled_backlog = 0;
    IntegerValue prev_start_min = start_min_buckets[0].first;
    for (const auto& [bucket_start, bucket_energy] : start_min_buckets) {
      const IntegerValue delta_t = bucket_start - prev_start_min;
      if (delta_t > 0) {
        const IntegerValue released = CapProdI(reachable_capacity, delta_t);
        scaled_backlog =
            AtMinOrMaxInt64I(released)
                ? IntegerValue(0)
                : std::max(IntegerValue(0), CapSubI(scaled_backlog, released));
        prev_start_min = bucket_start;
      }
      const IntegerValue two_backlog =
          CapProdI(IntegerValue(2), scaled_backlog);
      const IntegerValue factor = CapAddI(two_backlog, bucket_energy);
      if (AtMinOrMaxInt64I(factor) ||
          !AddProductTo(bucket_energy, factor, &large_rectangle_contrib)) {
        return false;
      }
      scaled_backlog = CapAddI(scaled_backlog, bucket_energy);
      if (AtMinOrMaxInt64I(scaled_backlog)) return false;
    }
  }

  const IntegerValue mean_large_rectangle_contrib =
      CeilRatio(large_rectangle_contrib, reachable_capacity);
  min_contrib = CapAddI(sum_event_contributions, mean_large_rectangle_contrib);
  if (AtMinOrMaxInt64I(min_contrib)) return false;
  min_contrib = CeilRatio(min_contrib, 2);
  return AddTo(sum_start_min_contributions, &min_contrib) &&
         !AtMinOrMaxInt64I(min_contrib);
}

// Chain of non-overlapping tasks whose union of possible demands acts as a
// single item in the capacity subset-sum DP (`_prec_chains`).
struct TaskChain {
  const CompletionTimeEvent* first = nullptr;
  const CompletionTimeEvent* last = nullptr;
  std::vector<int64_t> possible_demands;
};

// First sorts `residual_tasks` by raw `lp_end` to record baseline ranks
// `lp_ranks`, then re-sorts by effective `lp_end`:
//   `eff_lp_end(u) = min(lp_end(u), min_{u ≺ v}(lp_end(v) - delay(u, v) -
//                                              untrimmed_size_min(v)))`
// so predecessors on tight/violated precedences enter the prefix together with
// or ahead of their successors.
void SortResidualTasksByEffectiveLpEnd(
    const ClusterPrecedences& cluster_preds, bool check_precedences,
    std::vector<CompletionTimeEvent*>& residual_tasks,
    std::vector<int>& lp_ranks) {
  const int num_residual = residual_tasks.size();
  absl::c_stable_sort(residual_tasks, [](const CompletionTimeEvent* e1,
                                         const CompletionTimeEvent* e2) {
    return e1->lp_end < e2->lp_end;
  });
  lp_ranks.resize(num_residual);
  for (int i = 0; i < num_residual; ++i) lp_ranks[i] = i;
  if (!check_precedences || !cluster_preds.has_any_precedence) return;

  struct KeyedTask {
    double eff_lp_end;
    int raw_rank;
    CompletionTimeEvent* task;
  };
  std::vector<KeyedTask> keyed_tasks;
  keyed_tasks.reserve(num_residual);
  for (int r = 0; r < num_residual; ++r) {
    CompletionTimeEvent* u = residual_tasks[r];
    double eff_lp_end = u->lp_end;
    for (const CompletionTimeEvent* v : residual_tasks) {
      if (u == v) continue;
      if (cluster_preds.FirstMustFinishBeforeSecondStarts(u, v)) {
        const IntegerValue shift =
            CapAddI(cluster_preds.MinDelay(u, v), v->untrimmed_size_min);
        if (!AtMinOrMaxInt64I(shift)) {
          eff_lp_end = std::min(eff_lp_end, v->lp_end - ToDouble(shift));
        }
      }
    }
    keyed_tasks.push_back({eff_lp_end, r, u});
  }
  absl::c_stable_sort(keyed_tasks, [](const KeyedTask& a, const KeyedTask& b) {
    return std::tie(a.eff_lp_end, a.raw_rank) <
           std::tie(b.eff_lp_end, b.raw_rank);
  });
  for (int i = 0; i < num_residual; ++i) {
    residual_tasks[i] = keyed_tasks[i].task;
    lp_ranks[i] = keyed_tasks[i].raw_rank;
  }
}

// Updates `chains` and the reachable capacity subset-sum `dp` when appending
// `event` to the current prefix. Sequential/precedence-linked tasks cannot
// overlap in time, so merging them takes the union of their possible demands
// instead of summing both concurrently (`_prec_chains`).
void UpdateChainsAndReachableCapacity(
    const CompletionTimeEvent* event, IntegerValue capacity_max,
    bool check_precedences, const ClusterPrecedences& cluster_preds,
    const VariablesAssignment& assignment,
    std::vector<int64_t>& tmp_possible_demands, std::vector<TaskChain>& chains,
    MaxBoundedSubsetSum& dp) {
  if (capacity_max <= 1 || !check_precedences) {
    AddEventDemandsToCapacitySubsetSum(event, assignment, capacity_max,
                                       tmp_possible_demands, dp);
    return;
  }

  ExtractEventPossibleDemands(event, assignment, capacity_max,
                              tmp_possible_demands);
  bool merged_into_chain = false;
  for (TaskChain& chain : chains) {
    const bool prec_after_last =
        cluster_preds.FirstMustFinishBeforeSecondStarts(chain.last, event);
    const bool after_last =
        prec_after_last ||
        (!event->lifted && chain.last->end_max <= event->start_min);
    const bool prec_before_first =
        !after_last &&
        cluster_preds.FirstMustFinishBeforeSecondStarts(event, chain.first);
    const bool before_first =
        prec_before_first || (!after_last && !chain.first->lifted &&
                              event->end_max <= chain.first->start_min);
    if (after_last || before_first) {
      if (after_last) {
        chain.last = event;
      } else {
        chain.first = event;
      }
      chain.possible_demands.insert(chain.possible_demands.end(),
                                    tmp_possible_demands.begin(),
                                    tmp_possible_demands.end());
      gtl::STLSortAndRemoveDuplicates(&chain.possible_demands);
      merged_into_chain = true;
      break;
    }
  }
  if (!merged_into_chain) {
    chains.push_back(TaskChain{event, event, std::move(tmp_possible_demands)});
    AddEventDemandsToCapacitySubsetSum(event, assignment, capacity_max,
                                       tmp_possible_demands, dp);
    return;
  }

  dp.Reset(capacity_max.value());
  for (const TaskChain& chain : chains) {
    if (dp.CurrentMax() == capacity_max) break;
    if (chain.possible_demands.size() == 1) {
      dp.Add(chain.possible_demands[0]);
    } else {
      dp.AddChoices(chain.possible_demands);
    }
  }
}

// Tries Queyranne-Schulz / Queyranne-Wang precedence weight transfer on prefix
// `residual_tasks[0..prefix_end]`: for each `u` with a successor `v` minimizing
// `lp_end(v) - shift(u, v) < lp_end(u) - 1e-6` where
// `shift(u, v) = MinDelay(u, v) + untrimmed_size_min(v)`, eliminates `end(u)`
// via `end(u) <= end(v) - shift(u, v)`, moving `u->energy_min` onto `end(v)`
// and adding `u->energy_min * shift(u, v)` to `min_contrib`. Updates output
// parameters iff the transferred cut has strictly higher efficacy and no
// overflow.
void TryPrecedenceWeightTransfer(
    absl::Span<CompletionTimeEvent* const> residual_tasks, int prefix_end,
    const ClusterPrecedences& cluster_preds, IntegerValue base_min_contrib,
    double& efficacy, IntegerValue& chosen_min_contrib,
    bool& chosen_uses_prec_transfer, bool& chosen_has_custom_coeffs,
    std::vector<IntegerValue>& candidate_coeffs) {
  if (!cluster_preds.has_any_precedence) return;

  candidate_coeffs.assign(prefix_end + 1, IntegerValue(0));
  IntegerValue prec_min_contrib = base_min_contrib;
  double prec_lp_contrib = 0.0;
  bool any_transfer = false;
  bool transfer_overflow = false;
  for (int u_idx = 0; u_idx <= prefix_end; ++u_idx) {
    const CompletionTimeEvent* u = residual_tasks[u_idx];
    int best_v_idx = u_idx;
    double best_target_lp = u->lp_end;
    IntegerValue best_shift = 0;
    for (int v_idx = 0; v_idx <= prefix_end; ++v_idx) {
      if (u_idx == v_idx) continue;
      const CompletionTimeEvent* v = residual_tasks[v_idx];
      if (cluster_preds.FirstMustFinishBeforeSecondStarts(u, v)) {
        const IntegerValue shift =
            CapAddI(cluster_preds.MinDelay(u, v), v->untrimmed_size_min);
        if (AtMinOrMaxInt64I(shift)) continue;
        const double target_lp = v->lp_end - ToDouble(shift);
        if (target_lp + 1e-6 < best_target_lp) {
          best_target_lp = target_lp;
          best_v_idx = v_idx;
          best_shift = shift;
        }
      }
    }
    candidate_coeffs[best_v_idx] =
        CapAddI(candidate_coeffs[best_v_idx], u->energy_min);
    if (AtMinOrMaxInt64I(candidate_coeffs[best_v_idx])) {
      transfer_overflow = true;
      break;
    }
    if (best_v_idx != u_idx) {
      any_transfer = true;
      if (!AddProductTo(u->energy_min, best_shift, &prec_min_contrib) ||
          AtMinOrMaxInt64I(prec_min_contrib)) {
        transfer_overflow = true;
        break;
      }
    }
  }
  if (!any_transfer || transfer_overflow) return;

  IntegerValue prec_sum_sq = 0;
  for (int k = 0; k <= prefix_end; ++k) {
    if (candidate_coeffs[k] == 0) continue;
    prec_lp_contrib +=
        residual_tasks[k]->lp_end * ToDouble(candidate_coeffs[k]);
    if (!AddSquareTo(candidate_coeffs[k], &prec_sum_sq)) return;
  }
  if (prec_sum_sq <= 0) return;

  const double prec_efficacy = (ToDouble(prec_min_contrib) - prec_lp_contrib) /
                               std::sqrt(ToDouble(prec_sum_sq));
  if (prec_efficacy > efficacy) {
    efficacy = prec_efficacy;
    chosen_min_contrib = prec_min_contrib;
    chosen_uses_prec_transfer = true;
    chosen_has_custom_coeffs = true;
  }
}

}  // namespace

// We generate the cut from the Smith's rule from:
// M. Queyranne, Structure of a simple scheduling polyhedron,
// Mathematical Programming 58 (1993), 263–285
//
// The original cut is:
//    sum(end_min_i * size_min_i) >=
//        (sum(size_min_i^2) + sum(size_min_i)^2) / 2
// We strengthen this cut by noticing that if all tasks start after S,
// then replacing end_min_i by (end_min_i - S) is still valid.
//
// A second difference is that we lift intervals that start before a given
// value, but are forced to cross it. This lifting procedure implies trimming
// the interval to its part that is after the given value.
//
// In the case of a cumulative constraint with a capacity of C, we compute a
// valid equation by splitting the task (size_min si, demand_min di) into di
// tasks of size si and demand 1, that we spread across C no_overlap
// constraints. When doing so, the lhs of the equation is the same, the first
// term of the rhs is also unchanged. A lower bound of the second term of the
// rhs is reached when the split is exact (each no_overlap sees a long demand of
// sum(si * di / C). Thus the second term is greater or equal to
//   (sum (si * di) ^ 2) / (2 * C)
//
// Sometimes, the min energy of the task i is greater than si * di.
// Let's introduce ai the minimum energy of the task and rewrite the previous
// equation. In that new setting, we can rewrite the cumulative transformation
// by splitting each task into at least di tasks of size at least si and demand
// 1.
//
// In that setting, the lhs is rewritten as sum(ai * ei) and the second term of
// the rhs is rewritten as sum(ai) ^ 2 / (2 * C).
//
// The question is how to rewrite the term `sum(di * si * si)`. The minimum
// contribution is when the task has size si and demand ai / si. (note that si
// is the minimum size of the task, and di its minimum demand). We can
// replace the small rectangle area term by ai * si.
//
//     sum (ai * ei) - sum (ai) * current_start_min >=
//         sum(si * ai) / 2 + (sum (ai) ^ 2) / (2 * C)
//
// The separation procedure is implemented using two loops:
//   - first, we loop on potential start times in increasing order.
//   - second loop, we add tasks that must contribute after this start time
//     ordered by increasing end time in the LP relaxation.
void GenerateCompletionTimeCutsWithEnergy(
    absl::string_view cut_name,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    absl::Span<std::unique_ptr<CompletionTimeEvent>> events,
    IntegerValue capacity_max, const CtExhaustiveHelper& helper, Model* model,
    TopNCuts& top_n_cuts,
    std::vector<CompletionTimeEvent>& residual_event_storage) {
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();
  std::vector<int64_t> tmp_possible_demands;

  // Step 1: Tighten event release/completion bounds with explicit and
  // disjunctive precedences before choosing candidate window starts.
  std::vector<IntegerValue> orig_start_mins;
  orig_start_mins.reserve(events.size());
  for (const auto& e : events) {
    orig_start_mins.push_back(e->orig_start_min);
  }
  gtl::STLSortAndRemoveDuplicates(&orig_start_mins);

  const ClusterPrecedences cluster_preds =
      TightenEventsWithPrecedences(events, capacity_max, assignment, helper);

  // Sort by start min to bucketize by start_min.
  absl::c_stable_sort(
      events, [](const std::unique_ptr<CompletionTimeEvent>& e1,
                 const std::unique_ptr<CompletionTimeEvent>& e2) {
        return std::tie(e1->start_min, e1->demand_min, e1->lp_end) <
               std::tie(e2->start_min, e2->demand_min, e2->lp_end);
      });

  // First loop: we loop on potential start times.
  MaxBoundedSubsetSum dp;
  MaxBoundedSubsetSum dp_no_chains;
  std::vector<CompletionTimeEvent*> residual_tasks;
  std::vector<int> lp_ranks;
  std::vector<std::pair<IntegerValue, IntegerValue>> start_min_buckets;
  std::vector<std::pair<IntegerValue, IntegerValue>> orig_start_min_buckets;
  std::vector<TaskChain> chains;
  std::vector<IntegerValue> best_coeffs;
  std::vector<IntegerValue> candidate_coeffs;

  for (int start = 0; start < events.size(); ++start) {
    // Skip to the next start_min value.
    if (start > 0 && events[start]->start_min == events[start - 1]->start_min) {
      continue;
    }

    // Step 2: Collect tasks starting at/after `sequence_start_min` together
    // with earlier tasks lifted across `sequence_start_min`.
    const IntegerValue sequence_start_min = events[start]->start_min;
    const bool sequence_start_min_is_original = std::binary_search(
        orig_start_mins.begin(), orig_start_mins.end(), sequence_start_min);
    residual_tasks.clear();
    for (int i = start; i < events.size(); ++i) {
      residual_tasks.push_back(events[i].get());
    }

    // Look at events starting before `sequence_start_min` that are forced to
    // cross it (`end_min > sequence_start_min`), trimming their residual size
    // and energy to the suffix after `sequence_start_min`.
    residual_event_storage.clear();
    for (int before = 0; before < start; ++before) {
      if (events[before]->end_min > sequence_start_min) {
        CopyAndTrimEventAfterAndAppendIfPositiveEnergy(
            events[before].get(), sequence_start_min, assignment,
            residual_event_storage);
      }
    }
    for (int i = 0; i < residual_event_storage.size(); ++i) {
      residual_tasks.push_back(&residual_event_storage[i]);
    }

    // If we have fewer than kCtExhaustiveTargetSize tasks, we are already
    // covered by the exhaustive cut generator.
    if (residual_tasks.size() <= kCtExhaustiveTargetSize) continue;

    const int num_residual = residual_tasks.size();
    const bool check_precedences = num_residual <= 100;

    SortResidualTasksByEffectiveLpEnd(cluster_preds, check_precedences,
                                      residual_tasks, lp_ranks);

    // Step 3: Sweep prefixes in `eff_lp_end` order, evaluating Jackson's fluid
    // bound and optional precedence weight transfer to find the most violated
    // cut.
    int best_end = -1;
    double best_efficacy = 0.01;
    IntegerValue best_min_contrib = 0;
    bool best_uses_subset_sum = false;
    bool best_uses_jackson = false;
    bool best_uses_prec_tighten = false;
    bool best_uses_prec_chains = false;
    bool best_uses_prec_transfer = false;
    best_coeffs.clear();

    // Used in the first term of the rhs of the equation.
    IntegerValue sum_event_contributions = 0;
    // Used in the second term of the rhs of the equation.
    IntegerValue sum_energy = 0;
    // Sum of energy_min * start_min for the fluid release-date bound.
    IntegerValue sum_start_min_contributions = 0;
    IntegerValue sum_orig_start_min_contributions = 0;
    // For normalization.
    IntegerValue sum_square_energy = 0;

    double lp_contrib = 0.0;
    IntegerValue current_start_min(kMaxIntegerValue);
    IntegerValue max_start_min(kMinIntegerValue);
    start_min_buckets.clear();
    orig_start_min_buckets.clear();
    chains.clear();
    int max_lp_rank = -1;
    bool has_tightened_size_or_energy = false;
    bool has_tightened_start_min = false;

    dp.Reset(capacity_max.value());
    dp_no_chains.Reset(capacity_max.value());

    // Second loop: we add tasks one by one.
    for (int i = 0; i < num_residual; ++i) {
      const CompletionTimeEvent* event = residual_tasks[i];
      DCHECK_GE(event->start_min, sequence_start_min);
      max_lp_rank = std::max(max_lp_rank, lp_ranks[i]);

      // Make sure we do not overflow.
      if (!AddTo(event->energy_min, &sum_energy)) break;
      // In the no_overlap case, we have:
      //   area = event->size_min ^ 2
      // In the simple cumulative case, we split the task
      // (demand_min, size_min) into demand_min tasks in the no_overlap case.
      //   area = event->demand_min * event->size_min * event->size_min
      // In the cumulative case, we can have energy_min > size_min * demand_min.
      // In that case, we use energy_min * size_min.
      if (!AddProductTo(event->energy_min, event->size_min,
                        &sum_event_contributions)) {
        break;
      }
      if (!AddProductTo(event->energy_min, event->start_min,
                        &sum_start_min_contributions)) {
        break;
      }
      const IntegerValue orig_window_start_min =
          sequence_start_min_is_original
              ? std::max(sequence_start_min, event->orig_start_min)
              : event->orig_start_min;
      if (!AddProductTo(event->energy_min, orig_window_start_min,
                        &sum_orig_start_min_contributions)) {
        break;
      }
      if (!AddSquareTo(event->energy_min, &sum_square_energy)) break;

      if (event->start_min > orig_window_start_min) {
        has_tightened_start_min = true;
      }
      if (event->lifted) {
        has_tightened_size_or_energy |= event->use_precedences;
      } else if (sequence_start_min_is_original &&
                 event->orig_start_min < sequence_start_min &&
                 event->orig_end_min - sequence_start_min < event->size_min) {
        has_tightened_size_or_energy = true;
      }

      lp_contrib += event->lp_end * ToDouble(event->energy_min);
      current_start_min = std::min(current_start_min, event->start_min);
      max_start_min = std::max(max_start_min, event->start_min);

      InsertIntoStartMinBuckets(event->start_min, event->energy_min,
                                start_min_buckets);
      InsertIntoStartMinBuckets(orig_window_start_min, event->energy_min,
                                orig_start_min_buckets);

      AddEventDemandsToCapacitySubsetSum(event, assignment, capacity_max,
                                         tmp_possible_demands, dp_no_chains);
      UpdateChainsAndReachableCapacity(event, capacity_max, check_precedences,
                                       cluster_preds, assignment,
                                       tmp_possible_demands, chains, dp);

      // Ignore cuts covered by the exhaustive cut generator.
      if (i < kCtExhaustiveTargetSize) continue;

      const IntegerValue reachable_capacity = dp.CurrentMax();
      // Skip if no subset of event demands fits within `capacity_max` (avoids
      // dividing by zero in CeilRatio).
      if (reachable_capacity <= 0) continue;

      IntegerValue min_contrib = 0;
      if (!ComputeFluidMinContrib(
              start_min_buckets, sum_energy, sum_event_contributions,
              sum_start_min_contributions, reachable_capacity, min_contrib)) {
        break;
      }

      // Check if Jackson's rule (fluid release-date bound) strictly improved
      // over the single-current_start_min bound.
      bool uses_jackson = false;
      if (current_start_min < max_start_min) {
        const IntegerValue base_large_rect = CapProdI(sum_energy, sum_energy);
        if (!AtMinOrMaxInt64I(base_large_rect)) {
          const IntegerValue base_mean_rect =
              CeilRatio(base_large_rect, reachable_capacity);
          IntegerValue base_min_contrib =
              CapAddI(sum_event_contributions, base_mean_rect);
          if (!AtMinOrMaxInt64I(base_min_contrib)) {
            base_min_contrib = CeilRatio(base_min_contrib, 2);
            if (AddProductTo(sum_energy, current_start_min,
                             &base_min_contrib) &&
                min_contrib > base_min_contrib) {
              uses_jackson = true;
            }
          }
        }
      }

      // Check if TaskChain merging strictly improved min_contrib over the
      // unchained reachable capacity.
      const IntegerValue unchained_capacity = dp_no_chains.CurrentMax();
      bool uses_prec_chains = false;
      if (reachable_capacity < unchained_capacity) {
        IntegerValue min_contrib_no_chains = 0;
        if (ComputeFluidMinContrib(start_min_buckets, sum_energy,
                                   sum_event_contributions,
                                   sum_start_min_contributions,
                                   unchained_capacity, min_contrib_no_chains) &&
            min_contrib > min_contrib_no_chains) {
          uses_prec_chains = true;
        }
      }

      // Check if precedence bound tightening or eff_lp_end ordering actually
      // changed the prefix subset or strictly increased min_contrib.
      bool uses_prec_tighten =
          (max_lp_rank > i) || has_tightened_size_or_energy;
      if (!uses_prec_tighten && has_tightened_start_min) {
        IntegerValue untightened_min_contrib = 0;
        if (ComputeFluidMinContrib(
                orig_start_min_buckets, sum_energy, sum_event_contributions,
                sum_orig_start_min_contributions, reachable_capacity,
                untightened_min_contrib) &&
            min_contrib > untightened_min_contrib) {
          uses_prec_tighten = true;
        }
      }

      // The efficacy of the cut is the normalized violation of the above
      // equation. We will normalize by the sqrt of the sum of squared energies.
      double efficacy = (ToDouble(min_contrib) - lp_contrib) /
                        std::sqrt(ToDouble(sum_square_energy));
      IntegerValue chosen_min_contrib = min_contrib;
      bool chosen_uses_prec_transfer = false;
      bool chosen_has_custom_coeffs = false;

      if (check_precedences) {
        TryPrecedenceWeightTransfer(residual_tasks, i, cluster_preds,
                                    min_contrib, efficacy, chosen_min_contrib,
                                    chosen_uses_prec_transfer,
                                    chosen_has_custom_coeffs, candidate_coeffs);
      }

      // For a given start time, we only keep the best cut.
      // The reason is that if the cut is strongly violated, we can get a
      // sequence of violated cuts as we add more tasks. These new cuts will
      // be less violated, but will not bring anything useful to the LP
      // relaxation. At the same time, this sequence of cuts can push out
      // other cuts from a disjoint set of tasks.
      if (efficacy > best_efficacy) {
        best_efficacy = efficacy;
        best_end = i;
        best_min_contrib = chosen_min_contrib;
        best_uses_subset_sum = unchained_capacity < capacity_max;
        best_uses_jackson = uses_jackson;
        best_uses_prec_tighten = uses_prec_tighten;
        best_uses_prec_chains = uses_prec_chains;
        best_uses_prec_transfer = chosen_uses_prec_transfer;
        if (chosen_has_custom_coeffs) {
          best_coeffs = candidate_coeffs;
        } else {
          best_coeffs.clear();
        }
      }
    }

    // Step 4: Emit the best violated cut (if any) and attribute triggered
    // strengthening tags.
    if (best_end != -1) {
      LinearConstraintBuilder cut(model, best_min_contrib, kMaxIntegerValue);
      bool is_lifted = false;
      bool is_lifted_plus = false;
      bool add_energy_to_name = false;
      for (int i = 0; i <= best_end; ++i) {
        const CompletionTimeEvent* event = residual_tasks[i];
        is_lifted |= event->lifted;
        is_lifted_plus |= event->lifted_plus;
        add_energy_to_name |= event->use_decomposed_energy_min;
        const IntegerValue coeff =
            best_coeffs.empty() ? event->energy_min : best_coeffs[i];
        if (coeff != 0) {
          cut.AddTerm(event->end, coeff);
        }
      }
      std::string full_name(cut_name);
      if (add_energy_to_name) full_name.append("_energy");
      if (is_lifted_plus) {
        full_name.append("_lifted_plus");
      } else if (is_lifted) {
        full_name.append("_lifted");
      }
      if (best_uses_subset_sum) full_name.append("_subsetsum");
      if (best_uses_jackson) full_name.append("_jackson");
      if (best_uses_prec_tighten || best_uses_prec_chains ||
          best_uses_prec_transfer) {
        full_name.append("_prec");
        if (best_uses_prec_tighten) full_name.append("_tighten");
        if (best_uses_prec_chains) full_name.append("_chains");
        if (best_uses_prec_transfer) full_name.append("_transfer");
      }
      LinearConstraint built_cut;
      if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut)) {
        top_n_cuts.AddCut(std::move(built_cut), full_name, lp_values);
      }
    }
  }
}

CutGenerator CreateNoOverlapCompletionTimeCutGenerator(
    SchedulingConstraintHelper* helper, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  // Include start variables because backward-time cuts mirror interval starts
  // into `event->end`.
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kEnd | IntegerVariablesToAddMask::kStart);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  result.generate_cuts = [helper, model](LinearConstraintManager* manager) {
    if (!helper->SynchronizeAndSetTimeDirection(true)) return false;

    auto generate_cuts = [model, manager,
                          helper](bool time_is_forward) -> bool {
      if (!helper->SynchronizeAndSetTimeDirection(time_is_forward)) {
        return false;
      }
      std::vector<std::unique_ptr<CompletionTimeEvent>> events;
      const auto& lp_values = manager->LpValues();
      for (int index = 0; index < helper->NumTasks(); ++index) {
        if (!helper->IsPresent(index)) continue;
        const IntegerValue size_min = helper->SizeMin(index);
        if (size_min > 0) {
          auto event =
              std::make_unique<CompletionTimeEvent>(index, helper, nullptr);
          event->lp_end = event->end.LpValue(lp_values);
          events.push_back(std::move(event));
        }
      }

      CtExhaustiveHelper exhaustive_helper;
      TopNCuts top_n_cuts(5);
      std::vector<CompletionTimeEvent> residual_event_storage;
      std::vector<absl::Span<std::unique_ptr<CompletionTimeEvent>>>
          disjoint_events = SplitEventsInIndendentSets(events);
      for (const absl::Span<std::unique_ptr<CompletionTimeEvent>>& cluster :
           disjoint_events) {
        // Neither GenerateShortCompletionTimeCutsWithExactBound (>= 3 tasks)
        // nor GenerateCompletionTimeCutsWithEnergy (> kCtExhaustiveTargetSize)
        // can emit cuts for clusters of size <= 2.
        if (cluster.size() <= 2) continue;
        // Initialize per cluster so small clusters still detect precedences
        // when the full constraint has more than 100 tasks.
        exhaustive_helper.Init(cluster, model);
        if (!GenerateShortCompletionTimeCutsWithExactBound(
                "NoOverlapCompletionTimeExhaustive", lp_values, cluster,
                /*capacity_max=*/IntegerValue(1), exhaustive_helper, model,
                top_n_cuts, residual_event_storage)) {
          return false;
        }

        GenerateCompletionTimeCutsWithEnergy(
            "NoOverlapCompletionTimeQueyrane", lp_values, cluster,
            /*capacity_max=*/IntegerValue(1), exhaustive_helper, model,
            top_n_cuts, residual_event_storage);
      }
      top_n_cuts.TransferToManager(manager);
      return true;
    };
    if (!generate_cuts(/*time_is_forward=*/true)) return false;
    if (!generate_cuts(/*time_is_forward=*/false)) return false;
    return true;
  };
  return result;
}

CutGenerator CreateCumulativeCompletionTimeCutGenerator(
    SchedulingConstraintHelper* helper, SchedulingDemandHelper* demands_helper,
    const AffineExpression& capacity, Model* model) {
  CutGenerator result;
  result.only_run_at_level_zero = true;
  AppendVariablesFromCapacityAndDemands(capacity, demands_helper, model,
                                        &result.vars);
  // Include start variables because backward-time cuts mirror interval starts
  // into `event->end`.
  AddIntegerVariableFromIntervals(
      helper, model, &result.vars,
      IntegerVariablesToAddMask::kEnd | IntegerVariablesToAddMask::kStart);
  gtl::STLSortAndRemoveDuplicates(&result.vars);

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  SatSolver* sat_solver = model->GetOrCreate<SatSolver>();
  result.generate_cuts = [integer_trail, helper, demands_helper, capacity,
                          sat_solver,
                          model](LinearConstraintManager* manager) -> bool {
    auto generate_cuts = [integer_trail, sat_solver, model, manager, helper,
                          demands_helper,
                          capacity](bool time_is_forward) -> bool {
      DCHECK_EQ(sat_solver->CurrentDecisionLevel(), 0);
      if (!helper->SynchronizeAndSetTimeDirection(time_is_forward)) {
        return false;
      }
      if (!demands_helper->CacheAllEnergyValues()) return true;

      std::vector<std::unique_ptr<CompletionTimeEvent>> events;
      const auto& lp_values = manager->LpValues();
      const VariablesAssignment& assignment = sat_solver->Assignment();
      for (int index = 0; index < helper->NumTasks(); ++index) {
        if (!helper->IsPresent(index)) continue;
        if (!DecomposedEnergyIsPropagated(assignment, index, helper,
                                          demands_helper)) {
          return true;  // Propagation did not reach a fixed point. Abort.
        }
        if (helper->SizeMin(index) > 0 &&
            demands_helper->DemandMin(index) > 0) {
          auto event = std::make_unique<CompletionTimeEvent>(index, helper,
                                                             demands_helper);
          event->lp_end = event->end.LpValue(lp_values);
          events.push_back(std::move(event));
        }
      }

      CtExhaustiveHelper exhaustive_helper;
      const IntegerValue capacity_max = integer_trail->UpperBound(capacity);
      TopNCuts top_n_cuts(5);
      std::vector<absl::Span<std::unique_ptr<CompletionTimeEvent>>>
          disjoint_events = SplitEventsInIndendentSets(events);
      std::vector<CompletionTimeEvent> residual_event_storage;
      for (absl::Span<std::unique_ptr<CompletionTimeEvent>> cluster :
           disjoint_events) {
        // Neither GenerateShortCompletionTimeCutsWithExactBound (>= 3 tasks)
        // nor GenerateCompletionTimeCutsWithEnergy (> kCtExhaustiveTargetSize)
        // can emit cuts for clusters of size <= 2.
        if (cluster.size() <= 2) continue;
        // Initialize per cluster so small clusters still detect precedences
        // when the full constraint has more than 100 tasks.
        exhaustive_helper.Init(cluster, model);
        if (!GenerateShortCompletionTimeCutsWithExactBound(
                "CumulativeCompletionTimeExhaustive", lp_values, cluster,
                capacity_max, exhaustive_helper, model, top_n_cuts,
                residual_event_storage)) {
          return false;
        }

        GenerateCompletionTimeCutsWithEnergy(
            "CumulativeCompletionTimeQueyrane", lp_values, cluster,
            capacity_max, exhaustive_helper, model, top_n_cuts,
            residual_event_storage);
      }
      top_n_cuts.TransferToManager(manager);
      return true;
    };

    if (!generate_cuts(/*time_is_forward=*/true)) return false;
    if (!generate_cuts(/*time_is_forward=*/false)) return false;
    return true;
  };
  return result;
}

namespace {

struct FrozenPresenceView {
  IntegerVariable var = kNoIntegerVariable;
  bool is_direct = true;
};

void CollectReservoirCutVariables(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, Model* model,
    std::vector<IntegerVariable>* vars,
    std::vector<FrozenPresenceView>* presence_views) {
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();
  presence_views->clear();
  presence_views->reserve(times.size());
  for (int i = 0; i < times.size(); ++i) {
    FrozenPresenceView pv;
    if (assignment.LiteralIsFalse(presences[i])) {
      presence_views->push_back(pv);
      continue;
    }
    if (!times[i].IsConstant()) {
      vars->push_back(PositiveVariable(times[i].var));
    }
    if (!deltas[i].IsConstant()) {
      vars->push_back(PositiveVariable(deltas[i].var));
    }
    if (!assignment.LiteralIsTrue(presences[i]) &&
        encoder->LiteralOrNegationHasView(presences[i], &pv.var,
                                          &pv.is_direct)) {
      vars->push_back(PositiveVariable(pv.var));
    }
    presence_views->push_back(pv);
  }
  gtl::STLSortAndRemoveDuplicates(vars);
}

// Returns {has_lp_view, lp_value} for `lit` using the frozen construction-time
// view so generated cuts never reference variables absent from `CutGenerator`.
std::pair<bool, double> GetFrozenPresenceLpValue(
    Literal lit, FrozenPresenceView pv, const VariablesAssignment& assignment,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values) {
  if (assignment.LiteralIsTrue(lit)) return {true, 1.0};
  if (assignment.LiteralIsFalse(lit)) return {true, 0.0};
  if (pv.var == kNoIntegerVariable) return {false, 0.0};
  const double val = lp_values[pv.var];
  return {true, pv.is_direct ? val : 1.0 - val};
}

// Adds `coeff * z` to `cut` using the frozen construction-time view `pv`.
// Returns false if `-coeff` would overflow int64_t.
bool AddFrozenPresenceTerm(FrozenPresenceView pv, int64_t coeff,
                           LinearConstraintBuilder* cut) {
  if (coeff == 0) return true;
  if (coeff == std::numeric_limits<int64_t>::min()) return false;
  DCHECK_NE(pv.var, kNoIntegerVariable);
  if (pv.is_direct) {
    cut->AddTerm(pv.var, IntegerValue(coeff));
  } else {
    cut->AddTerm(pv.var, IntegerValue(-coeff));
    cut->AddConstant(IntegerValue(coeff));
  }
  return true;
}

double ExactUnsignedDiffAsDouble(int64_t hi, int64_t lo) {
  DCHECK_GE(hi, lo);
  return static_cast<double>(static_cast<uint64_t>(hi) -
                             static_cast<uint64_t>(lo));
}

// Evaluates f_{a,b}(t) = clamp(b + 1 - t, 0, b - a + 1).
int64_t WindowWeight(int64_t t, int64_t a, int64_t b) {
  const int64_t width = b - a + 1;
  if (t <= a) return width;
  if (t >= b + 1) return 0;
  return b + 1 - t;
}

// Represents the affine function `offset - slope_neg * t` over [t_min, t_max].
struct WindowEnvelope {
  int64_t slope_neg = 0;  // In [0, scale].
  int64_t offset = 0;
  double lp_value = 0.0;
};

// Computes the tightest valid integer-coefficient linear lower bound
// (`offset - slope_neg * t <= scale * f_{a,b}(t)` for all t in [t_min, t_max])
// or upper bound (`>=`) at `t_lp`. Returns std::nullopt on overflow.
std::optional<WindowEnvelope> ComputeWindowEnvelope(int64_t t_min,
                                                    int64_t t_max, double t_lp,
                                                    int64_t a, int64_t b,
                                                    int64_t scale,
                                                    bool is_lower_bound) {
  const int64_t width = b - a + 1;
  if (t_max <= a) {
    int64_t c = 0;
    if (MulIntoOverflow(scale, width, &c)) return std::nullopt;
    return WindowEnvelope{0, c, static_cast<double>(c)};
  }
  if (t_min >= b + 1) {
    return WindowEnvelope{0, 0, 0.0};
  }
  if (t_min >= a && t_max <= b + 1) {
    int64_t c = 0;
    if (MulIntoOverflow(scale, b + 1, &c)) return std::nullopt;
    return WindowEnvelope{scale, c, static_cast<double>(c) - scale * t_lp};
  }

  // Breakpoints of the piecewise-linear function f_{a,b}(t) on [t_min, t_max].
  int64_t bps[4];
  int num_bps = 0;
  bps[num_bps++] = t_min;
  if (t_min < a && a < t_max) bps[num_bps++] = a;
  if (t_min < b + 1 && b + 1 < t_max) bps[num_bps++] = b + 1;
  bps[num_bps++] = t_max;

  // Candidate integer slopes in [0, scale]: 0, scale, and rounded secant.
  int64_t cand_slopes[3] = {0, scale, 0};
  int num_cands = 2;
  if (is_lower_bound) {
    if (t_min < a && t_max <= b + 1) {
      const double s = ExactUnsignedDiffAsDouble(t_max, a) /
                       ExactUnsignedDiffAsDouble(t_max, t_min);
      cand_slopes[num_cands++] = std::clamp<int64_t>(
          std::llround(std::clamp(s, 0.0, 1.0) * scale), 0, scale);
    } else if (t_min < a && b + 1 < t_max) {
      const double s =
          static_cast<double>(width) / ExactUnsignedDiffAsDouble(b + 1, t_min);
      cand_slopes[num_cands++] = std::clamp<int64_t>(
          std::llround(std::clamp(s, 0.0, 1.0) * scale), 0, scale);
    }
  } else {
    if (a <= t_min && b + 1 < t_max) {
      const double s = ExactUnsignedDiffAsDouble(b + 1, t_min) /
                       ExactUnsignedDiffAsDouble(t_max, t_min);
      cand_slopes[num_cands++] = std::clamp<int64_t>(
          std::llround(std::clamp(s, 0.0, 1.0) * scale), 0, scale);
    } else if (t_min < a && b + 1 < t_max) {
      const double s =
          static_cast<double>(width) / ExactUnsignedDiffAsDouble(t_max, a);
      cand_slopes[num_cands++] = std::clamp<int64_t>(
          std::llround(std::clamp(s, 0.0, 1.0) * scale), 0, scale);
    }
  }

  std::optional<WindowEnvelope> best;
  for (int ci = 0; ci < num_cands; ++ci) {
    const int64_t m = cand_slopes[ci];
    bool overflow = false;
    int64_t c = is_lower_bound ? std::numeric_limits<int64_t>::max()
                               : std::numeric_limits<int64_t>::min();
    for (int bi = 0; bi < num_bps; ++bi) {
      const int64_t t = bps[bi];
      int64_t sf = 0;
      int64_t mt = 0;
      if (MulIntoOverflow(scale, WindowWeight(t, a, b), &sf) ||
          MulIntoOverflow(m, t, &mt)) {
        overflow = true;
        break;
      }
      int64_t val = sf;
      if (AddIntoOverflow(mt, &val)) {
        overflow = true;
        break;
      }
      c = is_lower_bound ? std::min(c, val) : std::max(c, val);
    }
    if (overflow) continue;
    const double lp_val =
        static_cast<double>(c) - static_cast<double>(m) * t_lp;
    if (!best.has_value() ||
        (is_lower_bound ? lp_val > best->lp_value : lp_val < best->lp_value)) {
      best = WindowEnvelope{m, c, lp_val};
    }
  }
  return best;
}

// Adds a tight linear lower bound on `z_e * d_e` to `cut` (for state 1:
// guaranteed at or before t) and returns its LP value.
double AddGuaranteedEventLowerBound(AffineExpression delta,
                                    FrozenPresenceView presence_view,
                                    bool is_mandatory, bool has_view,
                                    int64_t d_min, int64_t d_max, double d_lp,
                                    double z_lp, LinearConstraintBuilder* cut) {
  if (is_mandatory) {
    if (cut != nullptr) cut->AddTerm(delta, IntegerValue(1));
    return d_lp;
  }
  if (!has_view) {
    const int64_t c = std::min<int64_t>(0, d_min);
    if (cut != nullptr && c != 0) cut->AddConstant(IntegerValue(c));
    return static_cast<double>(c);
  }
  if (d_min == d_max) {
    if (cut != nullptr) {
      CHECK(AddFrozenPresenceTerm(presence_view, d_min, cut));
    }
    return static_cast<double>(d_min) * z_lp;
  }
  // Two exact McCormick lower bounds on z * d for z in {0,1}, d in
  // [d_min,d_max]:
  //   (1) d_min * z
  //   (2) d + d_max * z - d_max
  const double lp1 = static_cast<double>(d_min) * z_lp;
  const double lp2 = d_lp + static_cast<double>(d_max) * (z_lp - 1.0);
  if (lp1 >= lp2) {
    if (cut != nullptr && d_min != 0) {
      CHECK(AddFrozenPresenceTerm(presence_view, d_min, cut));
    }
    return lp1;
  }
  if (cut != nullptr) {
    cut->AddTerm(delta, IntegerValue(1));
    if (d_max != 0) {
      CHECK(AddFrozenPresenceTerm(presence_view, d_max, cut));
      cut->AddConstant(IntegerValue(-d_max));
    }
  }
  return lp2;
}

// Adds a tight linear lower bound on `1[t_e <= t] * z_e * d_e` (for state 2:
// uncertain t_min <= t < t_max) and returns its LP value.
double AddUncertainEventLowerBound(AffineExpression delta,
                                   FrozenPresenceView presence_view,
                                   bool is_mandatory, bool has_view,
                                   int64_t d_min, int64_t d_max, double d_lp,
                                   double z_lp, LinearConstraintBuilder* cut) {
  if (d_min >= 0) return 0.0;
  if (d_max <= 0) {
    // Pure consumer: min(0, z * d) == z * d always.
    return AddGuaranteedEventLowerBound(delta, presence_view, is_mandatory,
                                        has_view, d_min, d_max, d_lp, z_lp,
                                        cut);
  }
  // Zero-crossing demand (d_min < 0 < d_max).
  if (is_mandatory) {
    const double lp1 = static_cast<double>(d_min);
    const double lp2 = d_lp - static_cast<double>(d_max);
    if (lp1 >= lp2) {
      if (cut != nullptr) cut->AddConstant(IntegerValue(d_min));
      return lp1;
    }
    if (cut != nullptr) {
      cut->AddTerm(delta, IntegerValue(1));
      cut->AddConstant(IntegerValue(-d_max));
    }
    return lp2;
  }
  if (has_view) {
    if (cut != nullptr) {
      CHECK(AddFrozenPresenceTerm(presence_view, d_min, cut));
    }
    return static_cast<double>(d_min) * z_lp;
  }
  if (cut != nullptr) cut->AddConstant(IntegerValue(d_min));
  return static_cast<double>(d_min);
}

void GenerateOneSidedReservoirTimeTableCuts(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences,
    absl::Span<const FrozenPresenceView> presence_views, int64_t capacity,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    Model* model, TopNCuts* top_n_cuts) {
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();

  struct EventInfo {
    int index;
    int64_t t_min;
    int64_t t_max;
    int64_t d_min;
    int64_t d_max;
    double d_lp;
    double z_lp;
    double s1_lp;
    double s2_lp;
    bool is_mandatory;
    bool has_view;
  };
  std::vector<EventInfo> events;
  events.reserve(times.size());
  int64_t sum_max_pos = 0;
  for (int i = 0; i < times.size(); ++i) {
    if (assignment.LiteralIsFalse(presences[i])) continue;
    const int64_t d_min = integer_trail->LevelZeroLowerBound(deltas[i]).value();
    const int64_t d_max = integer_trail->LevelZeroUpperBound(deltas[i]).value();
    if (d_min == 0 && d_max == 0) continue;
    if (d_max > 0 && AddIntoOverflow(d_max, &sum_max_pos)) {
      sum_max_pos = std::numeric_limits<int64_t>::max();
    }

    const int64_t t_min = integer_trail->LevelZeroLowerBound(times[i]).value();
    const int64_t t_max = integer_trail->LevelZeroUpperBound(times[i]).value();
    const bool is_mandatory = assignment.LiteralIsTrue(presences[i]);
    const auto [has_view, z_lp] = GetFrozenPresenceLpValue(
        presences[i], presence_views[i], assignment, lp_values);
    const double d_lp = deltas[i].LpValue(lp_values);
    const double s1_lp = AddGuaranteedEventLowerBound(
        deltas[i], presence_views[i], is_mandatory, has_view, d_min, d_max,
        d_lp, z_lp, /*cut=*/nullptr);
    const double s2_lp =
        t_min < t_max ? AddUncertainEventLowerBound(
                            deltas[i], presence_views[i], is_mandatory,
                            has_view, d_min, d_max, d_lp, z_lp, /*cut=*/nullptr)
                      : 0.0;
    events.push_back({i, t_min, t_max, d_min, d_max, d_lp, z_lp, s1_lp, s2_lp,
                      is_mandatory, has_view});
  }
  if (sum_max_pos <= capacity) return;

  // Sweep all level-0 breakpoints to find violated timestamps.
  std::vector<std::pair<int64_t, double>> sweep;
  sweep.reserve(2 * events.size());
  for (const EventInfo& e : events) {
    if (e.t_min < e.t_max) {
      if (e.s2_lp != 0.0) sweep.push_back({e.t_min, e.s2_lp});
      const double diff = e.s1_lp - e.s2_lp;
      if (diff != 0.0) sweep.push_back({e.t_max, diff});
    } else if (e.s1_lp != 0.0) {
      sweep.push_back({e.t_max, e.s1_lp});
    }
  }
  absl::c_sort(sweep,
               [](const auto& a, const auto& b) { return a.first < b.first; });

  std::vector<std::pair<double, int64_t>> violated_times;
  double cur_lp = 0.0;
  for (int i = 0; i < sweep.size();) {
    const int64_t t = sweep[i].first;
    while (i < sweep.size() && sweep[i].first == t) {
      cur_lp += sweep[i].second;
      ++i;
    }
    const double violation = cur_lp - static_cast<double>(capacity);
    if (violation >= kMinCutViolation) {
      violated_times.push_back({violation, t});
    }
  }
  if (violated_times.empty()) return;

  // Build at most the top 10 most-violated timestamps to keep work O(N).
  const int kMaxCandidateTimes = 10;
  if (violated_times.size() > kMaxCandidateTimes) {
    std::partial_sort(
        violated_times.begin(), violated_times.begin() + kMaxCandidateTimes,
        violated_times.end(),
        [](const auto& a, const auto& b) { return a.first > b.first; });
    violated_times.resize(kMaxCandidateTimes);
  }

  for (const auto [unused_viol, t] : violated_times) {
    LinearConstraintBuilder cut(model, kMinIntegerValue,
                                IntegerValue(capacity));
    for (const EventInfo& e : events) {
      if (e.t_min > t) continue;
      if (e.t_max <= t) {
        AddGuaranteedEventLowerBound(deltas[e.index], presence_views[e.index],
                                     e.is_mandatory, e.has_view, e.d_min,
                                     e.d_max, e.d_lp, e.z_lp, &cut);
      } else {
        AddUncertainEventLowerBound(deltas[e.index], presence_views[e.index],
                                    e.is_mandatory, e.has_view, e.d_min,
                                    e.d_max, e.d_lp, e.z_lp, &cut);
      }
    }
    LinearConstraint built_cut;
    if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut) &&
        built_cut.ub > kMinIntegerValue && built_cut.ub < kMaxIntegerValue &&
        !PossibleOverflow(*integer_trail, built_cut)) {
      top_n_cuts->AddCut(std::move(built_cut), "ReservoirTimeTable", lp_values);
    }
  }
}

// Adds a valid linear lower bound on `coeff * (offset - slope_neg * time)` to
// `cut`, returning false on integer overflow.
bool AddScaledEnvelopeTerm(int64_t coeff, const WindowEnvelope& env,
                           AffineExpression time,
                           LinearConstraintBuilder* cut) {
  if (coeff == 0) return true;
  int64_t const_term = 0;
  int64_t time_coeff = 0;
  if (MulIntoOverflow(coeff, env.offset, &const_term) ||
      MulIntoOverflow(coeff, -env.slope_neg, &time_coeff)) {
    return false;
  }
  if (const_term != 0) cut->AddConstant(IntegerValue(const_term));
  if (time_coeff != 0) cut->AddTerm(time, IntegerValue(time_coeff));
  return true;
}

void GenerateOneSidedReservoirIntegralCuts(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences,
    absl::Span<const FrozenPresenceView> presence_views, int64_t capacity,
    const util_intops::StrongVector<IntegerVariable, double>& lp_values,
    Model* model, TopNCuts* top_n_cuts) {
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();

  struct EventData {
    int index;
    int64_t t_min;
    int64_t t_max;
    int64_t d_min;
    int64_t d_max;
    double t_lp;
    double d_lp;
    double z_lp;
    bool is_mandatory;
    bool has_view;
  };
  std::vector<EventData> events;
  events.reserve(times.size());
  int64_t global_t_min = std::numeric_limits<int64_t>::max();
  int64_t global_t_max = std::numeric_limits<int64_t>::min();
  int64_t sum_max_pos = 0;
  int64_t max_abs_d = 0;
  for (int i = 0; i < times.size(); ++i) {
    if (assignment.LiteralIsFalse(presences[i])) continue;
    const int64_t d_min = integer_trail->LevelZeroLowerBound(deltas[i]).value();
    const int64_t d_max = integer_trail->LevelZeroUpperBound(deltas[i]).value();
    if (d_min == 0 && d_max == 0) continue;
    if (d_max > 0 && AddIntoOverflow(d_max, &sum_max_pos)) {
      sum_max_pos = std::numeric_limits<int64_t>::max();
    }
    const int64_t abs_d_min = d_min == std::numeric_limits<int64_t>::min()
                                  ? std::numeric_limits<int64_t>::max()
                                  : std::abs(d_min);
    const int64_t abs_d_max = d_max == std::numeric_limits<int64_t>::min()
                                  ? std::numeric_limits<int64_t>::max()
                                  : std::abs(d_max);
    max_abs_d = std::max(max_abs_d, std::max(abs_d_min, abs_d_max));

    const int64_t t_min = integer_trail->LevelZeroLowerBound(times[i]).value();
    const int64_t t_max = integer_trail->LevelZeroUpperBound(times[i]).value();
    global_t_min = std::min(global_t_min, t_min);
    global_t_max = std::max(global_t_max, t_max);

    const bool is_mandatory = assignment.LiteralIsTrue(presences[i]);
    const auto [has_view, z_lp] = GetFrozenPresenceLpValue(
        presences[i], presence_views[i], assignment, lp_values);
    events.push_back({i, t_min, t_max, d_min, d_max,
                      times[i].LpValue(lp_values), deltas[i].LpValue(lp_values),
                      z_lp, is_mandatory, has_view});
  }
  if (events.empty() || sum_max_pos <= capacity) return;

  // Sweep the LP step profile to locate violated time windows [a, b].
  std::vector<std::pair<double, double>> lp_sweep;
  lp_sweep.reserve(events.size());
  for (const EventData& e : events) {
    lp_sweep.push_back({e.t_lp, e.z_lp * e.d_lp});
  }
  absl::c_sort(lp_sweep,
               [](const auto& a, const auto& b) { return a.first < b.first; });

  struct CandidateWindow {
    double score;
    int64_t a;
    int64_t b;
  };
  std::vector<CandidateWindow> windows;
  double level = 0.0;
  bool in_violation = false;
  double viol_start = 0.0;
  double peak_t = 0.0;
  double peak_excess = 0.0;
  double area_excess = 0.0;
  const auto clamp_double_to_int64 = [&](double x) -> int64_t {
    // Guard against hi rounding up to 2^63 when global_t_max >= 2^63 - 512.
    constexpr double kInt64MaxAsDouble =
        static_cast<double>(std::numeric_limits<int64_t>::max());
    if (!(x > static_cast<double>(global_t_min))) return global_t_min;
    if (!(x < static_cast<double>(global_t_max)) || x >= kInt64MaxAsDouble) {
      return global_t_max;
    }
    return static_cast<int64_t>(x);
  };
  const auto push_window = [&](int64_t a, int64_t b, double score) {
    a = std::clamp(a, global_t_min, global_t_max);
    b = std::clamp(b, global_t_min, global_t_max);
    if (a <= b && b < kMaxIntegerValue.value()) {
      windows.push_back({score, a, b});
    }
  };
  for (int i = 0; i < lp_sweep.size();) {
    const double t = lp_sweep[i].first;
    while (i < lp_sweep.size() && lp_sweep[i].first == t) {
      level += lp_sweep[i].second;
      ++i;
    }
    const double next_t = i < lp_sweep.size()
                              ? lp_sweep[i].first
                              : static_cast<double>(global_t_max) + 1.0;
    const double excess = level - static_cast<double>(capacity);
    if (excess >= kMinCutViolation) {
      if (!in_violation) {
        in_violation = true;
        viol_start = t;
        peak_t = t;
        peak_excess = excess;
        area_excess = 0.0;
      }
      if (excess > peak_excess) {
        peak_excess = excess;
        peak_t = t;
      }
      area_excess += excess * std::max(1.0, next_t - t);
    } else if (in_violation) {
      const double viol_end = t - 1.0;
      const int64_t a_lo = clamp_double_to_int64(std::floor(viol_start));
      const int64_t b_hi = clamp_double_to_int64(std::ceil(viol_end));
      push_window(a_lo, b_hi, area_excess);
      push_window(clamp_double_to_int64(std::ceil(viol_start)),
                  clamp_double_to_int64(std::floor(viol_end)),
                  area_excess * 0.9);
      // Prefix [global_t_min, b_hi] makes f_{a,b} convex (exact for producers);
      // suffix [a_lo, global_t_max] makes f_{a,b} concave (exact for
      // consumers).
      push_window(global_t_min, b_hi, area_excess * 0.85);
      push_window(a_lo, global_t_max, area_excess * 0.85);
      const int64_t p_int = clamp_double_to_int64(std::floor(peak_t));
      push_window(p_int, p_int, peak_excess);
      in_violation = false;
    }
  }
  if (in_violation) {
    const int64_t a_lo = clamp_double_to_int64(std::floor(viol_start));
    push_window(a_lo, global_t_max, area_excess);
    const int64_t p_int = clamp_double_to_int64(std::floor(peak_t));
    push_window(p_int, p_int, peak_excess);
  }
  // Always include the global window (tightens McCormick envelopes on variable
  // or optional events).
  push_window(global_t_min, global_t_max, 0.0);

  // Deduplicate and take top 8 candidate windows.
  absl::c_sort(windows, [](const CandidateWindow& x, const CandidateWindow& y) {
    return std::tie(x.a, x.b, y.score) < std::tie(y.a, y.b, x.score);
  });
  int unique_size = 0;
  for (int i = 0; i < windows.size(); ++i) {
    if (unique_size > 0 && windows[unique_size - 1].a == windows[i].a &&
        windows[unique_size - 1].b == windows[i].b) {
      windows[unique_size - 1].score =
          std::max(windows[unique_size - 1].score, windows[i].score);
      continue;
    }
    windows[unique_size++] = windows[i];
  }
  windows.resize(unique_size);
  const int kMaxWindows = 12;
  if (windows.size() > kMaxWindows) {
    std::partial_sort(windows.begin(), windows.begin() + kMaxWindows,
                      windows.end(),
                      [](const CandidateWindow& x, const CandidateWindow& y) {
                        return x.score > y.score;
                      });
    windows.resize(kMaxWindows);
  }

  for (const CandidateWindow& win : windows) {
    const int64_t a = win.a;
    const int64_t b = win.b;
    int64_t width = 0;
    {
      int64_t diff = 0;
      if (SubIntoOverflow(b, a, &diff) || AddIntoOverflow(1, &diff) ||
          diff <= 0) {
        continue;
      }
      width = diff;
    }

    // Use a small integer scale S = 60 when safe to approximate secant slopes
    // tightly with exact integer arithmetic; fall back to S = 1 otherwise.
    int64_t scale = 1;
    int64_t global_span = 0;
    if (width <= 100000 && max_abs_d <= 100000000 &&
        !SubIntoOverflow(global_t_max, global_t_min, &global_span) &&
        global_span <= 1000000) {
      scale = 60;
    }

    int64_t rhs_sw = 0;
    int64_t rhs = 0;
    if (MulIntoOverflow(scale, width, &rhs_sw) ||
        MulIntoOverflow(capacity, rhs_sw, &rhs) ||
        rhs >= kMaxIntegerValue.value() || rhs <= kMinIntegerValue.value()) {
      continue;
    }

    LinearConstraintBuilder cut(model, kMinIntegerValue, IntegerValue(rhs));
    bool failed = false;
    for (const EventData& e : events) {
      if (e.t_min >= b + 1) continue;
      const AffineExpression time = times[e.index];
      const AffineExpression delta = deltas[e.index];
      const FrozenPresenceView presence_view = presence_views[e.index];

      int64_t v_min = 0;
      int64_t v_max = 0;
      if (MulIntoOverflow(scale, WindowWeight(e.t_max, a, b), &v_min) ||
          MulIntoOverflow(scale, WindowWeight(e.t_min, a, b), &v_max)) {
        failed = true;
        break;
      }

      const std::optional<WindowEnvelope> lb_env = ComputeWindowEnvelope(
          e.t_min, e.t_max, e.t_lp, a, b, scale, /*is_lower_bound=*/true);
      const std::optional<WindowEnvelope> ub_env = ComputeWindowEnvelope(
          e.t_min, e.t_max, e.t_lp, a, b, scale, /*is_lower_bound=*/false);
      if (!lb_env.has_value() || !ub_env.has_value()) {
        failed = true;
        break;
      }

      if (e.is_mandatory && e.d_min == e.d_max) {
        // Exact mandatory fixed demand.
        const WindowEnvelope& env = e.d_min > 0 ? *lb_env : *ub_env;
        if (!AddScaledEnvelopeTerm(e.d_min, env, time, &cut)) {
          failed = true;
          break;
        }
      } else if (e.is_mandatory) {
        // Mandatory variable demand: tighter of the 2 McCormick lower bounds on
        // d * v where v = scale * f_{a,b}(t) in [v_min, v_max].
        //   (1) d_min * v + v_min * d - d_min * v_min
        //   (2) d_max * v + v_max * d - d_max * v_max
        const WindowEnvelope& env1 = e.d_min >= 0 ? *lb_env : *ub_env;
        const WindowEnvelope& env2 = e.d_max >= 0 ? *lb_env : *ub_env;
        const double lp1 = static_cast<double>(e.d_min) * env1.lp_value +
                           static_cast<double>(v_min) * (e.d_lp - e.d_min);
        const double lp2 = static_cast<double>(e.d_max) * env2.lp_value +
                           static_cast<double>(v_max) * (e.d_lp - e.d_max);
        const int64_t d_ref = lp1 >= lp2 ? e.d_min : e.d_max;
        const int64_t v_ref = lp1 >= lp2 ? v_min : v_max;
        const WindowEnvelope& env = lp1 >= lp2 ? env1 : env2;
        int64_t neg_dv = 0;
        if (MulIntoOverflow(d_ref, -v_ref, &neg_dv) ||
            !AddScaledEnvelopeTerm(d_ref, env, time, &cut)) {
          failed = true;
          break;
        }
        if (v_ref != 0) cut.AddTerm(delta, IntegerValue(v_ref));
        if (neg_dv != 0) cut.AddConstant(IntegerValue(neg_dv));
      } else if (!e.has_view) {
        // Optional without LP view: use conservative constant lower bound.
        int64_t p_min = 0;
        if (e.d_min < 0 && MulIntoOverflow(e.d_min, v_max, &p_min)) {
          failed = true;
          break;
        }
        if (p_min < 0) cut.AddConstant(IntegerValue(p_min));
      } else if (e.d_min == e.d_max) {
        // Optional fixed demand with LP view.
        if (e.d_min > 0) {
          // Lower bound on z * v: max(v_min * z, lb_env + v_max * (z - 1)).
          const double lp1 = static_cast<double>(v_min) * e.z_lp;
          const double lp2 =
              lb_env->lp_value + static_cast<double>(v_max) * (e.z_lp - 1.0);
          if (lp1 >= lp2) {
            int64_t dv = 0;
            if (MulIntoOverflow(e.d_min, v_min, &dv) ||
                !AddFrozenPresenceTerm(presence_view, dv, &cut)) {
              failed = true;
              break;
            }
          } else {
            int64_t dv = 0;
            if (MulIntoOverflow(e.d_min, v_max, &dv) ||
                !AddScaledEnvelopeTerm(e.d_min, *lb_env, time, &cut) ||
                !AddFrozenPresenceTerm(presence_view, dv, &cut)) {
              failed = true;
              break;
            }
            if (dv != 0) cut.AddConstant(IntegerValue(-dv));
          }
        } else {
          // d_min < 0 -> upper bound on z * v: min(v_max * z, ub_env +
          // v_min*(z-1)).
          const double lp1 = static_cast<double>(v_max) * e.z_lp;
          const double lp2 =
              ub_env->lp_value + static_cast<double>(v_min) * (e.z_lp - 1.0);
          if (lp1 <= lp2) {
            int64_t dv = 0;
            if (MulIntoOverflow(e.d_min, v_max, &dv) ||
                !AddFrozenPresenceTerm(presence_view, dv, &cut)) {
              failed = true;
              break;
            }
          } else {
            int64_t dv = 0;
            if (MulIntoOverflow(e.d_min, v_min, &dv) ||
                !AddScaledEnvelopeTerm(e.d_min, *ub_env, time, &cut) ||
                !AddFrozenPresenceTerm(presence_view, dv, &cut)) {
              failed = true;
              break;
            }
            if (dv != 0) cut.AddConstant(IntegerValue(-dv));
          }
        }
      } else {
        // Optional variable demand with LP view.
        // Product d * v lies in [p_min, p_max]. Compare:
        //   (1) p_min * z
        //   (2) McCormickLB(d, v) + p_max * (z - 1)
        int64_t p1 = 0, p2 = 0, p3 = 0, p4 = 0;
        if (MulIntoOverflow(e.d_min, v_min, &p1) ||
            MulIntoOverflow(e.d_min, v_max, &p2) ||
            MulIntoOverflow(e.d_max, v_min, &p3) ||
            MulIntoOverflow(e.d_max, v_max, &p4)) {
          failed = true;
          break;
        }
        const int64_t p_min = std::min({p1, p2, p3, p4});
        const int64_t p_max = std::max({p1, p2, p3, p4});
        const WindowEnvelope& env1 = e.d_min >= 0 ? *lb_env : *ub_env;
        const WindowEnvelope& env2 = e.d_max >= 0 ? *lb_env : *ub_env;
        const double mc1 = static_cast<double>(e.d_min) * env1.lp_value +
                           static_cast<double>(v_min) * (e.d_lp - e.d_min);
        const double mc2 = static_cast<double>(e.d_max) * env2.lp_value +
                           static_cast<double>(v_max) * (e.d_lp - e.d_max);
        const double mc_best = std::max(mc1, mc2);
        const double lp1 = static_cast<double>(p_min) * e.z_lp;
        const double lp2 =
            mc_best + static_cast<double>(p_max) * (e.z_lp - 1.0);
        if (lp1 >= lp2) {
          if (!AddFrozenPresenceTerm(presence_view, p_min, &cut)) {
            failed = true;
            break;
          }
        } else {
          const int64_t d_ref = mc1 >= mc2 ? e.d_min : e.d_max;
          const int64_t v_ref = mc1 >= mc2 ? v_min : v_max;
          const WindowEnvelope& env = mc1 >= mc2 ? env1 : env2;
          int64_t neg_dv = 0;
          if (MulIntoOverflow(d_ref, -v_ref, &neg_dv) ||
              !AddScaledEnvelopeTerm(d_ref, env, time, &cut)) {
            failed = true;
            break;
          }
          if (v_ref != 0) cut.AddTerm(delta, IntegerValue(v_ref));
          if (neg_dv != 0) cut.AddConstant(IntegerValue(neg_dv));
          if (!AddFrozenPresenceTerm(presence_view, p_max, &cut)) {
            failed = true;
            break;
          }
          if (p_max != 0) cut.AddConstant(IntegerValue(-p_max));
        }
      }
    }
    if (failed) continue;

    LinearConstraint built_cut;
    if (cut.BuildIntoConstraintAndCheckOverflow(&built_cut) &&
        built_cut.ub > kMinIntegerValue && built_cut.ub < kMaxIntegerValue &&
        !PossibleOverflow(*integer_trail, built_cut)) {
      const double activity = ComputeActivity(built_cut, lp_values);
      if (activity >= static_cast<double>(built_cut.ub.value()) +
                          kMinCutViolation * static_cast<double>(scale)) {
        top_n_cuts->AddCut(std::move(built_cut), "ReservoirIntegral",
                           lp_values);
      }
    }
  }
}

}  // namespace

CutGenerator CreateReservoirTimeTableCutGenerator(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, int64_t min_level, int64_t max_level,
    Model* model) {
  CHECK_EQ(times.size(), deltas.size());
  CHECK_EQ(times.size(), presences.size());
  CHECK_LE(min_level, 0);
  CHECK_GE(max_level, 0);
  CutGenerator result;
  result.only_run_at_level_zero = true;
  std::vector<FrozenPresenceView> presence_views;
  CollectReservoirCutVariables(times, deltas, presences, model, &result.vars,
                               &presence_views);

  std::vector<AffineExpression> owned_times(times.begin(), times.end());
  std::vector<AffineExpression> owned_deltas(deltas.begin(), deltas.end());
  std::vector<AffineExpression> negated_deltas;
  negated_deltas.reserve(deltas.size());
  for (const AffineExpression& d : deltas) {
    negated_deltas.push_back(d.Negated());
  }
  std::vector<Literal> owned_presences(presences.begin(), presences.end());

  result.generate_cuts = [owned_times = std::move(owned_times),
                          owned_deltas = std::move(owned_deltas),
                          negated_deltas = std::move(negated_deltas),
                          owned_presences = std::move(owned_presences),
                          presence_views = std::move(presence_views), min_level,
                          max_level, model](LinearConstraintManager* manager) {
    const auto& lp_values = manager->LpValues();
    if (lp_values.empty()) return true;
    TopNCuts top_n_cuts(5);
    if (max_level < kMaxIntegerValue.value()) {
      GenerateOneSidedReservoirTimeTableCuts(
          owned_times, owned_deltas, owned_presences, presence_views, max_level,
          lp_values, model, &top_n_cuts);
    }
    if (min_level > kMinIntegerValue.value()) {
      GenerateOneSidedReservoirTimeTableCuts(
          owned_times, negated_deltas, owned_presences, presence_views,
          -min_level, lp_values, model, &top_n_cuts);
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };
  return result;
}

CutGenerator CreateReservoirIntegralCutGenerator(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, int64_t min_level, int64_t max_level,
    Model* model) {
  CHECK_EQ(times.size(), deltas.size());
  CHECK_EQ(times.size(), presences.size());
  CHECK_LE(min_level, 0);
  CHECK_GE(max_level, 0);
  CutGenerator result;
  result.only_run_at_level_zero = true;
  std::vector<FrozenPresenceView> presence_views;
  CollectReservoirCutVariables(times, deltas, presences, model, &result.vars,
                               &presence_views);

  std::vector<AffineExpression> owned_times(times.begin(), times.end());
  std::vector<AffineExpression> owned_deltas(deltas.begin(), deltas.end());
  std::vector<AffineExpression> negated_deltas;
  negated_deltas.reserve(deltas.size());
  for (const AffineExpression& d : deltas) {
    negated_deltas.push_back(d.Negated());
  }
  std::vector<Literal> owned_presences(presences.begin(), presences.end());

  result.generate_cuts = [owned_times = std::move(owned_times),
                          owned_deltas = std::move(owned_deltas),
                          negated_deltas = std::move(negated_deltas),
                          owned_presences = std::move(owned_presences),
                          presence_views = std::move(presence_views), min_level,
                          max_level, model](LinearConstraintManager* manager) {
    const auto& lp_values = manager->LpValues();
    if (lp_values.empty()) return true;
    TopNCuts top_n_cuts(5);
    if (max_level < kMaxIntegerValue.value()) {
      GenerateOneSidedReservoirIntegralCuts(
          owned_times, owned_deltas, owned_presences, presence_views, max_level,
          lp_values, model, &top_n_cuts);
    }
    if (min_level > kMinIntegerValue.value()) {
      GenerateOneSidedReservoirIntegralCuts(
          owned_times, negated_deltas, owned_presences, presence_views,
          -min_level, lp_values, model, &top_n_cuts);
    }
    top_n_cuts.TransferToManager(manager);
    return true;
  };
  return result;
}

}  // namespace sat
}  // namespace operations_research
