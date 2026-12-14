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

#include "ortools/linear_solver/proto_solver/preprocessor.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/lp_utils.h"
#include "ortools/lp_data/sparse.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/exact_bound_propagator.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/fp_roundtrip_conv.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/logging.h"
#include "ortools/util/return_macros.h"
#include "ortools/util/stats.h"
#include "ortools/util/time_limit.h"

using ::operations_research::glop::ColIndex;
using ::operations_research::glop::ColToRowIndex;
using ::operations_research::glop::Fractional;
using ::operations_research::glop::kInfinity;
using ::operations_research::glop::LinearProgram;
using ::operations_research::glop::RowIndex;
using ::operations_research::glop::SparseColumn;
using ::operations_research::glop::SparseMatrix;

namespace operations_research {

// Helper function to check the bounds of the SetVariableBounds() and
// SetConstraintBounds() functions.
inline bool AreBoundsValid(Fractional lower_bound, Fractional upper_bound) {
  if (std::isnan(lower_bound)) return false;
  if (std::isnan(upper_bound)) return false;
  if (lower_bound == kInfinity && upper_bound == kInfinity) return false;
  if (lower_bound == -kInfinity && upper_bound == -kInfinity) return false;
  if (lower_bound > upper_bound) return false;
  return true;
}

// --------------------------------------------------------
// MakeBoundsInteger
// --------------------------------------------------------

bool MakeBoundsInteger(double variable_tolerance, double constraint_tolerance,
                       sat::MPModelProtoWrapper* model, SolverLogger* logger) {
  CHECK(model != nullptr);
  CHECK(std::isfinite(variable_tolerance) && variable_tolerance >= 0.0)
      << variable_tolerance;
  CHECK(std::isfinite(constraint_tolerance) && constraint_tolerance >= 0.0)
      << constraint_tolerance;
  // Make integer the bounds of integer variables. A bound within
  // `variable_tolerance` of an integer is relaxed outward to that integer, so
  // the new bounds can be looser than the original ones by at most
  // `variable_tolerance`. With a zero `variable_tolerance`, bounds are only
  // tightened.
  int64_t num_changed_var_bounds = 0;
  const int num_variables = model->num_variables();
  for (int col = 0; col < num_variables; ++col) {
    const sat::MipVariableProto& var = model->variables(col);
    if (!var.is_integer()) continue;
    const Fractional lb = std::ceil(var.lower_bound() - variable_tolerance);
    const Fractional ub = std::floor(var.upper_bound() + variable_tolerance);
    if (!AreBoundsValid(lb, ub)) {
      return false;
    }
    if (lb != var.lower_bound() || ub != var.upper_bound()) {
      num_changed_var_bounds++;
      model->mutable_variables(col)->set_lower_bound(lb);
      model->mutable_variables(col)->set_upper_bound(ub);
    }
  }

  // Make integer the bounds of EXACT integer constraints.
  int64_t num_changed_ct_bounds = 0;
  const int num_constraints = model->num_constraints();
  for (int row = 0; row < num_constraints; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(row);
    const int num_terms = ct.vars().size();
    bool integer_constraint = true;
    for (int i = 0; i < num_terms; ++i) {
      const Fractional coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;

      // Don't affect the constraint if it has a non-integer variable.
      if (!model->variables(ct.vars(i)).is_integer()) {
        integer_constraint = false;
        break;
      }

      // Don't affect the constraint if it has a non-integer coefficient. Note
      // that we require each coefficient to be precisely an integer in order to
      // avoid floating point errors.
      if (std::round(coeff) != coeff) {
        integer_constraint = false;
        break;
      }
    }
    if (!integer_constraint) continue;

    const double row_tol = ct.tolerance();
    CHECK(std::isfinite(row_tol) && row_tol >= 0.0) << row_tol;
    const double max_relax = std::min(constraint_tolerance, row_tol);
    const double old_lb = ct.lower_bound();
    const double old_ub = ct.upper_bound();
    double lb = old_lb;
    if (std::isfinite(old_lb)) {
      const double min_allowed_lb = ExactSumUb(old_lb, -max_relax);
      lb = std::max(std::floor(old_lb), std::ceil(min_allowed_lb)) + 0.0;
    }
    double ub = old_ub;
    if (std::isfinite(old_ub)) {
      const double max_allowed_ub = ExactSumLb(old_ub, max_relax);
      ub = std::min(std::ceil(old_ub), std::floor(max_allowed_ub)) + 0.0;
    }
    if (!AreBoundsValid(lb, ub)) {
      if (!ct.enforcement_vars().empty()) continue;
      return false;
    }

    const double lb_spend =
        (std::isfinite(old_lb) && lb < old_lb) ? ExactSumUb(old_lb, -lb) : 0.0;
    const double ub_spend =
        (std::isfinite(old_ub) && ub > old_ub) ? ExactSumUb(ub, -old_ub) : 0.0;
    const double spend = std::max(lb_spend, ub_spend);
    if (lb != old_lb || ub != old_ub) {
      num_changed_ct_bounds++;
      sat::EnforcedLinearConstraintProto* mutable_ct =
          model->mutable_constraints(row);
      mutable_ct->set_lower_bound(lb);
      mutable_ct->set_upper_bound(ub);
      if (spend > 0.0) {
        sat::SpendConstraintTolerance(spend, mutable_ct);
      }
    }
  }
  if (logger != nullptr &&
      (num_changed_var_bounds > 0 || num_changed_ct_bounds > 0)) {
    SOLVER_LOG(
        logger, "[IntegerBounds] Tightened ",
        FormatCounter(num_changed_var_bounds), " integer variable bounds and ",
        FormatCounter(num_changed_ct_bounds), " integer constraint bounds.");
  }
  return true;
}

// --------------------------------------------------------
// ImpliedIntegerPreprocessor
// --------------------------------------------------------

glop::Preprocessor::Result ImpliedIntegerPreprocessor::Run(
    LinearProgram* linear_program) {
  SCOPED_INSTRUCTION_COUNT(time_limit_);
  RETURN_VALUE_IF_NULL(linear_program, {.postsolve_is_needed = false});
  int64_t num_implied_integer_variables = 0;
  const Fractional tolerance = integer_solution_tolerance_;
  for (ColIndex col(0); col < linear_program->num_variables(); ++col) {
    DCHECK_EQ(linear_program->GetFirstSlackVariable(), glop::kInvalidCol);

    // Skip the integer variables.
    if (linear_program->GetVariableType(col) !=
        LinearProgram::VariableType::CONTINUOUS) {
      continue;
    }

    const bool is_implied_integer =
        VariableOccursInAtLeastOneEqualityConstraint(*linear_program, col)
            ? AnyEqualityConstraintImpliesIntegrality(*linear_program, col)
            : AllInequalityConstraintsImplyIntegrality(*linear_program, col);

    if (is_implied_integer) {
      linear_program->SetVariableType(
          col, LinearProgram::VariableType::IMPLIED_INTEGER);
      num_implied_integer_variables++;
      VLOG(2) << "Marked col " << col << " implied integer.";

      // We need to tighten its bounds if they are not integer, otherwise
      // other preprocessor complains.
      const Fractional lb =
          std::ceil(linear_program->variable_lower_bounds()[col] - tolerance);
      const Fractional ub =
          std::floor(linear_program->variable_upper_bounds()[col] + tolerance);
      if (!AreBoundsValid(lb, ub)) {
        return {.postsolve_is_needed = false,
                .solve_status = glop::PrimalInfeasibleSolveStatus()};
      }
      linear_program->SetVariableBounds(col, lb, ub);
    }
  }
  VLOG(2) << "ImpliedIntegerPreprocessor detected "
          << num_implied_integer_variables << " implied integer variables.";

  DCHECK(linear_program->BoundsOfIntegerVariablesAreInteger(
      integer_solution_tolerance_));

  // TODO(user): Because this presolve step detects new integer variables and
  // does not tighten the bounds of a constraint if all its variables become
  // integer, this invariant is currently not enforced:
  // DCHECK(linear_program->BoundsOfIntegerConstraintsAreInteger(
  //    integer_solution_tolerance_));

  return {.postsolve_is_needed = false};  // Does not require postsolve.
}

bool ImpliedIntegerPreprocessor::AnyEqualityConstraintImpliesIntegrality(
    const LinearProgram& linear_program, ColIndex variable) {
  for (const SparseColumn::Entry entry :
       linear_program.GetSparseColumn(variable)) {
    // Process only equality constraints.
    if (linear_program.constraint_upper_bounds()[entry.row()] ==
        linear_program.constraint_lower_bounds()[entry.row()]) {
      if (ConstraintSupportsImpliedIntegrality(linear_program, variable,
                                               entry.row())) {
        return true;
      }
    }
  }
  return false;
}

bool ImpliedIntegerPreprocessor::AllInequalityConstraintsImplyIntegrality(
    const LinearProgram& linear_program, ColIndex variable) {
  // Check variable bounds.
  Fractional lower_bound = linear_program.variable_lower_bounds()[variable];
  Fractional upper_bound = linear_program.variable_upper_bounds()[variable];
  if (!IsIntegerWithinTolerance(lower_bound, integer_solution_tolerance_) ||
      !IsIntegerWithinTolerance(upper_bound, integer_solution_tolerance_)) {
    // The bounds are not integer.
    // We cannot deduce anything if the variable as an objective.
    //
    // TODO(user): Actually we can if the bound that minimize the cost is
    // integer but not the other. Improve the code.
    if (linear_program.objective_coefficients()[variable] != 0.0) return false;

    // No objective. If the variable domain contains an integer point, then
    // there is a chance for this variable to be integer. This is because if the
    // condition on the constraints below is true, then the constraints will
    // always imply the variable to be inside a [integer_lb, integer_ub] domain.
    // And if the intersection of this domain with the variable domain is
    // non-empty, then it contains one or more integer points and we can always
    // set the variable to one of these integer values.
    if (std::ceil(lower_bound) > std::floor(upper_bound)) return false;
  }

  // Primal detection for each constraint containing variable.
  for (const SparseColumn::Entry entry :
       linear_program.GetSparseColumn(variable)) {
    if (!ConstraintSupportsImpliedIntegrality(linear_program, variable,
                                              entry.row())) {
      return false;
    }
  }
  return true;
}

bool ImpliedIntegerPreprocessor::ConstraintSupportsImpliedIntegrality(
    const LinearProgram& linear_program, ColIndex variable, RowIndex row) {
  const SparseMatrix& coefficients_transpose =
      linear_program.GetTransposeSparseMatrix();
  const Fractional variable_coefficient = coefficients_transpose.LookUpValue(
      ColToRowIndex(variable), RowToColIndex(row));

  for (const SparseColumn::Entry entry :
       coefficients_transpose.column(RowToColIndex(row))) {
    const ColIndex col = RowToColIndex(entry.row());
    if (col == variable) continue;

    // Check if the variables in the row are all integers.
    if (!linear_program.IsVariableInteger(col)) {
      return false;
    }

    // Check if the coefficient ratios are all integers.
    const Fractional coefficient_ratio =
        entry.coefficient() / variable_coefficient;
    if (!IsIntegerWithinTolerance(coefficient_ratio,
                                  integer_solution_tolerance_)) {
      return false;
    }
  }

  // Check if the constraint bound ratios are integers.
  // Note that we ignore infinities.
  if (linear_program.constraint_lower_bounds()[row] != -kInfinity) {
    const Fractional constraint_lower_bound_ratio =
        linear_program.constraint_lower_bounds()[row] / variable_coefficient;
    if (!IsIntegerWithinTolerance(constraint_lower_bound_ratio,
                                  integer_solution_tolerance_)) {
      return false;
    }
  }
  if (linear_program.constraint_upper_bounds()[row] != kInfinity) {
    const Fractional constraint_upper_bound_ratio =
        linear_program.constraint_upper_bounds()[row] / variable_coefficient;
    if (!IsIntegerWithinTolerance(constraint_upper_bound_ratio,
                                  integer_solution_tolerance_)) {
      return false;
    }
  }
  return true;
}

bool ImpliedIntegerPreprocessor::VariableOccursInAtLeastOneEqualityConstraint(
    const LinearProgram& linear_program, ColIndex variable) {
  for (const SparseColumn::Entry entry :
       linear_program.GetSparseColumn(variable)) {
    // Check if the constraint is an equality.
    if (linear_program.constraint_upper_bounds()[entry.row()] ==
        linear_program.constraint_lower_bounds()[entry.row()]) {
      return true;
    }
  }
  return false;
}

// --------------------------------------------------------
// ReduceCostOverExclusiveOrConstraintPreprocessor
// --------------------------------------------------------

glop::Preprocessor::Result ReduceCostOverExclusiveOrConstraintPreprocessor::Run(
    LinearProgram* linear_program) {
  SCOPED_INSTRUCTION_COUNT(time_limit_);
  RETURN_VALUE_IF_NULL(linear_program, {.postsolve_is_needed = false});
  const RowIndex num_constraints = linear_program->num_constraints();
  const SparseMatrix& transpose = linear_program->GetTransposeSparseMatrix();
  for (RowIndex row(0); row < num_constraints; ++row) {
    if (linear_program->constraint_lower_bounds()[row] != 1.0) continue;
    if (linear_program->constraint_upper_bounds()[row] != 1.0) continue;
    Fractional min_cost = std::numeric_limits<Fractional>::infinity();
    bool constraint_is_exclusive_or = true;
    for (const SparseColumn::Entry e : transpose.column(RowToColIndex(row))) {
      const ColIndex var = RowToColIndex(e.row());
      if (!linear_program->IsVariableInteger(var) ||
          linear_program->variable_lower_bounds()[var] != 0.0 ||
          linear_program->variable_upper_bounds()[var] != 1.0 ||
          e.coefficient() != 1.0) {
        constraint_is_exclusive_or = false;
        break;
      }
      min_cost =
          std::min(min_cost, linear_program->objective_coefficients()[var]);
    }
    if (constraint_is_exclusive_or && min_cost > 0.0 &&
        glop::IsFinite(min_cost)) {
      for (const SparseColumn::Entry e : transpose.column(RowToColIndex(row))) {
        const ColIndex var = RowToColIndex(e.row());
        const Fractional cost = linear_program->objective_coefficients()[var];
        linear_program->SetObjectiveCoefficient(var, cost - min_cost);
      }
      linear_program->SetObjectiveOffset(linear_program->objective_offset() +
                                         min_cost);
    }
  }
  return {.postsolve_is_needed = false};
}

// --------------------------------------------------------
// ShiftVariableBounds
// --------------------------------------------------------

namespace {

constexpr double kGapRelative = 0x1p-52;
constexpr double kGapAbsolute = 0x1p-1022;
constexpr double kMaxExactInteger = 0x1p53;

// Returns an upper bound on `(y + offset) - UnshiftVariableValue(y, offset, lb,
// ub)` for finite pre-shift bounds `[lb, ub]`. Fixed variables and integer
// variables whose pre-shift bounds lie in `[-2^53, 2^53]` invert exactly; other
// bounded variables reserve `round_up(max(|lb|, |ub|) * 2^-52 + 2^-1022)`.
double PostsolveErrorBound(const double lb, const double ub,
                           const bool is_integer) {
  if (lb == ub ||
      (is_integer && -kMaxExactInteger <= lb && ub <= kMaxExactInteger)) {
    return 0.0;
  }
  const double max_abs = std::max(std::abs(lb), std::abs(ub));
  TightSum err;
  err.AddProd(max_abs, kGapRelative);
  err.Add(kGapAbsolute);
  return err.TightUpperBound();
}

// Returns `enforcement_value - offset` if it is an integer representable as an
// `int64_t`.
std::optional<int64_t> ShiftedEnforcementValue(const int64_t enforcement_value,
                                               const double offset) {
  const auto [floor_val, ceil_val] = SumFloorCeil(enforcement_value, -offset);
  if (!floor_val.has_value() || !ceil_val.has_value() ||
      *floor_val != *ceil_val) {
    return std::nullopt;
  }
  return *floor_val;
}

// Rounds `value + offset` downward and clamps to `[orig_lb, orig_ub]`.
double UnshiftVariableValue(const double value, const double offset,
                            const double orig_lb, const double orig_ub) {
  if (offset == 0.0) return value;
  DCHECK_LE(orig_lb, orig_ub);
  return std::clamp(ExactSumLb(value, offset), orig_lb, orig_ub);
}

VariableShiftPostsolve ShiftVariableBounds(std::vector<double> offsets,
                                           sat::MPModelProtoWrapper* model,
                                           SolverLogger* logger,
                                           const double max_objective_error) {
  const int num_cols = model->num_variables();
  CHECK_EQ(offsets.size(), num_cols);
  int num_shifted = 0;
  double max_shift = 0.0;
  std::vector<double> orig_lbs(num_cols);
  std::vector<double> orig_ubs(num_cols);
  std::vector<double> var_lbs(num_cols);
  std::vector<double> var_ubs(num_cols);
  std::vector<double> var_errors(num_cols, 0.0);
  TightSum objective_offset;
  objective_offset.Add(model->objective_offset());
  TightSum obj_postsolve_error;
  bool has_obj_postsolve_error = false;
  for (int col = 0; col < num_cols; ++col) {
    const sat::MipVariableProto& var = model->variables(col);
    const double orig_lb = var.lower_bound();
    const double orig_ub = var.upper_bound();
    orig_lbs[col] = orig_lb;
    orig_ubs[col] = orig_ub;

    const double offset = offsets[col];
    if (offset == 0.0) {
      offsets[col] = 0.0;
      continue;
    }
    // We should never shift an integer variable by a non-integer value, this is
    // not correct.
    CHECK(std::isfinite(offset));
    if (var.is_integer()) CHECK_EQ(offset, std::round(offset));

    // Unbounded variables have no finite postsolve rounding-error bound, so
    // leave them unshifted.
    if (!std::isfinite(orig_lb) || !std::isfinite(orig_ub)) {
      offsets[col] = 0.0;
      continue;
    }
    // Non-integer shifts do not preserve distance to the nearest integer, so
    // require `maximum_distance_to_integer() == 0.5` unless shifting a fixed
    // variable to zero.
    if (!(orig_lb == orig_ub && offset == orig_lb) &&
        offset != std::round(offset) &&
        var.maximum_distance_to_integer() != 0.5) {
      return {};
    }

    // There is no tolerance on the variable bounds, so they must shift exactly
    // without overflow.
    const auto [shifted_lb_lo, shifted_lb_hi] = SumBounds(orig_lb, -offset);
    const auto [shifted_ub_lo, shifted_ub_hi] = SumBounds(orig_ub, -offset);
    if (shifted_lb_lo != shifted_lb_hi || !std::isfinite(shifted_lb_lo) ||
        shifted_ub_lo != shifted_ub_hi || !std::isfinite(shifted_ub_lo)) {
      return {};
    }
    const double var_error =
        PostsolveErrorBound(orig_lb, orig_ub, var.is_integer());
    if (!std::isfinite(var_error)) return {};

    var_lbs[col] = shifted_lb_lo;
    var_ubs[col] = shifted_ub_lo;
    var_errors[col] = var_error;
    ++num_shifted;
    const double cost = var.objective_coefficient();
    objective_offset.AddProd(cost, offset);
    if (var_error > 0.0 && cost != 0.0) {
      obj_postsolve_error.AddProd(std::abs(cost), var_error);
      has_obj_postsolve_error = true;
    }
    max_shift = std::max(max_shift, std::abs(offset));
  }

  if (num_shifted == 0) return {};

  // The new objective offset is rounded down, and its rounding width plus the
  // accumulated postsolve rounding error is charged to
  // `objective_max_rounding_error()`.
  const double old_obj_err = model->objective_max_rounding_error();
  const auto [new_obj_lb, new_obj_ub] = objective_offset.TightBounds();
  if (!std::isfinite(new_obj_lb) || !std::isfinite(new_obj_ub)) {
    return {};
  }
  const double new_objective_offset = new_obj_lb;
  double objective_error = old_obj_err;
  if (new_obj_lb != new_obj_ub || has_obj_postsolve_error) {
    TightSum obj_err_sum;
    obj_err_sum.Add(old_obj_err);
    // `new_obj_lb` and `new_obj_ub` are equal or adjacent finite doubles, so
    // their difference is exact in double (and 0.0 when equal).
    obj_err_sum.Add(new_obj_ub - new_obj_lb);
    if (has_obj_postsolve_error) {
      obj_err_sum.AddProd(obj_postsolve_error);
    }
    objective_error = obj_err_sum.TightUpperBound();
    if (!std::isfinite(objective_error) ||
        (objective_error != old_obj_err &&
         objective_error > max_objective_error)) {
      return {};
    }
  }

  // Each finite constraint bound is shifted exactly and rounded outward, and
  // its outward width plus `sum |a_j| * var_errors[j]` is deducted from
  // `ct.tolerance()`.
  const int num_rows = model->num_constraints();
  std::vector<double> row_lbs(num_rows);
  std::vector<double> row_ubs(num_rows);
  std::vector<double> row_tols(num_rows);
  std::vector<std::vector<int64_t>> row_enforcement_values(num_rows);
  for (int row = 0; row < num_rows; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(row);
    const int num_enf = ct.enforcement_vars().size();
    if (num_enf > 0) {
      row_enforcement_values[row].resize(num_enf);
      for (int i = 0; i < num_enf; ++i) {
        const int col = ct.enforcement_vars(i);
        const int64_t value = ct.enforcement_values(i);
        if (offsets[col] == 0.0) {
          row_enforcement_values[row][i] = value;
          continue;
        }
        // Inexact postsolve rounding could map an inactive shifted enforcement
        // value onto the active target in the original model.
        if (var_errors[col] > 0.0) return {};
        const std::optional<int64_t> shifted =
            ShiftedEnforcementValue(value, offsets[col]);
        if (!shifted.has_value()) return {};
        row_enforcement_values[row][i] = *shifted;
      }
    }

    const int num_terms = ct.vars().size();
    TightSum neg_sum;
    TightSum postsolve_error;
    bool has_postsolve_error = false;
    for (int k = 0; k < num_terms; ++k) {
      const int col = ct.vars(k);
      const double offset = offsets[col];
      if (offset != 0.0) {
        const double coeff = ct.coeffs(k);
        neg_sum.AddProd(coeff, offset);
        if (var_errors[col] > 0.0 && coeff != 0.0) {
          postsolve_error.AddProd(std::abs(coeff), var_errors[col]);
          has_postsolve_error = true;
        }
      }
    }
    neg_sum.Negate();

    double new_tol = ct.tolerance();
    const auto deduct_side = [&](const double rounding_width) {
      if (rounding_width == 0.0 && !has_postsolve_error) return true;
      TightSum slack;
      slack.Add(ct.tolerance());
      slack.Add(-rounding_width);
      if (has_postsolve_error) {
        slack.AddProd(postsolve_error, /*negate=*/true);
      }
      const double remaining = slack.TightLowerBound();
      if (remaining < 0.0) return false;
      new_tol = std::min(new_tol, remaining);
      return true;
    };

    if (std::isfinite(ct.lower_bound())) {
      TightSum shifted = neg_sum;
      shifted.Add(ct.lower_bound());
      const auto [lb, ub] = shifted.TightBounds();
      if (!std::isfinite(lb) || !std::isfinite(ub)) return {};
      row_lbs[row] = lb;
      if (!deduct_side(ub - lb)) return {};
    } else {
      row_lbs[row] = ct.lower_bound();
    }
    if (std::isfinite(ct.upper_bound())) {
      TightSum shifted = neg_sum;
      shifted.Add(ct.upper_bound());
      const auto [lb, ub] = shifted.TightBounds();
      if (!std::isfinite(lb) || !std::isfinite(ub)) return {};
      row_ubs[row] = ub;
      if (!deduct_side(ub - lb)) return {};
    } else {
      row_ubs[row] = ct.upper_bound();
    }
    row_tols[row] = new_tol;
  }

  // Do the actual shifting.
  for (int col = 0; col < num_cols; ++col) {
    if (offsets[col] != 0.0) {
      sat::MipVariableProto* var = model->mutable_variables(col);
      var->set_lower_bound(var_lbs[col]);
      var->set_upper_bound(var_ubs[col]);
    }
  }
  for (int row = 0; row < num_rows; ++row) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(row);
    for (int i = 0; i < ct->enforcement_vars().size(); ++i) {
      if (offsets[ct->enforcement_vars(i)] != 0.0) {
        ct->set_enforcement_values(i, row_enforcement_values[row][i]);
      }
    }
    if (row_tols[row] != ct->tolerance()) ct->set_tolerance(row_tols[row]);
    if (row_lbs[row] != ct->lower_bound()) ct->set_lower_bound(row_lbs[row]);
    if (row_ubs[row] != ct->upper_bound()) ct->set_upper_bound(row_ubs[row]);
  }
  if (new_objective_offset != model->objective_offset()) {
    model->set_objective_offset(new_objective_offset);
  }
  if (objective_error != old_obj_err) {
    model->set_objective_max_rounding_error(objective_error);
  }

