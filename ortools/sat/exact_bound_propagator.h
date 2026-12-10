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

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/types/span.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/util/time_limit.h"

namespace operations_research::sat {

struct BoundPropagatorParameters {
  // If true, enables dual reasoning in addition to primal reasoning.
  bool enable_dual_reasoning ABSL_REQUIRE_EXPLICIT_INIT;

  // The minimum progress needed to propagate a bound update.
  double propagation_update_threshold ABSL_REQUIRE_EXPLICIT_INIT;

  // The tolerance to use for constraint bounds in primal reasoning.
  double constraint_tolerance ABSL_REQUIRE_EXPLICIT_INIT;

  // When a variable appears in the objective, the dual reasoning only moves the
  // bound which can not worsen the objective, and pushes it to at most
  // favorable_direction_tightening_limit for a lower bound and at least
  // -favorable_direction_tightening_limit for an upper bound, avoiding
  // convergence to infinity in the case of unbounded objectives (or infeasible
  // problems).
  double favorable_direction_tightening_limit ABSL_REQUIRE_EXPLICIT_INIT;

  // When a variable does not appear in the objective, the dual reasoning moves
  // both bounds, and pushes them to at most
  // non_objective_var_tightening_limit for a lower bound and at least
  // -non_objective_var_tightening_limit for an upper bound, avoiding
  // convergence to infinity.
  double non_objective_var_tightening_limit ABSL_REQUIRE_EXPLICIT_INIT;

  // The maximum number of individual constraint propagations to perform. Must
  // be positive.
  uint64_t max_iterations ABSL_REQUIRE_EXPLICIT_INIT;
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
//   `parameters.favorable_direction_tightening_limit` and
//   `parameters.non_objective_var_tightening_limit` are also finite and >= 0.
// - `parameters.max_iterations` is > 0.
//
// Returns false if a contradiction is detected (bound crossing), true
// otherwise. If `time_limit->LimitReached()` becomes true, stops early and
// returns true with the valid bounds deduced so far.
//
// `obj_lb` and `obj_ub` must be valid proven bounds on the optimal unscaled
// objective (use -inf/+inf if unknown). Primal reasoning propagates the
// implied constraint `obj_lb <= obj <= obj_ub`, whereas dual reasoning ignores
// `obj_lb` and `obj_ub` and assumes moving a variable in its objective-
// improving direction cannot become infeasible because of `obj_lb`. Do NOT pass
// user-imposed objective cutoff/range constraints that exclude better feasible
// solutions here; those must remain explicit constraints in `mp_model`.
bool PropagateExactBounds(const MPModelProtoWrapper& mp_model,
                          const BoundPropagatorParameters& parameters,
                          absl::Span<double> var_lbs,
                          absl::Span<double> var_ubs, double obj_lb,
                          double obj_ub, TimeLimit* absl_nonnull time_limit);

}  // namespace operations_research::sat

#endif  // ORTOOLS_SAT_EXACT_BOUND_PROPAGATOR_H_
