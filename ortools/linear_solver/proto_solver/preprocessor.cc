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
#include <numeric>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/graph/connected_components.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/linear_solver/proto_solver/singleton_presolve.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/sparse.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/exact_bound_propagator.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mip_model_wrapper.h"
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

bool MakeBoundsInteger(sat::MipModelProtoWrapper* model, SolverLogger* logger) {
  CHECK(model != nullptr);
  // Tighten the bounds of integer variables strictly inward to integers.
  int64_t num_changed_var_bounds = 0;
  const int num_variables = model->num_variables();
  for (int col = 0; col < num_variables; ++col) {
    const sat::MipVariableProto& var = model->variables(col);
    if (!var.is_integer()) continue;
    const Fractional lb = std::ceil(var.lower_bound()) + 0.0;
    const Fractional ub = std::floor(var.upper_bound()) + 0.0;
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

    const double max_relax = ct.tolerance();
    CHECK(std::isfinite(max_relax) && max_relax >= 0.0) << max_relax;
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
                                           sat::MipModelProtoWrapper* model,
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
  TightSum objective_offset = model->exact_objective_offset();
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

  // The objective offset is stored exactly in `exact_objective_offset()`, so
  // only non-zero postsolve rounding error is charged to
  // `objective_max_rounding_error()`.
  const double old_obj_err = model->objective_max_rounding_error();
  const auto [new_obj_lb, new_obj_ub] = objective_offset.TightBounds();
  if (!std::isfinite(new_obj_lb) || !std::isfinite(new_obj_ub)) {
    return {};
  }
  double objective_error = old_obj_err;
  if (has_obj_postsolve_error) {
    TightSum obj_err_sum;
    obj_err_sum.Add(old_obj_err);
    obj_err_sum.AddProd(obj_postsolve_error);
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
  model->set_exact_objective_offset(std::move(objective_offset));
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
    sat::MipModelProtoWrapper* model, SolverLogger* logger,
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
    sat::MipModelProtoWrapper* model, SolverLogger* logger) {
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
// ExactBoundPropagate
// --------------------------------------------------------

MipPresolveStatus ExactBoundPropagate(
    const sat::SatParameters& params,
    sat::MipModelProtoWrapper* mp_model_wrapper, SolverLogger* logger) {
  const double constraint_tolerance = params.mip_tight_precision();

  // Copy exact variable bounds (snapping integer variable bounds inward). The
  // algorithm works directly on these vectors and writes tightened bounds back
  // at the end.
  const int num_variables = mp_model_wrapper->num_variables();
  std::vector<double> var_lbs(num_variables);
  std::vector<double> var_ubs(num_variables);
  const auto init_var_bounds = [&]() -> bool {
    for (int v = 0; v < num_variables; ++v) {
      const sat::MipVariableProto& var_proto = mp_model_wrapper->variables(v);
      var_lbs[v] = var_proto.lower_bound();
      var_ubs[v] = var_proto.upper_bound();
      if (var_proto.is_integer()) {
        var_lbs[v] = std::ceil(var_lbs[v]);
        var_ubs[v] = std::floor(var_ubs[v]);
      }
      if (var_lbs[v] > var_ubs[v]) {
        if (logger != nullptr) {
          SOLVER_LOG(
              logger, "Variable ", v,
              " has infeasible bound at the beginning of ExactPresolve: [",
              var_proto.lower_bound(), ",", var_proto.upper_bound(), "]");
        }
        return false;
      }
    }
    return true;
  };
  if (!init_var_bounds()) return MipPresolveStatus::kInfeasible;

  const int num_constraints = mp_model_wrapper->num_constraints();
  sat::BoundPropagatorParameters prop_params{
      .enable_dual_reasoning =
          params.mip_presolve_restrict_bounds() &&
          !params.keep_all_feasible_solutions_in_presolve(),
      .propagation_update_threshold = 0.0,
      .constraint_tolerance = constraint_tolerance,
      .non_objective_var_tightening_limit = 1e4,
      .max_iterations = 1 + 60 * static_cast<uint64_t>(num_constraints),
  };

  // TODO(user): We probably want to explicitly support a time limit here.
  TimeLimit time_limit;
  MipPresolveStatus status = PropagateExactBounds(
      *mp_model_wrapper, prop_params, absl::MakeSpan(var_lbs),
      absl::MakeSpan(var_ubs), -kInfinity, kInfinity, &time_limit);
  bool retried_with_ct_tolerance = false;
  if (status == MipPresolveStatus::kInfeasible) {
    bool has_larger_ct_tolerance = false;
    for (int c = 0; c < num_constraints; ++c) {
      if (mp_model_wrapper->constraints(c).tolerance() > constraint_tolerance) {
        has_larger_ct_tolerance = true;
        break;
      }
    }
    if (has_larger_ct_tolerance) {
      CHECK(init_var_bounds());
      prop_params.use_per_constraint_tolerance = true;
      retried_with_ct_tolerance = true;
      status = PropagateExactBounds(
          *mp_model_wrapper, prop_params, absl::MakeSpan(var_lbs),
          absl::MakeSpan(var_ubs), -kInfinity, kInfinity, &time_limit);
    }
  }
  if (StatusIsClosed(status)) {
    return status;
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
    DCHECK_GE(var_lbs[v], var_proto->lower_bound());
    DCHECK_LE(var_ubs[v], var_proto->upper_bound());
    const bool was_unfixed =
        var_proto->lower_bound() < var_proto->upper_bound();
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
      SOLVER_LOG(logger, "[ExactBoundPropagation] ", FormatCounter(num_changed),
                 " bounds were tightened (", FormatCounter(num_fixed),
                 " variables fixed). Max change ",
                 RoundTripDoubleFormat(max_change), ". All variables in [",
                 min_of_all_domains, ",", max_of_all_domains, "]",
                 retried_with_ct_tolerance
                     ? " (retried with per-constraint tolerances)."
                     : ".");
    }
    return MipPresolveStatus::kReduced;
  }
  return MipPresolveStatus::kUnchanged;
}

// --------------------------------------------------------
// MergeExactDuplicateRows
// --------------------------------------------------------

namespace {

struct RowTerm {
  int var;
  double coeff;

  bool operator==(const RowTerm& other) const {
    return var == other.var && coeff == other.coeff;
  }

  template <typename H>
  friend H AbslHashValue(H h, const RowTerm& t) {
    return H::combine(std::move(h), t.var, t.coeff);
  }
};

struct EnfTerm {
  int var;
  int64_t value;

  bool operator==(const EnfTerm& other) const {
    return var == other.var && value == other.value;
  }

  template <typename H>
  friend H AbslHashValue(H h, const EnfTerm& t) {
    return H::combine(std::move(h), t.var, t.value);
  }
};

struct RowKey {
  // Points into `canonical_terms` and `canonical_enfs`, which outlive the map.
  absl::Span<const RowTerm> terms;
  absl::Span<const EnfTerm> enforcements;

  bool operator==(const RowKey& other) const {
    return terms == other.terms && enforcements == other.enforcements;
  }

  template <typename H>
  friend H AbslHashValue(H h, const RowKey& key) {
    return H::combine(std::move(h), key.terms, key.enforcements);
  }
};

}  // namespace

MipPresolveStatus MergeExactDuplicateRows(sat::MipModelProtoWrapper* model,
                                          SolverLogger* logger) {
  CHECK(model != nullptr);
  const int num_constraints = model->num_constraints();
  if (num_constraints < 2) return MipPresolveStatus::kUnchanged;

  // Normalize -0.0 to +0.0 so hash keys and bounds match regardless of sign.
  const auto normalize_zero = [](double x) { return x == 0.0 ? 0.0 : x; };

  sat::CompactVectorVectorBuilder<int, RowTerm> terms_builder;
  sat::CompactVectorVectorBuilder<int, EnfTerm> enf_builder;
  std::vector<bool> row_eligible(num_constraints, false);
  std::vector<bool> row_negated(num_constraints, false);
  std::vector<int> row_exp(num_constraints, 0);
  std::vector<RowTerm> scratch_terms;
  std::vector<EnfTerm> scratch_enf;

  for (int c = 0; c < num_constraints; ++c) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(c);
    if (ct.lower_bound() == -kInfinity && ct.upper_bound() == kInfinity) {
      continue;
    }
    DCHECK_EQ(ct.vars().size(), ct.coeffs().size());
    DCHECK_EQ(ct.enforcement_vars().size(), ct.enforcement_values().size());

    scratch_terms.clear();
    int min_exp = std::numeric_limits<int>::max();
    int max_exp = std::numeric_limits<int>::min();
    const int num_terms = ct.vars().size();
    for (int i = 0; i < num_terms; ++i) {
      const double coeff = ct.coeffs(i);
      if (coeff == 0.0) continue;
      const int var = ct.vars(i);
      const sat::MipVariableProto& var_proto = model->variables(var);
      if (var_proto.lower_bound() == 0.0 && var_proto.upper_bound() == 0.0) {
        continue;
      }
      scratch_terms.push_back({.var = var, .coeff = coeff});
      int e = 0;
      std::frexp(std::abs(coeff), &e);
      min_exp = std::min(min_exp, e);
      max_exp = std::max(max_exp, e);
    }
    if (scratch_terms.empty()) continue;

    absl::c_sort(scratch_terms, [](const RowTerm& a, const RowTerm& b) {
      return a.var < b.var;
    });

    // Normalize sign and, when all term exponents lie within [-1021, 1021],
    // shift by the midpoint exponent so every canonical coefficient stays
    // normal and bit-exact (avoiding overflow and subnormal rounding).
    const bool negated = scratch_terms[0].coeff < 0.0;
    const int exp = (min_exp >= -1021 && max_exp <= 1021)
                        ? min_exp + (max_exp - min_exp) / 2
                        : 0;

    scratch_enf.clear();
    const int num_enf = ct.enforcement_vars().size();
    for (int i = 0; i < num_enf; ++i) {
      scratch_enf.push_back(
          {.var = ct.enforcement_vars(i), .value = ct.enforcement_values(i)});
    }
    absl::c_sort(scratch_enf, [](const EnfTerm& a, const EnfTerm& b) {
      return a.var != b.var ? a.var < b.var : a.value < b.value;
    });
    scratch_enf.erase(std::unique(scratch_enf.begin(), scratch_enf.end()),
                      scratch_enf.end());

    row_negated[c] = negated;
    row_exp[c] = exp;
    for (RowTerm& t : scratch_terms) {
      const double signed_c = negated ? -t.coeff : t.coeff;
      t.coeff = normalize_zero(std::ldexp(signed_c, -exp));
      terms_builder.Add(c, t);
    }
    for (const EnfTerm& e : scratch_enf) {
      enf_builder.Add(c, e);
    }
    row_eligible[c] = true;
  }

  const sat::CompactVectorVector<int, RowTerm> canonical_terms(
      std::move(terms_builder), num_constraints);
  const sat::CompactVectorVector<int, EnfTerm> canonical_enfs(
      std::move(enf_builder), num_constraints);

  const auto scale_bound_exact = [&](double b,
                                     int exp) -> std::optional<double> {
    if (!std::isfinite(b) || b == 0.0 || exp == 0) return normalize_zero(b);
    const double scaled = std::ldexp(b, exp);
    if (!std::isfinite(scaled) || std::ldexp(scaled, -exp) != b) {
      return std::nullopt;
    }
    return normalize_zero(scaled);
  };
  const auto scale_tol_down = [](double tol, int exp) -> double {
    if (tol == 0.0 || exp == 0) return tol;
    const double scaled = std::ldexp(tol, exp);
    if (!std::isfinite(scaled)) return kInfinity;
    // Step down 1 ULP if negative `exp` caused subnormal rounding upward, so
    // `scaled <= 2^exp * tol` in exact real arithmetic.
    if (std::ldexp(scaled, -exp) > tol) return std::nextafter(scaled, 0.0);
    return scaled;
  };

  absl::flat_hash_map<RowKey, int> rep_by_key;
  rep_by_key.reserve(num_constraints);
  int64_t num_merged = 0;
  int64_t num_feasibility_repairs = 0;

  for (int c = 0; c < num_constraints; ++c) {
    if (!row_eligible[c]) continue;
    const RowKey key{.terms = canonical_terms[c],
                     .enforcements = canonical_enfs[c]};
    const auto [it, inserted] = rep_by_key.try_emplace(key, c);
    if (inserted) continue;

    const int rep = it->second;
    sat::EnforcedLinearConstraintProto* rep_ct =
        model->mutable_constraints(rep);
    const sat::EnforcedLinearConstraintProto& dup_ct = model->constraints(c);
    const bool flip = row_negated[c] != row_negated[rep];
    const int delta_exp = row_exp[rep] - row_exp[c];
    const std::optional<double> dup_lb_opt = scale_bound_exact(
        flip ? -dup_ct.upper_bound() : dup_ct.lower_bound(), delta_exp);
    const std::optional<double> dup_ub_opt = scale_bound_exact(
        flip ? -dup_ct.lower_bound() : dup_ct.upper_bound(), delta_exp);
    if (!dup_lb_opt.has_value() || !dup_ub_opt.has_value()) continue;

    const double dup_lb = *dup_lb_opt;
    const double dup_ub = *dup_ub_opt;
    const double rep_lb = rep_ct->lower_bound();
    const double rep_ub = rep_ct->upper_bound();
    const double rep_tol = rep_ct->tolerance();
    const double dup_tol = scale_tol_down(dup_ct.tolerance(), delta_exp);
    DCHECK(std::isfinite(rep_tol) && rep_tol >= 0.0);
    DCHECK(dup_tol >= 0.0);

    double new_lb = std::max(rep_lb, dup_lb);
    double new_ub = std::min(rep_ub, dup_ub);
    bool repaired_feasibility = false;
    if (!AreBoundsValid(new_lb, new_ub)) {
      if (!rep_ct->enforcement_vars().empty()) continue;
      if (!std::isfinite(new_lb) || !std::isfinite(new_ub)) {
        return MipPresolveStatus::kInfeasible;
      }
      if (!std::isfinite(dup_tol)) continue;
      const double feas_lo =
          std::max(ExactSumUb(rep_lb, -rep_tol), ExactSumUb(dup_lb, -dup_tol));
      const double feas_hi =
          std::min(ExactSumLb(rep_ub, rep_tol), ExactSumLb(dup_ub, dup_tol));
      if (feas_lo > feas_hi) {
        // Leave unmerged if the exact outer intervals intersect strictly
        // between two adjacent doubles; otherwise prove infeasibility.
        for (const auto [lb, lb_tol] :
             {std::pair{rep_lb, rep_tol}, std::pair{dup_lb, dup_tol}}) {
          if (!std::isfinite(lb)) continue;
          for (const auto [ub, ub_tol] :
               {std::pair{rep_ub, rep_tol}, std::pair{dup_ub, dup_tol}}) {
            if (!std::isfinite(ub)) continue;
            TightSum gap;
            gap.Add(lb).Add(-lb_tol).Add(-ub).Add(-ub_tol);
            if (gap > 0.0) return MipPresolveStatus::kInfeasible;
          }
        }
        continue;
      }
      const double repaired =
          std::clamp(std::midpoint(new_ub, new_lb), feas_lo, feas_hi) + 0.0;
      new_lb = repaired;
      new_ub = repaired;
      repaired_feasibility = true;
    }

    // Do not merge two one-sided constraints into a strictly ranged two-sided
    // constraint (`lb < ub`): ExtractEnforcementLiterals() only handles
    // one-sided constraints, so combining opposite-side big-M pairs here
    // currently prevents enforcement extraction.
    const bool rep_two_sided = std::isfinite(rep_lb) && std::isfinite(rep_ub);
    const bool dup_two_sided = std::isfinite(dup_lb) && std::isfinite(dup_ub);
    if (!rep_two_sided && !dup_two_sided && std::isfinite(new_lb) &&
        std::isfinite(new_ub) && new_lb < new_ub) {
      continue;
    }

    // Choose the largest finite `new_tol` (capped by input tolerances) such
    // that `new_lb - new_tol >= lb_i - tol_i` and
    // `new_ub + new_tol <= ub_i + tol_i` hold in exact real arithmetic for both
    // constraints.
    double max_tol =
        std::isfinite(dup_tol) ? std::max(rep_tol, dup_tol) : rep_tol;
    if (std::isfinite(rep_lb)) {
      max_tol =
          std::min(max_tol, ExactSumLb(ExactSumLb(new_lb, -rep_lb), rep_tol));
    }
    if (std::isfinite(dup_lb) && std::isfinite(dup_tol)) {
      max_tol =
          std::min(max_tol, ExactSumLb(ExactSumLb(new_lb, -dup_lb), dup_tol));
    }
    if (std::isfinite(rep_ub)) {
      max_tol =
          std::min(max_tol, ExactSumLb(ExactSumLb(rep_ub, -new_ub), rep_tol));
    }
    if (std::isfinite(dup_ub) && std::isfinite(dup_tol)) {
      max_tol =
          std::min(max_tol, ExactSumLb(ExactSumLb(dup_ub, -new_ub), dup_tol));
    }
    const double new_tol = std::max(0.0, max_tol);

    rep_ct->set_lower_bound(new_lb);
    rep_ct->set_upper_bound(new_ub);
    if (new_tol != rep_tol) rep_ct->set_tolerance(new_tol);
    sat::ClearConstraintToAlwaysTrue(model->mutable_constraints(c));
    ++num_merged;
    if (repaired_feasibility) ++num_feasibility_repairs;
  }

  if (num_merged > 0) {
    if (logger != nullptr) {
      SOLVER_LOG(
          logger, "[DuplicateRows] Merged ", FormatCounter(num_merged),
          " duplicate constraints",
          num_feasibility_repairs > 0
              ? absl::StrCat(" (", FormatCounter(num_feasibility_repairs),
                             " feasibility repairs)")
              : "",
          ".");
    }
    return MipPresolveStatus::kReduced;
  }
  return MipPresolveStatus::kUnchanged;
}

// --------------------------------------------------------
// SubstituteExactEquivalentVariables
// --------------------------------------------------------

namespace {

// Returns `a + b` when it is finite and bit-exact in IEEE-754 double, else
// `std::nullopt`.
std::optional<double> SumIfExactAndFinite(double a, double b) {
  if (!std::isfinite(a) || !std::isfinite(b)) return std::nullopt;
  const auto [lo, hi] = SumBounds(a, b);
  if (lo != hi || !std::isfinite(lo)) return std::nullopt;
  return lo + 0.0;
}

inline std::pair<int, int> TermLocks(double lb, double ub, double coeff) {
  const int down =
      (std::isfinite(lb) && coeff > 0.0) + (std::isfinite(ub) && coeff < 0.0);
  const int up =
      (std::isfinite(ub) && coeff > 0.0) + (std::isfinite(lb) && coeff < 0.0);
  return {down, up};
}

struct TwoTerms {
  int v0;
  double c0;
  int v1;
  double c1;
};

// Extracts the two non-zero terms on non-zero-fixed variables of an unenforced
// row `ct`, or returns `std::nullopt` if the row does not have exactly two such
// terms on distinct variables.
std::optional<TwoTerms> ExtractTwoTerms(
    const sat::MipModelProtoWrapper& model,
    const sat::EnforcedLinearConstraintProto& ct) {
  if (!ct.enforcement_vars().empty()) return std::nullopt;
  if (ct.lower_bound() == -kInfinity && ct.upper_bound() == kInfinity) {
    return std::nullopt;
  }
  int count = 0;
  TwoTerms terms{};
  const int num_terms = ct.vars().size();
  for (int i = 0; i < num_terms; ++i) {
    const double coeff = ct.coeffs(i);
    if (coeff == 0.0) continue;
    const int var = ct.vars(i);
    const sat::MipVariableProto& var_proto = model.variables(var);
    if (var_proto.lower_bound() == 0.0 && var_proto.upper_bound() == 0.0) {
      continue;
    }
    if (count == 0) {
      terms.v0 = var;
      terms.c0 = coeff;
    } else if (count == 1) {
      terms.v1 = var;
      terms.c1 = coeff;
    } else {
      return std::nullopt;
    }
    ++count;
  }
  if (count != 2 || terms.v0 == terms.v1) return std::nullopt;
  return terms;
}

struct SubstitutionCandidate {
  int row;
  TwoTerms terms;
};

// Lazily-built spanning-forest index used on the conflict path of
// `SubstituteExactEquivalentVariables()` to find the unique path between two
// conflicting variables and repair row bounds in-place within `tolerance()`.
class EqualityForestRepairer {
 public:
  EqualityForestRepairer(int num_vars,
                         absl::Span<const SubstitutionCandidate> tree_edges)
      : seen_stamp_(num_vars, 0), parent_(num_vars) {
    sat::CompactVectorVectorBuilder<int, Adj> adj_builder;
    for (const SubstitutionCandidate& e : tree_edges) {
      adj_builder.Add(
          e.terms.v0,
          {.neighbor = e.terms.v1, .row = e.row, .coeff = e.terms.c1});
      adj_builder.Add(
          e.terms.v1,
          {.neighbor = e.terms.v0, .row = e.row, .coeff = e.terms.c0});
    }
    tree_adj_.ResetFromBuilder(std::move(adj_builder), num_vars);
  }

  // Tries to expand `[0, 0]` bounds outward along the unique spanning-tree path
  // from `v_hi` to `v_lo` to allow
  // `sign(v_lo) * x[v_lo] - sign(v_hi) * x[v_hi]` to reach `gap > 0` within the
  // path rows' `tolerance()` budgets. Returns true if repaired in-place, or
  // false without modifying `model` if the path cannot cover `gap`.
  bool TryRepairPath(sat::MipModelProtoWrapper* model,
                     DenseConnectedComponentsFinder* components, int rep,
                     int v_hi, int v_lo, const TightSum& gap) {
    DCHECK_NE(v_hi, v_lo);
    DCHECK_GT(gap, 0.0);

    ++current_stamp_;
    queue_.clear();
    queue_.push_back(v_hi);
    seen_stamp_[v_hi] = current_stamp_;
    bool found = false;
    for (size_t head = 0; head < queue_.size() && !found; ++head) {
      const int u = queue_[head];
      for (const Adj& adj : tree_adj_[u]) {
        if (seen_stamp_[adj.neighbor] == current_stamp_) continue;
        seen_stamp_[adj.neighbor] = current_stamp_;
        parent_[adj.neighbor] = {
            .neighbor = u, .row = adj.row, .coeff = adj.coeff};
        if (adj.neighbor == v_lo) {
          found = true;
          break;
        }
        queue_.push_back(adj.neighbor);
      }
    }
    DCHECK(found);

    const bool rep_pos_is_smaller =
        components->FindRoot(2 * rep) < components->FindRoot(2 * rep + 1);
    const auto var_sign = [&](int v) -> double {
      return ((components->FindRoot(2 * v) < components->FindRoot(2 * v + 1)) ==
              rep_pos_is_smaller)
                 ? 1.0
                 : -1.0;
    };

    struct PathEdge {
      int row;
      double abs_coeff;
      double tol;
      double q_lo;
      bool expand_upper;
    };
    std::vector<PathEdge> path_edges;
    for (int curr = v_lo; curr != v_hi; curr = parent_[curr].neighbor) {
      const int row = parent_[curr].row;
      const double c_curr = parent_[curr].coeff;
      const double abs_coeff = std::abs(c_curr);
      const double tol = model->constraints(row).tolerance();
      DCHECK(std::isfinite(tol) && tol >= 0.0);
      const double q_lo = ExactQuotientLb(tol, abs_coeff);
      // Edges with `q_lo == 0` have `tol / abs_coeff < DBL_TRUE_MIN`, so they
      // can never cover any positive double residual.
      if (q_lo == 0.0) continue;
      // Along step `prev -> curr`, `c_curr * x_curr + c_prev * x_prev =
      // (c_curr * s_curr) * (s_curr * x_curr - s_prev * x_prev)`, so allowing a
      // positive shift in `s_curr * x_curr - s_prev * x_prev` expands the upper
      // bound iff `c_curr * s_curr > 0`.
      path_edges.push_back({.row = row,
                            .abs_coeff = abs_coeff,
                            .tol = tol,
                            .q_lo = q_lo,
                            .expand_upper = (c_curr * var_sign(curr) > 0.0)});
    }

    // Prefer edges with larger scaled tolerance capacity to touch as few rows
    // as possible. Tie-break by row index for determinism.
    absl::c_sort(path_edges, [](const PathEdge& a, const PathEdge& b) {
      if (a.q_lo != b.q_lo) return a.q_lo > b.q_lo;
      return a.row < b.row;
    });

    // Check greedy coverage first so a failed integer-bracketing attempt leaves
    // shared edges untouched for the alternate bracketing integer.
    TightSum remaining = gap;
    int num_edits = 0;
    double last_delta = 0.0;
    for (const PathEdge& edge : path_edges) {
      const double needed_delta =
          ExactProdUb(edge.abs_coeff, remaining.TightUpperBound());
      if (needed_delta <= edge.tol) {
        DCHECK_GT(needed_delta, 0.0);
        last_delta = needed_delta;
        ++num_edits;
        remaining.Clear();
        break;
      }
      last_delta = edge.tol;
      ++num_edits;
      remaining.Add(-edge.q_lo);
      if (remaining <= 0.0) break;
    }
    if (remaining > 0.0) return false;

    for (int i = 0; i < num_edits; ++i) {
      const PathEdge& edge = path_edges[i];
      const bool is_last = (i + 1 == num_edits);
      const double delta = is_last ? last_delta : edge.tol;
      const double new_tol = is_last ? ExactSumLb(edge.tol, -delta) : 0.0;
      sat::EnforcedLinearConstraintProto* ct =
          model->mutable_constraints(edge.row);
      DCHECK_EQ(ct->lower_bound(), 0.0);
      DCHECK_EQ(ct->upper_bound(), 0.0);
      DCHECK_GT(delta, 0.0);
      DCHECK_GE(new_tol, 0.0);
      if (edge.expand_upper) {
        ct->set_upper_bound(delta);
      } else {
        ct->set_lower_bound(-delta);
      }
      if (new_tol == 0.0) {
        ct->clear_tolerance();
      } else {
        ct->set_tolerance(new_tol);
      }
    }
    return true;
  }

 private:
  struct Adj {
    int neighbor;
    int row;
    // Coefficient of `neighbor` (in `tree_adj_`) or of the child (in `parent_`)
    // in `row`.
    double coeff;
  };

  sat::CompactVectorVector<int, Adj> tree_adj_;
  std::vector<int> seen_stamp_;
  int current_stamp_ = 0;
  std::vector<Adj> parent_;
  std::vector<int> queue_;
};

// Per-variable state tracked across a batch round of
// `SubstituteExactEquivalentVariables()`.
struct VariableInfo {
  // Constraint lock counts across all active rows in the current round:
  // `down_locks` counts constraints that can be violated by decreasing the
  // variable, and `up_locks` counts those violated by increasing it.
  int down_locks = 0;
  int up_locks = 0;
  // Whether the variable appears as an enforcement literal of any active row
  // (never eliminated so enforcement semantics stay untouched).
  bool is_enforcement = false;

  // Planned substitution `var = target_sign * target_var` in the current round,
  // or `target_var == -1` if the variable is not being eliminated.
  int target_var = -1;
  double target_sign = 1.0;

  // Representative state: if `skip_representative` becomes true (e.g. an
  // inexact objective or row-term merge, or a repaired bound conflict), every
  // planned substitution targeting this variable is aborted for the current
  // round. `repaired_conflict` marks that a bound conflict on this component
  // was already handled in this round so its spanning tree is stale.
  bool is_representative_changed = false;
  bool skip_representative = false;
  bool repaired_conflict = false;
  // Unrounded intersected bounds (in the representative's sign frame, with
  // individual integer variables already rounded to their effective integer
  // domains) and the source variable that established each bound.
  double raw_lb = 0.0;
  double raw_ub = 0.0;
  int lb_source = -1;
  int ub_source = -1;
  double new_max_distance_to_integer = 0.0;
  double accumulated_objective = 0.0;

  // Per-row scratch fields used with a monotonically increasing `current_stamp`
  // to detect and merge duplicate representative terms in O(row_len).
  int row_stamp = 0;
  double row_coeff = 0.0;
  int row_pos = -1;
};

}  // namespace

void VariableSubstitutionPostsolve::Postsolve(
    absl::Span<double> solution) const {
  const int solution_size = solution.size();
  for (int i = substitutions_.size(); --i >= 0;) {
    const Substitution& sub = substitutions_[i];
    CHECK_GE(sub.var, 0);
    CHECK_LT(sub.var, solution_size);
    CHECK_GE(sub.target_var, 0);
    CHECK_LT(sub.target_var, solution_size);
    solution[sub.var] = sub.scale * solution[sub.target_var] + 0.0;
  }
}

MipPresolveStatus SubstituteExactEquivalentVariables(
    sat::MipModelProtoWrapper* absl_nonnull model,
    VariableSubstitutionPostsolve* absl_nonnull postsolve, SolverLogger* logger,
    const bool allow_dual_reductions) {
  *postsolve = VariableSubstitutionPostsolve();

  const int num_vars = model->num_variables();
  const int num_rows = model->num_constraints();
  if (num_vars < 2 || num_rows == 0) return MipPresolveStatus::kUnchanged;

  std::vector<VariableInfo> var_info(num_vars);
  std::vector<SubstitutionCandidate> substitution_candidates;
  std::vector<SubstitutionCandidate> tree_edges;
  std::vector<int> component_representative;
  int current_stamp = 0;
  std::vector<int> out_vars;
  std::vector<double> out_coeffs;

  std::vector<VariableSubstitutionPostsolve::Substitution> substitutions;
  int64_t num_equality_substitutions = 0;
  int64_t num_single_lock_substitutions = 0;
  int64_t num_feasibility_repairs = 0;

  const auto is_better_representative = [&](int var_a, int var_b) -> bool {
    if (var_info[var_a].is_enforcement != var_info[var_b].is_enforcement) {
      return var_info[var_a].is_enforcement;
    }
    const bool a_is_integer = model->variables(var_a).is_integer();
    const bool b_is_integer = model->variables(var_b).is_integer();
    if (a_is_integer != b_is_integer) return a_is_integer;
    return var_a < var_b;
  };

  for (int round = 0; round < 8; ++round) {
    for (VariableInfo& info : var_info) {
      info.down_locks = 0;
      info.up_locks = 0;
      info.is_enforcement = false;
    }
    substitution_candidates.clear();
    tree_edges.clear();

    // Signed equivalence graph over nodes `2 * v` (+v) and `2 * v + 1` (-v),
    // allocated lazily only when a `+/-X == +/-Y` row is found.
    DenseConnectedComponentsFinder components;
    for (int r = 0; r < num_rows; ++r) {
      const sat::EnforcedLinearConstraintProto& ct = model->constraints(r);
      const double lb = ct.lower_bound();
      const double ub = ct.upper_bound();
      if (lb == -kInfinity && ub == kInfinity) continue;
      for (const int enf_var : ct.enforcement_vars()) {
        var_info[enf_var].is_enforcement = true;
      }
      const int num_terms = ct.vars().size();
      for (int i = 0; i < num_terms; ++i) {
        const double coeff = ct.coeffs(i);
        if (coeff == 0.0) continue;
        const auto [down_lock, up_lock] = TermLocks(lb, ub, coeff);
        var_info[ct.vars(i)].down_locks += down_lock;
        var_info[ct.vars(i)].up_locks += up_lock;
      }
      const std::optional<TwoTerms> two_terms = ExtractTwoTerms(*model, ct);
      if (!two_terms.has_value() ||
          std::abs(two_terms->c0) != std::abs(two_terms->c1)) {
        continue;
      }
      if (lb == 0.0 && ub == 0.0) {
        if (components.GetNumberOfNodes() == 0) {
          components.SetNumberOfNodes(2 * num_vars);
        }
        const int literal0 = 2 * two_terms->v0;
        const int literal1 = 2 * two_terms->v1;
        // Skip redundant or contradictory closing edges so `+v` and `-v` stay
        // in disjoint mirror components (any closing `v == -v` row remains and
        // rewrites to `+/-2 * rep == 0`).
        if (components.Connected(literal0, literal1) ||
            components.Connected(literal0, literal1 ^ 1)) {
          continue;
        }
        const int target1 =
            (two_terms->c0 == two_terms->c1) ? (literal1 ^ 1) : literal1;
        components.AddEdge(literal0, target1);
        components.AddEdge(literal0 ^ 1, target1 ^ 1);
        tree_edges.push_back({.row = r, .terms = *two_terms});
      } else if (allow_dual_reductions && ((lb == 0.0 && !std::isfinite(ub)) ||
                                           (ub == 0.0 && !std::isfinite(lb)))) {
        substitution_candidates.push_back({.row = r, .terms = *two_terms});
      }
    }
    const bool has_equality_graph = components.GetNumberOfNodes() > 0;
    if (!has_equality_graph && substitution_candidates.empty()) break;

    for (int var = 0; var < num_vars; ++var) {
      VariableInfo& info = var_info[var];
      info.target_var = -1;
      info.is_representative_changed = false;
      info.skip_representative = false;
      info.repaired_conflict = false;
      const sat::MipVariableProto& var_proto = model->variables(var);
      info.raw_lb = var_proto.lower_bound();
      info.raw_ub = var_proto.upper_bound();
      if (var_proto.is_integer()) {
        info.raw_lb = std::ceil(info.raw_lb) + 0.0;
        info.raw_ub = std::floor(info.raw_ub) + 0.0;
      }
      info.lb_source = var;
      info.ub_source = var;
      info.new_max_distance_to_integer =
          var_proto.maximum_distance_to_integer();
      info.accumulated_objective = var_proto.objective_coefficient();
    }

    int64_t round_repairs = 0;
    // Lazily built once per round only if a bound conflict needs tolerance
    // repair along the spanning forest.
    std::optional<EqualityForestRepairer> forest_repairer;
    const auto get_forest_repairer = [&]() -> EqualityForestRepairer& {
      if (!forest_repairer.has_value()) {
        forest_repairer.emplace(num_vars, tree_edges);
      }
      return *forest_repairer;
    };

    // 1) Collect substitutions from `+/-X == +/-Y` equivalence classes.
    if (has_equality_graph) {
      component_representative.assign(2 * num_vars, -1);
      for (int var = 0; var < num_vars; ++var) {
        const int pos_root = components.FindRoot(2 * var);
        const int neg_root = components.FindRoot(2 * var + 1);
        DCHECK_NE(pos_root, neg_root);
        const int component = std::min(pos_root, neg_root);
        if (component_representative[component] < 0 ||
            is_better_representative(var,
                                     component_representative[component])) {
          component_representative[component] = var;
        }
      }
      for (int var = 0; var < num_vars; ++var) {
        const int pos_root = components.FindRoot(2 * var);
        const int neg_root = components.FindRoot(2 * var + 1);
        const int rep = component_representative[std::min(pos_root, neg_root)];
        if (rep == var || var_info[var].is_enforcement) continue;
        VariableInfo& rep_info = var_info[rep];
        if (rep_info.repaired_conflict) continue;
        const sat::MipVariableProto& var_proto = model->variables(var);
        const sat::MipVariableProto& rep_proto = model->variables(rep);
        if (var_proto.is_integer() && !rep_proto.is_integer()) continue;

        if (!AreBoundsValid(rep_info.raw_lb, rep_info.raw_ub) ||
            !AreBoundsValid(var_info[var].raw_lb, var_info[var].raw_ub)) {
          return MipPresolveStatus::kInfeasible;
        }

        const double sign =
            ((pos_root < neg_root) ==
             (components.FindRoot(2 * rep) < components.FindRoot(2 * rep + 1)))
                ? 1.0
                : -1.0;
        var_info[var].target_var = rep;
        var_info[var].target_sign = sign;
        rep_info.is_representative_changed = true;

        const double mapped_lb =
            sign > 0.0 ? var_info[var].raw_lb : -var_info[var].raw_ub + 0.0;
        const double mapped_ub =
            sign > 0.0 ? var_info[var].raw_ub : -var_info[var].raw_lb + 0.0;
        double candidate_lb = rep_info.raw_lb;
        int candidate_lb_source = rep_info.lb_source;
        if (mapped_lb > candidate_lb) {
          candidate_lb = mapped_lb;
          candidate_lb_source = var;
        }
        double candidate_ub = rep_info.raw_ub;
        int candidate_ub_source = rep_info.ub_source;
        if (mapped_ub < candidate_ub) {
          candidate_ub = mapped_ub;
          candidate_ub_source = var;
        }

        if (!AreBoundsValid(candidate_lb, candidate_ub)) {
          TightSum gap;
          gap.Add(candidate_lb).Add(-candidate_ub);
          if (!get_forest_repairer().TryRepairPath(model, &components, rep,
                                                   /*v_hi=*/candidate_ub_source,
                                                   /*v_lo=*/candidate_lb_source,
                                                   gap)) {
            return MipPresolveStatus::kInfeasible;
          }
          ++round_repairs;
          ++num_feasibility_repairs;
          rep_info.repaired_conflict = true;
          rep_info.skip_representative = true;
          continue;
        }

        if (rep_proto.is_integer()) {
          const double snapped_lb = std::ceil(candidate_lb) + 0.0;
          const double snapped_ub = std::floor(candidate_ub) + 0.0;
          if (snapped_lb > snapped_ub) {
            // No integer lies in `[candidate_lb, candidate_ub]`, so both bounds
            // are strictly fractional and come from non-representative
            // continuous variables, with `snapped_ub = floor(candidate_lb)` and
            // `snapped_lb = ceil(candidate_ub)` bracketing them inside `rep`'s
            // integer domain. Try the closer integer first.
            DCHECK_NE(candidate_lb_source, rep);
            DCHECK_NE(candidate_ub_source, rep);
            DCHECK_EQ(snapped_ub, std::floor(candidate_lb));
            DCHECK_EQ(snapped_lb, std::ceil(candidate_ub));
            DCHECK_GE(snapped_ub, std::ceil(rep_proto.lower_bound()));
            DCHECK_LE(snapped_lb, std::floor(rep_proto.upper_bound()));

            TightSum gap_lo;
            gap_lo.Add(candidate_lb).Add(-snapped_ub);
            TightSum gap_hi;
            gap_hi.Add(snapped_lb).Add(-candidate_ub);
            TightSum diff = gap_lo;
            diff.AddProd(gap_hi, /*negate=*/true);

            EqualityForestRepairer& repairer = get_forest_repairer();
            const auto try_lo = [&]() {
              return repairer.TryRepairPath(
                  model, &components, rep,
                  /*v_hi=*/rep, /*v_lo=*/candidate_lb_source, gap_lo);
            };
            const auto try_hi = [&]() {
              return repairer.TryRepairPath(model, &components, rep,
                                            /*v_hi=*/candidate_ub_source,
                                            /*v_lo=*/rep, gap_hi);
            };
            const bool repaired =
                (diff <= 0.0) ? (try_lo() || try_hi()) : (try_hi() || try_lo());
            if (!repaired) return MipPresolveStatus::kInfeasible;
            ++round_repairs;
            ++num_feasibility_repairs;
            rep_info.repaired_conflict = true;
            rep_info.skip_representative = true;
            continue;
          }
        }

        rep_info.raw_lb = candidate_lb;
        rep_info.lb_source = candidate_lb_source;
        rep_info.raw_ub = candidate_ub;
        rep_info.ub_source = candidate_ub_source;
        if (!rep_proto.is_integer()) {
          rep_info.new_max_distance_to_integer =
              std::min(rep_info.new_max_distance_to_integer,
                       var_proto.maximum_distance_to_integer());
        }
        const std::optional<double> obj_sum =
            SumIfExactAndFinite(rep_info.accumulated_objective,
                                sign * var_proto.objective_coefficient());
        if (!obj_sum.has_value()) {
          rep_info.skip_representative = true;
          continue;
        }
        rep_info.accumulated_objective = *obj_sum;
      }
    }

    // 2) Collect disjoint single-lock continuous substitutions `X = +/-Y`.
    for (const SubstitutionCandidate& candidate : substitution_candidates) {
      const TwoTerms& two_terms = candidate.terms;
      if (has_equality_graph && (components.GetSize(2 * two_terms.v0) > 1 ||
                                 components.GetSize(2 * two_terms.v1) > 1)) {
        continue;
      }
      const sat::EnforcedLinearConstraintProto& ct =
          model->constraints(candidate.row);
      for (const bool first : {true, false}) {
        const int var = first ? two_terms.v0 : two_terms.v1;
        const int target = first ? two_terms.v1 : two_terms.v0;
        const double var_coeff = first ? two_terms.c0 : two_terms.c1;
        const double target_coeff = first ? two_terms.c1 : two_terms.c0;
        VariableInfo& info = var_info[var];
        VariableInfo& target_info = var_info[target];
        if (info.target_var >= 0 || info.is_representative_changed ||
            target_info.target_var >= 0 || info.is_enforcement) {
          continue;
        }
        const sat::MipVariableProto& var_proto = model->variables(var);
        if (var_proto.is_integer() ||
            var_proto.maximum_distance_to_integer() < 0.5 ||
            !AreBoundsValid(var_proto.lower_bound(), var_proto.upper_bound()) ||
            var_proto.lower_bound() == var_proto.upper_bound()) {
          continue;
        }
        const auto [down_lock, up_lock] =
            TermLocks(ct.lower_bound(), ct.upper_bound(), var_coeff);
        const double var_objective = var_proto.objective_coefficient();
        if (!((var_objective >= 0.0 && info.down_locks == 1 &&
               down_lock == 1) ||
              (var_objective <= 0.0 && info.up_locks == 1 && up_lock == 1))) {
          continue;
        }
        const double scale = (var_coeff == target_coeff) ? -1.0 : 1.0;
        if (!AreBoundsValid(target_info.raw_lb, target_info.raw_ub)) {
          continue;
        }
        const double min_scaled_target =
            scale > 0.0 ? target_info.raw_lb : -target_info.raw_ub + 0.0;
        const double max_scaled_target =
            scale > 0.0 ? target_info.raw_ub : -target_info.raw_lb + 0.0;
        if (var_proto.lower_bound() > min_scaled_target ||
            max_scaled_target > var_proto.upper_bound()) {
          continue;
        }

        info.target_var = target;
        info.target_sign = scale;
        target_info.is_representative_changed = true;
        if (const std::optional<double> obj_sum = SumIfExactAndFinite(
                target_info.accumulated_objective, scale * var_objective);
            obj_sum.has_value()) {
          target_info.accumulated_objective = *obj_sum;
        } else {
          target_info.skip_representative = true;
        }
        break;
      }
    }

    // 3) Validate exact row-term merges in one O(nnz) pass; drop any component
    // whose merged terms are not bit-exact in double.
    for (int r = 0; r < num_rows; ++r) {
      const sat::EnforcedLinearConstraintProto& ct = model->constraints(r);
      if (ct.lower_bound() == -kInfinity && ct.upper_bound() == kInfinity) {
        continue;
      }
      ++current_stamp;
      const int num_terms = ct.vars().size();
      for (int i = 0; i < num_terms; ++i) {
        const double coeff = ct.coeffs(i);
        if (coeff == 0.0) continue;
        const int var = ct.vars(i);
        const VariableInfo& info = var_info[var];
        const bool is_substituted =
            info.target_var >= 0 &&
            !var_info[info.target_var].skip_representative;
        const int rep = is_substituted ? info.target_var : var;
        const double scaled_coeff =
            is_substituted ? info.target_sign * coeff : coeff;
        VariableInfo& rep_info = var_info[rep];
        if (rep_info.row_stamp != current_stamp) {
          rep_info.row_stamp = current_stamp;
          rep_info.row_coeff = scaled_coeff;
        } else if (const std::optional<double> sum =
                       SumIfExactAndFinite(rep_info.row_coeff, scaled_coeff);
                   sum.has_value()) {
          rep_info.row_coeff = *sum;
        } else {
          rep_info.skip_representative = true;
        }
      }
    }

    // 4) Commit surviving substitutions and rewrite affected constraints.
    int64_t round_substitutions = 0;
    for (int var = 0; var < num_vars; ++var) {
      VariableInfo& info = var_info[var];
      if (info.target_var < 0) continue;
      if (var_info[info.target_var].skip_representative) {
        info.target_var = -1;
        continue;
      }
      sat::MipVariableProto* mutable_var = model->mutable_variables(var);
      mutable_var->set_lower_bound(0.0);
      mutable_var->set_upper_bound(0.0);
      mutable_var->set_is_integer(true);
      mutable_var->clear_objective_coefficient();
      substitutions.push_back({.var = var,
                               .target_var = info.target_var,
                               .scale = info.target_sign});
      if (has_equality_graph && components.GetSize(2 * var) > 1) {
        ++num_equality_substitutions;
      } else {
        ++num_single_lock_substitutions;
      }
      ++round_substitutions;
    }
    if (round_substitutions == 0 && round_repairs == 0) break;
    if (round_substitutions == 0) continue;

    for (int rep = 0; rep < num_vars; ++rep) {
      const VariableInfo& rep_info = var_info[rep];
      if (!rep_info.is_representative_changed || rep_info.skip_representative) {
        continue;
      }
      sat::MipVariableProto* mutable_rep = model->mutable_variables(rep);
      const double commit_lb = mutable_rep->is_integer()
                                   ? std::ceil(rep_info.raw_lb) + 0.0
                                   : rep_info.raw_lb;
      const double commit_ub = mutable_rep->is_integer()
                                   ? std::floor(rep_info.raw_ub) + 0.0
                                   : rep_info.raw_ub;
      DCHECK(AreBoundsValid(commit_lb, commit_ub));
      mutable_rep->set_lower_bound(commit_lb);
      mutable_rep->set_upper_bound(commit_ub);
      if (!mutable_rep->is_integer()) {
        mutable_rep->set_maximum_distance_to_integer(
            rep_info.new_max_distance_to_integer);
      }
      if (rep_info.accumulated_objective == 0.0) {
        mutable_rep->clear_objective_coefficient();
      } else {
        mutable_rep->set_objective_coefficient(rep_info.accumulated_objective);
      }
    }

    for (int r = 0; r < num_rows; ++r) {
      const sat::EnforcedLinearConstraintProto& ct_const =
          model->constraints(r);
      if (ct_const.lower_bound() == -kInfinity &&
          ct_const.upper_bound() == kInfinity) {
        continue;
      }
      const int num_terms = ct_const.vars().size();
      bool touches_substituted = false;
      for (int i = 0; i < num_terms; ++i) {
        if (ct_const.coeffs(i) != 0.0 &&
            var_info[ct_const.vars(i)].target_var >= 0) {
          touches_substituted = true;
          break;
        }
      }
      if (!touches_substituted) continue;

      sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(r);
      const double lb = ct->lower_bound();
      const double ub = ct->upper_bound();
      ++current_stamp;
      out_vars.clear();
      out_coeffs.clear();
      for (int i = 0; i < num_terms; ++i) {
        const double coeff = ct->coeffs(i);
        if (coeff == 0.0) continue;
        const int var = ct->vars(i);
        const VariableInfo& info = var_info[var];
        const int rep = info.target_var >= 0 ? info.target_var : var;
        const double scaled_coeff =
            info.target_var >= 0 ? info.target_sign * coeff + 0.0 : coeff;
        VariableInfo& rep_info = var_info[rep];
        if (rep_info.row_stamp != current_stamp) {
          rep_info.row_stamp = current_stamp;
          rep_info.row_pos = out_vars.size();
          out_vars.push_back(rep);
          out_coeffs.push_back(scaled_coeff);
        } else {
          out_coeffs[rep_info.row_pos] =
              out_coeffs[rep_info.row_pos] + scaled_coeff + 0.0;
        }
      }
      int write_idx = 0;
      for (int i = 0; i < static_cast<int>(out_vars.size()); ++i) {
        if (out_coeffs[i] == 0.0) continue;
        ct->set_vars(write_idx, out_vars[i]);
        ct->set_coeffs(write_idx, out_coeffs[i]);
        ++write_idx;
      }
      sat::ResizeConstraintTerms(write_idx, ct);
      if (write_idx == 0 && lb <= 0.0 && 0.0 <= ub) {
        sat::ClearConstraintToAlwaysTrue(ct);
      }
    }
  }

  if (!substitutions.empty() && model->has_solution_hint()) {
    sat::MipPartialVariableAssignment* hint = model->mutable_solution_hint();
    const int hint_size = std::min(hint->vars_size(), hint->values_size());
    std::vector<int> hint_idx(num_vars, -1);
    for (int i = 0; i < hint_size; ++i) {
      const int var = hint->vars(i);
      if (var >= 0 && var < num_vars) hint_idx[var] = i;
    }
    // Propagate hints along substitution chains without clamping intermediate
    // variables (whose bounds were fixed to [0, 0] by later rounds), then clamp
    // newly populated targets against their final bounds.
    for (const VariableSubstitutionPostsolve::Substitution& substitution :
         substitutions) {
      if (hint_idx[substitution.var] < 0) continue;
      const double var_value = hint->values(hint_idx[substitution.var]);
      if (hint_idx[substitution.target_var] < 0) {
        hint_idx[substitution.target_var] = hint->vars_size();
        hint->add_vars(substitution.target_var);
        hint->add_values(substitution.scale * var_value + 0.0);
      }
      hint->set_values(hint_idx[substitution.var], 0.0);
    }
    for (int i = hint_size; i < hint->vars_size(); ++i) {
      const sat::MipVariableProto& var_proto = model->variables(hint->vars(i));
      if (var_proto.lower_bound() <= var_proto.upper_bound()) {
        hint->set_values(i, std::clamp(hint->values(i), var_proto.lower_bound(),
                                       var_proto.upper_bound()));
      }
    }
  }

  const bool reduced = !substitutions.empty() || num_feasibility_repairs > 0;
  if (logger != nullptr && reduced) {
    SOLVER_LOG(logger, "[ExactEquivalences] Substituted ",
               FormatCounter(substitutions.size()), " variables (",
               FormatCounter(num_equality_substitutions), " from +/-X = +/-Y, ",
               FormatCounter(num_single_lock_substitutions),
               " from single-lock continuous)",
               num_feasibility_repairs > 0
                   ? absl::StrCat(" (", FormatCounter(num_feasibility_repairs),
                                  " feasibility repairs)")
                   : "",
               ".");
  }
  if (!substitutions.empty()) {
    *postsolve = VariableSubstitutionPostsolve(std::move(substitutions));
  }
  return reduced ? MipPresolveStatus::kReduced : MipPresolveStatus::kUnchanged;
}

// --------------------------------------------------------
// PresolveTrivialConstraints
// --------------------------------------------------------

namespace {

// Anchor point in [lb, ub] closest to 0.0 (always finite when lb <= ub).
double BaseValue(double lb, double ub) {
  if (lb <= 0.0 && 0.0 <= ub) return 0.0;
  return lb > 0.0 ? lb : ub;
}

// Computes the exact minimum and maximum activity of constraint `row` over the
// current variable bounds, skipping zero coefficients.
std::pair<TightSum, TightSum> ComputeExactActivityBounds(
    const sat::MipModelProtoWrapper& model, const int row) {
  const sat::EnforcedLinearConstraintProto& constraint = model.constraints(row);
  const int num_terms = constraint.vars().size();
  TightSum min_activity;
  TightSum max_activity;
  for (int k = 0; k < num_terms; ++k) {
    const double coeff = constraint.coeffs(k);
    if (coeff == 0.0) continue;
    const sat::MipVariableProto& var = model.variables(constraint.vars(k));
    const double lb = var.lower_bound();
    const double ub = var.upper_bound();
    min_activity.AddProd(coeff, coeff > 0.0 ? lb : ub);
    max_activity.AddProd(coeff, coeff > 0.0 ? ub : lb);
  }
  return {std::move(min_activity), std::move(max_activity)};
}

// Returns, for every variable, whether it appears in some remaining constraint
// with a non-zero coefficient or as an enforcement literal.
std::vector<bool> FindUsedVariables(const sat::MipModelProtoWrapper& model) {
  std::vector<bool> used(model.num_variables(), false);
  const int num_constraints = model.num_constraints();
  for (int row = 0; row < num_constraints; ++row) {
    const sat::EnforcedLinearConstraintProto& constraint =
        model.constraints(row);
    const int num_terms = constraint.vars().size();
    for (int k = 0; k < num_terms; ++k) {
      if (constraint.coeffs(k) != 0.0) {
        used[constraint.vars(k)] = true;
      }
    }
    for (const int ev : constraint.enforcement_vars()) {
      used[ev] = true;
    }
  }
  return used;
}

// Fixes every variable appearing in no remaining constraint by dual reasoning
// on its inner minimization objective coefficient.
MipPresolveStatus FixEmptyColumns(sat::MipModelProtoWrapper* model,
                                  int64_t* num_fixed_empty_cols) {
  const std::vector<bool> used = FindUsedVariables(*model);
  const int num_variables = model->num_variables();
  MipPresolveStatus status = MipPresolveStatus::kUnchanged;
  for (int j = 0; j < num_variables; ++j) {
    if (used[j]) continue;
    sat::MipVariableProto* var = model->mutable_variables(j);
    const double old_lb = var->lower_bound();
    const double old_ub = var->upper_bound();
    double lb = old_lb;
    double ub = old_ub;
    const double cost = var->objective_coefficient();
    if (var->is_integer()) {
      lb = std::ceil(old_lb);
      ub = std::floor(old_ub);
      if (lb > ub) return MipPresolveStatus::kInfeasible;
    }
    double value;
    if (cost > 0.0) {
      if (lb == -kInfinity) return MipPresolveStatus::kInfeasibleOrUnbounded;
      value = lb;
    } else if (cost < 0.0) {
      if (ub == kInfinity) return MipPresolveStatus::kInfeasibleOrUnbounded;
      value = ub;
    } else {
      value = BaseValue(lb, ub);
    }
    // Adding `0.0` canonicalizes `-0.0` to `+0.0`.
    value += 0.0;
    var->set_lower_bound(value);
    var->set_upper_bound(value);
    var->clear_maximum_distance_to_integer();
    if (old_lb != value || old_ub != value) {
      ++(*num_fixed_empty_cols);
      status = MipPresolveStatus::kReduced;
    }
  }
  return status;
}

}  // namespace

MipPresolveStatus PresolveTrivialConstraints(sat::MipModelProtoWrapper* model,
                                             SolverLogger* logger,
                                             const bool allow_dual_reductions) {
  for (int j = 0; j < model->num_variables(); ++j) {
    const sat::MipVariableProto& var = model->variables(j);
    if (var.lower_bound() > var.upper_bound()) {
      return MipPresolveStatus::kInfeasible;
    }
  }

  int64_t num_relaxed_sides = 0;
  int64_t num_removed_rows = 0;
  int64_t num_removed_enforcements = 0;
  const int num_constraints = model->num_constraints();
  std::vector<int> rows_to_remove;
  for (int row = 0; row < num_constraints; ++row) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(row);
    const double lb = ct->lower_bound();
    const double ub = ct->upper_bound();
    if (lb == -kInfinity && ub == kInfinity) {
      rows_to_remove.push_back(row);
      ++num_removed_rows;
      continue;
    }

    // Remove the enforcement literals that always hold, and delete the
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
      rows_to_remove.push_back(row);
      ++num_removed_rows;
      continue;
    }
    num_removed_enforcements += num_enforcements - new_num_enforcements;
    ct->mutable_enforcement_vars()->Truncate(new_num_enforcements);
    ct->mutable_enforcement_values()->Truncate(new_num_enforcements);

    auto [min_activity, max_activity] = ComputeExactActivityBounds(*model, row);
    const double ct_tolerance = ct->tolerance();
    if (ct->enforcement_vars().empty()) {
      if (std::isfinite(lb) && std::isfinite(ub)) {
        if (TightSum().Add(lb).Add(-ub).AddProd(-2.0, ct_tolerance) > 0.0) {
          return MipPresolveStatus::kInfeasible;
        }
      } else if (lb == kInfinity || ub == -kInfinity) {
        return MipPresolveStatus::kInfeasible;
      }
      TightSum outer_max = max_activity;
      outer_max.Add(ct_tolerance);
      TightSum outer_min = min_activity;
      outer_min.Add(-ct_tolerance);
      if (outer_max < lb || outer_min > ub) {
        return MipPresolveStatus::kInfeasible;
      }
    }

    min_activity.Add(ct_tolerance);
    max_activity.Add(-ct_tolerance);
    const bool lb_redundant = min_activity >= lb;
    const bool ub_redundant = max_activity <= ub;
    if (lb_redundant && ub_redundant) {
      rows_to_remove.push_back(row);
      ++num_removed_rows;
    } else if (lb_redundant && lb != -kInfinity) {
      ct->clear_lower_bound();
      ++num_relaxed_sides;
    } else if (ub_redundant && ub != kInfinity) {
      ct->clear_upper_bound();
      ++num_relaxed_sides;
    }
  }
  model->RemoveConstraints(rows_to_remove);

  int64_t num_fixed_empty_cols = 0;
  if (allow_dual_reductions) {
    const MipPresolveStatus col_status =
        FixEmptyColumns(model, &num_fixed_empty_cols);
    if (StatusIsClosed(col_status)) return col_status;
  }

  if (num_removed_rows > 0 || num_relaxed_sides > 0 ||
      num_removed_enforcements > 0 || num_fixed_empty_cols > 0) {
    if (logger != nullptr) {
      SOLVER_LOG(logger, "[PresolveTrivialConstraint] Removed ",
                 FormatCounter(num_removed_rows), " rows, relaxed ",
                 FormatCounter(num_relaxed_sides), " bounds",
                 num_removed_enforcements > 0
                     ? absl::StrCat(", removed ",
                                    FormatCounter(num_removed_enforcements),
                                    " enforcements")
                     : "",
                 " and fixed ", FormatCounter(num_fixed_empty_cols),
                 " empty columns.");
    }
    return MipPresolveStatus::kReduced;
  }
  return MipPresolveStatus::kUnchanged;
}