  // Update the hint if any.
  if (model->has_solution_hint()) {
    sat::MipPartialVariableAssignment* hint = model->mutable_solution_hint();
    for (int i = 0; i < hint->vars_size(); ++i) {
      const int col = hint->vars(i);
      if (col >= 0 && col < num_cols) {
        hint->set_values(i, hint->values(i) - offsets[col]);
      }
    }
  }

  if (logger != nullptr && num_shifted > 0) {
    SOLVER_LOG(logger, "[Shifting] Shifted ", FormatCounter(num_shifted),
               " variable towards zero with max shift magnitude ", max_shift,
               ".");
  }

  return VariableShiftPostsolve(std::move(offsets), std::move(orig_lbs),
                                std::move(orig_ubs));
}

}  // namespace

VariableShiftPostsolve::VariableShiftPostsolve(std::vector<double> offsets,
                                               std::vector<double> orig_lbs,
                                               std::vector<double> orig_ubs)
    : offsets_(std::move(offsets)),
      orig_lbs_(std::move(orig_lbs)),
      orig_ubs_(std::move(orig_ubs)) {
  CHECK_EQ(offsets_.size(), orig_lbs_.size());
  CHECK_EQ(offsets_.size(), orig_ubs_.size());
}

void VariableShiftPostsolve::Postsolve(absl::Span<double> values) const {
  if (offsets_.empty()) return;
  CHECK_EQ(values.size(), offsets_.size());
  for (int v = 0; v < offsets_.size(); ++v) {
    values[v] = UnshiftVariableValue(values[v], offsets_[v], orig_lbs_[v],
                                     orig_ubs_[v]);
  }
}

