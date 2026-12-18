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

#include "ortools/sat/exact_bound_propagator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/cleanup/cleanup.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/time_limit.h"

namespace operations_research::sat {

namespace {

constexpr double kInf = std::numeric_limits<double>::infinity();
// Sentinel constraint index for the variable-level dual reasoning limits. The
// corresponding barriers are always immutable.
constexpr int kNoConstraint = -1;
// Sentinel constraint index value used during the initial row-major dual pass
// before a variable has found a blocking constraint.
constexpr int kSeekingConstraint = -2;
// Sentinel index into `SideData::exact_activities` when a constraint side has
// not yet materialized an exact `TightSum`.
constexpr int kNoActivity = -1;

// Direction of a bound or constraint activity: kLower for lower bounds / min
// activity, kUpper for upper bounds / max activity.
enum class Side { kLower = 0, kUpper = 1 };

// Precision/direction of a deduced bound (primal implied bound or dual
// barrier).
enum class BoundKind {
  // Full-precision bound (TightSum + exact quotient), rounded outward (looser)
  // so it is always sound.
  kExact,
  // Fast double-enclosure bound at least as tight as kExact; used to skip exact
  // computation when even the optimistic primal bound cannot  tighten or when
  // an optimistic dual barrier already blocks.
  kOptimistic,
  // Fast double-enclosure bound at most as tight as kExact; used in dual
  // reasoning to skip exact computation when even the pessimistic barrier is
  // already at least as tight as the current best barrier.
  kPessimistic
};

template <Side side>
constexpr Side kOp = side == Side::kLower ? Side::kUpper : Side::kLower;

template <Side side>
constexpr double kSideInf = side == Side::kLower ? -kInf : kInf;

template <Side side>
inline double UlpStepToTighter(const double v) {
  return side == Side::kLower ? FastStepUp(v) : FastStepDown(v);
}

template <Side side>
inline double UlpStepToLooser(const double v) {
  return side == Side::kLower ? FastStepDown(v) : FastStepUp(v);
}

// Returns a sound tighter (for the given side) bound on `num / denom`.
template <Side side>
inline double FastDivToTighter(const double num, const double denom) {
  DCHECK_NE(denom, 0.0);
  if (std::isfinite(num)) return UlpStepToTighter<side>(num / denom);
  return denom > 0.0 ? num : -num;
}

// Returns a sound looser (for the given side) bound on `num / denom`.
template <Side side>
inline double FastDivToLooser(const double num, const double denom) {
  DCHECK_NE(denom, 0.0);
  if (std::isfinite(num)) return UlpStepToLooser<side>(num / denom);
  return denom > 0.0 ? num : -num;
}

// Returns the best looser (for the given side) bound on `num / denom`.
template <Side side>
inline double BestLooserQuotient(const double num, const double denom) {
  return side == Side::kLower ? ExactQuotientLb(num, denom)
                              : ExactQuotientUb(num, denom);
}

// Returns an outward-rounded double bound on the exact integer rounding
// (`ceil` for Side::kLower, `floor` for Side::kUpper) of `num / denom`.
template <Side side>
inline double BestLooserIntQuotient(const double num, const double denom) {
  const auto [q_floor, q_ceil] = QuotientFloorCeil(num, denom);
  if (q_floor.has_value() && q_ceil.has_value()) {
    if constexpr (side == Side::kLower) {
      return Int64DoubleBounds(*q_ceil).first;
    } else {
      return Int64DoubleBounds(*q_floor).second;
    }
  }
  return BestLooserQuotient<side>(num, denom);
}

template <Side side, BoundKind kind>
inline double DivideTermBound(const double term_bound, const double coeff) {
  if constexpr (kind == BoundKind::kExact) {
    return BestLooserQuotient<side>(term_bound, coeff);
  } else if constexpr (kind == BoundKind::kOptimistic) {
    return FastDivToTighter<side>(term_bound, coeff);
  } else {
    return FastDivToLooser<side>(term_bound, coeff);
  }
}

// For a lower bound (Side::kLower), larger is tighter; for an upper bound
// (Side::kUpper), smaller is tighter.
template <Side side>
inline bool IsTighterThan(const double a, const double b) {
  return side == Side::kLower ? a > b : a < b;
}

template <Side side>
inline double ShiftToTighter(const double bound, const double delta) {
  return side == Side::kLower ? bound + delta : bound - delta;
}

template <Side side>
inline double ShiftToLooser(const double bound, const double delta) {
  return side == Side::kLower ? bound - delta : bound + delta;
}

template <Side side>
inline double Loosest(const double a, const double b) {
  const double r = side == Side::kLower ? std::min(a, b) : std::max(a, b);
  return r == 0.0 ? 0.0 : r;
}

template <Side side>
inline double RoundToTighter(const double bound) {
  const double r = side == Side::kLower ? std::ceil(bound) : std::floor(bound);
  return r == 0.0 ? 0.0 : r;
}

template <Side side>
inline double RoundToLooser(const double bound) {
  const double r = side == Side::kLower ? std::floor(bound) : std::ceil(bound);
  return r == 0.0 ? 0.0 : r;
}

template <Side side>
inline double ConstraintBound(const EnforcedLinearConstraintProto& ct) {
  return side == Side::kLower ? ct.lower_bound() : ct.upper_bound();
}

// Returns a sound optimistic (tighter) bound on `bound - tol` (kLower) or
// `bound + tol` (kUpper) for finite `bound` and finite `tol >= 0.0`.
template <Side side>
inline double OptimisticRelaxedBound(const double bound, const double tol) {
  DCHECK(std::isfinite(bound));
  DCHECK_GE(tol, 0.0);
  DCHECK(std::isfinite(tol));
  return tol > 0.0 ? UlpStepToTighter<side>(ShiftToLooser<side>(bound, tol))
                   : bound;
}

// Extracts `value_down` (kLower) or `value_up` (kUpper) from a double enclosure
// `[value_down, value_up]`.
template <Side side>
inline double EnclosureValue(const std::pair<double, double>& enclosure) {
  return side == Side::kLower ? enclosure.first : enclosure.second;
}

template <Side side>
inline double TightSumBound(const TightSum& sum) {
  return side == Side::kLower ? sum.TightLowerBound() : sum.TightUpperBound();
}

// Soundly adds `coeff * bound` to a double enclosure `[value_down, value_up]`.
inline void AddProdToEnclosure(std::pair<double, double>& enclosure,
                               const double coeff, const double bound) {
  const double prod = coeff * bound;
  enclosure.first = FastStepDown(enclosure.first + FastStepDown(prod));
  enclosure.second = FastStepUp(enclosure.second + FastStepUp(prod));
}

}  // namespace

class BoundPropagatorImpl {
 public:
  BoundPropagatorImpl(const MPModelProtoWrapper& mp_model,
                      const BoundPropagatorParameters& parameters,
                      absl::Span<double> var_lbs, absl::Span<double> var_ubs);

  // Propagates the bounds of the variables using the constraints of the model.
  // Sets `status_` to `kInfeasible` if a primal contradiction is detected or
  // `kInfeasibleOrUnbounded` if dual reasoning detects an unblocked improving
  // ray. `obj_lb` and `obj_ub` are valid proven bounds on the optimal
  // objective. If Propagate is called multiple times, the new bounds are
  // considered only if they are tighter.
  void Propagate(double obj_lb, double obj_ub,
                 TimeLimit* absl_nonnull time_limit);

  absl::Span<const int> tightened_variables() const { return tightened_vars_; }
  MipPresolveStatus status() const { return status_; }
  double applied_obj_lb() const { return obj_constraint_.lower_bound(); }
  double applied_obj_ub() const { return obj_constraint_.upper_bound(); }