// --------------------------------------------------------
// PresolveFixedVariables
// --------------------------------------------------------

namespace {

// Folds fixed terms with exact total `shift` into `ct`'s bounds and tolerance
// using outward rounding. Returns false (leaving `ct` unchanged) if a rounded
// bound overflows or if `ct->tolerance()` does not cover the rounding errors.
bool TryFoldFixedConstraintBounds(const TightSum& shift,
                                  sat::EnforcedLinearConstraintProto* ct) {
  const double lower_bound = ct->lower_bound();
  const double upper_bound = ct->upper_bound();
  const double tolerance = ct->tolerance();
  double new_lower_bound = lower_bound;
  double new_tolerance = tolerance;

  if (std::isfinite(lower_bound)) {
    TightSum exact_bound = shift;
    exact_bound.Negate();
    exact_bound.Add(lower_bound);
    new_lower_bound = exact_bound.TightLowerBound();
    if (!std::isfinite(new_lower_bound)) return false;
    // `lower_slack = tolerance - ((lb - S) - new_lb) = S + tolerance - lb +
    // new_lb`.
    TightSum lower_slack = shift;
    lower_slack.Add(tolerance);
    lower_slack.Add(-lower_bound);
    lower_slack.Add(new_lower_bound);
    new_tolerance = lower_slack.TightLowerBound();
  }

  double new_upper_bound = upper_bound;
  if (std::isfinite(upper_bound)) {
    TightSum exact_bound = shift;
    exact_bound.Negate();
    exact_bound.Add(upper_bound);
    new_upper_bound = exact_bound.TightUpperBound();
    if (!std::isfinite(new_upper_bound)) return false;
    // `upper_slack = tolerance - (new_ub - (ub - S)) = (ub - S) + tolerance -
    // new_ub`.
    exact_bound.Add(tolerance);
    exact_bound.Add(-new_upper_bound);
    const double upper_slack = exact_bound.TightLowerBound();
    if (upper_slack < new_tolerance) {
      new_tolerance = upper_slack;
    }
  }

  if (new_tolerance < 0.0) return false;
  if (lower_bound != new_lower_bound) ct->set_lower_bound(new_lower_bound);
  if (upper_bound != new_upper_bound) ct->set_upper_bound(new_upper_bound);
  new_tolerance += 0.0;
  if (tolerance != new_tolerance) {
    if (new_tolerance == 0.0) {
      ct->clear_tolerance();
    } else {
      ct->set_tolerance(new_tolerance);
    }
  }
  return true;
}

}  // namespace