VariableShiftPostsolve ShiftVariableBounds(
    const std::function<double(const sat::MipVariableProto&)>& get_var_shift,
    sat::MPModelProtoWrapper* model, SolverLogger* logger,
    const double max_objective_error) {
  const int num_cols = model->num_variables();
  std::vector<double> offsets(num_cols, 0.0);
  for (int col = 0; col < num_cols; ++col) {
    offsets[col] = get_var_shift(model->variables(col));
  }
  return ShiftVariableBounds(std::move(offsets), model, logger,
                             max_objective_error);
}

std::function<double(const sat::MipVariableProto&)> IntegerShifts() {
  return [](const sat::MipVariableProto& var) {
    const double lb = var.lower_bound();
    const double ub = var.upper_bound();
    DCHECK(!std::isfinite(lb) || !var.is_integer() || lb == std::round(lb));
    DCHECK(!std::isfinite(ub) || !var.is_integer() || ub == std::round(ub));
    if (!std::isfinite(lb) || !std::isfinite(ub) || lb > ub) return 0.0;
    if (lb == ub) return lb;
    // For `0 < lb < ub`, the offset is the largest multiple of
    // `g = max(1, ulp(ub))` that is at most `lb`. Since `ulp(lb) <= ulp(ub)`,
    // `lb`, `ub` and the offset are all multiples of `ulp(lb)`, and `ub` and
    // the offset are multiples of `ulp(ub)`. So `lb - offset` and `ub - offset`
    // are multiples of the ulp of `lb` and `ub` respectively, with a smaller
    // magnitude, hence exact. Using `g >= 1` keeps the offset integer. The case
    // `lb < ub < 0` is symmetric.
    if (lb > 0.0) {
      const double g = FastTwoExp(std::max(0, FastILogB(ub) - 52));
      if (lb < g) return 0.0;
      return std::floor(lb / g) * g;
    }
    if (ub < 0.0) {
      const double g = FastTwoExp(std::max(0, FastILogB(-lb) - 52));
      if (ub > -g) return 0.0;
      return std::ceil(ub / g) * g;
    }
    return 0.0;
  };
}

