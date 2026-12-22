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

#ifndef ORTOOLS_SAT_LS_SCHEDULING_INDEX_H_
#define ORTOOLS_SAT_LS_SCHEDULING_INDEX_H_

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/functional_dag.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

// Sentinel indicating "no literal" (mandatory interval or unconditional edge).
constexpr int kNoLiteral = std::numeric_limits<int>::max();
// Sentinel indicating the implicit "all listed mode literals are false" option
// of a presolve-reduced `at_most_one` mode group.
constexpr int kImplicitAllFalseLit = std::numeric_limits<int>::min();

// Atomic interval extracted directly from `ConstraintProto::kInterval`.
struct IntervalPrimitive {
  int proto_ct = -1;
  AffineExpr start;
  AffineExpr size;
  AffineExpr end;
  int presence_lit = kNoLiteral;
  bool is_optional = false;
  bool is_barrier = false;
  int64_t est = 0;
  int64_t lst = 0;
  int64_t min_dur = 0;
  int64_t max_dur = 0;
};

// Sequence-dependent setup circuit linked 1-to-1 to a `NoOverlapPrimitive`.
struct MachineSetupPrimitive {
  int circuit_proto_ct = -1;
  int depot_node = -1;
  // Indexed by local position `0..intervals.size()-1` on the machine.
  std::vector<int> local_to_node;
  std::vector<int64_t> init_setup_est;
  std::vector<std::vector<int64_t>> setup_time;
  std::vector<std::vector<int>> arc_lit;
  std::vector<int> depot_out_lit;
  std::vector<int> depot_in_lit;
  bool valid() const { return circuit_proto_ct >= 0; }
};

// Disjunctive machine extracted directly from `ConstraintProto::kNoOverlap`.
struct NoOverlapPrimitive {
  int proto_ct = -1;
  std::vector<int> intervals;  // Indices into `SchedulingIndex::intervals`.
  MachineSetupPrimitive setup;
};

// Cumulative resource extracted directly from `ConstraintProto::kCumulative`.
struct CumulativePrimitive {
  int proto_ct = -1;
  AffineExpr capacity;
  int64_t min_capacity = 0;
  int64_t max_capacity = 0;
  std::vector<int> intervals;
  std::vector<AffineExpr> demands;
  // True when presolve added this cumulative as a redundant relaxation over
  // disjunctive `no_overlap` machines (e.g., 47/50 `jssp_fjssp` models).
  bool is_redundant = false;
};

// One selectable execution mode of a `TaskPrimitive`.
// Unifies single-mode intervals, FJSP machine alternatives (`exactly_one` /
// `{p, ~p}` / `at_most_one`), and MRCPSP `ModeTask` encodings.
struct TaskMode {
  int mode_lit = kNoLiteral;
  int64_t duration = 0;
  // Minimum `makespan - start[task]` required when this mode is selected
  // (at least `duration`, may exceed `duration` for mode-dependent sink lags).
  int64_t min_makespan_lag = 0;
  int64_t est = 0;
  int64_t lst = 0;
  int64_t fixed_cost = 0;
  // Intervals active when this mode is chosen (subset of task's intervals).
  std::vector<int> active_intervals;
  // Disjunctive `no_overlap` machine indices active in this mode.
  std::vector<int> machines;
  // Non-redundant cumulative `(cum_idx, demand)` active in this mode.
  std::vector<std::pair<int, int64_t>> cum_demands;
  // Additional `(var, val)` assignments implied by selecting this mode
  // (e.g., variable size, renewable/non-renewable demands).
  std::vector<std::pair<int, int64_t>> implied_var_vals;
};

// Logical scheduling task composed from 1 or more `IntervalPrimitive`s.
struct TaskPrimitive {
  // Primary start expression (shared across all modes if `start.var >= 0`).
  AffineExpr start;
  // All intervals belonging to this task (main + alternative + mode splits).
  std::vector<int> intervals;
  // Available execution modes (always non-empty).
  std::vector<TaskMode> modes;
  // True if the task itself may be left unscheduled (optional without EXO).
  bool is_optional = false;
  int optional_presence_lit = kNoLiteral;
  // True if all modes have the same `start` variable (standard JSP/FJSP/RCPSP).
  bool shared_start_var = true;
};