MipPresolveStatus PresolveFixedVariables(sat::MipModelProtoWrapper* model,
                                         SolverLogger* logger) {
  const int num_variables = model->num_variables();
  std::vector<bool> is_fixed(num_variables, false);
  bool has_fixed = false;
  for (int j = 0; j < num_variables; ++j) {
    const sat::MipVariableProto& var = model->variables(j);
    const double lb = var.lower_bound();
    if (lb != var.upper_bound()) continue;
    DCHECK(std::isfinite(lb));
    if (var.is_integer() && std::floor(lb) != lb) continue;
    is_fixed[j] = true;
    has_fixed = true;
  }
  if (!has_fixed) return MipPresolveStatus::kUnchanged;

  // Rewrite constraints in-place: remove constraints with falsified fixed
  // enforcement literals, drop satisfied fixed enforcement literals, and fold
  // fixed linear terms into bounds whenever the tolerance budget covers the
  // rounding error.
  const int num_constraints = model->num_constraints();
  std::vector<int> rows_to_remove;
  int64_t num_folded_terms = 0;
  int64_t num_removed_enforcements = 0;
  TightSum shift;
  for (int row = 0; row < num_constraints; ++row) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(row);
    const int num_ev = ct->enforcement_vars().size();
    bool falsified = false;
    for (int k = 0; k < num_ev; ++k) {
      const int var = ct->enforcement_vars(k);
      if (is_fixed[var] &&
          TightSum().Add(model->variables(var).lower_bound()) !=
              ct->enforcement_values(k)) {
        falsified = true;
        break;
      }
    }
    if (falsified) {
      rows_to_remove.push_back(row);
      continue;
    }

    int new_num_ev = 0;
    for (int k = 0; k < num_ev; ++k) {
      const int var = ct->enforcement_vars(k);
      if (!is_fixed[var]) {
        if (new_num_ev != k) {
          ct->set_enforcement_vars(new_num_ev, var);
          ct->set_enforcement_values(new_num_ev, ct->enforcement_values(k));
        }
        ++new_num_ev;
      }
    }
    if (new_num_ev < num_ev) {
      num_removed_enforcements += num_ev - new_num_ev;
      ct->mutable_enforcement_vars()->Truncate(new_num_ev);
      ct->mutable_enforcement_values()->Truncate(new_num_ev);
    }

    const int num_terms = ct->vars().size();
    bool has_fixed_term = false;
    shift.Clear();
    for (int k = 0; k < num_terms; ++k) {
      const int var = ct->vars(k);
      if (is_fixed[var]) {
        has_fixed_term = true;
        shift.AddProd(ct->coeffs(k), model->variables(var).lower_bound());
      }
    }
    if (!has_fixed_term) continue;
    if (!TryFoldFixedConstraintBounds(shift, ct)) continue;

    int new_num_terms = 0;
    for (int k = 0; k < num_terms; ++k) {
      const int var = ct->vars(k);
      if (!is_fixed[var]) {
        if (new_num_terms != k) {
          ct->set_vars(new_num_terms, var);
          ct->set_coeffs(new_num_terms, ct->coeffs(k));
        }
        ++new_num_terms;
      }
    }
    num_folded_terms += num_terms - new_num_terms;
    sat::ResizeConstraintTerms(new_num_terms, ct);
  }
  model->RemoveConstraints(rows_to_remove);

  // Accumulate objective terms of fixed variables into
  // `exact_objective_offset()` whenever its tight double bounds stay finite.
  TightSum offset = model->exact_objective_offset();
  int64_t num_folded_obj_terms = 0;
  for (int j = 0; j < num_variables; ++j) {
    if (!is_fixed[j]) continue;
    sat::MipVariableProto* var = model->mutable_variables(j);
    const double cost = var->objective_coefficient();
    if (cost == 0.0) continue;
    const double val = var->lower_bound();
    if (val != 0.0) {
      if (!std::isfinite(cost) || !std::isfinite(val)) continue;
      offset.AddProd(cost, val);
      const auto [lb, ub] = offset.TightBounds();
      if (!std::isfinite(lb) || !std::isfinite(ub)) {
        offset.AddProd(-cost, val);
        continue;
      }
    }
    var->clear_objective_coefficient();
    ++num_folded_obj_terms;
  }
  if (num_folded_obj_terms > 0) {
    model->set_exact_objective_offset(std::move(offset));
  }

  if (logger != nullptr && (num_folded_terms > 0 || num_folded_obj_terms > 0 ||
                            !rows_to_remove.empty())) {
    SOLVER_LOG(logger, "[FixedVariablesPresolve] Removed ",
               FormatCounter(num_folded_terms), " constraint terms and ",
               FormatCounter(num_folded_obj_terms),
               " objective terms; removed ",
               FormatCounter(rows_to_remove.size()),
               " inactive enforced constraints.");
  }
  return (num_folded_terms > 0 || num_folded_obj_terms > 0 ||
          !rows_to_remove.empty() || num_removed_enforcements > 0)
             ? MipPresolveStatus::kReduced
             : MipPresolveStatus::kUnchanged;
}