VariableShiftPostsolve ShiftToZeroAndMarkAsIntegerUnusedVariables(
    const sat::SatParameters& params, const double max_objective_error,
    sat::MPModelProtoWrapper* model, SolverLogger* logger) {
  if (params.keep_all_feasible_solutions_in_presolve()) return {};

  const int num_variables = model->num_variables();
  std::vector<bool> is_used(num_variables, false);
  const int num_constraints = model->num_constraints();
  for (int c = 0; c < num_constraints; ++c) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(c);
    if (ct.lower_bound() == -kInfinity && ct.upper_bound() == kInfinity) {
      continue;
    }
    for (int i = 0; i < ct.vars().size(); ++i) {
      if (ct.coeffs(i) != 0.0) {
        is_used[ct.vars(i)] = true;
      }
    }
    for (const int var : ct.enforcement_vars()) {
      is_used[var] = true;
    }
  }

  double max_shift = 0.0;
  std::vector<int> vars_to_fix;
  std::vector<double> offsets(num_variables, 0.0);
  for (int v = 0; v < num_variables; ++v) {
    if (is_used[v]) continue;
    const sat::MipVariableProto& var = model->variables(v);
    if (var.lower_bound() == 0.0 && var.upper_bound() == 0.0 &&
        var.is_integer() && var.objective_coefficient() == 0.0) {
      continue;
    }

    double target = 0.0;
    if (var.objective_coefficient() > 0.0) {
      target = var.lower_bound();
    } else if (var.objective_coefficient() < 0.0) {
      target = var.upper_bound();
    } else if (var.lower_bound() > 0.0) {
      target = var.lower_bound();
    } else if (var.upper_bound() < 0.0) {
      target = var.upper_bound();
    }
    if (!std::isfinite(target)) continue;

    vars_to_fix.push_back(v);
    if (target != 0.0) {
      offsets[v] = target;
      max_shift = std::max(max_shift, std::abs(target));
    }
  }
  if (vars_to_fix.empty()) return {};

  VariableShiftPostsolve postsolve;
  if (max_shift > 0.0) {
    // Fix the variables first so their bounds shift with zero postsolve error,
    // saving their original bounds to restore if shifting fails.
    std::vector<std::pair<double, double>> orig_bounds;
    orig_bounds.reserve(vars_to_fix.size());
    for (const int v : vars_to_fix) {
      sat::MipVariableProto* mutable_var = model->mutable_variables(v);
      orig_bounds.emplace_back(mutable_var->lower_bound(),
                               mutable_var->upper_bound());
      mutable_var->set_lower_bound(offsets[v]);
      mutable_var->set_upper_bound(offsets[v]);
    }
    postsolve = ShiftVariableBounds(std::move(offsets), model,
                                    /*logger=*/nullptr, max_objective_error);
    if (postsolve.empty()) {
      for (int i = 0; i < vars_to_fix.size(); ++i) {
        sat::MipVariableProto* mutable_var =
            model->mutable_variables(vars_to_fix[i]);
        mutable_var->set_lower_bound(orig_bounds[i].first);
        mutable_var->set_upper_bound(orig_bounds[i].second);
      }
      return {};
    }
  }

  for (const int v : vars_to_fix) {
    sat::MipVariableProto* mutable_var = model->mutable_variables(v);
    mutable_var->set_lower_bound(0.0);
    mutable_var->set_upper_bound(0.0);
    mutable_var->set_is_integer(true);
    mutable_var->clear_objective_coefficient();
  }
  if (logger != nullptr) {
    SOLVER_LOG(logger, "[UnusedVariables] Fixed to zero and marked as integer ",
               FormatCounter(vars_to_fix.size()),
               " unused variables with max shift magnitude ", max_shift, ".");
  }
  return postsolve;
}

