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

#include "ortools/linear_solver/proto_solver/singleton_presolve.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/logging.h"

using ::operations_research::glop::kInfinity;

namespace operations_research {

// --------------------------------------------------------
// PresolveSingletons
// --------------------------------------------------------

namespace {

// Largest magnitude below which every integer is exactly representable.
constexpr double kMaxExactInteger = 0x1p53;

struct SingletonPresolveStats {
  int64_t num_tightened_bounds = 0;
  int64_t num_removed_rows = 0;
  // Includes the substituted columns.
  int64_t num_eliminated_cols = 0;
  int64_t num_substituted_cols = 0;
  int64_t num_tightened_equalities = 0;
  int64_t num_feasibility_repairs = 0;
};

// Outcome of one singleton-row or singleton-column step.
enum class SingletonStepOutcome {
  // The step completed, possibly without modifying the model.
  kContinue,
  // The inner feasible region was proven empty.
  kInfeasible,
  // The model was proven either inner-infeasible or outer-unbounded below.
  kInfeasibleOrUnbounded,
};

// Which side of a constraint `lb <= a * x <= ub` is converted into a bound.
enum class RowSide {
  // The side `a * x >= lb`.
  kLower,
  // The side `a * x <= ub`.
  kUpper,
};

// Returns the exact `excess(value)`, where `excess(x) = coeff * x - rhs` for
// the lower side and `rhs - coeff * x` for the upper side, so that the side
// reads `excess(x) >= 0`.
TightSum SideExcess(const double coeff, const double value, const double rhs,
                    const RowSide side) {
  TightSum excess;
  excess.AddProd(coeff, value).Add(-rhs);
  if (side == RowSide::kUpper) excess.Negate();
  return excess;
}

// Returns whether `num / den` (`den != 0`) is exactly an integer.
bool IsExactIntegerRatio(const double num, const double den) {
  DCHECK_NE(den, 0.0);
  const double q = num / den;
  if (!std::isfinite(q) || q != std::trunc(q)) return false;
  TightSum check;
  check.AddProd(den, q).Add(-num);
  return check == 0.0;
}

// Returns the integer `x` in `[lb, ub]` (finite integer-valued bounds) closest
// to the boundary of the side `excess(rest + coeff * x) >= 0`, where
// `excess(v) = v - rhs` for the lower side and `rhs - v` for the upper side.
// Without clamping, this is the exact `ceil` (if the side bounds `x` from
// below) or `floor` (otherwise) of the exact quotient `(rhs - rest) / coeff`.
// It is found by exact side checks around the rounded quotient estimate, which
// is within a few units of the exact quotient when `x` stays within 2^53 in
// magnitude, as guaranteed by the presolve for valid presolved solutions.
double ExactIntegerSideValue(const TightSum& rest, const double coeff,
                             const double rhs, const RowSide side,
                             const double lb, const double ub) {
  DCHECK_NE(coeff, 0.0);
  DCHECK_LE(lb, ub);
  constexpr int kMaxSteps = 64;
  const auto satisfies_side = [&](const double x) {
    TightSum excess = rest;
    excess.AddProd(coeff, x).Add(-rhs);
    if (side == RowSide::kUpper) excess.Negate();
    return excess >= 0.0;
  };
  // Moving `x` by `step` increases `excess`.
  const double step = (side == RowSide::kLower) == (coeff > 0.0) ? 1.0 : -1.0;
  TightSum target = rest;
  target.Negate().Add(rhs);
  double x =
      std::clamp(std::round(target.TightLowerBound() / coeff), lb, ub) + 0.0;
  for (int i = 0; i < kMaxSteps && !satisfies_side(x); ++i) {
    if (x + step < lb || x + step > ub) break;
    x += step;
  }
  for (int i = 0; i < kMaxSteps; ++i) {
    if (x - step < lb || x - step > ub || !satisfies_side(x - step)) break;
    x -= step;
  }
  return x;
}

// Bounds of a variable being tightened by its singleton rows.
struct SingletonDomain {
  double lb;
  double ub;