 private:
  // Per-side activity tracking, queue state, and dual reasoning state:
  // - Side::kLower tracks minimum constraint activity sum(min(coeff * var))
  //   (used for primal propagation from upper_bound and dual reasoning from
  //   lower_bound) and variable lower-bound dual state.
  // - Side::kUpper tracks maximum constraint activity sum(max(coeff * var))
  //   (used for primal propagation from lower_bound and dual reasoning from
  //   upper_bound) and variable upper-bound dual state.
  struct SideData {
    SideData(int num_variables, int num_constraints, bool enable_dual_reasoning)
        : cst_activity_index(std::make_unique<int[]>(num_constraints)),
          cst_activity_bound_enclosure(
              std::make_unique<std::optional<std::pair<double, double>>[]>(
                  num_constraints)),
          cst_num_infinite_terms(std::make_unique<int[]>(num_constraints)),
          cst_in_queue_or_useless(std::make_unique<bool[]>(num_constraints)),
          cst_activity_changed(enable_dual_reasoning
                                   ? std::make_unique<bool[]>(num_constraints)
                                   : nullptr),
          var_tightest_dual_bound(
              enable_dual_reasoning ? std::make_unique<double[]>(num_variables)
                                    : nullptr),
          var_blocking_cst(enable_dual_reasoning
                               ? std::make_unique<int[]>(num_variables)
                               : nullptr),
          var_blocking_cst_cursor_index(
              enable_dual_reasoning ? std::make_unique<int[]>(num_variables)
                                    : nullptr) {
      std::fill_n(cst_activity_index.get(), num_constraints, kNoActivity);
      if (enable_dual_reasoning) {
        std::fill_n(var_blocking_cst.get(), num_variables, kNoConstraint);
      }
    }

    // Exact minimum (kLower) or maximum (kUpper) activity of each constraint,
    // excluding infinite terms. Allocated lazily in `exact_activities` and
    // indexed via `cst_activity_index` (`kNoActivity` if not yet computed)
    // because `TightSum` is large and most constraints are handled by the fast
    // double enclosure alone. Fixed size of index array: num_constraints.
    std::unique_ptr<int[]> cst_activity_index;
    std::deque<TightSum> exact_activities;

    // Valid double enclosure `[value_down, value_up]` of the minimum (kLower)
    // or maximum (kUpper) constraint activity excluding infinite terms, with
    // `value_down` in [-inf, +DBL_MAX] and `value_up` in [-DBL_MAX, +inf].
    // Fixed size: num_constraints.
    std::unique_ptr<std::optional<std::pair<double, double>>[]>
        cst_activity_bound_enclosure;

    // Current number of infinite lower/upper bound terms in each constraint.
    // Fixed size: num_constraints.
    std::unique_ptr<int[]> cst_num_infinite_terms;

    // For each constraint, indicates whether this side is in the queue or
    // useless (and won't ever be added to the queue). Fixed size:
    // num_constraints.
    std::unique_ptr<bool[]> cst_in_queue_or_useless;

    // Tracks whether `cst_activity` of a constraint has changed since the last
    // time dual reasoning checked its watchers (or since RunInitialDualPass()).
    // Avoids scanning constraints queued only for initial primal propagation
    // when their activity has not changed. Fixed size: num_constraints (when
    // dual reasoning is enabled).
    std::unique_ptr<bool[]> cst_activity_changed;

    // Tightest bound allowed via dual reasoning for each variable. Fixed size:
    // num_variables (when dual reasoning is enabled).
    std::unique_ptr<double[]> var_tightest_dual_bound;

    // For each variable, watched constraint currently blocking dual LB/UB
    // tightening (or kNoConstraint if permanently blocked by the variable-level
    // dual limit), plus its cursor index into vars_to_constraint_coeffs_[v] for
    // cyclic O(1)-amortized scanning. Fixed size: num_variables (when dual
    // reasoning is enabled).
    std::unique_ptr<int[]> var_blocking_cst;
    std::unique_ptr<int[]> var_blocking_cst_cursor_index;

    // Sparse deferred dual bound updates, applied in batches whenever
    // queued_constraints_ empties so integer/toward-0 updates propagate first.
    std::vector<std::pair<int, double>> var_deferred_dual_bounds;
  };

  // Accumulates the initial activity enclosure and infinite-term count for one
  // side of a constraint during construction.
  struct SideInitAccumulator {
    bool init_primal = false;
    bool init_activity = false;
    int num_infinite_terms = 0;
    std::pair<double, double> enclosure = {0.0, 0.0};

    void AddTerm(const double coeff, const double bound) {
      if (!std::isfinite(bound)) {
        ++num_infinite_terms;
      } else if (init_activity && num_infinite_terms <= 1 && bound != 0.0) {
        AddProdToEnclosure(enclosure, coeff, bound);
      }
    }
  };

  const EnforcedLinearConstraintProto& constraint(int c) const {
    return c == obj_cst_idx_ ? obj_constraint_ : mp_model_.constraints(c);
  }

  template <Side side>
  double& var_bound(const int v) {
    return var_bounds_[static_cast<int>(side)][v];
  }

  template <Side side>
  double var_bound(const int v) const {
    return var_bounds_[static_cast<int>(side)][v];
  }

  // Returns the bound of `v` contributing to `coeff * v` on `side`.
  template <Side side>
  double TermVarBound(const int v, const double coeff) const {
    return coeff > 0.0 ? var_bound<side>(v) : var_bound<kOp<side>>(v);
  }

  template <Side side>
  SideData& side_data() {
    return side_data_[static_cast<int>(side)];
  }

  template <Side side>
  const SideData& side_data() const {
    return side_data_[static_cast<int>(side)];
  }

  template <Side side>
  double& var_tightest_dual_bound(const int v) {
    return side_data<side>().var_tightest_dual_bound[v];
  }

  template <Side side>
  double var_tightest_dual_bound(const int v) const {
    return side_data<side>().var_tightest_dual_bound[v];
  }

  template <Side side>
  int& var_blocking_cst(const int v) {
    return side_data<side>().var_blocking_cst[v];
  }

  template <Side side>
  int& var_blocking_cst_cursor_index(const int v) {
    return side_data<side>().var_blocking_cst_cursor_index[v];
  }

  // Clamps a candidate dual bound to its opposite bound and rounds outward to
  // an integer for integer and near-integer continuous variables.
  template <Side side>
  double ClampDualBound(const int v, double bound) const {
    bound = Loosest<side>(bound, var_bound<kOp<side>>(v));
    if (var_is_integer_[v] || var_is_near_integer_[v]) {
      bound = RoundToLooser<side>(bound);
    }
    return bound;
  }

  // Returns true if `v`'s dual limit allows tightening `var_bound<side>(v)` by
  // more than `parameters_.propagation_update_threshold`.
  template <Side side>
  bool CanDualTighten(const int v) const {
    return IsTighterThan<side>(
        var_tightest_dual_bound<side>(v),
        ShiftToTighter<side>(var_bound<side>(v),
                             parameters_.propagation_update_threshold));
  }

  // Returns true if dual reasoning needs constraint `ct`'s activity on `side`.
  template <Side side>
  bool NeedsActivityForDual(const EnforcedLinearConstraintProto& ct) const;

  // Returns true iff every enforcement literal of `ct` is fixed to its
  // enforcement value by the current variable bounds.
  bool IsAlwaysEnforced(const EnforcedLinearConstraintProto& ct) const;

  // Constructor helpers for per-side constraint initialization and span bounds.
  void UpdateMaxTermSpan(double& max_span, int v, double coeff) const;
  template <Side side>
  SideInitAccumulator StartConstraintSideInit(
      const EnforcedLinearConstraintProto& ct, bool always_enforced) const;
  template <Side side>
  void FinishConstraintSideInit(int c, const SideInitAccumulator& acc);

  // Enqueues `(c, side)` if it has at most one infinite term and is neither
  // useless nor already queued.
  template <Side side>
  void MaybeEnqueueConstraint(int c);

  // Initializes the exact activity sum for the given constraint and side if not
  // yet initialized.
  template <Side side>
  void MaybeInitializeActivity(int c);

  // Initializes the activity enclosure for the given constraint and side if not
  // yet initialized.
  template <Side side>
  void MaybeInitializeActivityBoundEnclosure(int c);

  // Updates the activity of constraint c on `side` assuming the given change of
  // bound of the term.
  template <Side side>
  void UpdateActivity(int c, double coeff, double old_bound, double new_bound);