// --------------------------------------------------------
// ClearTrivialConstraints
// --------------------------------------------------------

void ClearTrivialConstraints(sat::MPModelProtoWrapper* model,
                             SolverLogger* logger) {
  int64_t num_relaxed_bounds = 0;
  int64_t num_trivial_constraints = 0;
  int64_t num_removed_enforcements = 0;
  TightSum min_activity;
  TightSum max_activity;
  const int num_constraints = model->num_constraints();
  for (int c = 0; c < num_constraints; ++c) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(c);
    const double ct_lb = ct->lower_bound();
    const double ct_ub = ct->upper_bound();
    bool check_lb = ct_lb > -kInfinity;
    bool check_ub = ct_ub < kInfinity;
    if (!check_lb && !check_ub) {
      if (!ct->vars().empty() || !ct->enforcement_vars().empty()) {
        sat::ClearConstraintToAlwaysTrue(ct);
        ++num_trivial_constraints;
      }
      continue;
    }

    // Remove the enforcement literals that always hold, and clear the
    // constraint if one of them can never hold. Using the tight double
    // enclosure `[value_down, value_up]` of `value` makes both checks exact
    // even when `|value| > 2^53`: when `value` is not representable as a
    // double, `value_down` and `value_up` are consecutive doubles bracketing
    // `value`, so `value < lb` iff `value_down < lb` and `value > ub` iff
    // `value_up > ub`.
    const int num_enforcements = ct->enforcement_vars().size();
    CHECK_EQ(num_enforcements, ct->enforcement_values().size());
    bool never_enforced = false;
    int new_num_enforcements = 0;
    for (int i = 0; i < num_enforcements; ++i) {
      const int var_index = ct->enforcement_vars(i);
      const sat::MipVariableProto& var = model->variables(var_index);
      const int64_t value = ct->enforcement_values(i);
      const auto [value_down, value_up] = Int64DoubleBounds(value);
      if (value_down < var.lower_bound() || value_up > var.upper_bound()) {
        never_enforced = true;
        break;
      }
      if (value_down == value_up && var.lower_bound() == value_down &&
          var.upper_bound() == value_up) {
        continue;
      }
      ct->set_enforcement_vars(new_num_enforcements, var_index);
      ct->set_enforcement_values(new_num_enforcements, value);
      ++new_num_enforcements;
    }
    if (never_enforced) {
      sat::ClearConstraintToAlwaysTrue(ct);
      ++num_trivial_constraints;
      continue;
    }
    num_removed_enforcements += num_enforcements - new_num_enforcements;
    ct->mutable_enforcement_vars()->Truncate(new_num_enforcements);
    ct->mutable_enforcement_values()->Truncate(new_num_enforcements);

    if (check_lb) min_activity.Clear();
    if (check_ub) max_activity.Clear();
    const int num_terms = ct->vars().size();
    bool invalid_var_bounds = false;
    for (int i = 0; i < num_terms; ++i) {
      const double coeff = ct->coeffs(i);
      if (coeff == 0.0) continue;
      const sat::MipVariableProto& var = model->variables(ct->vars(i));
      double lb = var.lower_bound();
      double ub = var.upper_bound();
      if (lb > ub) {
        invalid_var_bounds = true;
        break;
      }
      if (coeff < 0.0) std::swap(lb, ub);
      if (check_lb) {
        if (!std::isfinite(lb)) {
          check_lb = false;
        } else if (lb != 0.0) {
          min_activity.AddProd(coeff, lb);
        }
      }
      if (check_ub) {
        if (!std::isfinite(ub)) {
          check_ub = false;
        } else if (ub != 0.0) {
          max_activity.AddProd(coeff, ub);
        }
      }
      if (!check_lb && !check_ub) break;
    }
    if (invalid_var_bounds) continue;

    const bool relaxed_lb = check_lb && min_activity.TightLowerBound() >= ct_lb;
    const bool relaxed_ub = check_ub && max_activity.TightUpperBound() <= ct_ub;
    if (relaxed_lb) ct->set_lower_bound(-kInfinity);
    if (relaxed_ub) ct->set_upper_bound(kInfinity);
    if (ct->lower_bound() == -kInfinity && ct->upper_bound() == kInfinity) {
      sat::ClearConstraintToAlwaysTrue(ct);
      ++num_trivial_constraints;
    } else if (relaxed_lb || relaxed_ub) {
      ++num_relaxed_bounds;
    }
  }
  if (logger != nullptr &&
      (num_trivial_constraints > 0 || num_relaxed_bounds > 0)) {
    SOLVER_LOG(logger, "[TrivialConstraints] Cleared ",
               FormatCounter(num_trivial_constraints),
               " trivial constraints and relaxed ",
               FormatCounter(num_relaxed_bounds), " constraint bounds.");
  }
  if (logger != nullptr && num_removed_enforcements > 0) {
    SOLVER_LOG(logger, "[TrivialConstraints] Removed ",
               FormatCounter(num_removed_enforcements),
               " enforcement literals on fixed variables.");
  }
}