// Temporal precedence between two logical tasks:
//   start[to] >= (from_start ? start[from] : start[from] + dur[from]) + delay.
struct TaskPrecedence {
  int proto_ct = -1;
  int from_task = -1;
  int to_task = -1;
  int64_t min_delay = 0;
  bool from_start = false;
  int enforcement_lit = kNoLiteral;
  int enforcement_lit2 = kNoLiteral;
};

// Pairwise mode incompatibility `(task1 == mode1) && (task2 == mode2)` banned
// (`at_most_one` / `enf_bool_and` over mode literals of distinct tasks).
struct ModeConflict {
  int task1 = -1;
  int mode1 = -1;
  int task2 = -1;
  int mode2 = -1;
};

// Non-renewable resource budget over multi-mode tasks (`rcpsp_mm`,
// `fzn_mrcpsp`).
struct NonRenewablePrimitive {
  int proto_ct = -1;
  int64_t capacity = 0;
  int64_t fixed_demand = 0;
  // Pairs of `(task_idx, demand_per_mode)` for tasks with non-zero demand.
  std::vector<std::pair<int, std::vector<int64_t>>> task_mode_demands;
};

// Piecewise-max task objective term:
//   weight * max(min_val, sign * val + offset)
// where `val = from_end ? end[task] : start[task]`, `sign = +1` for tardiness
// (`max(0, E - d)`), and `sign = -1` for earliness (`max(0, d - E)`).
struct TaskPiecewiseObjective {
  int task = -1;
  int obj_var = -1;
  int64_t weight = 0;
  bool from_end = true;
  bool is_earliness = false;
  int64_t offset = 0;
  int64_t min_val = 0;
};

// Structural decomposition of `CpModelProto::objective()` for scheduling.
struct SchedulingObjective {
  bool has_makespan = false;
  int makespan_var = -1;
  AffineExpr makespan_expr;
  int64_t makespan_weight = 0;
  // Optional sink dummy task or horizon barrier interval defining makespan.
  int makespan_sink_task = -1;
  int makespan_barrier_interval = -1;

  // Linear cost `task_start_cost[t] * start[t]` directly in objective.
  std::vector<int64_t> task_start_cost;
  // Piecewise-max tardiness and earliness terms (`jssp_wt`, `fzn_rcpsp-wet`).
  std::vector<TaskPiecewiseObjective> piecewise_terms;
  // Variable cumulative capacity costs (`fzn_racp`): `(cum_idx, cap_var,
  // weight)`.
  struct VarCapacityCost {
    int cum_idx = -1;
    int cap_var = -1;
    int64_t weight = 0;
  };
  std::vector<VarCapacityCost> var_capacity_costs;

  // Objective coefficients not covered by the structural terms above.
  std::vector<int64_t> residual_obj_coeffs;
  bool has_residual_obj = false;
  bool has_earliness = false;
};

// Classification of every constraint in `CpModelProto` for exact accounting.
enum class ConstraintRole : uint8_t {
  kEmpty = 0,
  kOwned = 1,
  kRedundant = 2,
  kDerived = 3,
  kResidual = 4,
};

// Immutable constraint-up scheduling index compiled directly from a presolved
// `CpModelProto` (zero intermediate `SchedulingModel` / `SchedulingRelaxation`
// classification). Safe to share read-only across workers.
class SchedulingIndex {
 public:
  SchedulingIndex() = default;

  // Extracts all scheduling primitives, objective decomposition,
  // `FunctionalDag`, and exact constraint roles from `model`.
  void Build(const CpModelProto& model);

  // Extracts current task starts, active mode indices, and active flags from an
  // existing CP-SAT variable assignment `values` (e.g., from
  // `SharedResponseManager`).
  void ExtractStateFromSolution(absl::Span<const int64_t> values,
                                std::vector<int64_t>* task_starts,
                                std::vector<int>* task_modes,
                                std::vector<uint8_t>* task_active) const;

  // Materializes a full CP-SAT variable assignment from scheduling state
  // `(task_starts, task_modes, task_active)` on top of `base_values` (which may
  // be empty for first-solution heuristics, in which case non-scheduling vars
  // start at domain minima).
  // Populates all interval vars, mode/presence lits, barrier intervals, SDST
  // circuit arcs, objective aux vars, and propagates `FunctionalDag`.
  // Returns false if any variable falls outside its domain or an affine inverse
  // is non-exact; callers MUST still verify with `SolutionIsFeasible()`.
  bool WriteSolution(absl::Span<const int64_t> task_starts,
                     absl::Span<const int> task_modes,
                     absl::Span<const uint8_t> task_active,
                     absl::Span<const int64_t> base_values,
                     std::vector<int64_t>* out_values) const;