// --------------------------------------------------------
// MergeExactDuplicateColumns
// --------------------------------------------------------

namespace {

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
    sat::MipModelProtoWrapper* model) {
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
    const sat::SatParameters& params, sat::MipModelProtoWrapper* model,
    SolverLogger* logger) {
  if (params.keep_all_feasible_solutions_in_presolve()) {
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

// --------------------------------------------------------
// MipPostsolveChain
// --------------------------------------------------------

void MipPostsolveChain::Add(Step step) {
  const bool is_empty =
      std::visit([](const auto& s) { return s.empty(); }, step);
  if (is_empty) return;
  steps_.push_back(std::move(step));
}

void MipPostsolveChain::Postsolve(absl::Span<double> values) const {
  for (int i = static_cast<int>(steps_.size()) - 1; i >= 0; --i) {
    std::visit([values](const auto& step) { step.Postsolve(values); },
               steps_[i]);
  }
}

// --------------------------------------------------------
// ExactPresolve
// --------------------------------------------------------

MipPresolveStatus ExactPresolve(const sat::SatParameters& params,
                                sat::MipModelProtoWrapper* const
                                absl_nonnull mp_model_wrapper,
                                MipPostsolveChain* const absl_nonnull postsolve,
                                const double max_objective_error,
                                SolverLogger* const logger) {
  const bool allow_dual_reductions =
      !params.keep_all_feasible_solutions_in_presolve();
  MipPresolveStatus status = PresolveFixedVariables(mp_model_wrapper, logger);
  if (StatusIsClosed(status)) return status;

  // Remove near-zero constraint terms within each row's `tolerance()` budget
  // after folding fixed variables and before trivial constraints, singletons,
  // bound propagation, and duplicate-column merging. This only shifts bounds
  // outward within `ct.tolerance()`, so it preserves `F_in` and `F_out` and is
  // valid even when keeping all feasible solutions.
  if (sat::RemoveNearZeroConstraintTerms(mp_model_wrapper, logger)) {
    status = ChainStatus(status, MipPresolveStatus::kReduced);
  }

  status =
      ChainStatus(status, PresolveTrivialConstraints(mp_model_wrapper, logger,
                                                     allow_dual_reductions));
  if (StatusIsClosed(status)) return status;
  // Run singleton presolve before bound propagation so originally-free or
  // unbounded singleton columns can eliminate their defining rows before
  // `ExactBoundPropagate()` tightens them to finite bounds.
  if (allow_dual_reductions) {
    SingletonColumnsPostsolve singleton_postsolve;
    status = ChainStatus(
        status, PresolveSingletons(mp_model_wrapper, logger,
                                   &singleton_postsolve, max_objective_error,
                                   params.mip_allow_rational_postsolve(),
                                   /*preserve_singleton_row_tolerance=*/
                                   params.mip_tight_precision()));
    if (StatusIsClosed(status)) return status;
    postsolve->Add(std::move(singleton_postsolve));
  }
  status = ChainStatus(status,
                       ExactBoundPropagate(params, mp_model_wrapper, logger));
  if (StatusIsClosed(status)) return status;
  status =
      ChainStatus(status, PresolveFixedVariables(mp_model_wrapper, logger));
  if (StatusIsClosed(status)) return status;
  status =
      ChainStatus(status, PresolveTrivialConstraints(mp_model_wrapper, logger,
                                                     allow_dual_reductions));
  if (StatusIsClosed(status)) return status;
  status =
      ChainStatus(status, MergeExactDuplicateRows(mp_model_wrapper, logger));
  if (StatusIsClosed(status)) return status;
  if (allow_dual_reductions) {
    SingletonColumnsPostsolve singleton_postsolve;
    status = ChainStatus(
        status, PresolveSingletons(mp_model_wrapper, logger,
                                   &singleton_postsolve, max_objective_error,
                                   params.mip_allow_rational_postsolve(),
                                   /*preserve_singleton_row_tolerance=*/
                                   params.mip_tight_precision()));
    if (StatusIsClosed(status)) return status;
    postsolve->Add(std::move(singleton_postsolve));
    VariableSubstitutionPostsolve substitution_postsolve;
    status = ChainStatus(status,
                         SubstituteExactEquivalentVariables(
                             mp_model_wrapper, &substitution_postsolve, logger,
                             /*allow_dual_reductions=*/
                             !params.enumerate_all_solutions() &&
                                 params.mip_presolve_restrict_bounds()));
    if (StatusIsClosed(status)) return status;
    postsolve->Add(std::move(substitution_postsolve));
    status =
        ChainStatus(status, PresolveFixedVariables(mp_model_wrapper, logger));
    if (StatusIsClosed(status)) return status;
    DuplicateColumnsPostsolve duplicate_columns_postsolve =
        MergeExactDuplicateColumns(params, mp_model_wrapper, logger);
    if (!duplicate_columns_postsolve.empty()) {
      status = ChainStatus(status, MipPresolveStatus::kReduced);
      postsolve->Add(std::move(duplicate_columns_postsolve));
    }
  }
  return status;
}

}  // namespace operations_research