  // Sets the bound of the variable and updates the activity of the constraints
  // to allow propagation.
  template <Side side>
  void UpdateVarBound(int v, double bound);

  // Lazily builds vars_to_constraint_coeffs_ on the first bound change.
  void MaybeInitializeVarsToConstraintCoeffs();

  // Returns true if constraint c on `side` has enough slack relative to its
  // largest finite term span that no term can tighten or prove infeasibility.
  template <Side side>
  bool CanSkipPrimalConstraint(int c);

  // Row-major initial dual pass: finds a blocking constraint for each variable
  // without building the transpose when every variable is blocked. If any
  // variable can tighten or may witness an unblocked improving ray, falls back
  // to sequential tightening from the first unblocked variable. Stops early and
  // returns `kReduced` if `time_limit_` is reached.
  MipPresolveStatus RunInitialDualPass();

  // Initializes the blocking constraint state for variable `v` on `side` during
  // RunInitialDualPass(). Returns true if `v` still needs a blocking
  // constraint.
  template <Side side>
  bool InitDualSearchState(int v);

  // Checks if constraint `c` blocks dual tightening of `v` on `side` during
  // RunInitialDualPass(). If so, records `c` as the blocking constraint and
  // returns true.
  template <Side side>
  bool TryFindInitialBlockingConstraint(int c, int v, double coeff);

  // Tries to tighten both bounds of `v` via dual reasoning, preferring the
  // bound that moves the domain toward 0 first.
  template <Side side>
  MipPresolveStatus TryDualTightenIfNeeded(int v, bool skip_blocked);
  MipPresolveStatus TryDualTightenBothSides(int v, bool skip_blocked);

  // Tries to tighten var_bound<side>(v) via dual reasoning using a single
  // watched blocking constraint per variable. Stops as soon as any blocking
  // constraint is found (watching it); returns `kInfeasibleOrUnbounded` if `v`
  // has an unblocked improving ray; otherwise tightens to the exact tightest
  // valid dual bound and watches the binding constraint.
  template <Side side>
  MipPresolveStatus TryDualTighten(int v);

  // Shared term-level bound primitive for `bound - tol - sum(w != v, max_w)`
  // (kLower) and `bound + tol - sum(w != v, min_w)` (kUpper). If `bound` is
  // non-finite, returns `bound` directly.
  template <Side side, BoundKind kind>
  double TermBound(int c, int v, double coeff, double bound, double tol = 0.0);

  // Returns an exact or optimistic primal bound on `v` implied by constraint
  // `c` and the current bounds of the other variables, already rounded for
  // integer variables.
  template <Side side, BoundKind kind>
  double CurrentPrimalImpliedBound(int c, int v, double coeff);

  // Returns the clamped exact, optimistic, or pessimistic dual bound barrier
  // implied by constraint `c` on variable `v`.
  template <Side side, BoundKind kind>
  double CurrentBoundBarrier(int c, int v, double coeff);

  // Applies the deferred dual updates to the bounds of the variables.
  template <Side side>
  void FlushDeferredDualBoundsForSide();
  void FlushDeferredDualBounds();

  // Tightens the objective constraint bound on `side` and enqueues the opposite
  // activity side for primal propagation when applicable.
  template <Side side>
  void UpdateObjectiveBound(double obj_bound);

  // Attempts primal tightening of `var_bound<var_side>(v)` from term `(v,
  // coeff)` in constraint `c`. Returns false on contradiction (bound crossing).
  template <Side var_side>
  bool PropagatePrimalTerm(int c, int v, double coeff);

  // Runs primal and dual propagation for one queued `(c, side)` entry.
  template <Side side>
  MipPresolveStatus PropagateConstraintSide(int c);

  const MPModelProtoWrapper& mp_model_;
  const BoundPropagatorParameters parameters_;

  std::optional<sat::CompactVectorVector<int, std::pair<int, double>>>
      vars_to_constraint_coeffs_;

  // Cached integrality flags per variable to avoid random pointer chases into
  // MipVariableProto in hot propagation loops. Fixed size: num_variables.
  std::unique_ptr<bool[]> var_is_integer_;
  std::unique_ptr<bool[]> var_is_near_integer_;

  // Deduplicated tracking of variables tightened during the most recent
  // `Propagate()` call. Fixed size of flag array: num_variables.
  std::unique_ptr<bool[]> var_is_tightened_;
  std::vector<int> tightened_vars_;

  // Lower and upper bounds of the variables. Modified during propagation.
  const std::array<absl::Span<double>, 2> var_bounds_;

  // The objective `obj_lb <= sum(c_i * x_i) + offset <= obj_ub` is stored as a
  // regular constraint at index `obj_cst_idx_` so primal propagation, activity
  // tracking, and lazy transpose construction share the same code path without
  // duplication (for primal reasoning, the objective bounds really act as a
  // linear constraint). Dual reasoning explicitly skips `obj_cst_idx_` since
  // objective bounds are proven bounds rather than model constraints.
  const int obj_cst_idx_;
  EnforcedLinearConstraintProto obj_constraint_;

  // Non-null only for the duration of a `Propagate()` call; checked
  // periodically to stop propagation early when the limit is reached.
  TimeLimit* time_limit_ = nullptr;

  bool initial_dual_pass_done_ = false;
  MipPresolveStatus status_ = MipPresolveStatus::kReduced;

  // Per-side (Side::kLower / Side::kUpper) activity, queue, and dual state.
  std::array<SideData, 2> side_data_;

  // Whether each constraint (including `obj_constraint_`) had all of its
  // enforcement literals fixed to their enforcement values at initialization.
  // Fixed size: num_constraints + 1.
  std::unique_ptr<bool[]> cst_is_always_enforced_;

  // Conservative upper bound on max_i |coeff_i| * (ub_i - lb_i) over terms of
  // each constraint, or +inf if any term had an infinite bound at
  // initialization. Because variable domains only shrink during propagation
  // (and integer variable bounds are always integers), this remains a valid
  // upper bound without maintenance. Fixed size: num_constraints + 1.
  std::unique_ptr<double[]> cst_max_term_span_ub_;