// --------------------------------------------------------
// ExactPresolve
// --------------------------------------------------------

bool ExactPresolve(const sat::SatParameters& params,
                   sat::MPModelProtoWrapper* mp_model_wrapper,
                   SolverLogger* logger) {
  // For now we use the same variable/constraint tolerance and use the tight
  // one.
  const double tolerance = params.mip_tight_precision();

  // Enlarge the variables by tolerance. The algorithm will directly work on
  // these vectors. We will push the computed bounds at the end.
  //
  // Note that using the tolerance initially allows chaining propagation in
  // an exact way (without re-adding tolerance in the middle).
  const int num_variables = mp_model_wrapper->num_variables();
  std::vector<double> var_lbs(num_variables);
  std::vector<double> var_ubs(num_variables);
  for (int v = 0; v < num_variables; ++v) {
    const sat::MipVariableProto& var_proto = mp_model_wrapper->variables(v);
    var_lbs[v] = ExactSumLb(var_proto.lower_bound(), -tolerance);
    var_ubs[v] = ExactSumUb(var_proto.upper_bound(), tolerance);
    if (var_proto.is_integer()) {
      var_lbs[v] = std::ceil(var_lbs[v]);
      var_ubs[v] = std::floor(var_ubs[v]);
    }
    if (var_lbs[v] > var_ubs[v]) {
      if (logger != nullptr) {
        SOLVER_LOG(logger, "Variable ", v,
                   " has infeasible bound at the beginning of ExactPresolve: [",
                   var_proto.lower_bound(), ",", var_proto.upper_bound(), "]");
      }
      return false;
    }
  }

  ClearTrivialConstraints(mp_model_wrapper, logger);

  const int num_constraints = mp_model_wrapper->num_constraints();

  // TODO(user): We probably want to explicitly support a time limit here.
  TimeLimit time_limit;
  if (!PropagateExactBounds(
          *mp_model_wrapper,
          {.enable_dual_reasoning =
               params.mip_presolve_restrict_bounds() &&
               !params.keep_all_feasible_solutions_in_presolve(),
           .propagation_update_threshold = 0.0,
           .constraint_tolerance = tolerance,
           .favorable_direction_tightening_limit = 1e7,
           .non_objective_var_tightening_limit = 1e4,
           .max_iterations = 1 + 60 * static_cast<uint64_t>(num_constraints)},
          absl::MakeSpan(var_lbs), absl::MakeSpan(var_ubs), -kInfinity,
          kInfinity, &time_limit)) {
    return false;
  }

  // Integrate the propagated bounds. Note that to keep things simple for
  // things like implied variable detection, we enlarge non-fixed bounds to the
  // nearest integer, so unfixed variables always get INTEGER bounds.
  int num_changed = 0;
  int num_fixed = 0;
  double min_of_all_domains = kInfinity;
  double max_of_all_domains = -kInfinity;
  double max_change = 0.0;
  for (int v = 0; v < num_variables; ++v) {
    sat::MipVariableProto* var_proto = mp_model_wrapper->mutable_variables(v);
    DCHECK_LE(var_lbs[v], var_ubs[v]);
    const bool was_unfixed =
        var_proto->lower_bound() < var_proto->upper_bound();
    // As we enlarged variable bounds, it is possible that the dual reasoning
    // pushed the bounds beyond the original bounds without making it
    // infeasible. We still want bounds to stay within the original bounds.
    var_lbs[v] = std::min(var_lbs[v], var_proto->upper_bound());
    var_ubs[v] = std::max(var_ubs[v], var_proto->lower_bound());
    if (var_ubs[v] != var_lbs[v]) {
      // Push the bounds outward to the nearest integer except if we fixed the
      // variable.
      var_lbs[v] = std::floor(var_lbs[v]);
      var_ubs[v] = std::ceil(var_ubs[v]);
    }

    if (var_lbs[v] > var_proto->lower_bound()) {
      ++num_changed;
      max_change = std::max(max_change, var_lbs[v] - var_proto->lower_bound());
      var_proto->set_lower_bound(var_lbs[v]);
    }
    if (var_ubs[v] < var_proto->upper_bound()) {
      ++num_changed;
      max_change = std::max(max_change, var_proto->upper_bound() - var_ubs[v]);
      var_proto->set_upper_bound(var_ubs[v]);
    }
    if (was_unfixed && var_proto->lower_bound() == var_proto->upper_bound()) {
      ++num_fixed;
    }
    min_of_all_domains = std::min(min_of_all_domains, var_proto->lower_bound());
    max_of_all_domains = std::max(max_of_all_domains, var_proto->upper_bound());
  }
  if (num_changed > 0) {
    if (logger != nullptr) {
      SOLVER_LOG(logger, "[ExactPresolve] ", FormatCounter(num_changed),
                 " bounds were tightened (", FormatCounter(num_fixed),
                 " variables fixed). Max change ",
                 RoundTripDoubleFormat(max_change), ". All variables in [",
                 min_of_all_domains, ",", max_of_all_domains, "].");
    }
    ClearTrivialConstraints(mp_model_wrapper, logger);
  }

  return true;
}