  // Concise human-readable summary of extracted structure & residual counts.
  std::string SummaryString() const;

  // Returns true iff `prec` is active under `(task_modes, task_active)`
  // (checks both tasks active and both optional/mode enforcement literals).
  bool IsPrecedenceActive(const TaskPrecedence& prec,
                          absl::Span<const int> task_modes,
                          absl::Span<const uint8_t> task_active) const;

  // --- Accessors ---
  const CpModelProto& model() const { return *model_; }
  int num_vars() const { return num_vars_; }
  int num_intervals() const { return static_cast<int>(intervals_.size()); }
  int num_tasks() const { return static_cast<int>(tasks_.size()); }
  int num_machines() const { return static_cast<int>(machines_.size()); }
  int num_cumulatives() const { return static_cast<int>(cumulatives_.size()); }
  int num_active_cumulatives() const { return num_active_cumulatives_; }
  int num_non_renewables() const {
    return static_cast<int>(non_renewables_.size());
  }
  int num_residual_constraints() const { return num_residual_constraints_; }

  bool has_scheduling() const {
    return !tasks_.empty() &&
           (!machines_.empty() || num_active_cumulatives_ > 0);
  }
  bool is_pure() const {
    return has_scheduling() && num_residual_constraints_ == 0 &&
           !objective_.has_residual_obj;
  }
  bool has_max_lag() const { return has_max_lag_; }
  bool has_setup_circuits() const { return has_setup_circuits_; }
  bool has_multi_mode() const { return has_multi_mode_; }
  bool has_optional_tasks() const { return has_optional_tasks_; }
  bool has_holey_start_domains() const { return has_holey_start_domains_; }

  absl::Span<const Domain> var_domains() const { return var_domains_; }
  absl::Span<const IntervalPrimitive> intervals() const { return intervals_; }
  absl::Span<const TaskPrimitive> tasks() const { return tasks_; }
  absl::Span<const NoOverlapPrimitive> machines() const { return machines_; }
  absl::Span<const CumulativePrimitive> cumulatives() const {
    return cumulatives_;
  }
  absl::Span<const TaskPrecedence> precedences() const { return precedences_; }
  absl::Span<const ModeConflict> mode_conflicts() const {
    return mode_conflicts_;
  }
  absl::Span<const NonRenewablePrimitive> non_renewables() const {
    return non_renewables_;
  }
  const SchedulingObjective& objective() const { return objective_; }
  const FunctionalDag& functional_dag() const { return functional_dag_; }
  absl::Span<const ConstraintRole> constraint_roles() const {
    return constraint_roles_;
  }
  const std::vector<bool>& is_residual_constraint() const {
    return is_residual_constraint_;
  }
  int IntervalToTask(int interval_idx) const {
    return interval_to_task_[interval_idx];
  }

 private:
  const CpModelProto* model_ = nullptr;
  int num_vars_ = 0;
  std::vector<Domain> var_domains_;
  std::vector<int64_t> obj_coeffs_;

  std::vector<IntervalPrimitive> intervals_;
  absl::flat_hash_map<int, int> proto_ct_to_interval_;
  std::vector<int> interval_to_task_;

  std::vector<NoOverlapPrimitive> machines_;
  std::vector<CumulativePrimitive> cumulatives_;
  int num_active_cumulatives_ = 0;

  std::vector<TaskPrimitive> tasks_;
  std::vector<TaskPrecedence> precedences_;
  std::vector<ModeConflict> mode_conflicts_;
  std::vector<NonRenewablePrimitive> non_renewables_;
  SchedulingObjective objective_;

  FunctionalDag functional_dag_;
  std::vector<ConstraintRole> constraint_roles_;
  std::vector<bool> is_residual_constraint_;
  int num_residual_constraints_ = 0;

  bool has_max_lag_ = false;
  bool has_setup_circuits_ = false;
  bool has_multi_mode_ = false;
  bool has_optional_tasks_ = false;
  bool has_holey_start_domains_ = false;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_SCHEDULING_INDEX_H_