  // Constraints to be propagated. The first element of the pair is the
  // constraint index, the second is the side.
  std::deque<std::pair<int, Side>> queued_constraints_;
};

BoundPropagatorImpl::BoundPropagatorImpl(
    const MPModelProtoWrapper& mp_model,
    const BoundPropagatorParameters& parameters,
    const absl::Span<double> var_lbs, const absl::Span<double> var_ubs)
    : mp_model_(mp_model),
      parameters_(parameters),
      var_is_integer_(std::make_unique<bool[]>(mp_model.num_variables())),
      var_is_near_integer_(std::make_unique<bool[]>(mp_model.num_variables())),
      var_is_tightened_(std::make_unique<bool[]>(mp_model.num_variables())),
      var_bounds_({var_lbs, var_ubs}),
      obj_cst_idx_(mp_model.num_constraints()),
      side_data_{
          SideData(mp_model.num_variables(), mp_model.num_constraints() + 1,
                   parameters.enable_dual_reasoning),
          SideData(mp_model.num_variables(), mp_model.num_constraints() + 1,
                   parameters.enable_dual_reasoning)},
      cst_is_always_enforced_(
          std::make_unique<bool[]>(mp_model.num_constraints() + 1)),
      cst_max_term_span_ub_(
          std::make_unique<double[]>(mp_model.num_constraints() + 1)) {
  DCHECK_EQ(var_lbs.size(), mp_model.num_variables());
  DCHECK_EQ(var_ubs.size(), mp_model.num_variables());
  DCHECK_GE(parameters.propagation_update_threshold, 0.0);
  DCHECK(std::isfinite(parameters.propagation_update_threshold));
  DCHECK_GE(parameters.constraint_tolerance, 0.0);
  DCHECK(std::isfinite(parameters.constraint_tolerance));
  DCHECK_GT(parameters.max_iterations, 0);
  if (parameters.enable_dual_reasoning) {
    DCHECK_GE(parameters.non_objective_var_tightening_limit, 0.0);
    DCHECK(std::isfinite(parameters.non_objective_var_tightening_limit));
  }
  for (int v = 0; v < mp_model.num_variables(); ++v) {
    DCHECK_LE(var_lbs[v], var_ubs[v]);
    DCHECK_LT(var_lbs[v], kInf);
    DCHECK_GT(var_ubs[v], -kInf);
    if (mp_model.variables(v).is_integer()) {
      DCHECK(!std::isfinite(var_lbs[v]) ||
             std::trunc(var_lbs[v]) == var_lbs[v]);
      DCHECK(!std::isfinite(var_ubs[v]) ||
             std::trunc(var_ubs[v]) == var_ubs[v]);
    }
  }
  std::fill_n(cst_max_term_span_ub_.get(), mp_model.num_constraints() + 1,
              kInf);
  obj_constraint_.set_lower_bound(-kInf);
  obj_constraint_.set_upper_bound(kInf);
  for (int v = 0; v < mp_model.num_variables(); ++v) {
    const MipVariableProto& var_proto = mp_model.variables(v);
    var_is_integer_[v] = var_proto.is_integer();
    var_is_near_integer_[v] = var_proto.maximum_distance_to_integer() < 0.5;
    const double coeff = var_proto.objective_coefficient();
    if (parameters_.enable_dual_reasoning) {
      // Never worsen the objective; tighten in the favorable direction (up to
      // the opposite bound, which may be infinite) or in both directions up to
      // `non_objective_var_tightening_limit` when `coeff == 0`.
      if (coeff == 0.0) {
        const double limit = parameters_.non_objective_var_tightening_limit;
        var_tightest_dual_bound<Side::kLower>(v) =
            Loosest<Side::kLower>(limit, var_bound<Side::kUpper>(v));
        var_tightest_dual_bound<Side::kUpper>(v) =
            Loosest<Side::kUpper>(-limit, var_bound<Side::kLower>(v));
      } else if (coeff < 0.0) {
        var_tightest_dual_bound<Side::kLower>(v) = var_bound<Side::kUpper>(v);
        var_tightest_dual_bound<Side::kUpper>(v) = kInf;
      } else {
        var_tightest_dual_bound<Side::kLower>(v) = -kInf;
        var_tightest_dual_bound<Side::kUpper>(v) = var_bound<Side::kLower>(v);
      }
    }
    if (coeff != 0.0) {
      obj_constraint_.add_vars(v);
      obj_constraint_.add_coeffs(coeff);
    }
  }

  if (parameters_.enable_dual_reasoning) {
    // Enforcement variables cannot move onto (or cross) their enforcement
    // values, since activating an enforced constraint could invalidate a
    // solution. Clamp each direction strictly before `value` (`value - 1` for
    // lower bounds, `value + 1` for upper bounds, rounded outward when
    // `|value +- 1| > 2^53`).
    for (int c = 0; c < mp_model.num_constraints(); ++c) {
      const EnforcedLinearConstraintProto& ct = mp_model.constraints(c);
      for (int i = 0; i < ct.enforcement_vars_size(); ++i) {
        const int v = ct.enforcement_vars(i);
        const int64_t value = ct.enforcement_values(i);
        const auto [value_down, value_up] = Int64DoubleBounds(value);
        if (value_down < var_bound<Side::kUpper>(v)) {
          const double min_safe_ub = value < std::numeric_limits<int64_t>::max()
                                         ? Int64DoubleBounds(value + 1).second
                                         : value_up;
          var_tightest_dual_bound<Side::kUpper>(v) = Loosest<Side::kUpper>(
              var_tightest_dual_bound<Side::kUpper>(v), min_safe_ub);
        }
        if (value_up > var_bound<Side::kLower>(v)) {
          const double max_safe_lb = value > std::numeric_limits<int64_t>::min()
                                         ? Int64DoubleBounds(value - 1).first
                                         : FastStepDown(value_down);
          var_tightest_dual_bound<Side::kLower>(v) = Loosest<Side::kLower>(
              var_tightest_dual_bound<Side::kLower>(v), max_safe_lb);
        }
      }
    }
  }

  // Decide which constraint sides are useful (for primal propagation or dual
  // reasoning), count infinite term bounds, compute initial activity enclosures
  // and max finite term spans, and enqueue constraints that can perform initial
  // primal propagation (keeping natural constraint order; slack-based skipping
  // happens in O(1) on pop inside Propagate()).
  for (int c = 0; c <= obj_cst_idx_; ++c) {
    const EnforcedLinearConstraintProto& ct = constraint(c);
    const bool always_enforced = IsAlwaysEnforced(ct);
    cst_is_always_enforced_[c] = always_enforced;
    SideInitAccumulator lower_acc =
        StartConstraintSideInit<Side::kLower>(ct, always_enforced);
    SideInitAccumulator upper_acc =
        StartConstraintSideInit<Side::kUpper>(ct, always_enforced);
    const bool track_span =
        c == obj_cst_idx_ || lower_acc.init_primal || upper_acc.init_primal;
    double max_term_span_ub = 0.0;
    for (int i = 0; i < ct.vars_size(); ++i) {
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;
      const int v = ct.vars(i);
      lower_acc.AddTerm(coeff, TermVarBound<Side::kLower>(v, coeff));
      upper_acc.AddTerm(coeff, TermVarBound<Side::kUpper>(v, coeff));
      if (track_span) UpdateMaxTermSpan(max_term_span_ub, v, coeff);
    }
    if (track_span) cst_max_term_span_ub_[c] = max_term_span_ub;
    FinishConstraintSideInit<Side::kLower>(c, lower_acc);
    FinishConstraintSideInit<Side::kUpper>(c, upper_acc);
  }
}

template <Side side>
bool BoundPropagatorImpl::NeedsActivityForDual(
    const EnforcedLinearConstraintProto& ct) const {
  if (!parameters_.enable_dual_reasoning ||
      !std::isfinite(ConstraintBound<side>(ct))) {
    return false;
  }
  for (int i = 0; i < ct.vars_size(); ++i) {
    const double coeff = ct.coeffs(i);
    if (coeff == 0.0) continue;
    const int v = ct.vars(i);
    if (coeff > 0.0 ? CanDualTighten<kOp<side>>(v) : CanDualTighten<side>(v)) {
      return true;
    }
  }
  return false;
}

void BoundPropagatorImpl::UpdateMaxTermSpan(double& max_span, const int v,
                                            const double coeff) const {
  if (!std::isfinite(max_span)) return;
  const double v_lb = var_bound<Side::kLower>(v);
  const double v_ub = var_bound<Side::kUpper>(v);
  if (!std::isfinite(v_lb) || !std::isfinite(v_ub)) {
    max_span = kInf;
    return;
  }
  if (v_ub > v_lb) {
    const double term_span =
        FastStepUp(std::abs(coeff) * FastStepUp(v_ub - v_lb));
    if (term_span > max_span) max_span = term_span;
  }
}

bool BoundPropagatorImpl::IsAlwaysEnforced(
    const EnforcedLinearConstraintProto& ct) const {
  DCHECK_EQ(ct.enforcement_vars_size(), ct.enforcement_values_size());
  for (int i = 0; i < ct.enforcement_vars_size(); ++i) {
    const int v = ct.enforcement_vars(i);
    const auto [value_down, value_up] =
        Int64DoubleBounds(ct.enforcement_values(i));
    if (value_down != value_up || var_bound<Side::kLower>(v) != value_down ||
        var_bound<Side::kUpper>(v) != value_up) {
      return false;
    }
  }
  return true;
}

template <Side side>
BoundPropagatorImpl::SideInitAccumulator
BoundPropagatorImpl::StartConstraintSideInit(
    const EnforcedLinearConstraintProto& ct, const bool always_enforced) const {
  SideInitAccumulator acc;
  acc.init_primal =
      always_enforced && std::isfinite(ConstraintBound<kOp<side>>(ct));
  acc.init_activity = acc.init_primal || NeedsActivityForDual<side>(ct);
  return acc;
}

template <Side side>
void BoundPropagatorImpl::FinishConstraintSideInit(
    const int c, const SideInitAccumulator& acc) {
  SideData& data = side_data<side>();
  data.cst_num_infinite_terms[c] = acc.num_infinite_terms;
  data.cst_in_queue_or_useless[c] = !acc.init_activity;
  if (acc.num_infinite_terms > 1) return;
  if (acc.init_activity) data.cst_activity_bound_enclosure[c] = acc.enclosure;
  if (acc.init_primal) MaybeEnqueueConstraint<side>(c);
}

template <Side side>
inline void BoundPropagatorImpl::MaybeEnqueueConstraint(const int c) {
  SideData& data = side_data<side>();
  if (data.cst_num_infinite_terms[c] <= 1 && !data.cst_in_queue_or_useless[c]) {
    queued_constraints_.push_back({c, side});
    data.cst_in_queue_or_useless[c] = true;
  }
}

void BoundPropagatorImpl::MaybeInitializeVarsToConstraintCoeffs() {
  if (vars_to_constraint_coeffs_.has_value()) return;

  sat::CompactVectorVectorBuilder<int, std::pair<int, double>>
      vars_to_constraint_coeffs_builder;
  for (int c = 0; c <= obj_cst_idx_; ++c) {
    const EnforcedLinearConstraintProto& ct = constraint(c);
    for (int i = 0; i < ct.vars_size(); ++i) {
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;
      vars_to_constraint_coeffs_builder.Add(ct.vars(i), {c, coeff});
    }
  }
  vars_to_constraint_coeffs_.emplace(
      std::move(vars_to_constraint_coeffs_builder), mp_model_.num_variables());
}

template <Side side>
inline bool BoundPropagatorImpl::CanSkipPrimalConstraint(const int c) {
  const double max_term_span_ub = cst_max_term_span_ub_[c];
  if (!std::isfinite(max_term_span_ub)) return false;

  const SideData& side_activity = side_data<side>();
  DCHECK_EQ(side_activity.cst_num_infinite_terms[c], 0);
  MaybeInitializeActivityBoundEnclosure<side>(c);
  const EnforcedLinearConstraintProto& ct = constraint(c);
  // The slack on the opposite side is at least as large as the following:
  const double activity_bound =
      EnclosureValue<kOp<side>>(*side_activity.cst_activity_bound_enclosure[c]);
  const double relaxed_bound = OptimisticRelaxedBound<kOp<side>>(
      ConstraintBound<kOp<side>>(ct), parameters_.constraint_tolerance);
  const double slack_down =
      FastStepDown(side == Side::kUpper ? activity_bound - relaxed_bound
                                        : relaxed_bound - activity_bound);
  // The primal reasoning cannot improve the bound if no term has a span that is
  // larger than the slack.
  return slack_down >= max_term_span_ub;
}

template <Side side>
void BoundPropagatorImpl::MaybeInitializeActivity(const int c) {
  SideData& side_activity = side_data<side>();
  DCHECK_LE(side_activity.cst_num_infinite_terms[c], 1);
  if (side_activity.cst_activity_index[c] != kNoActivity) return;

  side_activity.cst_activity_index[c] =
      static_cast<int>(side_activity.exact_activities.size());
  TightSum& activity = side_activity.exact_activities.emplace_back();
  const EnforcedLinearConstraintProto& ct = constraint(c);
  for (int i = 0; i < ct.vars_size(); ++i) {
    const double coeff = ct.coeffs(i);
    const double bound = TermVarBound<side>(ct.vars(i), coeff);
    if (std::isfinite(bound) && coeff != 0.0 && bound != 0.0) {
      activity.AddProd(coeff, bound);
    }
  }
  if (c == obj_cst_idx_) {
    activity.Add(mp_model_.exact_objective_offset());
  }
  side_activity.cst_activity_bound_enclosure[c] = activity.TightBounds();
}

template <Side side>
void BoundPropagatorImpl::MaybeInitializeActivityBoundEnclosure(const int c) {
  SideData& side_activity = side_data<side>();
  DCHECK_LE(side_activity.cst_num_infinite_terms[c], 1);
  if (side_activity.cst_activity_bound_enclosure[c].has_value()) return;

  std::pair<double, double> enclosure =
      c == obj_cst_idx_ ? mp_model_.exact_objective_offset().TightBounds()
                        : std::pair<double, double>{0.0, 0.0};
  const EnforcedLinearConstraintProto& ct = constraint(c);
  for (int i = 0; i < ct.vars_size(); ++i) {
    const double coeff = ct.coeffs(i);
    const double bound = TermVarBound<side>(ct.vars(i), coeff);
    if (std::isfinite(bound) && coeff != 0.0 && bound != 0.0) {
      AddProdToEnclosure(enclosure, coeff, bound);
    }
  }
  side_activity.cst_activity_bound_enclosure[c] = enclosure;
}

template <Side side>
void BoundPropagatorImpl::UpdateActivity(const int c, const double coeff,
                                         const double old_bound,
                                         const double new_bound) {
  DCHECK_NE(coeff, 0.0);
  DCHECK(std::isfinite(new_bound));
  SideData& side_activity = side_data<side>();
  if (!std::isfinite(old_bound)) --side_activity.cst_num_infinite_terms[c];

  if (const int idx = side_activity.cst_activity_index[c]; idx != kNoActivity) {
    TightSum& activity = side_activity.exact_activities[idx];
    if (std::isfinite(old_bound) && old_bound != 0.0) {
      activity.AddProd(-coeff, old_bound);
    }
    if (new_bound != 0.0) {
      activity.AddProd(coeff, new_bound);
    }
    // In the case where we already have an exact activity bound, we use its
    // tight bounds as enclosure.
    side_activity.cst_activity_bound_enclosure[c] = activity.TightBounds();
  } else if (side_activity.cst_activity_bound_enclosure[c].has_value()) {
    auto& enclosure = *side_activity.cst_activity_bound_enclosure[c];
    if (std::isfinite(old_bound) && old_bound != 0.0) {
      AddProdToEnclosure(enclosure, -coeff, old_bound);
    }
    if (new_bound != 0.0) AddProdToEnclosure(enclosure, coeff, new_bound);
  }
  if (side_activity.cst_num_infinite_terms[c] <= 1) {
    if (parameters_.enable_dual_reasoning) {
      side_activity.cst_activity_changed[c] = true;
    }
    MaybeEnqueueConstraint<side>(c);
  }
}

template <Side side>
void BoundPropagatorImpl::UpdateVarBound(const int v, const double bound) {
  if constexpr (side == Side::kLower) {
    DCHECK_LE(bound, var_bound<Side::kUpper>(v));
  } else {
    DCHECK_GE(bound, var_bound<Side::kLower>(v));
  }
  DCHECK(!var_is_integer_[v] || !std::isfinite(bound) ||
         std::trunc(bound) == bound);
  // Do not propagate too small progress.
  if (!IsTighterThan<side>(
          bound,
          ShiftToTighter<side>(var_bound<side>(v),
                               parameters_.propagation_update_threshold))) {
    return;
  }

  MaybeInitializeVarsToConstraintCoeffs();
  for (const auto [c, coeff] : (*vars_to_constraint_coeffs_)[v]) {
    if (coeff > 0.0) {
      UpdateActivity<side>(c, coeff, var_bound<side>(v), bound);
    } else {
      UpdateActivity<kOp<side>>(c, coeff, var_bound<side>(v), bound);
    }
  }
  var_bound<side>(v) = bound;
  if (!var_is_tightened_[v]) {
    var_is_tightened_[v] = true;
    tightened_vars_.push_back(v);
  }
}

template <Side side>
bool BoundPropagatorImpl::InitDualSearchState(const int v) {
  const double limit_bound =
      ClampDualBound<side>(v, var_tightest_dual_bound<side>(v));
  if (!IsTighterThan<side>(
          limit_bound,
          ShiftToTighter<side>(var_bound<side>(v),
                               parameters_.propagation_update_threshold))) {
    var_blocking_cst<side>(v) = kNoConstraint;
    return false;
  }
  var_blocking_cst<side>(v) = kSeekingConstraint;
  return true;
}

template <Side side>
inline bool BoundPropagatorImpl::TryFindInitialBlockingConstraint(
    const int c, const int v, const double coeff) {
  if (var_blocking_cst<side>(v) != kSeekingConstraint ||
      !std::isfinite(coeff > 0.0
                         ? ConstraintBound<kOp<side>>(mp_model_.constraints(c))
                         : ConstraintBound<side>(mp_model_.constraints(c)))) {
    return false;
  }
  const double threshold = ShiftToTighter<side>(
      var_bound<side>(v), parameters_.propagation_update_threshold);
  if (!IsTighterThan<side>(
          CurrentBoundBarrier<side, BoundKind::kOptimistic>(c, v, coeff),
          threshold) ||
      (!IsTighterThan<side>(
           CurrentBoundBarrier<side, BoundKind::kPessimistic>(c, v, coeff),
           threshold) &&
       !IsTighterThan<side>(
           CurrentBoundBarrier<side, BoundKind::kExact>(c, v, coeff),
           threshold))) {
    var_blocking_cst<side>(v) = c;
    return true;
  }
  return false;
}

template <Side side>
inline MipPresolveStatus BoundPropagatorImpl::TryDualTightenIfNeeded(
    const int v, const bool skip_blocked) {
  if (!skip_blocked || var_blocking_cst<side>(v) != kNoConstraint) {
    return TryDualTighten<side>(v);
  }
  return MipPresolveStatus::kReduced;
}

MipPresolveStatus BoundPropagatorImpl::TryDualTightenBothSides(
    const int v, const bool skip_blocked) {
  // Prefer moving the bound that brings the domain toward 0 first (UB when LB
  // is closer to 0 than UB, LB otherwise).
  if (-var_bound<Side::kLower>(v) <= var_bound<Side::kUpper>(v)) {
    if (const MipPresolveStatus status =
            TryDualTightenIfNeeded<Side::kUpper>(v, skip_blocked);
        status != MipPresolveStatus::kReduced) {
      return status;
    }
    return TryDualTightenIfNeeded<Side::kLower>(v, skip_blocked);
  }
  if (const MipPresolveStatus status =
          TryDualTightenIfNeeded<Side::kLower>(v, skip_blocked);
      status != MipPresolveStatus::kReduced) {
    return status;
  }
  return TryDualTightenIfNeeded<Side::kUpper>(v, skip_blocked);
}

MipPresolveStatus BoundPropagatorImpl::RunInitialDualPass() {
  const int num_variables = mp_model_.num_variables();
  if (vars_to_constraint_coeffs_.has_value()) {
    for (int v = 0; v < num_variables; ++v) {
      if (time_limit_->LimitReached()) return MipPresolveStatus::kReduced;
      if (const MipPresolveStatus status =
              TryDualTightenBothSides(v, /*skip_blocked=*/false);
          status != MipPresolveStatus::kReduced) {
        return status;
      }
    }
    return MipPresolveStatus::kReduced;
  }

  int num_unblocked = 0;
  for (int v = 0; v < num_variables; ++v) {
    if (InitDualSearchState<Side::kLower>(v)) ++num_unblocked;
    if (InitDualSearchState<Side::kUpper>(v)) ++num_unblocked;
  }
  if (num_unblocked == 0) return MipPresolveStatus::kReduced;

  const int num_constraints = mp_model_.num_constraints();
  for (int c = 0; c < num_constraints && num_unblocked > 0; ++c) {
    if (time_limit_->LimitReached()) return MipPresolveStatus::kReduced;

    const EnforcedLinearConstraintProto& ct = mp_model_.constraints(c);
    DeterministicTimer<{.scale = 1.0e-8, .offset = 1.0e-8}> timer(
        time_limit_, ct.vars_size());
    if (std::isfinite(ct.lower_bound()) || std::isfinite(ct.upper_bound())) {
      for (int i = 0; i < ct.vars_size(); ++i) {
        const double coeff = ct.coeffs(i);
        if (coeff == 0.0) continue;
        const int v = ct.vars(i);
        if (TryFindInitialBlockingConstraint<Side::kLower>(c, v, coeff)) {
          --num_unblocked;
        }
        if (TryFindInitialBlockingConstraint<Side::kUpper>(c, v, coeff)) {
          --num_unblocked;
        }
      }
    }
  }

  if (num_unblocked == 0) return MipPresolveStatus::kReduced;

  // At least one variable can tighten via dual reasoning (or may witness an
  // unblocked improving ray), so the transpose will be needed anyway. Run
  // sequential tightening starting from the first unblocked variable (earlier
  // variables already have their exact first blocking constraint installed and
  // will be revisited via queued_constraints_ if any watched constraint
  // loosens).
  int first_unblocked = 0;
  while (
      first_unblocked < num_variables &&
      var_blocking_cst<Side::kLower>(first_unblocked) != kSeekingConstraint &&
      var_blocking_cst<Side::kUpper>(first_unblocked) != kSeekingConstraint) {
    ++first_unblocked;
  }
  for (int v = first_unblocked; v < num_variables; ++v) {
    if (time_limit_->LimitReached()) return MipPresolveStatus::kReduced;
    if (const MipPresolveStatus status =
            TryDualTightenBothSides(v, /*skip_blocked=*/true);
        status != MipPresolveStatus::kReduced) {
      return status;
    }
  }
  return MipPresolveStatus::kReduced;
}

template <Side side>
MipPresolveStatus BoundPropagatorImpl::TryDualTighten(const int v) {
  int& blocking_cst = var_blocking_cst<side>(v);
  int& blocking_cst_cursor_index = var_blocking_cst_cursor_index<side>(v);
  const double current_bound = var_bound<side>(v);
  const double progress_threshold = ShiftToTighter<side>(
      current_bound, parameters_.propagation_update_threshold);

  const double limit_bound =
      ClampDualBound<side>(v, var_tightest_dual_bound<side>(v));
  if (!IsTighterThan<side>(limit_bound, progress_threshold)) {
    blocking_cst = kNoConstraint;
    return MipPresolveStatus::kReduced;
  }

  MaybeInitializeVarsToConstraintCoeffs();
  const absl::Span<const std::pair<int, double>> adj =
      (*vars_to_constraint_coeffs_)[v];
  const int num_adj = adj.size();
  double most_constrained_bound = limit_bound;
  int most_constraining_cst = kNoConstraint;
  int most_constraining_cst_cursor_index = 0;
  int idx = blocking_cst_cursor_index;
  if (idx >= num_adj) idx = 0;
  {
    DeterministicTimer<{.scale = 1.0e-8, .offset = 1.0e-8}> timer(time_limit_);
    TimeLimitCheckEveryNCalls time_limit_check(1000, time_limit_);
    for (int offset = 0; offset < num_adj; ++offset) {
      const auto [c, coeff] = adj[idx];
      if (c == obj_cst_idx_) {
        if (++idx == num_adj) idx = 0;
        continue;
      }
      timer.Advance(1);
      // Fast optimistic blocker check: if even the optimistic bound on the
      // exact barrier cannot tighten `current_bound`, watch this constraint.
      if (!IsTighterThan<side>(
              CurrentBoundBarrier<side, BoundKind::kOptimistic>(c, v, coeff),
              progress_threshold)) {
        blocking_cst = c;
        blocking_cst_cursor_index = idx;
        return MipPresolveStatus::kReduced;
      }
      // Fast pessimistic dominance check: if even the pessimistic bound on the
      // exact barrier is at least as tight as `most_constrained_bound`, this
      // constraint cannot loosen `most_constrained_bound`.
      if (IsTighterThan<side>(
              most_constrained_bound,
              CurrentBoundBarrier<side, BoundKind::kPessimistic>(c, v,
                                                                 coeff))) {
        const double exact_bound =
            CurrentBoundBarrier<side, BoundKind::kExact>(c, v, coeff);
        if (!IsTighterThan<side>(exact_bound, progress_threshold)) {
          blocking_cst = c;
          blocking_cst_cursor_index = idx;
          return MipPresolveStatus::kReduced;
        }
        if (IsTighterThan<side>(most_constrained_bound, exact_bound)) {
          most_constrained_bound = exact_bound;
          most_constraining_cst = c;
          most_constraining_cst_cursor_index = idx;
        }
      }
      if (time_limit_check.LimitReached()) {
        return MipPresolveStatus::kReduced;
      }
      if (++idx == num_adj) idx = 0;
    }
  }
  if (most_constrained_bound == kSideInf<kOp<side>>) {
    DCHECK_NE(mp_model_.variables(v).objective_coefficient(), 0.0);
    return MipPresolveStatus::kInfeasibleOrUnbounded;
  }
  blocking_cst = most_constraining_cst;
  blocking_cst_cursor_index = most_constraining_cst_cursor_index;

  const double opp_dual_limit = var_tightest_dual_bound<kOp<side>>(v);
  if (IsTighterThan<side>(most_constrained_bound, opp_dual_limit)) {
    const double deferred_bound = most_constrained_bound;
    // There is a chance to tighten the opposite bound past
    // `most_constrained_bound`. Defer the crossing of 0.
    if (!IsTighterThan<side>(current_bound, 0.0) &&
        IsTighterThan<side>(most_constrained_bound, 0.0)) {
      most_constrained_bound = 0.0;
    }
    // Defer crossing integer bounds.
    const double int_bound = RoundToLooser<side>(most_constrained_bound);
    if (!IsTighterThan<side>(current_bound, int_bound)) {
      most_constrained_bound = int_bound;
    }
    if (IsTighterThan<side>(deferred_bound, most_constrained_bound)) {
      DCHECK(IsTighterThan<side>(deferred_bound, progress_threshold));
      side_data<side>().var_deferred_dual_bounds.push_back({v, deferred_bound});
    }
  }
  UpdateVarBound<side>(v, most_constrained_bound);
  return MipPresolveStatus::kReduced;
}

template <Side side, BoundKind kind>
inline double BoundPropagatorImpl::TermBound(const int c, const int v,
                                             const double coeff, double bound,
                                             const double tol) {
  DCHECK(!std::isnan(bound));
  if constexpr (kind == BoundKind::kOptimistic) {
    if (tol > 0.0) bound = OptimisticRelaxedBound<side>(bound, tol);
  } else if constexpr (kind == BoundKind::kPessimistic) {
    DCHECK_EQ(tol, 0.0);
  }
  if (!std::isfinite(bound)) return bound;
  // Exact/optimistic/pessimistic bound on:
  //   bound -/+ tol - sum(w != v, op_bound(coeff_w * w))
  const double op_bound = TermVarBound<kOp<side>>(v, coeff);
  SideData& op_activity = side_data<kOp<side>>();
  if (op_activity.cst_num_infinite_terms[c] > 1 ||
      (op_activity.cst_num_infinite_terms[c] == 1 && std::isfinite(op_bound))) {
    return kSideInf<side>;
  }
  if constexpr (kind == BoundKind::kExact) {
    MaybeInitializeActivity<kOp<side>>(c);
    TightSum& activity =
        op_activity.exact_activities[op_activity.cst_activity_index[c]];
    const double signed_tol = side == Side::kLower ? tol : -tol;
    if (tol > 0.0) activity.Add(signed_tol);
    activity.Add(-bound);
    if (std::isfinite(op_bound) && op_bound != 0.0) {
      activity.AddProd(-coeff, op_bound);
    }
    const double term_bound = -TightSumBound<kOp<side>>(activity);
    if (std::isfinite(op_bound) && op_bound != 0.0) {
      activity.AddProd(coeff, op_bound);
    }
    activity.Add(bound);
    if (tol > 0.0) activity.Add(-signed_tol);
    return term_bound;
  } else {
    MaybeInitializeActivityBoundEnclosure<kOp<side>>(c);
    constexpr Side dir = kind == BoundKind::kOptimistic ? side : kOp<side>;
    double others_bound =
        EnclosureValue<dir>(*op_activity.cst_activity_bound_enclosure[c]);
    if (std::isfinite(op_bound) && op_bound != 0.0) {
      others_bound = UlpStepToLooser<dir>(
          others_bound - UlpStepToTighter<dir>(coeff * op_bound));
    }
    return UlpStepToTighter<dir>(bound - others_bound);
  }
}

template <Side side, BoundKind kind>
inline double BoundPropagatorImpl::CurrentPrimalImpliedBound(
    const int c, const int v, const double coeff) {
  DCHECK_NE(coeff, 0.0);
  const EnforcedLinearConstraintProto& ct = constraint(c);
  const double bound =
      coeff > 0.0 ? ConstraintBound<side>(ct) : ConstraintBound<kOp<side>>(ct);
  DCHECK(std::isfinite(bound));
  const double term_bound =
      coeff > 0.0 ? TermBound<side, kind>(c, v, coeff, bound,
                                          parameters_.constraint_tolerance)
                  : TermBound<kOp<side>, kind>(
                        c, v, coeff, bound, parameters_.constraint_tolerance);
  if constexpr (kind == BoundKind::kExact) {
    if (var_is_integer_[v]) {
      return BestLooserIntQuotient<side>(term_bound, coeff);
    }
  }
  double implied_bound = DivideTermBound<side, kind>(term_bound, coeff);
  if (var_is_integer_[v]) implied_bound = RoundToTighter<side>(implied_bound);
  return implied_bound;
}

template <Side side, BoundKind kind>
inline double BoundPropagatorImpl::CurrentBoundBarrier(const int c, const int v,
                                                       const double coeff) {
  DCHECK_NE(c, obj_cst_idx_);
  DCHECK_NE(coeff, 0.0);
  const EnforcedLinearConstraintProto& ct = constraint(c);
  const double term_bound =
      coeff > 0.0
          ? TermBound<side, kind>(c, v, coeff, ConstraintBound<kOp<side>>(ct))
          : TermBound<kOp<side>, kind>(c, v, coeff, ConstraintBound<side>(ct));
  return ClampDualBound<side>(v,
                              DivideTermBound<side, kind>(term_bound, coeff));
}

template <Side side>
void BoundPropagatorImpl::FlushDeferredDualBoundsForSide() {
  for (const auto [v, bound] : side_data<side>().var_deferred_dual_bounds) {
    UpdateVarBound<side>(v, ClampDualBound<side>(v, bound));
  }
  side_data<side>().var_deferred_dual_bounds.clear();
}

void BoundPropagatorImpl::FlushDeferredDualBounds() {
  FlushDeferredDualBoundsForSide<Side::kLower>();
  FlushDeferredDualBoundsForSide<Side::kUpper>();
}

template <Side side>
void BoundPropagatorImpl::UpdateObjectiveBound(const double obj_bound) {
  const double current_obj_bound = ConstraintBound<side>(obj_constraint_);
  if (!IsTighterThan<side>(obj_bound, current_obj_bound)) return;

  if (!std::isfinite(current_obj_bound)) {
    // First time this objective bound is useful (primal uses the opposite
    // side's activity).
    side_data<kOp<side>>().cst_in_queue_or_useless[obj_cst_idx_] = false;
  }
  if constexpr (side == Side::kLower) {
    obj_constraint_.set_lower_bound(obj_bound);
  } else {
    obj_constraint_.set_upper_bound(obj_bound);
  }
  MaybeEnqueueConstraint<kOp<side>>(obj_cst_idx_);
}

template <Side var_side>
inline bool BoundPropagatorImpl::PropagatePrimalTerm(const int c, const int v,
                                                     const double coeff) {
  const double optimistic_bound =
      CurrentPrimalImpliedBound<var_side, BoundKind::kOptimistic>(c, v, coeff);
  if (optimistic_bound == kSideInf<var_side>) return true;
  if (IsTighterThan<var_side>(
          optimistic_bound,
          ShiftToTighter<var_side>(var_bound<var_side>(v),
                                   parameters_.propagation_update_threshold)) ||
      IsTighterThan<var_side>(optimistic_bound, var_bound<kOp<var_side>>(v))) {
    const double exact_bound =
        CurrentPrimalImpliedBound<var_side, BoundKind::kExact>(c, v, coeff);
    if (IsTighterThan<var_side>(exact_bound, var_bound<kOp<var_side>>(v))) {
      return false;
    }
    UpdateVarBound<var_side>(v, exact_bound);
  }
  return true;
}

template <Side side>
MipPresolveStatus BoundPropagatorImpl::PropagateConstraintSide(const int c) {
  const EnforcedLinearConstraintProto& ct = constraint(c);
  const int num_terms = ct.vars_size();

  // Primal reasoning.
  if (cst_is_always_enforced_[c] &&
      std::isfinite(ConstraintBound<kOp<side>>(ct)) &&
      !CanSkipPrimalConstraint<side>(c)) {
    DeterministicTimer<{.scale = 1.0e-8, .offset = 1.0e-8}> timer(time_limit_,
                                                                  num_terms);
    bool only_zero_terms = true;
    for (int i = 0; i < num_terms; ++i) {
      const int v = ct.vars(i);
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;
      only_zero_terms = false;

      const bool feasible = coeff > 0.0
                                ? PropagatePrimalTerm<kOp<side>>(c, v, coeff)
                                : PropagatePrimalTerm<side>(c, v, coeff);
      if (!feasible) return MipPresolveStatus::kInfeasible;
    }
    if (only_zero_terms) {
      TightSum offset;
      if (c == obj_cst_idx_) {
        offset.Add(mp_model_.exact_objective_offset());
      }
      const double bound = ConstraintBound<kOp<side>>(ct);
      if (parameters_.constraint_tolerance == 0.0) {
        if (side == Side::kUpper ? offset < bound : offset > bound) {
          return MipPresolveStatus::kInfeasible;
        }
      } else if (side == Side::kUpper) {
        offset.Add(parameters_.constraint_tolerance);
        if (offset < bound) {
          return MipPresolveStatus::kInfeasible;
        }
      } else {
        offset.Add(-parameters_.constraint_tolerance);
        if (offset > bound) {
          return MipPresolveStatus::kInfeasible;
        }
      }
    }
  }
  if (!parameters_.enable_dual_reasoning) return MipPresolveStatus::kReduced;

  // Skip dual reasoning if this constraint's activity on `side` has not changed
  // since RunInitialDualPass() (or the previous dual check), if the constraint
  // is the objective (proven and does not need to be enforced), or if the
  // dual-relevant bound is not finite.
  if (side_data<side>().cst_activity_changed[c] && c != obj_cst_idx_ &&
      std::isfinite(ConstraintBound<side>(ct))) {
    // Dual reasoning: re-check variables watching this constraint on the
    // matching side.
    DeterministicTimer<{.scale = 1.0e-8, .offset = 1.0e-8}> timer(time_limit_,
                                                                  num_terms);
    TimeLimitCheckEveryNCalls time_limit_check(1000, time_limit_);
    for (int i = 0; i < num_terms; ++i) {
      const int v = ct.vars(i);
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;

      if (coeff > 0.0) {
        if (var_blocking_cst<kOp<side>>(v) == c) {
          if (const MipPresolveStatus status = TryDualTighten<kOp<side>>(v);
              status != MipPresolveStatus::kReduced) {
            return status;
          }
        }
      } else {
        if (var_blocking_cst<side>(v) == c) {
          if (const MipPresolveStatus status = TryDualTighten<side>(v);
              status != MipPresolveStatus::kReduced) {
            return status;
          }
        }
      }
      if (time_limit_check.LimitReached()) return MipPresolveStatus::kReduced;
    }
  }
  return MipPresolveStatus::kReduced;
}

void BoundPropagatorImpl::Propagate(const double obj_lb, const double obj_ub,
                                    TimeLimit* const absl_nonnull time_limit) {
  for (const int v : tightened_vars_) var_is_tightened_[v] = false;
  tightened_vars_.clear();
  if (status_ != MipPresolveStatus::kReduced || time_limit->LimitReached()) {
    return;
  }
  CHECK_LE(obj_lb, obj_ub);
  CHECK_NE(obj_lb, kInf);
  CHECK_NE(obj_ub, -kInf);

  time_limit_ = time_limit;
  const absl::Cleanup clear_time_limit = [this] { time_limit_ = nullptr; };

  UpdateObjectiveBound<Side::kLower>(obj_lb);
  UpdateObjectiveBound<Side::kUpper>(obj_ub);
  if (obj_constraint_.lower_bound() > obj_constraint_.upper_bound()) {
    status_ = MipPresolveStatus::kInfeasible;
    return;
  }

  // First pass of dual reasoning: find a blocking constraint or tighten each
  // variable, without building the transpose unless needed. Runs at most once
  // to completion across incremental `Propagate()` calls; subsequent dual
  // updates are triggered incrementally via `cst_activity_changed`.
  if (parameters_.enable_dual_reasoning && !initial_dual_pass_done_) {
    const MipPresolveStatus dual_status = RunInitialDualPass();
    if (dual_status != MipPresolveStatus::kReduced) {
      status_ = dual_status;
      return;
    }
    if (time_limit_->LimitReached()) return;
    initial_dual_pass_done_ = true;
  }

  if (parameters_.enable_dual_reasoning && queued_constraints_.empty()) {
    FlushDeferredDualBounds();
  }

  uint64_t iterations = 0;
  while (!queued_constraints_.empty() &&
         iterations < parameters_.max_iterations) {
    ++iterations;
    if (time_limit_->LimitReached()) return;

    const auto [c, side] = queued_constraints_.front();
    const MipPresolveStatus status =
        side == Side::kLower ? PropagateConstraintSide<Side::kLower>(c)
                             : PropagateConstraintSide<Side::kUpper>(c);
    if (status != MipPresolveStatus::kReduced) {
      status_ = status;
      return;
    }
    if (time_limit_->LimitReached()) return;

    // Pop the constraint from the queue.
    queued_constraints_.pop_front();
    SideData& side_activity = side == Side::kLower ? side_data<Side::kLower>()
                                                   : side_data<Side::kUpper>();
    side_activity.cst_in_queue_or_useless[c] = false;
    if (parameters_.enable_dual_reasoning) {
      side_activity.cst_activity_changed[c] = false;
    }
    if (parameters_.enable_dual_reasoning && queued_constraints_.empty()) {
      FlushDeferredDualBounds();
    }
  }
}

BoundPropagator::BoundPropagator(const MPModelProtoWrapper& mp_model,
                                 const BoundPropagatorParameters& parameters,
                                 const absl::Span<double> var_lbs,
                                 const absl::Span<double> var_ubs)
    : impl_(std::make_unique<BoundPropagatorImpl>(mp_model, parameters, var_lbs,
                                                  var_ubs)) {}

BoundPropagator::~BoundPropagator() = default;

void BoundPropagator::Propagate(const double obj_lb, const double obj_ub,
                                TimeLimit* const absl_nonnull time_limit) {
  impl_->Propagate(obj_lb, obj_ub, time_limit);
}

absl::Span<const int> BoundPropagator::tightened_variables() const {
  return impl_->tightened_variables();
}

MipPresolveStatus BoundPropagator::status() const { return impl_->status(); }

double BoundPropagator::applied_obj_lb() const {
  return impl_->applied_obj_lb();
}

double BoundPropagator::applied_obj_ub() const {
  return impl_->applied_obj_ub();
}

MipPresolveStatus PropagateExactBounds(
    const MPModelProtoWrapper& mp_model,
    const BoundPropagatorParameters& parameters,
    const absl::Span<double> var_lbs, const absl::Span<double> var_ubs,
    const double obj_lb, const double obj_ub,
    TimeLimit* const absl_nonnull time_limit) {
  if (time_limit->LimitReached()) return MipPresolveStatus::kReduced;
  BoundPropagatorImpl propagator(mp_model, parameters, var_lbs, var_ubs);
  propagator.Propagate(obj_lb, obj_ub, time_limit);
  return propagator.status();
}

}  // namespace operations_research::sat