// --------------------------------------------------------
// MergeExactDuplicateColumns
// --------------------------------------------------------

namespace {

// Anchor point in [lb, ub] closest to 0.0 (always finite when lb < ub).
double BaseValue(double lb, double ub) {
  if (lb <= 0.0 && 0.0 <= ub) return 0.0;
  return lb > 0.0 ? lb : ub;
}

// Only merge non-fixed continuous variables; duplicate integer/Boolean columns
// are already merged during CP-SAT's integer presolve
// (`CpModelPresolver::DetectDuplicateColumns`), where [0, 1] `at_most_one`
// structure is preserved.
bool IsEligibleForDuplicateMerge(const sat::MipVariableProto& var) {
  return !var.is_integer() && var.lower_bound() < var.upper_bound();
}

bool FiniteSumWouldOverflowDouble(const TightSum& sum, double x) {
  if (!std::isfinite(x) || !sum.IsFinite()) return false;
  const auto [cur_lb, cur_ub] = sum.TightBounds();
  return !std::isfinite(SumBounds(cur_lb, x).first) ||
         !std::isfinite(SumBounds(cur_ub, x).second);
}

struct ColTerm {
  int constraint;
  double coeff;

  bool operator==(const ColTerm& other) const {
    return constraint == other.constraint && coeff == other.coeff;
  }

  template <typename H>
  friend H AbslHashValue(H h, const ColTerm& t) {
    return H::combine(std::move(h), t.constraint, t.coeff);
  }
};

struct ColumnKey {
  double obj_coeff;
  // Points into `columns`, which outlives the hash map.
  absl::Span<const ColTerm> terms;

  bool operator==(const ColumnKey& other) const {
    return obj_coeff == other.obj_coeff && terms == other.terms;
  }

  template <typename H>
  friend H AbslHashValue(H h, const ColumnKey& key) {
    return H::combine(std::move(h), key.obj_coeff, key.terms);
  }
};

void UpdateSolutionHintForMergedColumns(
    absl::Span<const std::vector<DuplicateColumnsPostsolve::MergedVar>> classes,
    sat::MPModelProtoWrapper* model) {
  if (!model->has_solution_hint()) return;
  const int num_variables = model->num_variables();
  sat::MipPartialVariableAssignment* hint = model->mutable_solution_hint();
  const int hint_size = std::min(hint->vars_size(), hint->values_size());
  std::vector<std::optional<double>> hint_value(num_variables);
  for (int i = 0; i < hint_size; ++i) {
    const int var = hint->vars(i);
    if (var >= 0 && var < num_variables) {
      hint_value[var] = hint->values(i);
    }
  }
  std::vector<int> extra_hint_vars;
  for (const std::vector<DuplicateColumnsPostsolve::MergedVar>& members :
       classes) {
    bool any_hinted = false;
    double sum = 0.0;
    for (const DuplicateColumnsPostsolve::MergedVar& m : members) {
      if (hint_value[m.var].has_value()) any_hinted = true;
      sum += hint_value[m.var].value_or(BaseValue(m.lb, m.ub));
    }
    if (!any_hinted) continue;
    const int rep = members[0].var;
    const sat::MipVariableProto& rep_var = model->variables(rep);
    const double clamped =
        std::clamp(sum, rep_var.lower_bound(), rep_var.upper_bound());
    if (!hint_value[rep].has_value()) {
      extra_hint_vars.push_back(rep);
    }
    hint_value[rep] = clamped;
    for (size_t k = 1; k < members.size(); ++k) {
      if (hint_value[members[k].var].has_value()) {
        hint_value[members[k].var] = 0.0;
      }
    }
  }
  for (int i = 0; i < hint_size; ++i) {
    const int var = hint->vars(i);
    if (var >= 0 && var < num_variables && hint_value[var].has_value()) {
      hint->set_values(i, *hint_value[var]);
    }
  }
  for (const int var : extra_hint_vars) {
    hint->add_vars(var);
    hint->add_values(*hint_value[var]);
  }
}

}  // namespace

void DuplicateColumnsPostsolve::Postsolve(absl::Span<double> solution) const {
  const int solution_size = solution.size();
  std::vector<int> order;
  TightSum rem_sum;
  for (const std::vector<MergedVar>& members : classes_) {
    if (members.size() < 2) continue;
    const int rep = members[0].var;
    CHECK_GE(rep, 0);
    CHECK_LT(rep, solution_size);

    const double total = solution[rep];
    rem_sum.Clear();
    rem_sum.Add(total);
    order.resize(members.size());
    for (int i = 0; i < static_cast<int>(members.size()); ++i) {
      const MergedVar& m = members[i];
      CHECK_GE(m.var, 0);
      CHECK_LT(m.var, solution_size);
      const double base = BaseValue(m.lb, m.ub);
      solution[m.var] = base;
      rem_sum.Add(-base);
      order[i] = i;
    }

    if (rem_sum > 0.0) {
      absl::c_stable_sort(order, [&](int a, int b) {
        const double cap_a =
            members[a].ub - BaseValue(members[a].lb, members[a].ub);
        const double cap_b =
            members[b].ub - BaseValue(members[b].lb, members[b].ub);
        return cap_a > cap_b;
      });
      for (const int idx : order) {
        const MergedVar& m = members[idx];
        const double base = BaseValue(m.lb, m.ub);
        if (m.ub <= base) continue;
        rem_sum.Add(base);
        if (!std::isfinite(m.ub) || rem_sum <= m.ub) {
          solution[m.var] =
              std::clamp(rem_sum.TightLowerBound(), m.lb,
                         std::min(m.ub, std::numeric_limits<double>::max()));
          break;
        }
        solution[m.var] = m.ub;
        rem_sum.Add(-m.ub);
      }
    } else if (rem_sum < 0.0) {
      absl::c_stable_sort(order, [&](int a, int b) {
        const double cap_a =
            BaseValue(members[a].lb, members[a].ub) - members[a].lb;
        const double cap_b =
            BaseValue(members[b].lb, members[b].ub) - members[b].lb;
        return cap_a > cap_b;
      });
      for (const int idx : order) {
        const MergedVar& m = members[idx];
        const double base = BaseValue(m.lb, m.ub);
        if (m.lb >= base) continue;
        rem_sum.Add(base);
        if (!std::isfinite(m.lb) || rem_sum >= m.lb) {
          solution[m.var] = std::clamp(
              rem_sum.TightUpperBound(),
              std::max(m.lb, -std::numeric_limits<double>::max()), m.ub);
          break;
        }
        solution[m.var] = m.lb;
        rem_sum.Add(-m.lb);
      }
    }
  }
}