  // Tightens the domain with the bound implied by one side (`coeff * x >= rhs`
  // or `coeff * x <= rhs`) of a singleton row, and returns whether the side is
  // redundant (within the row tolerance) for every `x` in the new domain.
  //
  // The bound is derived from the exact quotient bounds `QuotientBounds(rhs,
  // coeff)`, rounded to the exact `ceil` / `floor` of `rhs / coeff` for integer
  // variables when this is safe, so it never cuts an exactly-feasible point.
  // When `is_integer` and `inner_tolerance > 0.0`, relaxes `rhs` outward by at
  // most `std::min(inner_tolerance, tolerance)` before integer rounding so
  // `inner_tolerance`-feasible integer points are preserved without growing
  // `F_out`.
  bool Tighten(const double coeff, const double rhs, const double tolerance,
               const bool is_integer, const RowSide side,
               const double inner_tolerance = 0.0) {
    if (side == RowSide::kLower ? rhs == -kInfinity : rhs == kInfinity) {
      return true;
    }
    const bool is_lower_bound = (side == RowSide::kLower) == (coeff > 0.0);
    const double eff_tol =
        is_integer ? std::min(inner_tolerance, tolerance) : 0.0;
    double bound_value = 0.0;
    bool use_exact_quotient = (eff_tol == 0.0);
    if (!use_exact_quotient) {
      const double relaxed = (side == RowSide::kLower)
                                 ? ExactSumLb(rhs, -eff_tol)
                                 : ExactSumUb(rhs, eff_tol);
      const auto [q_lb, q_ub] =
          QuotientBounds(std::isfinite(relaxed) ? relaxed : rhs, coeff);
      if (q_ub - q_lb <= 1.0) {
        bound_value =
            is_lower_bound ? std::ceil(q_ub) + 0.0 : std::floor(q_lb) + 0.0;
        if (!std::isfinite(bound_value)) return false;
        // Correct any outward rounding of `ExactSumLb`/`ExactSumUb` beyond
        // `eff_tol` (at most 2 integer steps when `|bound_value| <= 2^53`,
        // since `|q| <= 2^53` bounds `ULP(relaxed) <= 2 * |coeff|`).
        const double inward_step = is_lower_bound ? 1.0 : -1.0;
        while (SideExcess(coeff, bound_value, rhs, side).Add(eff_tol) < 0.0) {
          const double next = bound_value + inward_step;
          if (next == bound_value) {
            use_exact_quotient = true;
            break;
          }
          bound_value = next;
        }
        bound_value += 0.0;
      } else {
        use_exact_quotient = true;
      }
    }
    if (use_exact_quotient) {
      const auto [q_lb, q_ub] = QuotientBounds(rhs, coeff);
      // `q_ub` (`ExactQuotientUb`) is the smallest double `>= q = rhs / coeff`
      // and `q_lb` (`ExactQuotientLb`) is the largest double `<= q`.
      // - For integer variables, whenever `q_ub - q_lb <= 1.0` (which covers
      //   every exact quotient and every `|q| <= 2^53`, because every integer
      //   in `[-2^53, 2^53]` is an exact double), no integer lies strictly
      //   between `q_lb` and `q_ub`, so `std::ceil(q_ub)` equals the exact
      //   `ceil(q)` and `std::floor(q_lb)` equals the exact `floor(q)`. Adding
      //   `0.0` canonicalizes `-0.0` to `+0.0`.
      // - For continuous variables, `q_lb` (`ExactQuotientLb`) is the largest
      //   double `<= q` and `q_ub` (`ExactQuotientUb`) is the smallest double
      //   `>= q`, which is bit-identical to `fl(rhs / coeff)` plus a one-step
      //   outward retry whenever `fl(rhs / coeff)` is finite.
      // - For integer variables with `q_ub - q_lb > 1.0` (i.e., `|q| > 2^53` or
      //   overflow), finite endpoints are already exact integers and non-double
      //   integers lie strictly between `q_lb` and `q_ub`, so the outward
      //   endpoint cuts no integer point.
      bound_value = (is_integer && q_ub - q_lb <= 1.0)
                        ? (is_lower_bound ? std::ceil(q_ub) + 0.0
                                          : std::floor(q_lb) + 0.0)
                        : (is_lower_bound ? q_lb : q_ub);
      // If the exact quotient overflows in the tightening direction,
      // `bound_value` is +/-DBL_MAX, which still cuts nothing. If it overflows
      // in the relaxing direction, `bound_value` is infinite: no bound is
      // derived and the side is kept.
      if (!std::isfinite(bound_value)) return false;
    }

    // Backward check: every `x` within the bound satisfies the side within the
    // tolerance, i.e., `excess(bound_value) + tolerance >= 0`.
    TightSum excess = SideExcess(coeff, bound_value, rhs, side);
    excess.Add(tolerance);
    const bool makes_side_redundant = excess >= 0.0;
    if (is_lower_bound) {
      if (bound_value > lb) lb = bound_value;
    } else if (bound_value < ub) {
      ub = bound_value;
    }
    return makes_side_redundant;
  }
};

// Shifts a single row bound `rhs` by subtracting `a * bound`: a free (infinite)
// bound stays unchanged, and a finite `rhs` requires a finite `bound` and exact
// double representability of `rhs - a * bound`.
std::optional<double> ExactShiftedBound(const double rhs, const bool free,
                                        const double a, const double bound) {
  if (free) return rhs;
  TightSum ts;
  ts.AddProd(a, bound).Negate().Add(rhs);
  return ts.ExactValue();
}

// Computes a candidate double `cand` approximating
// `base + ((add ? cost : -cost) / a) * coeff` together with its exact scaled
// residual `a * cand - (a * base + (add ? cost : -cost) * coeff)`. Returns
// `std::nullopt` if no finite candidate is found.
std::optional<std::pair<double, TightSum>> ApproxShiftedCost(
    const double a, const double cost, const double multiplier,
    const double base, const double coeff, const bool add) {
  TightSum num;
  num.AddProd(a, base).AddProd(add ? cost : -cost, coeff);
  const auto [num_lb, num_ub] = num.TightBounds();
  double cand = kInfinity;
  if (std::isfinite(num_lb) && std::isfinite(num_ub) &&
      (num_lb == num_ub ||
       std::abs(num_lb) >= std::numeric_limits<double>::min())) {
    cand = (num_lb / a) + 0.0;
  }
  if (!std::isfinite(cand)) {
    TightSum approx;
    approx.Add(base).AddProd(add ? multiplier : -multiplier, coeff);
    const auto [lo, hi] = approx.TightBounds();
    if (!std::isfinite(lo) || !std::isfinite(hi)) return std::nullopt;
    cand = lo + 0.0;
  }
  num.Negate().AddProd(a, cand);
  return std::make_pair(cand, std::move(num));
}

// Returns whether `col_bound` is infinite, or `rest` is finite and
// `a * col_bound + *rest >= target_rhs` (when `need_ge`) or
// `a * col_bound + *rest <= target_rhs` (when `!need_ge`).
bool IsColBoundUnclamped(const double a, const double col_bound,
                         const bool need_ge, const double target_rhs,
                         const std::optional<TightSum>& rest) {
  if (!std::isfinite(col_bound)) return true;
  if (!rest.has_value()) return false;
  TightSum diff = *rest;
  diff.AddProd(a, col_bound).Add(-target_rhs);
  if (!need_ge) diff.Negate();
  return diff >= 0.0;
}

// Fixes variable `col`'s bounds to `[value, value]` and clears its
// `objective_coefficient` to `0.0`.
void FixAndZeroCostVar(sat::MipModelProtoWrapper* model, const int col,
                       const double value) {
  sat::MipVariableProto* vm = model->mutable_variables(col);
  vm->set_lower_bound(value);
  vm->set_upper_bound(value);
  vm->clear_objective_coefficient();
}

// Updates constraint `row`'s bounds to `(new_lb, new_ub)`, clearing infinite
// bounds to proto defaults.
void UpdateRowBounds(sat::MipModelProtoWrapper* model, const int row,
                     const double new_lb, const double new_ub) {
  sat::EnforcedLinearConstraintProto* cm = model->mutable_constraints(row);
  if (std::isfinite(new_lb)) {
    cm->set_lower_bound(new_lb);
  } else {
    cm->clear_lower_bound();
  }
  if (std::isfinite(new_ub)) {
    cm->set_upper_bound(new_ub);
  } else {
    cm->clear_upper_bound();
  }
}

// Updates constraint `row`'s tolerance budget, clearing it to default on `0.0`.
void SetRowTolerance(sat::MipModelProtoWrapper* model, const int row,
                     const double new_tolerance) {
  DCHECK(std::isfinite(new_tolerance));
  DCHECK_GE(new_tolerance, 0.0);
  sat::EnforcedLinearConstraintProto* cm = model->mutable_constraints(row);
  if (new_tolerance == 0.0) {
    cm->clear_tolerance();
  } else {
    cm->set_tolerance(new_tolerance);
  }
}

// Expands `row`'s finite bounds outward to cover `[needed_lo, needed_hi]`
// within `ct.tolerance()`, deducting the exact shift in `TightSum` arithmetic.
// Returns false without modifying `row` if the required expansion exceeds
// `ct.tolerance()` or cannot be represented in finite doubles.
bool ExpandRowBoundsWithinTolerance(sat::MipModelProtoWrapper* model,
                                    const int row, const double needed_lo,
                                    const double needed_hi) {
  const sat::EnforcedLinearConstraintProto& ct = model->constraints(row);
  const double row_lb = ct.lower_bound();
  const double row_ub = ct.upper_bound();
  const double row_tol = ct.tolerance();
  if (row_tol == 0.0 || row_lb == kInfinity || row_ub == -kInfinity) {
    return false;
  }
  const double new_lb =
      std::isfinite(row_lb) ? std::min(row_lb, needed_lo) : row_lb;
  const double new_ub =
      std::isfinite(row_ub) ? std::max(row_ub, needed_hi) : row_ub;
  if (new_lb > new_ub) return false;

  const auto remaining_tol = [&](const double old_b, const double new_b,
                                 const bool is_upper) -> double {
    if (!std::isfinite(old_b)) return row_tol;
    if (is_upper ? new_b <= old_b : new_b >= old_b) return row_tol;
    if (!std::isfinite(new_b)) return -1.0;
    TightSum rem;
    rem.Add(row_tol)
        .Add(is_upper ? old_b : new_b)
        .Add(is_upper ? -new_b : -old_b);
    return rem.TightLowerBound();
  };
  const double new_tol =
      std::min(remaining_tol(row_lb, new_lb, /*is_upper=*/false),
               remaining_tol(row_ub, new_ub, /*is_upper=*/true));
  if (new_tol < 0.0) return false;
  UpdateRowBounds(model, row, new_lb, new_ub);
  SetRowTolerance(model, row, new_tol);
  return true;
}

// Returns the exact non-negative violation of `row_lb <= coeff * x <= row_ub`
// at finite `x`.
TightSum ExactSingletonViolation(const double coeff, const double x,
                                 const double row_lb, const double row_ub) {
  TightSum viol;
  if (std::isfinite(row_lb)) {
    TightSum v_lo;
    v_lo.Add(row_lb).AddProd(-coeff, x);
    if (v_lo > 0.0) viol = std::move(v_lo);
  }
  if (std::isfinite(row_ub)) {
    TightSum v_hi;
    v_hi.AddProd(coeff, x).Add(-row_ub);
    TightSum diff = v_hi;
    diff.AddProd(viol, /*negate=*/true);
    if (diff > 0.0) viol = std::move(v_hi);
  }
  return viol;
}

// Repairs a locally infeasible unenforced singleton row `row_lb <= coeff * x <=
// row_ub` on `x in [eff_lb, eff_ub]` (integer-rounded if `is_integer`) by
// consuming the minimum amount of `ct.tolerance()` needed to restore local
// feasibility. Returns true if the row was repaired in `model`.
bool TryRepairSingletonRow(sat::MipModelProtoWrapper* model, const int row,
                           const double coeff, const double eff_lb,
                           const double eff_ub, const bool is_integer) {
  DCHECK_NE(coeff, 0.0);
  if (eff_ub < eff_lb) return false;
  const sat::EnforcedLinearConstraintProto& ct = model->constraints(row);
  const double row_lb = ct.lower_bound();
  const double row_ub = ct.upper_bound();
  if (ct.tolerance() == 0.0 || row_lb == kInfinity || row_ub == -kInfinity) {
    return false;
  }

  // Target interval `[target_lb, target_ub]` minimizing the exact violation
  // `max(0, row_lb - y, y - row_ub)` over `y = coeff * x`.
  double target_lb = row_lb;
  double target_ub = row_ub;
  if (row_lb > row_ub) {
    const double mid = std::midpoint(row_ub, row_lb) + 0.0;
    target_lb = mid;
    target_ub = mid;
  }

  const double min_arg = coeff > 0.0 ? eff_lb : eff_ub;
  const double max_arg = coeff > 0.0 ? eff_ub : eff_lb;
  double x_lo = 0.0;
  double x_hi = 0.0;
  if (std::isfinite(target_lb) && std::isfinite(max_arg) &&
      SideExcess(coeff, max_arg, target_lb, RowSide::kLower) < 0.0) {
    x_lo = x_hi = max_arg;
  } else if (std::isfinite(target_ub) && std::isfinite(min_arg) &&
             SideExcess(coeff, min_arg, target_ub, RowSide::kUpper) < 0.0) {
    x_lo = x_hi = min_arg;
  } else if (!is_integer) {
    // `[y_min, y_max]` intersects `[target_lb, target_ub]` for a continuous
    // variable, so local infeasibility came solely from `row_lb > row_ub`.
    DCHECK_GT(row_lb, row_ub);
    return ExpandRowBoundsWithinTolerance(model, row, target_lb, target_ub);
  } else {
    // Check the at most two integers in `[eff_lb, eff_ub]` bracketing
    // `[target_lb, target_ub] / coeff`.
    DCHECK(std::isfinite(target_lb));
    DCHECK(std::isfinite(target_ub));
    const double x_lo_rhs = coeff > 0.0 ? target_lb : target_ub;
    const double x_hi_rhs = coeff > 0.0 ? target_ub : target_lb;
    double cand_lo =
        std::clamp(std::floor(QuotientBounds(x_lo_rhs, coeff).first) + 0.0,
                   eff_lb, eff_ub);
    double cand_hi =
        std::clamp(std::ceil(QuotientBounds(x_hi_rhs, coeff).second) + 0.0,
                   eff_lb, eff_ub);
    if (!std::isfinite(cand_lo) && !std::isfinite(cand_hi)) return false;
    if (!std::isfinite(cand_lo)) cand_lo = cand_hi;
    if (!std::isfinite(cand_hi)) cand_hi = cand_lo;
    if (cand_lo == cand_hi) {
      x_lo = x_hi = cand_lo;
    } else {
      TightSum diff = ExactSingletonViolation(coeff, cand_lo, row_lb, row_ub);
      diff.AddProd(ExactSingletonViolation(coeff, cand_hi, row_lb, row_ub),
                   /*negate=*/true);
      if (diff < 0.0) {
        x_lo = x_hi = cand_lo;
      } else if (diff > 0.0) {
        x_lo = x_hi = cand_hi;
      } else {
        x_lo = cand_lo;
        x_hi = cand_hi;
      }
    }
  }
  return ExpandRowBoundsWithinTolerance(
      model, row, ExactProdLb(coeff, coeff > 0.0 ? x_lo : x_hi),
      ExactProdUb(coeff, coeff > 0.0 ? x_hi : x_lo));
}

// Returns true when no value of `x` in `[var_lb, var_ub]` satisfies
// `row_lb <= coeff * x <= row_ub` exactly (with zero tolerance), proving the
// inner feasible region empty.
bool IsSingletonRowInfeasible(const double coeff, const double var_lb,
                              const double var_ub, const double row_lb,
                              const double row_ub) {
  DCHECK_NE(coeff, 0.0);
  DCHECK_LE(var_lb, var_ub);
  DCHECK_LE(row_lb, row_ub);
  const double max_arg = coeff > 0.0 ? var_ub : var_lb;
  if (std::isfinite(row_lb) && std::isfinite(max_arg) &&
      SideExcess(coeff, max_arg, row_lb, RowSide::kLower) < 0.0) {
    return true;
  }
  const double min_arg = coeff > 0.0 ? var_lb : var_ub;
  if (std::isfinite(row_ub) && std::isfinite(min_arg) &&
      SideExcess(coeff, min_arg, row_ub, RowSide::kUpper) < 0.0) {
    return true;
  }
  return false;
}

// Writes bounds `(lb, ub)` to variable `col`, counting each bound that changes
// in `stats->num_tightened_bounds`. Returns true if either bound changed.
bool WriteRoundedVarBounds(const int col, const double lb, const double ub,
                           sat::MipModelProtoWrapper* model,
                           SingletonPresolveStats* stats) {
  const sat::MipVariableProto& var_proto = model->variables(col);
  const bool lb_changed = lb != var_proto.lower_bound();
  const bool ub_changed = ub != var_proto.upper_bound();
  if (!lb_changed && !ub_changed) return false;
  sat::MipVariableProto* vm = model->mutable_variables(col);
  if (lb_changed) {
    vm->set_lower_bound(lb);
    ++stats->num_tightened_bounds;
  }
  if (ub_changed) {
    vm->set_upper_bound(ub);
    ++stats->num_tightened_bounds;
  }
  return true;
}

// Deduplicating FIFO queue of indices in `[0, size)`.
struct IndexQueue {
  std::vector<int> items;
  size_t head = 0;
  std::vector<bool> queued;

