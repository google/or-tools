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

#ifndef ORTOOLS_SAT_EXACT_BOUND_PROPAGATOR_H_
#define ORTOOLS_SAT_EXACT_BOUND_PROPAGATOR_H_

#include <cstdint>
#include <memory>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/types/span.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/util/time_limit.h"

namespace operations_research::sat {

struct BoundPropagatorParameters {
  // If true, enables dual reasoning in addition to primal reasoning.
  bool enable_dual_reasoning ABSL_REQUIRE_EXPLICIT_INIT;

  // The minimum progress needed to propagate a bound update.
  double propagation_update_threshold ABSL_REQUIRE_EXPLICIT_INIT;

  // The tolerance to use for constraint bounds in primal reasoning.
  double constraint_tolerance ABSL_REQUIRE_EXPLICIT_INIT;

  // When a variable does not appear in the objective, the dual reasoning moves
  // both bounds, and pushes them to at most
  // non_objective_var_tightening_limit for a lower bound and at least
  // -non_objective_var_tightening_limit for an upper bound, avoiding
  // convergence to infinity.
  double non_objective_var_tightening_limit ABSL_REQUIRE_EXPLICIT_INIT;

  // The maximum number of individual constraint propagations to perform per
  // `Propagate()` call. Must be positive.
  uint64_t max_iterations ABSL_REQUIRE_EXPLICIT_INIT;

  // When true, primal reasoning relaxes each constraint bound by
  // `std::max(constraint_tolerance, ct.tolerance())` instead of only
  // `constraint_tolerance`.
  bool use_per_constraint_tolerance = false;
};

class BoundPropagatorImpl;

// Incremental exact bound propagator for `MipModelProtoWrapper`.
//
// Maintains constraint activity bounds, lazy exact `TightSum` activities,
// transpose adjacency, and dual-reasoning watchers across multiple
// `Propagate()` calls with progressively tighter objective bounds.
//
// Preconditions match `PropagateExactBounds()`. `mp_model`, `var_lbs`, and
// `var_ubs` must outlive this object, and `mp_model`'s constraints and
// `var_lbs`/`var_ubs` must not be mutated externally while it is alive.
class BoundPropagator {
 public:
  BoundPropagator(const MipModelProtoWrapper& mp_model,
                  const BoundPropagatorParameters& parameters,
                  absl::Span<double> var_lbs, absl::Span<double> var_ubs);
  ~BoundPropagator();

  BoundPropagator(const BoundPropagator&) = delete;
  BoundPropagator& operator=(const BoundPropagator&) = delete;

  // Propagates variable bounds in `var_lbs`/`var_ubs` using the model
  // constraints and the valid proven objective bounds
  // `obj_lb <= obj <= obj_ub` (use -inf/+inf if unknown).
  //
  // May be called multiple times with progressively tighter `(obj_lb, obj_ub)`.
  // Once `status()` is closed (`kInfeasible` or `kInfeasibleOrUnbounded`),
  // subsequent calls return immediately without changing `status()`. Otherwise,
  // sets `status()` to `kInfeasible` if a primal contradiction (bound crossing,
  // violated empty constraint, or crossed objective bounds) is detected,
  // `kInfeasibleOrUnbounded` if dual reasoning detects an unblocked improving
  // ray, `kReduced` if this call tightened at least one variable bound, or
  // `kUnchanged` if this call left all variable bounds unchanged. If
  // `time_limit->LimitReached()` becomes true, stops early and leaves any
  // remaining queued constraints intact for subsequent calls.
  void Propagate(double obj_lb, double obj_ub,
                 TimeLimit* absl_nonnull time_limit);

  // Deduplicated variable indices whose bounds in `var_lbs`/`var_ubs` were
  // tightened during the most recent `Propagate()` call.
  absl::Span<const int> tightened_variables() const;

  // Returns the propagation status (`kUnchanged` initially). Closed statuses
  // (`kInfeasible` and `kInfeasibleOrUnbounded`) are sticky across subsequent
  // `Propagate()` calls; otherwise, returns `kReduced` if the most recent
  // `Propagate()` call tightened at least one variable bound and `kUnchanged`
  // otherwise.
  MipPresolveStatus status() const;

  // Returns the tightest objective lower/upper bounds applied across all
  // `Propagate()` calls so far (`-inf`/`+inf` before any finite bound).
  double applied_obj_lb() const;
  double applied_obj_ub() const;

 private:
  std::unique_ptr<BoundPropagatorImpl> impl_;
};

// Propagates the bounds of the variables in the given MPModelProto using the
// constraints of the model. Considers and updates only bounds in the two spans,
// not in `mp_model`.
//
// Preconditions:
// - `var_lbs` and `var_ubs` have size `mp_model.num_variables()`, and for every
//   variable `v`: `var_lbs[v] <= var_ubs[v]`, `var_lbs[v] < +inf`, and
//   `var_ubs[v] > -inf` (no NaNs). If variable `v` is integer, any finite
//   `var_lbs[v]` or `var_ubs[v]` must be an exact integer.
// - `parameters.propagation_update_threshold` and
//   `parameters.constraint_tolerance` are finite and >= 0; if
//   `parameters.enable_dual_reasoning` is true,
//   `parameters.non_objective_var_tightening_limit` is also finite and >= 0.
// - `parameters.max_iterations` is > 0.
//
// Returns:
// - `MipPresolveStatus::kUnchanged` if propagation completed (or stopped
//   early because `time_limit->LimitReached()` became true or `max_iterations`
//   was reached) without tightening any bound in `var_lbs` or `var_ubs`.
// - `MipPresolveStatus::kReduced` if at least one bound in `var_lbs` or
//   `var_ubs` was tightened and no contradiction or unblocked improving ray
//   was detected, leaving valid deduced bounds in `var_lbs` and `var_ubs`.
// - `MipPresolveStatus::kInfeasible` if a primal contradiction (bound crossing
//   or violated empty constraint) was detected; `var_lbs` and `var_ubs` are
//   left in an unspecified state.
// - `MipPresolveStatus::kInfeasibleOrUnbounded` if dual reasoning (when
//   enabled) detected a single-variable unblocked improving ray, proving the
//   model is either infeasible or unbounded below; `var_lbs` and `var_ubs` are
//   left in an unspecified state.
//
// `obj_lb` and `obj_ub` must be valid proven bounds on the optimal unscaled
// objective (use -inf/+inf if unknown). Primal reasoning propagates the
// implied constraint `obj_lb <= obj <= obj_ub`, whereas dual reasoning ignores
// `obj_lb` and `obj_ub` and assumes moving a variable in its objective-
// improving direction cannot become infeasible because of `obj_lb`. Do NOT pass
// user-imposed objective cutoff/range constraints that exclude better feasible
// solutions here; those must remain explicit constraints in `mp_model`.
MipPresolveStatus PropagateExactBounds(
    const MipModelProtoWrapper& mp_model,
    const BoundPropagatorParameters& parameters, absl::Span<double> var_lbs,
    absl::Span<double> var_ubs, double obj_lb, double obj_ub,
    TimeLimit* absl_nonnull time_limit);

}  // namespace operations_research::sat

#endif  // ORTOOLS_SAT_EXACT_BOUND_PROPAGATOR_H_