DuplicateColumnsPostsolve MergeExactDuplicateColumns(
    const sat::SatParameters& params, sat::MPModelProtoWrapper* model,
    SolverLogger* logger) {
  if (params.keep_all_feasible_solutions_in_presolve() ||
      params.enumerate_all_solutions()) {
    return {};
  }

  const int num_variables = model->num_variables();
  std::vector<bool> eligible(num_variables, false);
  int num_potentially_eligible = 0;
  for (int v = 0; v < num_variables; ++v) {
    if (IsEligibleForDuplicateMerge(model->variables(v))) {
      eligible[v] = true;
      ++num_potentially_eligible;
    }
  }
  if (num_potentially_eligible < 2) return {};

  const int num_constraints = model->num_constraints();
  sat::CompactVectorVectorBuilder<int, ColTerm> column_builder;
  for (int c = 0; c < num_constraints; ++c) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(c);
    if (ct.lower_bound() == -kInfinity && ct.upper_bound() == kInfinity) {
      continue;
    }
    for (const int enf_var : ct.enforcement_vars()) {
      eligible[enf_var] = false;
    }
    const int num_terms = ct.vars().size();
    for (int i = 0; i < num_terms; ++i) {
      const int var = ct.vars(i);
      if (!eligible[var]) continue;
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;
      column_builder.Add(var, ColTerm{.constraint = c, .coeff = coeff});
    }
  }
  const sat::CompactVectorVector<int, ColTerm> columns(
      std::move(column_builder), num_variables);
  if (columns.num_entries() == 0) return {};

  // Note that constraint enforcement belongs to rows (`ct.enforcement_vars()`),
  // and variables used as enforcement literals are excluded via `eligible`.
  // Two variables with equal `ColumnKey` appear with identical coefficients in
  // the exact same set of constraints (enforced or not), so they are governed
  // by the exact same enforcement conditions in every row.
  std::vector<std::vector<DuplicateColumnsPostsolve::MergedVar>> raw_groups;
  absl::flat_hash_map<ColumnKey, int> group_by_column;
  for (int v = 0; v < num_variables; ++v) {
    const absl::Span<const ColTerm> terms = columns[v];
    if (!eligible[v] || terms.empty()) continue;

    const sat::MipVariableProto& var = model->variables(v);
    const double lb = var.lower_bound();
    const double ub = var.upper_bound();
    // Normalize -0.0 to +0.0 so both representations share the same key.
    const double obj_coeff =
        var.objective_coefficient() == 0.0 ? 0.0 : var.objective_coefficient();
    const ColumnKey key{.obj_coeff = obj_coeff, .terms = terms};

    const auto [it, inserted] =
        group_by_column.try_emplace(key, raw_groups.size());
    if (inserted) {
      raw_groups.push_back({{.var = v, .lb = lb, .ub = ub}});
    } else {
      raw_groups[it->second].push_back({.var = v, .lb = lb, .ub = ub});
    }
  }

  std::vector<bool> is_absorbed(num_variables, false);
  int64_t num_absorbed = 0;
  std::vector<std::vector<DuplicateColumnsPostsolve::MergedVar>> classes;
  TightSum lb_sum;
  TightSum ub_sum;
  TightSum base_sum;
  const auto finalize_class =
      [&](std::vector<DuplicateColumnsPostsolve::MergedVar>& current_members) {
        if (current_members.size() < 2) return;
        sat::MipVariableProto* rep_var =
            model->mutable_variables(current_members[0].var);
        rep_var->set_lower_bound(lb_sum.TightLowerBound());
        rep_var->set_upper_bound(ub_sum.TightUpperBound());
        for (size_t k = 1; k < current_members.size(); ++k) {
          const int absorbed = current_members[k].var;
          is_absorbed[absorbed] = true;
          ++num_absorbed;
          sat::MipVariableProto* dup_var = model->mutable_variables(absorbed);
          dup_var->set_lower_bound(0.0);
          dup_var->set_upper_bound(0.0);
          dup_var->set_is_integer(true);
          dup_var->clear_objective_coefficient();
        }
        classes.push_back(std::move(current_members));
      };

  for (const std::vector<DuplicateColumnsPostsolve::MergedVar>& group :
       raw_groups) {
    if (group.size() < 2) continue;
    lb_sum.Clear();
    ub_sum.Clear();
    base_sum.Clear();
    lb_sum.Add(group[0].lb);
    ub_sum.Add(group[0].ub);
    base_sum.Add(BaseValue(group[0].lb, group[0].ub));
    std::vector<DuplicateColumnsPostsolve::MergedVar> current_members = {
        group[0]};
    for (size_t i = 1; i < group.size(); ++i) {
      const DuplicateColumnsPostsolve::MergedVar& m = group[i];
      const double base = BaseValue(m.lb, m.ub);
      if (FiniteSumWouldOverflowDouble(lb_sum, m.lb) ||
          FiniteSumWouldOverflowDouble(ub_sum, m.ub) ||
          FiniteSumWouldOverflowDouble(base_sum, base)) {
        finalize_class(current_members);
        lb_sum.Clear();
        ub_sum.Clear();
        base_sum.Clear();
        lb_sum.Add(m.lb);
        ub_sum.Add(m.ub);
        base_sum.Add(base);
        current_members = {m};
      } else {
        lb_sum.Add(m.lb);
        ub_sum.Add(m.ub);
        base_sum.Add(base);
        current_members.push_back(m);
      }
    }
    finalize_class(current_members);
  }
  if (classes.empty()) return {};
  absl::c_sort(classes,
               [](const std::vector<DuplicateColumnsPostsolve::MergedVar>& a,
                  const std::vector<DuplicateColumnsPostsolve::MergedVar>& b) {
                 return a[0].var < b[0].var;
               });

  for (int c = 0; c < num_constraints; ++c) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(c);
    const int num_terms = ct->vars().size();
    int new_size = 0;
    for (int i = 0; i < num_terms; ++i) {
      const int var = ct->vars(i);
      if (is_absorbed[var]) continue;
      if (new_size != i) {
        ct->set_vars(new_size, var);
        ct->set_coeffs(new_size, ct->coeffs(i));
      }
      ++new_size;
    }
    if (new_size < num_terms) {
      sat::ResizeConstraintTerms(new_size, ct);
    }
  }

  UpdateSolutionHintForMergedColumns(classes, model);

  if (logger != nullptr) {
    SOLVER_LOG(logger, "[DuplicateColumns] Merged ",
               FormatCounter(num_absorbed), " duplicate variables across ",
               FormatCounter(classes.size()), " equivalence classes.");
  }

  return DuplicateColumnsPostsolve(std::move(classes));
}

}  // namespace operations_research