  explicit IndexQueue(const int size) : queued(size, false) {}
  bool empty() const { return head == items.size(); }
  void Push(const int index) {
    if (queued[index]) return;
    queued[index] = true;
    items.push_back(index);
  }
  int Pop() {
    DCHECK(!empty());
    const int index = items[head++];
    queued[index] = false;
    return index;
  }
};

// Worklist-based singleton-row and singleton-column presolve, modeled on glop's
// `SingletonPreprocessor::Run()`.
//
// A term `(row, pos)` is *live* if `row` is not removed and its coefficient is
// non-zero. A *singleton row* is an unenforced row with exactly one live term,
// and a *singleton column* is a variable with exactly one live term and no
// occurrence in any `enforcement_vars`.
//
// Processing order:
// 1. Two deduplicating FIFO queues are initialized in increasing index order:
//    a row queue with all singleton rows and a column queue with all singleton
//    columns.
// 2. While the row queue is non-empty, its front row is popped and folded into
//    its variable's bounds (`ProcessRow()`). Only when the row queue is empty
//    is the front column of the column queue popped and processed
//    (`ProcessCol()`), which tries in order: fixed column, costed
//    ray/dominated fixing, tightening an inequality row to an equality for an
//    unbounded continuous costed column, zero-cost free/one-sided fixing, and
//    substitution (`TrySubstituteCol()`). The pass stops when both queues are
//    empty.
// 3. A row is pushed when it becomes a singleton row (its next-to-last live
//    term is eliminated, so `row_live_` drops to 1). A column is pushed when
//    it becomes a singleton column (a row containing it is removed), and after
//    `ProcessRow()` changes its bounds while it is a singleton column. Pushing
//    an index that is already queued is a no-op. When a removed row has
//    several live terms, their columns are pushed in increasing position
//    order. After a term removal leaves a kept row with `row_live_ >= 2`,
//    `MaybeRemoveTrivialRow()` removes it if both sides hold within
//    tolerance.
// 4. Removed terms are zeroed in place, so `(row, pos)` stays valid, and
//    removed rows are only marked. `Finalize()` then deletes the zeroed terms
//    of eliminated columns from the kept rows and deletes the removed rows,
//    preserving the relative order of the remaining terms and rows.
//
// Each column is eliminated at most once and each row is removed at most once.
// A row is pushed when its live-term count reaches 1 (at most once) and, when
// `preserve_singleton_row_tolerance_ > 0`, at most once more when its sole
// continuous variable's live-row count drops to 1; a column is pushed at most
// once on reaching a live count of 1 plus once per `ProcessRow()`. Hence there
// are at most `num_constraints + num_variables` row steps and
// `num_variables + num_constraints` column steps. Cached `RowActivity` entries
// are populated lazily in O(row len) and updated in O(1) on term removal or
// bound tightening; shared postsolve rows make zero-cost substitutions and all
// postsolve steps O(row len + k). Cached `RowIntegrality` entries (for integer
// substitutions) are populated lazily in O(row len), updated in O(1) on term
// removal, and recomputed in O(row len) only when the last live term of
// minimum coefficient magnitude is removed, i.e., at most once per distinct
// coefficient magnitude of the row.
class SingletonPresolver {
 public:
  SingletonPresolver(sat::MipModelProtoWrapper* model,
                     SingletonColumnsPostsolve* postsolve,
                     double max_objective_error, bool allow_rational_postsolve,
                     double preserve_singleton_row_tolerance)
      : model_(model),
        postsolve_(postsolve),
        max_objective_error_(max_objective_error),
        allow_rational_postsolve_(allow_rational_postsolve),
        preserve_singleton_row_tolerance_(preserve_singleton_row_tolerance),
        num_vars_(model->num_variables()),
        num_rows_(model->num_constraints()),
        col_count_(num_vars_, 0),
        sole_term_(num_vars_, Term{.row = -1, .pos = -1}),
        col_eliminated_(num_vars_, false),
        row_live_(num_rows_, 0),
        row_removed_(num_rows_, false),
        row_has_eliminated_term_(num_rows_, false),
        row_queue_(num_rows_),
        col_queue_(num_vars_),
        row_activity_(num_rows_),
        row_integrality_(num_rows_),
        saved_row_id_(num_rows_, -1) {}

  // Runs the pass to a fixed point and compacts `model`. On a closed status
  // (`kInfeasible` or `kInfeasibleOrUnbounded`), `model` is left in an
  // unspecified state.
  MipPresolveStatus Run();

  const SingletonPresolveStats& stats() const { return stats_; }

 private:
  // A term `(row, pos)` of a column in a row's linear expression.
  struct Term {
    int row;
    int pos;
  };

  struct RowActivity {
    TightSum min_finite;
    TightSum max_finite;
    int num_min_inf = 0;
    int num_max_inf = 0;

    void UpdateTerm(double coeff, double var_lb, double var_ub, bool add);
    void UpdateTermBounds(double coeff, double old_lb, double old_ub,
                          double new_lb, double new_ub);
    // Exact activity bound of the row without the term contributing
    // `coeff * value`, or std::nullopt if infinite.
    std::optional<TightSum> RestBound(bool is_max, double coeff,
                                      double value) const;
  };

  // Summary of the live terms of a row for `HasIntegralRatios()`, valid while
  // `num_unit > 0`.
  struct RowIntegrality {
    // Smallest live `|coeff|`, attained by `num_unit` live terms.
    double unit = 0.0;
    int num_unit = 0;
    // Live terms whose coefficient is not an exact integer multiple of `unit`.
    int num_non_multiple = 0;
    // Live terms with a non-integer variable.
    int num_non_integer = 0;
  };

  // Builds the column term lists and live counts, and fills both queues.
  void Init();
  // Sets `sole_term_[col]` to the unique live term of singleton column `col`.
  void SetSoleTerm(int col);
  // Decrements `col_count_[col]` after one of its live terms was removed,
  // pushing `col` if it becomes a singleton column.
  void DecrementColCount(int col);
  // Marks unenforced `row` removed and releases its live terms.
  void RemoveRow(int row);
  // Removes kept, unenforced `row` (`row_live_[row] >= 2`) if both sides are
  // implied by variable bounds within `ct.tolerance()`.
  void MaybeRemoveTrivialRow(int row);
  // Records `|coeff| / ratio_tol` (or `+inf` when `ratio_tol == 0`) into
  // `col_top_ratios_` for all live terms of `row`.
  void RecordRowTopRatios(int row, double ratio_tol);
  // Updates `col_top_ratios_` when `row`'s tolerance drops below
  // `row_ratio_tol_[row]`, halving the recorded denominator so each row scans
  // at most O(log(tol / min_double)) times while staying a sound upper bound.
  void RefreshRowTopRatios(int row);
  // Returns whether converting singleton row `row` (`coeff * var`) into exact
  // zero-tolerance bounds on continuous `var` could amplify a
  // `min(preserve_singleton_row_tolerance_, row_tol)` residual past another
  // live row's tolerance budget.
  bool HasAmplifyingOtherRow(int row, int var, double coeff,
                             double row_tol) const;
  // Folds singleton row `row` into the bounds of its variable, removing it if
  // both of its sides become redundant.
  SingletonStepOutcome ProcessRow(int row);
  // Tightens, fixes, or eliminates `col` if it is still a singleton column.
  SingletonStepOutcome ProcessCol(int col);
  // Eliminates singleton column `col` by fixing it to finite witness `b`. When
  // folding `b` into `objective_offset` or its row's bounds is not
  // representable in IEEE-754 double precision, still tightens the column's
  // bounds to `[b, b]` in place (which is exact with identity postsolve) so
  // later passes such as `PresolveTrivialConstraints()` and
  // `PresolveFixedVariables()` can exploit the fixed value.
  SingletonStepOutcome EliminateColAtWitness(int col, double b);
  // Substitutes singleton column `col` out of its row, returning true if the
  // substitution succeeded. Integer columns require `HasIntegralRatios()`.
  bool TrySubstituteCol(int col);
  // Returns whether every live term `(var_k, coeff_k)` of `row` has an integer
  // variable and an exact integer ratio `coeff_k / a`, and every finite bound
  // of `row` has an exact integer ratio to `a`, where `a` is the coefficient
  // at `pos`.
  bool HasIntegralRatios(int row, int pos);

  // Records the substitution of singleton column `col` out of its row (with
  // the row's current bounds, see `SingletonColumnsPostsolve::
  // AddSubstitution()`) and eliminates `col`, keeping it as a fixed zero-cost
  // placeholder that Postsolve() overwrites. The caller then updates or
  // removes the row.
  void EliminateSubstitutedCol(int col, double tolerance, bool target_upper);
  // Finishes saved postsolve rows, then deletes the zeroed terms of eliminated
  // columns and the removed rows.
  void Finalize();

  RowIntegrality ComputeRowIntegrality(int row) const;
  void RemoveTermFromRowIntegrality(int row, int var, double coeff) {
    RowIntegrality& info = row_integrality_[row];
    if (info.num_unit == 0) return;
    if (!model_->variables(var).is_integer()) --info.num_non_integer;
    if (std::abs(coeff) == info.unit) {
      // On reaching 0, `info` is recomputed by its next use.
      --info.num_unit;
    } else if (!IsExactIntegerRatio(coeff, info.unit)) {
      --info.num_non_multiple;
    }
  }
  const RowActivity& GetRowActivity(int row);
  void RemoveTermFromRowActivity(int row, double coeff, double var_lb,
                                 double var_ub) {
    if (row_activity_[row] != nullptr) {
      row_activity_[row]->UpdateTerm(coeff, var_lb, var_ub, /*add=*/false);
    }
  }
  void UpdateRowActivityTerm(int row, double coeff, double old_lb,
                             double old_ub, double new_lb, double new_ub) {
    if (row_activity_[row] != nullptr) {
      row_activity_[row]->UpdateTermBounds(coeff, old_lb, old_ub, new_lb,
                                           new_ub);
    }
  }
  void UpdateRowActivityForVar(int var, double old_lb, double old_ub,
                               double new_lb, double new_ub) {
    for (int i = col_start_[var]; i < col_start_[var + 1]; ++i) {
      const Term term = col_terms_[i];
      if (row_activity_[term.row] == nullptr) continue;
      DCHECK(!row_removed_[term.row]);
      const double coeff = model_->constraints(term.row).coeffs(term.pos);
      if (coeff == 0.0) continue;
      row_activity_[term.row]->UpdateTermBounds(coeff, old_lb, old_ub, new_lb,
                                                new_ub);
    }
  }

  sat::MipModelProtoWrapper* const model_;
  SingletonColumnsPostsolve* const postsolve_;
  const double max_objective_error_;
  const bool allow_rational_postsolve_;
  const double preserve_singleton_row_tolerance_;
  const int num_vars_;
  const int num_rows_;
  SingletonPresolveStats stats_;

  // `col_count_[col]` is the number of live terms of `col` (in enforced or
  // unenforced rows) plus 2 per occurrence of `col` in any `enforcement_vars`,
  // so it equals 1 iff `col` is a singleton column. It only decreases.
  std::vector<int> col_count_;
  // `col_terms_[col_start_[col] .. col_start_[col + 1])` are the terms of `col`
  // with a non-zero coefficient in the input model.
  std::vector<int> col_start_;
  std::vector<Term> col_terms_;
  // The unique live term of `col` while `col_count_[col] == 1`, and the term
  // zeroed by its elimination once `col_eliminated_[col]`.
  std::vector<Term> sole_term_;
  std::vector<bool> col_eliminated_;

  // Number of live terms of each row. It only decreases.
  std::vector<int> row_live_;
  std::vector<bool> row_removed_;
  // Whether a kept term of `row` was zeroed by a column elimination.
  std::vector<bool> row_has_eliminated_term_;

  IndexQueue row_queue_;
  IndexQueue col_queue_;

  std::vector<std::unique_ptr<RowActivity>> row_activity_;
  std::vector<RowIntegrality> row_integrality_;
  std::vector<int> saved_row_id_;

  // Top-2 largest `|coeff| / row_ratio_tol_[row]` ratios (or `+inf` when
  // `row_ratio_tol_[row] == 0`) across rows containing a variable. Populated in
  // `Init()` and refreshed whenever a kept row's tolerance drops below
  // `row_ratio_tol_[row]`, only when `preserve_singleton_row_tolerance_ > 0.0`.
  struct ColTopRatios {
    double max1 = 0.0;
    int row1 = -1;
    double max2 = 0.0;
  };
  std::vector<ColTopRatios> col_top_ratios_;
  // Tolerance denominator currently reflected in `col_top_ratios_` for each
  // row (always `<= ct.tolerance()`). Populated only when
  // `preserve_singleton_row_tolerance_ > 0.0`.
  std::vector<double> row_ratio_tol_;
};

void SingletonPresolver::RowActivity::UpdateTerm(const double coeff,
                                                 const double var_lb,
                                                 const double var_ub,
                                                 const bool add) {
  DCHECK_NE(coeff, 0.0);
  const double signed_coeff = add ? coeff : -coeff;
  const int delta = add ? 1 : -1;
  const auto update = [&](const double v, TightSum& sum, int& num_inf) {
    if (std::isfinite(v)) {
      sum.AddProd(signed_coeff, v);
    } else {
      num_inf += delta;
      DCHECK_GE(num_inf, 0);
    }
  };
  update(coeff > 0.0 ? var_lb : var_ub, min_finite, num_min_inf);
  update(coeff > 0.0 ? var_ub : var_lb, max_finite, num_max_inf);
}

void SingletonPresolver::RowActivity::UpdateTermBounds(const double coeff,
                                                       const double old_lb,
                                                       const double old_ub,
                                                       const double new_lb,
                                                       const double new_ub) {
  DCHECK_NE(coeff, 0.0);
  const auto replace = [&](const double old_v, const double new_v,
                           TightSum& sum, int& num_inf) {
    if (old_v == new_v) return;
    if (std::isfinite(old_v)) {
      sum.AddProd(-coeff, old_v);
    } else {
      --num_inf;
      DCHECK_GE(num_inf, 0);
    }
    if (std::isfinite(new_v)) {
      sum.AddProd(coeff, new_v);
    } else {
      ++num_inf;
    }
  };
  replace(coeff > 0.0 ? old_lb : old_ub, coeff > 0.0 ? new_lb : new_ub,
          min_finite, num_min_inf);
  replace(coeff > 0.0 ? old_ub : old_lb, coeff > 0.0 ? new_ub : new_lb,
          max_finite, num_max_inf);
}

std::optional<TightSum> SingletonPresolver::RowActivity::RestBound(
    const bool is_max, const double coeff, const double value) const {
  const bool own_is_inf = !std::isfinite(value);
  const int num_inf = is_max ? num_max_inf : num_min_inf;
  DCHECK_GE(num_inf, own_is_inf ? 1 : 0);
  if (num_inf > (own_is_inf ? 1 : 0)) return std::nullopt;
  TightSum rest = is_max ? max_finite : min_finite;
  if (!own_is_inf) rest.AddProd(-coeff, value);
  return rest;
}

const SingletonPresolver::RowActivity& SingletonPresolver::GetRowActivity(
    const int row) {
  std::unique_ptr<RowActivity>& activity = row_activity_[row];
  const auto compute_from_scratch = [&]() {
    RowActivity fresh;
    const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
    for (int k = 0; k < ct.vars().size(); ++k) {
      const double coeff = ct.coeffs(k);
      if (coeff == 0.0) continue;
      const sat::MipVariableProto& var = model_->variables(ct.vars(k));
      fresh.UpdateTerm(coeff, var.lower_bound(), var.upper_bound(),
                       /*add=*/true);
    }
    return fresh;
  };
  if (activity != nullptr) {
#ifndef NDEBUG
    if (model_->constraints(row).vars().size() <= 128) {
      const RowActivity fresh = compute_from_scratch();
      DCHECK_EQ(activity->num_min_inf, fresh.num_min_inf);
      DCHECK_EQ(activity->num_max_inf, fresh.num_max_inf);
      DCHECK(TightSum(activity->min_finite)
                 .AddProd(fresh.min_finite, /*negate=*/true) == 0.0);
      DCHECK(TightSum(activity->max_finite)
                 .AddProd(fresh.max_finite, /*negate=*/true) == 0.0);
    }
#endif
    return *activity;
  }
  activity = std::make_unique<RowActivity>(compute_from_scratch());
  return *activity;
}

void SingletonPresolver::Init() {
  if (preserve_singleton_row_tolerance_ > 0.0) {
    col_top_ratios_.resize(num_vars_);
    row_ratio_tol_.resize(num_rows_);
  }
  std::vector<int> num_col_terms(num_vars_, 0);
  for (int row = 0; row < num_rows_; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
    for (const int ev : ct.enforcement_vars()) {
      col_count_[ev] += 2;
    }
    const int num_terms = ct.vars().size();
    for (int pos = 0; pos < num_terms; ++pos) {
      const double coeff = ct.coeffs(pos);
      if (coeff == 0.0) continue;
      const int col = ct.vars(pos);
      ++col_count_[col];
      ++num_col_terms[col];
      ++row_live_[row];
    }
    if (preserve_singleton_row_tolerance_ > 0.0) {
      row_ratio_tol_[row] = ct.tolerance();
      RecordRowTopRatios(row, row_ratio_tol_[row]);
    }
  }
  col_start_.assign(num_vars_ + 1, 0);
  for (int col = 0; col < num_vars_; ++col) {
    col_start_[col + 1] = col_start_[col] + num_col_terms[col];
  }
  col_terms_.resize(col_start_[num_vars_]);
  std::vector<int> next = col_start_;
  for (int row = 0; row < num_rows_; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
    const int num_terms = ct.vars().size();
    for (int pos = 0; pos < num_terms; ++pos) {
      if (ct.coeffs(pos) == 0.0) continue;
      col_terms_[next[ct.vars(pos)]++] = Term{.row = row, .pos = pos};
    }
  }
  for (int row = 0; row < num_rows_; ++row) {
    if (row_live_[row] == 1 &&
        model_->constraints(row).enforcement_vars().empty()) {
      row_queue_.Push(row);
    }
  }
  for (int col = 0; col < num_vars_; ++col) {
    if (col_count_[col] == 1) {
      SetSoleTerm(col);
      col_queue_.Push(col);
    }
  }
}

void SingletonPresolver::SetSoleTerm(const int col) {
  DCHECK_EQ(col_count_[col], 1);
  int num_live = 0;
  for (int i = col_start_[col]; i < col_start_[col + 1]; ++i) {
    const Term term = col_terms_[i];
    if (row_removed_[term.row]) continue;
    if (model_->constraints(term.row).coeffs(term.pos) == 0.0) continue;
    sole_term_[col] = term;
    ++num_live;
  }
  CHECK_EQ(num_live, 1);
}

void SingletonPresolver::DecrementColCount(const int col) {
  DCHECK_GT(col_count_[col], 0);
  if (--col_count_[col] == 1) {
    SetSoleTerm(col);
    col_queue_.Push(col);
    if (preserve_singleton_row_tolerance_ > 0.0 &&
        !model_->variables(col).is_integer()) {
      const int sole_row = sole_term_[col].row;
      if (row_live_[sole_row] == 1 &&
          model_->constraints(sole_row).enforcement_vars().empty()) {
        row_queue_.Push(sole_row);
      }
    }
  }
}

void SingletonPresolver::RemoveRow(const int row) {
  DCHECK(!row_removed_[row]);
  const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
  DCHECK(ct.enforcement_vars().empty());
  row_removed_[row] = true;
  row_live_[row] = 0;
  row_activity_[row].reset();
  row_integrality_[row] = RowIntegrality();
  ++stats_.num_removed_rows;
  const int num_terms = ct.vars().size();
  for (int pos = 0; pos < num_terms; ++pos) {
    if (ct.coeffs(pos) != 0.0) DecrementColCount(ct.vars(pos));
  }
}

void SingletonPresolver::MaybeRemoveTrivialRow(const int row) {
  DCHECK(!row_removed_[row]);
  DCHECK_GE(row_live_[row], 2);
  const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
  DCHECK(ct.enforcement_vars().empty());
  const double row_lb = ct.lower_bound();
  const double row_ub = ct.upper_bound();
  const double tolerance = ct.tolerance();
  DCHECK(std::isfinite(tolerance));
  DCHECK_GE(tolerance, 0.0);
  const RowActivity& activity = GetRowActivity(row);
  if (row_lb != -kInfinity) {
    if (activity.num_min_inf > 0) return;
    TightSum min_with_tol = activity.min_finite;
    min_with_tol.Add(tolerance);
    if (min_with_tol < row_lb) return;
  }
  if (row_ub != kInfinity) {
    if (activity.num_max_inf > 0) return;
    TightSum max_with_tol = activity.max_finite;
    max_with_tol.Add(-tolerance);
    if (max_with_tol > row_ub) return;
  }
  RemoveRow(row);
}

void SingletonPresolver::RecordRowTopRatios(const int row,
                                            const double ratio_tol) {
  const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
  const int num_terms = ct.vars().size();
  for (int pos = 0; pos < num_terms; ++pos) {
    const double coeff = ct.coeffs(pos);
    if (coeff == 0.0) continue;
    const double ratio =
        ratio_tol > 0.0 ? std::abs(coeff) / ratio_tol : kInfinity;
    ColTopRatios& top = col_top_ratios_[ct.vars(pos)];
    if (top.row1 == row) {
      top.max1 = std::max(top.max1, ratio);
    } else if (ratio >= top.max1) {
      top.max2 = top.max1;
      top.max1 = ratio;
      top.row1 = row;
    } else if (ratio > top.max2) {
      top.max2 = ratio;
    }
  }
}

void SingletonPresolver::RefreshRowTopRatios(const int row) {
  if (preserve_singleton_row_tolerance_ == 0.0) return;
  const double row_tol = model_->constraints(row).tolerance();
  if (row_tol >= row_ratio_tol_[row]) return;
  // Halve the recorded denominator so repeated small deductions on a long row
  // trigger at most O(log(tol / min_double)) scans while keeping
  // `col_top_ratios_` a sound upper bound on `|coeff| / ct.tolerance()`.
  row_ratio_tol_[row] = 0.5 * row_tol;
  RecordRowTopRatios(row, row_ratio_tol_[row]);
}

bool SingletonPresolver::HasAmplifyingOtherRow(const int row, const int var,
                                               const double coeff,
                                               const double row_tol) const {
  if (preserve_singleton_row_tolerance_ == 0.0 || col_count_[var] <= 1) {
    return false;
  }
  const double eff_tol = std::min(preserve_singleton_row_tolerance_, row_tol);
  if (eff_tol == 0.0) return false;
  const ColTopRatios& top = col_top_ratios_[var];
  const double max_other_ratio = (top.row1 == row) ? top.max2 : top.max1;
  return max_other_ratio == kInfinity ||
         max_other_ratio * eff_tol > std::abs(coeff);
}

SingletonStepOutcome SingletonPresolver::ProcessRow(const int row) {
  // Rows are processed before columns, and processing a row only modifies that
  // row, so a queued row is still an unremoved singleton row.
  DCHECK(!row_removed_[row]);
  DCHECK_EQ(row_live_[row], 1);
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  DCHECK(constraint.enforcement_vars().empty());
  int pos = 0;
  while (constraint.coeffs(pos) == 0.0) ++pos;
  const int var = constraint.vars(pos);
  const double coeff = constraint.coeffs(pos);

  const sat::MipVariableProto& variable = model_->variables(var);
  const bool is_integer = variable.is_integer();
  const double old_var_lb = variable.lower_bound();
  const double old_var_ub = variable.upper_bound();
  SingletonDomain var_domain{.lb = old_var_lb, .ub = old_var_ub};
  bool lower_redundant = false;
  bool upper_redundant = false;
  const auto try_tighten = [&]() -> bool {
    const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
    const double row_lb = ct.lower_bound();
    const double row_ub = ct.upper_bound();
    if (row_lb > row_ub) return false;
    const double row_tol = ct.tolerance();
    const double int_inner_tol =
        is_integer ? preserve_singleton_row_tolerance_ : 0.0;
    var_domain = {.lb = old_var_lb, .ub = old_var_ub};
    lower_redundant = var_domain.Tighten(coeff, row_lb, row_tol, is_integer,
                                         RowSide::kLower, int_inner_tol);
    // Add `+ 0.0` to canonicalize `-0.0` to `+0.0`, matching the verified Rust
    // port (`singleton.rs`).
    upper_redundant =
        var_domain.Tighten(coeff, row_ub + 0.0, row_tol, is_integer,
                           RowSide::kUpper, int_inner_tol);
    if (var_domain.ub < var_domain.lb) return false;
    if (!(lower_redundant && upper_redundant) &&
        IsSingletonRowInfeasible(coeff, var_domain.lb, var_domain.ub, row_lb,
                                 row_ub)) {
      return false;
    }
    return true;
  };
  if (!try_tighten()) {
    const double eff_lb =
        is_integer ? (std::ceil(old_var_lb) + 0.0) : old_var_lb;
    const double eff_ub =
        is_integer ? (std::floor(old_var_ub) + 0.0) : old_var_ub;
    if (!TryRepairSingletonRow(model_, row, coeff, eff_lb, eff_ub,
                               is_integer) ||
        !try_tighten()) {
      return SingletonStepOutcome::kInfeasible;
    }
    RefreshRowTopRatios(row);
    ++stats_.num_feasibility_repairs;
  }
  if (!is_integer &&
      (var_domain.lb != old_var_lb || var_domain.ub != old_var_ub) &&
      HasAmplifyingOtherRow(row, var, coeff,
                            model_->constraints(row).tolerance())) {
    return SingletonStepOutcome::kContinue;
  }

  const bool bounds_changed =
      WriteRoundedVarBounds(var, var_domain.lb, var_domain.ub, model_, &stats_);
  if (lower_redundant && upper_redundant) RemoveRow(row);
  if (bounds_changed) {
    UpdateRowActivityForVar(var, old_var_lb, old_var_ub, var_domain.lb,
                            var_domain.ub);
  }
  if (bounds_changed && col_count_[var] == 1) col_queue_.Push(var);
  return SingletonStepOutcome::kContinue;
}

SingletonStepOutcome SingletonPresolver::EliminateColAtWitness(const int col,
                                                               const double b) {
  const auto [row, pos] = sole_term_[col];
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  DCHECK(constraint.enforcement_vars().empty());
  const double a = constraint.coeffs(pos);
  DCHECK_NE(a, 0.0);
  const double row_lb = constraint.lower_bound();
  const double row_ub = constraint.upper_bound();
  const bool lb_free = row_lb == -kInfinity;
  const bool ub_free = row_ub == kInfinity;
  const sat::MipVariableProto& var_proto = model_->variables(col);
  const double old_var_lb = var_proto.lower_bound();
  const double old_var_ub = var_proto.upper_bound();
  DCHECK_GE(b, old_var_lb);
  DCHECK_LE(b, old_var_ub);
  const double cost = var_proto.objective_coefficient();

  TightSum new_offset = model_->exact_objective_offset();
  bool offset_finite = true;
  if (cost != 0.0 && b != 0.0) {
    new_offset.AddProd(cost, b);
    const auto [lb, ub] = new_offset.TightBounds();
    offset_finite = std::isfinite(lb) && std::isfinite(ub);
  }
  const std::optional<double> new_lb =
      offset_finite ? ExactShiftedBound(row_lb, lb_free, a, b) : std::nullopt;
  const std::optional<double> new_ub =
      new_lb ? ExactShiftedBound(row_ub, ub_free, a, b) : std::nullopt;
  if (!new_ub.has_value()) {
    if (WriteRoundedVarBounds(col, b, b, model_, &stats_)) {
      UpdateRowActivityTerm(row, a, old_var_lb, old_var_ub, b, b);
    }
    return SingletonStepOutcome::kContinue;
  }
  const int num_live_terms = row_live_[row];
  // `ProcessCol()` already repaired or rejected `row_lb > row_ub` and any
  // 1-term row that is inner-infeasible on `[eff_lb, eff_ub]`. Shifting by
  // exact `a * b` therefore preserves `new_lb <= new_ub`, and every witness `b`
  // chosen by `ProcessCol()` satisfies the finite side(s) of a 1-term row
  // exactly.
  DCHECK_LE(*new_lb, *new_ub);
  if (num_live_terms == 1) {
    DCHECK_LE(*new_lb, 0.0);
    DCHECK_GE(*new_ub, 0.0);
  }
  if (cost != 0.0 && b != 0.0) {
    model_->set_exact_objective_offset(std::move(new_offset));
  }
  FixAndZeroCostVar(model_, col, b);
  DCHECK(!col_eliminated_[col]);
  col_eliminated_[col] = true;
  ++stats_.num_eliminated_cols;
  model_->mutable_constraints(row)->set_coeffs(pos, 0.0);
  if (saved_row_id_[row] != -1) {
    postsolve_->AddSavedRowTerm(saved_row_id_[row], col, a);
  }
  RemoveTermFromRowActivity(row, a, old_var_lb, old_var_ub);
  RemoveTermFromRowIntegrality(row, col, a);
  col_count_[col] = 0;
  --row_live_[row];
  row_has_eliminated_term_[row] = true;
  if (num_live_terms == 1 || (lb_free && ub_free)) {
    RemoveRow(row);
    return SingletonStepOutcome::kContinue;
  }
  UpdateRowBounds(model_, row, *new_lb, *new_ub);
  if (row_live_[row] == 1) {
    row_queue_.Push(row);
  } else {
    MaybeRemoveTrivialRow(row);
  }
  return SingletonStepOutcome::kContinue;
}

SingletonStepOutcome SingletonPresolver::ProcessCol(const int col) {
  // `col` may have lost its last live term since it was pushed.
  if (col_count_[col] != 1) return SingletonStepOutcome::kContinue;
  const auto [row, pos] = sole_term_[col];
  DCHECK(!row_removed_[row]);
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  if (!constraint.enforcement_vars().empty()) {
    return SingletonStepOutcome::kContinue;
  }
  DCHECK_EQ(constraint.vars(pos), col);
  const double a = constraint.coeffs(pos);
  DCHECK_NE(a, 0.0);
  double row_lb = constraint.lower_bound();
  double row_ub = constraint.upper_bound();
  if (row_lb > row_ub) {
    if (!std::isfinite(row_lb) || !std::isfinite(row_ub)) {
      return SingletonStepOutcome::kInfeasible;
    }
    const double mid = std::midpoint(row_ub, row_lb) + 0.0;
    if (!ExpandRowBoundsWithinTolerance(model_, row, mid, mid)) {
      return SingletonStepOutcome::kInfeasible;
    }
    RefreshRowTopRatios(row);
    ++stats_.num_feasibility_repairs;
    row_lb = mid;
    row_ub = mid;
  }
  bool lb_free = row_lb == -kInfinity;
  bool ub_free = row_ub == kInfinity;

  const sat::MipVariableProto& var_proto = model_->variables(col);
  const bool is_int = var_proto.is_integer();
  // Skip continuous variables with a non-trivial integrality distance
  // restriction (`maximum_distance_to_integer != 0.5`).
  if (!is_int && var_proto.maximum_distance_to_integer() != 0.5) {
    return SingletonStepOutcome::kContinue;
  }
  const double old_lb = var_proto.lower_bound();
  const double old_ub = var_proto.upper_bound();
  const double cost = var_proto.objective_coefficient();

  const double eff_lb = is_int ? (std::ceil(old_lb) + 0.0) : old_lb;
  const double eff_ub = is_int ? (std::floor(old_ub) + 0.0) : old_ub;
  if (eff_ub < eff_lb) return SingletonStepOutcome::kInfeasible;
  if (row_live_[row] == 1 &&
      IsSingletonRowInfeasible(a, eff_lb, eff_ub, row_lb, row_ub)) {
    if (!TryRepairSingletonRow(model_, row, a, eff_lb, eff_ub, is_int)) {
      return SingletonStepOutcome::kInfeasible;
    }
    RefreshRowTopRatios(row);
    ++stats_.num_feasibility_repairs;
    row_lb = model_->constraints(row).lower_bound();
    row_ub = model_->constraints(row).upper_bound();
    lb_free = row_lb == -kInfinity;
    ub_free = row_ub == kInfinity;
  }
  if (WriteRoundedVarBounds(col, eff_lb, eff_ub, model_, &stats_)) {
    UpdateRowActivityTerm(row, a, old_lb, old_ub, eff_lb, eff_ub);
  }

  std::optional<double> b;
  bool prefer_substitution = false;
  if (eff_lb == eff_ub) {
    b = eff_lb;
  } else if (cost != 0.0) {
    const bool improving_up = cost < 0.0;
    const bool hits_upper = improving_up == (a > 0.0);
    const double var_limit = improving_up ? eff_ub : eff_lb;
    const bool target_free = hits_upper ? ub_free : lb_free;
    if (!std::isfinite(var_limit)) {
      if (target_free) return SingletonStepOutcome::kInfeasibleOrUnbounded;
      const bool tightened = !is_int && row_lb < row_ub;
      if (tightened) {
        // Tighten the inequality row into an equality at the blocking bound
        // (`row_ub` if `hits_upper`, else `row_lb`) before trying substitution,
        // so unbounded continuous columns can use the tightened equality bound.
        // Revert if substitution fails: leaving an inequality tightened to an
        // equality without eliminating the singleton can block downstream dual
        // bound propagation (`ExactBoundPropagate()`) on the remaining terms.
        sat::EnforcedLinearConstraintProto* cm =
            model_->mutable_constraints(row);
        if (hits_upper) {
          cm->set_lower_bound(row_ub);
        } else {
          cm->set_upper_bound(row_lb);
        }
      }
      if (TrySubstituteCol(col)) {
        if (tightened) ++stats_.num_tightened_equalities;
      } else if (tightened) {
        UpdateRowBounds(model_, row, row_lb, row_ub);
      }
      return SingletonStepOutcome::kContinue;
    } else if (target_free) {
      b = var_limit;
    }
  } else if (lb_free && ub_free) {
    b = std::isfinite(eff_lb) ? eff_lb : (std::isfinite(eff_ub) ? eff_ub : 0.0);
  } else if (lb_free || ub_free) {
    // Pick the bound that maximizes slack on the single finite row side. When
    // that bound is strictly farther from zero than the opposite bound, try
    // substitution first so Postsolve() restores a tighter value near zero, and
    // fall back to fixing at `candidate` if substitution is rejected.
    const bool slack_is_lb = lb_free == (a > 0.0);
    const double candidate = slack_is_lb ? eff_lb : eff_ub;
    const double other = slack_is_lb ? eff_ub : eff_lb;
    if (std::isfinite(candidate)) {
      b = candidate;
      prefer_substitution = std::abs(candidate) > std::abs(other);
    }
  }
  if (!b.has_value() || prefer_substitution) {
    if (TrySubstituteCol(col) || !b.has_value()) {
      return SingletonStepOutcome::kContinue;
    }
  }
  return EliminateColAtWitness(col, *b);
}

SingletonPresolver::RowIntegrality SingletonPresolver::ComputeRowIntegrality(
    const int row) const {
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  RowIntegrality info;
  info.unit = kInfinity;
  for (const double coeff : constraint.coeffs()) {
    if (coeff != 0.0) info.unit = std::min(info.unit, std::abs(coeff));
  }
  for (int k = 0; k < constraint.vars().size(); ++k) {
    const double coeff = constraint.coeffs(k);
    if (coeff == 0.0) continue;
    if (!model_->variables(constraint.vars(k)).is_integer()) {
      ++info.num_non_integer;
    }
    if (std::abs(coeff) == info.unit) {
      ++info.num_unit;
    } else if (!IsExactIntegerRatio(coeff, info.unit)) {
      ++info.num_non_multiple;
    }
  }
  return info;
}

bool SingletonPresolver::HasIntegralRatios(const int row, const int pos) {
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  const double a = constraint.coeffs(pos);
  DCHECK_NE(a, 0.0);
  RowIntegrality& info = row_integrality_[row];
  if (info.num_unit == 0) info = ComputeRowIntegrality(row);
#ifndef NDEBUG
  if (constraint.vars().size() <= 128) {
    const RowIntegrality fresh = ComputeRowIntegrality(row);
    DCHECK_EQ(info.unit, fresh.unit);
    DCHECK_EQ(info.num_unit, fresh.num_unit);
    DCHECK_EQ(info.num_non_multiple, fresh.num_non_multiple);
    DCHECK_EQ(info.num_non_integer, fresh.num_non_integer);
  }
#endif
  // Every ratio `coeff_k / a` is a non-zero integer iff `|a|` is the smallest
  // live `|coeff_k|` and every live `coeff_k` is an integer multiple of it.
  if (info.num_non_integer > 0 || info.num_non_multiple > 0 ||
      std::abs(a) != info.unit) {
    return false;
  }
  for (const double rhs :
       {constraint.lower_bound(), constraint.upper_bound()}) {
    if (std::isfinite(rhs) && !IsExactIntegerRatio(rhs, a)) return false;
  }
  return true;
}

bool SingletonPresolver::TrySubstituteCol(const int col) {
  DCHECK_EQ(col_count_[col], 1);
  const auto [row, pos] = sole_term_[col];
  if (row_live_[row] < 2) return false;
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  DCHECK(constraint.enforcement_vars().empty());
  const double a = constraint.coeffs(pos);
  const double row_lb = constraint.lower_bound();
  const double row_ub = constraint.upper_bound();
  const double tolerance = constraint.tolerance();
  if (!(row_lb <= row_ub)) return false;
  const sat::MipVariableProto& var_proto = model_->variables(col);
  const bool is_int = var_proto.is_integer();
  const double col_lb = var_proto.lower_bound();
  const double col_ub = var_proto.upper_bound();
  const double cost = var_proto.objective_coefficient();
  DCHECK_LT(col_lb, col_ub);

  // A zero-cost column unbounded in the direction that adds slack to the only
  // finite side of its row can satisfy that side exactly, so the row is dropped
  // without any tolerance or integrality condition. Postsolve() sets `col` to
  // the value closest to the side's boundary that satisfies it exactly (an
  // exact `ceil` / `floor` for an integer column), clamped to `[col_lb,
  // col_ub]`. This value lies between `col`'s other bound and
  // `(rhs - rest_bound) / a`, where `rest_bound` is the activity bound of the
  // rest of the row requiring the most slack from `col`. Both must be finite,
  // and at most 2^53 in magnitude for an integer column (so that its values
  // are exact) or below `DBL_MAX / 2` otherwise, with `|a| * max_abs < DBL_MAX`
  // so that `|a * other_col_bound| < DBL_MAX` and any overflow of `target_term`
  // in Postsolve() is guaranteed to lie on the already-satisfied side.
  if (cost == 0.0 && (row_lb == -kInfinity) != (row_ub == kInfinity)) {
    const bool target_upper = row_lb == -kInfinity;
    const bool slack_increases_col = target_upper != (a > 0.0);
    const double slack_col_bound = slack_increases_col ? col_ub : col_lb;
    const double other_col_bound = slack_increases_col ? col_lb : col_ub;
    if (std::isinf(slack_col_bound) &&
        (allow_rational_postsolve_ || std::isfinite(other_col_bound))) {
      bool can_drop = allow_rational_postsolve_;
      if (!can_drop) {
        const std::optional<TightSum> rest_bound =
            GetRowActivity(row).RestBound(
                /*is_max=*/target_upper, a,
                (a > 0.0) == target_upper ? col_ub : col_lb);
        if (rest_bound.has_value()) {
          TightSum extreme_term = *rest_bound;
          extreme_term.Negate().Add(target_upper ? row_ub : row_lb);
          const double max_abs =
              std::max(std::abs(other_col_bound),
                       MaxAbsScaledTightSum(extreme_term, std::abs(a)));
          can_drop =
              max_abs <= (is_int ? kMaxExactInteger
                                 : 0.5 * std::numeric_limits<double>::max()) &&
              ExactProdUb(std::abs(a), max_abs) <
                  std::numeric_limits<double>::max();
        }
      }
      if (can_drop) {
        EliminateSubstitutedCol(col, /*tolerance=*/0.0, target_upper);
        RemoveRow(row);
        return true;
      }
    }
  }

  // An integer column is only substituted when `HasIntegralRatios()` makes the
  // relaxed row exact (see below), so it needs no tolerance. Continuous
  // columns need a positive row tolerance for the 4-ulp double postsolve
  // margin unless `allow_rational_postsolve_` is set.
  if (is_int ? !HasIntegralRatios(row, pos)
             : (!allow_rational_postsolve_ && tolerance <= 0.0)) {
    return false;
  }

  const bool improving_up = cost < 0.0;
  const bool target_upper =
      cost == 0.0 ? row_lb == -kInfinity : improving_up == (a > 0.0);
  const double target_rhs = target_upper ? row_ub : row_lb;
  if (!std::isfinite(target_rhs)) return false;
  // Continuous costed substitutions with double postsolve always have
  // `margin > 0` and so strictly increase the objective rounding error;
  // integer or rational-postsolve ones have `margin == 0` and can add 0 error
  // when the exact postsolve value always lies in `[col_lb, col_ub]` and cost
  // transfer is exact.
  if (cost != 0.0 &&
      !((is_int || allow_rational_postsolve_)
            ? model_->objective_max_rounding_error() <= max_objective_error_
            : model_->objective_max_rounding_error() < max_objective_error_)) {
    return false;
  }

  const RowActivity& activity = GetRowActivity(row);
  const std::optional<TightSum> rest_min =
      activity.RestBound(/*is_max=*/false, a, a > 0.0 ? col_lb : col_ub);
  const std::optional<TightSum> rest_max =
      activity.RestBound(/*is_max=*/true, a, a > 0.0 ? col_ub : col_lb);

  // For a costed column in an inequality row, require the target side to block
  // `col` before its own improving bound `col_limit`, then drop `col_limit`
  // when relaxing the row. In an equality row, the row itself pins
  // `a * col = target_rhs - rest`, so relaxing it by both column bounds is the
  // exact projection: Postsolve() restores `col` within `[col_lb, col_ub]`
  // with the row tight within its tolerance, and the transferred cost is exact
  // up to the same charged error.
  const bool improving_bound_unclamped =
      cost != 0.0 &&
      IsColBoundUnclamped(a, improving_up ? col_ub : col_lb, target_upper,
                          target_rhs, target_upper ? rest_min : rest_max);
  double term_col_lb = col_lb;
  double term_col_ub = col_ub;
  if (cost != 0.0 && row_lb != row_ub) {
    if (!improving_bound_unclamped) return false;
    (improving_up ? term_col_ub : term_col_lb) =
        improving_up ? kInfinity : -kInfinity;
  }

  // Bound `|col|` over the outer-feasible box to size the 4-ulp postsolve
  // margin of a continuous column, keep the values of an integer column exact,
  // and guard against overflow in Postsolve(). Postsolve() always targets
  // `target_rhs` (and for a costed column in an inequality row, the blocking
  // check above keeps the column off its improving bound), so both sides use
  // `target_rhs`. Skipped when `allow_rational_postsolve_` is set, since exact
  // rational/integer postsolve has zero rounding error and never overflows.
  double margin = 0.0;
  if (!allow_rational_postsolve_) {
    const auto side_term_bound = [&](const bool is_upper, const double rhs,
                                     const std::optional<TightSum>& rest) {
      if (!std::isfinite(rhs) || !rest.has_value()) {
        return is_upper ? kInfinity : -kInfinity;
      }
      TightSum term = *rest;
      term.Negate().Add(rhs).Add(is_upper ? tolerance : -tolerance);
      return is_upper ? term.TightUpperBound() : term.TightLowerBound();
    };
    const auto [implied_lb, implied_ub] = RelaxedDivInterval(
        side_term_bound(/*is_upper=*/false, target_rhs, rest_max),
        side_term_bound(/*is_upper=*/true, target_rhs, rest_min), a);
    const double max_abs = std::max(std::abs(std::max(col_lb, implied_lb)),
                                    std::abs(std::min(col_ub, implied_ub)));
    if (!(max_abs < 0.5 * std::numeric_limits<double>::max()) ||
        !(ExactProdUb(std::abs(a), max_abs) <
          std::numeric_limits<double>::max())) {
      return false;
    }
    // Postsolve() restores an integer column exactly, so it needs no margin.
    if (is_int) {
      if (!(max_abs <= kMaxExactInteger)) return false;
    } else {
      const double ulp = FastStepUp(max_abs) - max_abs;
      margin = ExactProdUb(std::abs(a), 4.0 * ulp);
      if (!std::isfinite(margin)) return false;
    }
  }

  // Relax both row sides outward and charge `margin` plus rounding error to the
  // row tolerance.
  //
  // For an integer column, `HasIntegralRatios()` makes this relaxation the
  // exact projection onto integer points: dividing the row by `a` gives
  // `row_lb / a <= col + r <= row_ub / a` (or reversed if `a < 0`) with integer
  // `r = rest / a` and integer finite bounds, so some integer `col` in
  // `[col_lb, col_ub]` satisfies it iff `r` satisfies the interval sum.
  TightSum slack;
  slack.Add(tolerance).Add(-margin);
  if (slack < 0.0) return false;
  double new_tolerance = slack.TightLowerBound();
  const auto relax_side = [&](const bool is_upper, const double rhs,
                              const double col_bound, double* out) {
    *out = is_upper ? kInfinity : -kInfinity;
    if (!std::isfinite(rhs) || !std::isfinite(col_bound)) return true;
    TightSum exact;
    exact.Add(rhs).AddProd(-a, col_bound);
    const double bound =
        is_upper ? exact.TightUpperBound() : exact.TightLowerBound();
    if (!std::isfinite(bound)) return false;
    TightSum side_slack = slack;
    if (!is_upper) exact.Negate();
    side_slack.Add(is_upper ? -bound : bound).Add(exact);
    if (side_slack < 0.0) return false;
    new_tolerance = std::min(new_tolerance, side_slack.TightLowerBound());
    *out = bound;
    return true;
  };
  double new_lb;
  double new_ub;
  if (!relax_side(/*is_upper=*/false, row_lb,
                  a > 0.0 ? term_col_ub : term_col_lb, &new_lb) ||
      !relax_side(/*is_upper=*/true, row_ub,
                  a > 0.0 ? term_col_lb : term_col_ub, &new_ub)) {
    return false;
  }
  CHECK_GE(new_tolerance, 0.0);

  // For a costed column, transfer its cost to the remaining terms and offset,
  // charging both the postsolve residual error and any cost-transfer rounding
  // error to `objective_max_rounding_error`.
  const bool row_deleted = (new_lb == -kInfinity && new_ub == kInfinity);
  // When the exact root `r = (target_rhs - rest) / a` always lies in
  // `[col_lb, col_ub]` for every assignment within variable bounds, `col` is
  // implied free (so the relaxed row is redundant and will be removed by
  // MaybeRemoveTrivialRow()).
  const bool non_improving_bound_unclamped =
      cost != 0.0 &&
      IsColBoundUnclamped(a, improving_up ? col_lb : col_ub, !target_upper,
                          target_rhs, !target_upper ? rest_min : rest_max);
  const bool root_in_col_domain =
      improving_bound_unclamped && non_improving_bound_unclamped;
  // Allow substituting a costed singleton out of a strictly ranged row when
  // doing so eliminates one of its two finite bounds (turning it into a
  // one-sided inequality).
  const bool ranged_row_became_one_sided =
      std::isfinite(row_lb) && std::isfinite(row_ub) && row_lb < row_ub &&
      (new_lb == -kInfinity || new_ub == kInfinity);
  // Skip substituting a costed singleton column when its row is kept with >= 2
  // remaining terms (unless a ranged row becomes one-sided): unlike free or
  // implied-free columns (which delete the row) or 2-term rows (which fold into
  // a variable bound), this does not simplify the constraint while splashing
  // the column's cost onto all remaining variables and bloating CP-SAT's
  // objective.
  if (cost != 0.0 && !row_deleted && !root_in_col_domain &&
      !ranged_row_became_one_sided && row_live_[row] >= 3) {
    return false;
  }
  const int num_terms = constraint.vars().size();
  std::vector<double> new_costs;
  TightSum new_offset = model_->exact_objective_offset();
  double new_obj_err = model_->objective_max_rounding_error();
  if (cost != 0.0) {
    const double abs_a = std::abs(a);
    const double multiplier = cost / a;
    if (!std::isfinite(multiplier)) return false;
    // For integer columns with `tolerance < |a|`, `HasIntegralRatios()` ensures
    // `rest` is an exact integer multiple of `a` for every integer presolved
    // solution, so the relaxed row holds with zero violation and the exact root
    // `r = (target_rhs - rest) / a` always lies in `[col_lb, col_ub]` (with
    // `margin == 0.0`), giving zero postsolve residual error.
    //
    // Otherwise, when `improving_bound_unclamped` holds, Postsolve() can only
    // clamp `col` at its non-improving bound, which strictly moves `col` in the
    // improving direction (`orig_obj(postsolve(y)) <= presolved_obj(y)` up to
    // the `2 * margin` double-rounding error). So no `tolerance` clamping
    // charge is needed; we only charge `tolerance` when clamping on the
    // improving bound is possible (which can only happen on equality rows).
    if (tolerance > 0.0 && !(is_int && tolerance < abs_a)) {
      const double abs_mult_ub = ExactQuotientUb(std::abs(cost), abs_a);
      if (!std::isfinite(abs_mult_ub)) return false;
      const double residual_part =
          improving_bound_unclamped ? margin : tolerance;
      if (residual_part > 0.0 || margin > 0.0) {
        TightSum obj_err;
        obj_err.Add(new_obj_err)
            .AddProd(abs_mult_ub, residual_part)
            .AddProd(abs_mult_ub, margin);
        new_obj_err = obj_err.TightUpperBound();
        if (!std::isfinite(new_obj_err) || new_obj_err > max_objective_error_) {
          return false;
        }
      }
    }
    new_costs.reserve(row_live_[row] - 1);
    for (int k = 0; k < num_terms; ++k) {
      const double coeff = constraint.coeffs(k);
      if (k == pos || coeff == 0.0) continue;
      const sat::MipVariableProto& other =
          model_->variables(constraint.vars(k));
      const std::optional<std::pair<double, TightSum>> shifted =
          ApproxShiftedCost(a, cost, multiplier, other.objective_coefficient(),
                            coeff, /*add=*/false);
      if (!shifted.has_value()) return false;
      new_costs.push_back(shifted->first);
      if (!(shifted->second == 0.0)) {
        const double v_lb = other.lower_bound();
        const double v_ub = other.upper_bound();
        if (!std::isfinite(v_lb) || !std::isfinite(v_ub)) return false;
        const double coeff_err = MaxAbsScaledTightSum(shifted->second, abs_a);
        if (!std::isfinite(coeff_err)) return false;
        const double max_var = std::max(std::abs(v_lb), std::abs(v_ub));
        if (max_var > 0.0) {
          TightSum obj_err;
          obj_err.Add(new_obj_err).AddProd(coeff_err, max_var);
          new_obj_err = obj_err.TightUpperBound();
          if (!std::isfinite(new_obj_err) ||
              new_obj_err > max_objective_error_) {
            return false;
          }
        }
      }
    }
    if (target_rhs != 0.0) {
      if (TightSum().AddProd(a, multiplier).Add(-cost) == 0.0) {
        new_offset.AddProd(multiplier, target_rhs);
      } else {
        const std::optional<std::pair<double, TightSum>> shifted_offset =
            ApproxShiftedCost(a, cost, multiplier, /*base=*/0.0, target_rhs,
                              /*add=*/true);
        if (!shifted_offset.has_value()) return false;
        new_offset.Add(shifted_offset->first);
        if (!(shifted_offset->second == 0.0)) {
          const double offset_err =
              MaxAbsScaledTightSum(shifted_offset->second, abs_a);
          if (!std::isfinite(offset_err)) return false;
          TightSum obj_err;
          obj_err.Add(new_obj_err).Add(offset_err);
          new_obj_err = obj_err.TightUpperBound();
          if (!std::isfinite(new_obj_err) ||
              new_obj_err > max_objective_error_) {
            return false;
          }
        }
      }
      const auto [offset_lb, offset_ub] = new_offset.TightBounds();
      if (!std::isfinite(offset_lb) || !std::isfinite(offset_ub)) return false;
    }
  }

  if (cost != 0.0) {
    int idx = 0;
    for (int k = 0; k < num_terms; ++k) {
      if (k == pos || constraint.coeffs(k) == 0.0) continue;
      sat::MipVariableProto* other =
          model_->mutable_variables(constraint.vars(k));
      if (new_costs[idx] == 0.0) {
        other->clear_objective_coefficient();
      } else {
        other->set_objective_coefficient(new_costs[idx]);
      }
      ++idx;
    }
    CHECK_EQ(idx, new_costs.size());
    if (target_rhs != 0.0) {
      model_->set_exact_objective_offset(std::move(new_offset));
    }
    if (new_obj_err != model_->objective_max_rounding_error()) {
      model_->set_objective_max_rounding_error(new_obj_err);
    }
  }
  EliminateSubstitutedCol(col, tolerance, target_upper);
  if (row_deleted) {
    RemoveRow(row);
    return true;
  }
  UpdateRowBounds(model_, row, new_lb, new_ub);
  SetRowTolerance(model_, row, new_tolerance);
  if (row_live_[row] == 1) {
    row_queue_.Push(row);
  } else {
    MaybeRemoveTrivialRow(row);
  }
  if (!row_removed_[row]) RefreshRowTopRatios(row);
  return true;
}

void SingletonPresolver::EliminateSubstitutedCol(const int col,
                                                 const double tolerance,
                                                 const bool target_upper) {
  const auto [row, pos] = sole_term_[col];
  const sat::EnforcedLinearConstraintProto& constraint =
      model_->constraints(row);
  const double a = constraint.coeffs(pos);
  const sat::MipVariableProto& var_proto = model_->variables(col);
  const double col_lb = var_proto.lower_bound();
  const double col_ub = var_proto.upper_bound();
  int& saved_row = saved_row_id_[row];
  if (saved_row == -1) saved_row = postsolve_->AddSavedRow();
  postsolve_->AddSubstitution(
      col, a, constraint.lower_bound(), constraint.upper_bound(), tolerance,
      col_lb, col_ub, var_proto.is_integer(), target_upper, saved_row);

  // Keep `col` as a fixed zero-cost placeholder; Postsolve() overwrites it.
  const double placeholder =
      col_lb > 0.0 ? col_lb : (col_ub < 0.0 ? col_ub : 0.0);
  FixAndZeroCostVar(model_, col, placeholder);
  DCHECK(!col_eliminated_[col]);
  col_eliminated_[col] = true;
  ++stats_.num_eliminated_cols;
  ++stats_.num_substituted_cols;
  model_->mutable_constraints(row)->set_coeffs(pos, 0.0);
  RemoveTermFromRowActivity(row, a, col_lb, col_ub);
  RemoveTermFromRowIntegrality(row, col, a);
  col_count_[col] = 0;
  --row_live_[row];
  row_has_eliminated_term_[row] = true;
}

void SingletonPresolver::Finalize() {
  std::vector<int> rows_to_remove;
  for (int row = 0; row < num_rows_; ++row) {
    // Append remaining non-zero terms of substituted rows before deleting rows
    // or compacting zeroed entries.
    if (saved_row_id_[row] != -1) {
      const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
      for (int pos = 0; pos < ct.vars().size(); ++pos) {
        if (ct.coeffs(pos) != 0.0) {
          postsolve_->AddSavedRowTerm(saved_row_id_[row], ct.vars(pos),
                                      ct.coeffs(pos));
        }
      }
    }
    if (row_removed_[row]) {
      rows_to_remove.push_back(row);
      continue;
    }
    if (!row_has_eliminated_term_[row]) continue;
    sat::EnforcedLinearConstraintProto* ct = model_->mutable_constraints(row);
    const int num_terms = ct->vars().size();
    int new_num_terms = 0;
    for (int pos = 0; pos < num_terms; ++pos) {
      const int col = ct->vars(pos);
      const bool eliminated_here = col_eliminated_[col] &&
                                   sole_term_[col].row == row &&
                                   sole_term_[col].pos == pos;
      if (eliminated_here) {
        DCHECK_EQ(ct->coeffs(pos), 0.0);
        continue;
      }
      ct->set_vars(new_num_terms, col);
      ct->set_coeffs(new_num_terms, ct->coeffs(pos));
      ++new_num_terms;
    }
    sat::ResizeConstraintTerms(new_num_terms, ct);
  }
  model_->RemoveConstraints(rows_to_remove);
}

MipPresolveStatus SingletonPresolver::Run() {
  Init();
  while (true) {
    SingletonStepOutcome outcome;
    if (!row_queue_.empty()) {
      outcome = ProcessRow(row_queue_.Pop());
    } else if (!col_queue_.empty()) {
      outcome = ProcessCol(col_queue_.Pop());
    } else {
      break;
    }
    switch (outcome) {
      case SingletonStepOutcome::kContinue:
        break;
      case SingletonStepOutcome::kInfeasible:
        return MipPresolveStatus::kInfeasible;
      case SingletonStepOutcome::kInfeasibleOrUnbounded:
        return MipPresolveStatus::kInfeasibleOrUnbounded;
    }
  }
  // Each column is eliminated and each row removed at most once, and the
  // queue sizes bound the number of steps (see the class comment).
  CHECK_LE(stats_.num_eliminated_cols + stats_.num_removed_rows,
           int64_t{num_vars_} + num_rows_);
  DCHECK_LE(row_queue_.items.size(), preserve_singleton_row_tolerance_ > 0.0
                                         ? int64_t{num_rows_} + num_vars_
                                         : int64_t{num_rows_});
  DCHECK_LE(col_queue_.items.size(), int64_t{num_vars_} + num_rows_);
  Finalize();
  return (stats_.num_tightened_bounds > 0 || stats_.num_removed_rows > 0 ||
          stats_.num_eliminated_cols > 0 ||
          stats_.num_tightened_equalities > 0 ||
          stats_.num_feasibility_repairs > 0)
             ? MipPresolveStatus::kReduced
             : MipPresolveStatus::kUnchanged;
}

}  // namespace

int SingletonColumnsPostsolve::AddSavedRow() {
  const int id = saved_rows_.size();
  saved_rows_.emplace_back();
  return id;
}

void SingletonColumnsPostsolve::AddSavedRowTerm(const int saved_row,
                                                const int var,
                                                const double coeff) {
  CHECK_GE(saved_row, 0);
  CHECK_LT(saved_row, saved_rows_.size());
  CHECK_GE(var, 0);
  CHECK_LT(var, num_variables_);
  CHECK_NE(coeff, 0.0);
  saved_rows_[saved_row].vars.push_back(var);
  saved_rows_[saved_row].coeffs.push_back(coeff);
}

void SingletonColumnsPostsolve::AddSubstitution(
    const int col, const double coeff, const double row_lb, const double row_ub,
    const double tolerance, const double col_lb, const double col_ub,
    const bool is_integer, const bool target_upper, const int saved_row) {
  CHECK_GE(col, 0);
  CHECK_LT(col, num_variables_);
  CHECK_NE(coeff, 0.0);
  CHECK(std::isfinite(target_upper ? row_ub : row_lb));
  CHECK_LE(row_lb, row_ub);
  CHECK_LT(col_lb, col_ub);
  if (is_integer) {
    CHECK_EQ(col_lb, std::ceil(col_lb));
    CHECK_EQ(col_ub, std::floor(col_ub));
  }
  CHECK_GE(saved_row, 0);
  CHECK_LT(saved_row, saved_rows_.size());
  const int removed_index = saved_rows_[saved_row].vars.size();
  saved_rows_[saved_row].vars.push_back(col);
  saved_rows_[saved_row].coeffs.push_back(coeff);
  substitutions_.push_back({.col = col,
                            .coeff = coeff,
                            .row_lb = row_lb,
                            .row_ub = row_ub,
                            .tolerance = tolerance,
                            .col_lb = col_lb,
                            .col_ub = col_ub,
                            .is_integer = is_integer,
                            .target_upper = target_upper,
                            .saved_row = saved_row,
                            .removed_index = removed_index});
}

void SingletonColumnsPostsolve::Postsolve(absl::Span<double> solution) const {
  if (substitutions_.empty()) return;
  CHECK_EQ(solution.size(), num_variables_);
  std::vector<TightSum> row_sums(saved_rows_.size());
  std::vector<int> row_cursor;
  row_cursor.reserve(saved_rows_.size());
  for (const SavedRow& row : saved_rows_) {
    row_cursor.push_back(row.vars.size());
  }
  constexpr int kMaxSteps = 64;
  constexpr double kMaxFinite = std::numeric_limits<double>::max();
  for (int i = static_cast<int>(substitutions_.size()) - 1; i >= 0; --i) {
    const Substitution& s = substitutions_[i];
    const SavedRow& row = saved_rows_[s.saved_row];
    TightSum& rest = row_sums[s.saved_row];
    int& cursor = row_cursor[s.saved_row];
    CHECK_GT(cursor, s.removed_index);
    while (cursor > s.removed_index + 1) {
      --cursor;
      const double value = solution[row.vars[cursor]];
      CHECK(std::isfinite(value));
      rest.AddProd(row.coeffs[cursor], value);
    }
    const double finite_lb = std::max(s.col_lb, -kMaxFinite);
    const double finite_ub = std::min(s.col_ub, kMaxFinite);
    if (s.is_integer) {
      solution[s.col] = ExactIntegerSideValue(
          rest, s.coeff, s.target_upper ? s.row_ub : s.row_lb,
          s.target_upper ? RowSide::kUpper : RowSide::kLower, finite_lb,
          finite_ub);
      continue;
    }
    TightSum target_term = rest;
    target_term.Negate().Add(s.target_upper ? s.row_ub : s.row_lb);
    if (s.tolerance == 0.0) {
      // Zero-tolerance continuous substitutions come from one-sided rows
      // dropped for a slack-unbounded column or from `allow_rational_postsolve`
      // substitutions on zero-tolerance rows. Compute the outward-rounded
      // quotient on the feasible side directly so even subnormal `target_term`
      // values satisfy a one-sided row exactly in one step.
      const double tb = s.target_upper ? target_term.TightLowerBound()
                                       : target_term.TightUpperBound();
      const auto [q_lb, q_ub] = QuotientBounds(tb, s.coeff);
      const double q = (s.target_upper == (s.coeff > 0.0)) ? q_lb : q_ub;
      solution[s.col] = std::clamp(q, finite_lb, finite_ub);
      continue;
    }
    double value =
        std::clamp(QuotientBounds(target_term.TightLowerBound(), s.coeff).first,
                   finite_lb, finite_ub);
    for (int step = 0; step < kMaxSteps; ++step) {
      TightSum activity = rest;
      activity.AddProd(s.coeff, value);
      const auto violates = [&](const bool is_upper) {
        const double rhs = is_upper ? s.row_ub : s.row_lb;
        if (rhs == (is_upper ? kInfinity : -kInfinity)) return false;
        TightSum diff = activity;
        diff.Add(is_upper ? -s.tolerance : s.tolerance).Add(-rhs);
        return is_upper ? diff > 0.0 : diff < 0.0;
      };
      const bool too_low = violates(/*is_upper=*/false);
      const bool too_high = violates(/*is_upper=*/true);
      if (too_low == too_high) break;
      const double next = (too_low == (s.coeff > 0.0)) ? FastStepUp(value)
                                                       : FastStepDown(value);
      if (next < finite_lb || next > finite_ub) break;
      value = next;
    }
    solution[s.col] = value;
  }
}

MipPresolveStatus PresolveSingletons(
    sat::MipModelProtoWrapper* model, SolverLogger* logger,
    SingletonColumnsPostsolve* absl_nonnull postsolve,
    const double max_objective_error, const bool allow_rational_postsolve,
    const double preserve_singleton_row_tolerance) {
  CHECK(std::isfinite(model->objective_max_rounding_error()));
  CHECK_GE(model->objective_max_rounding_error(), 0.0);
  CHECK(std::isfinite(max_objective_error));
  CHECK(std::isfinite(preserve_singleton_row_tolerance));
  CHECK_GE(preserve_singleton_row_tolerance, 0.0);
  *postsolve = SingletonColumnsPostsolve(model->num_variables());
  SingletonPresolver presolver(model, postsolve, max_objective_error,
                               allow_rational_postsolve,
                               preserve_singleton_row_tolerance);
  const MipPresolveStatus status = presolver.Run();
  if (StatusIsClosed(status)) return status;

  const SingletonPresolveStats& stats = presolver.stats();
  if (logger != nullptr && status == MipPresolveStatus::kReduced) {
    SOLVER_LOG(
        logger, "[SingletonPresolve] Tightened ",
        FormatCounter(stats.num_tightened_bounds), " bounds, eliminated ",
        FormatCounter(stats.num_eliminated_cols), " singleton columns (",
        FormatCounter(stats.num_substituted_cols), " substituted), tightened ",
        FormatCounter(stats.num_tightened_equalities),
        " rows to equalities, and removed ",
        FormatCounter(stats.num_removed_rows), " rows",
        stats.num_feasibility_repairs > 0
            ? absl::StrCat(" (", FormatCounter(stats.num_feasibility_repairs),
                           " feasibility repairs)")
            : "",
        ".");
  }
  return status;
}

}  // namespace operations_research
