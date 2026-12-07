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
#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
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

bool ShiftVariableBounds(absl::Span<const double> offsets,
                         sat::MPModelProtoWrapper* model,
                         SolverLogger* logger) {
  const int num_cols = model->num_variables();
  CHECK_EQ(offsets.size(), num_cols);
  int num_shifted = 0;
  double max_shift = 0.0;
  glop::KahanSum objective_offset;
  for (int col = 0; col < num_cols; ++col) {
    const double offset = offsets[col];
    if (offset != 0.0) {
      const sat::MipVariableProto& var = model->variables(col);
      // We should never shift an integer variable by a non-integer value, this
      // is not correct.
      CHECK(std::isfinite(offset));
      if (var.is_integer()) CHECK_EQ(offset, std::round(offset));

      ++num_shifted;
      objective_offset.Add(var.objective_coefficient() * offset);
      max_shift = std::max(max_shift, std::abs(offset));
    }
  }

  if (num_shifted == 0) return false;
  if (!std::isfinite(objective_offset.Value())) return false;

  const int num_rows = model->num_constraints();
  std::vector<double> row_offsets(num_rows, 0.0);
  for (int row = 0; row < num_rows; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model->constraints(row);
    const int num_terms = ct.vars().size();
    glop::KahanSum sum;
    for (int k = 0; k < num_terms; ++k) {
      const int col = ct.vars(k);
      const Fractional offset = offsets[col];
      if (offset != 0.0) {
        sum.Add(ct.coeffs(k) * offset);
      }
    }
    if (!std::isfinite(sum.Value())) return false;
    row_offsets[row] = sum.Value();
  }

  // Do the actual shifting.
  for (int col = 0; col < num_cols; ++col) {
    const Fractional offset = offsets[col];
    if (offset != 0.0) {
      sat::MipVariableProto* var = model->mutable_variables(col);
      var->set_lower_bound(var->lower_bound() - offset);
      var->set_upper_bound(var->upper_bound() - offset);
    }
  }
  for (int row = 0; row < num_rows; ++row) {
    sat::EnforcedLinearConstraintProto* ct = model->mutable_constraints(row);
    for (int i = 0; i < ct->enforcement_vars().size(); ++i) {
      const int col = ct->enforcement_vars()[i];
      if (offsets[col] != 0.0) {
        // Note that we should only have integer enforcement with a domain
        // containing integer value expressible as int.
        DCHECK_LE(offsets[col], static_cast<double>(kint64max));
        DCHECK_GE(offsets[col], static_cast<double>(kint64min));
        ct->set_enforcement_values(i, ct->enforcement_values()[i] -
                                          static_cast<int64_t>(offsets[col]));
      }
    }
    const Fractional row_offset = row_offsets[row];
    if (row_offset != 0.0) {
      ct->set_lower_bound(ct->lower_bound() - row_offset);
      ct->set_upper_bound(ct->upper_bound() - row_offset);
    }
  }
  if (objective_offset.Value() != 0.0) {
    model->set_objective_offset(model->objective_offset() +
                                objective_offset.Value());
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

  return true;
}

std::vector<double> ShiftVariableBounds(
    const std::function<double(const sat::MipVariableProto&)>& get_var_shift,
    sat::MPModelProtoWrapper* model, SolverLogger* logger) {
  const int num_cols = model->num_variables();
  std::vector<double> offsets(num_cols, 0.0);
  for (int col = 0; col < num_cols; ++col) {
    offsets[col] = get_var_shift(model->variables(col));
  }
  if (!ShiftVariableBounds(offsets, model, logger)) return {};
  return offsets;
}

std::vector<double> ShiftToZeroAndMarkAsIntegerUnusedVariables(
    const sat::SatParameters& params, sat::MPModelProtoWrapper* model,
    SolverLogger* logger) {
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

  if (max_shift > 0.0) {
    if (!ShiftVariableBounds(offsets, model, /*logger=*/nullptr)) return {};
  } else {
    offsets.clear();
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
  return offsets;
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
// PresolveSingletons
// --------------------------------------------------------

namespace {

struct SingletonPresolveStats {
  int64_t num_tightened_bounds = 0;
  int64_t num_removed_rows = 0;
  int64_t num_eliminated_cols = 0;
  int64_t num_tightened_equalities = 0;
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

// Returns the exact `excess(value)`, where `excess(x) = a * x - rhs` for the
// lower side and `rhs - a * x` for the upper side, so that the side reads
// `excess(x) >= 0`.
TightSum SideExcess(const double coeff, const double value, const double rhs,
                    const RowSide side) {
  TightSum excess;
  excess.AddProd(coeff, value).Add(-rhs);
  if (side == RowSide::kUpper) {
    excess.Negate();
  }
  return excess;
}

// Bounds of a variable being tightened by its singleton rows.
struct SingletonDomain {
  double lb;
  double ub;

  // Tightens the domain with the bound implied by one side (`a * x >= rhs` or
  // `a * x <= rhs`) of a singleton row, and returns whether the side is
  // redundant (within the row tolerance) for every `x` in the new domain.
  //
  // The bound is derived from the exact quotient bounds `QuotientBounds(rhs,
  // a)`, rounded to the exact `ceil` / `floor` of `rhs / a` for integer
  // variables when this is safe, so it never cuts an exactly-feasible point.
  bool Tighten(const double coeff, const double rhs, const double tolerance,
               const bool is_integer, const RowSide side) {
    if (side == RowSide::kLower ? rhs == -kInfinity : rhs == kInfinity) {
      return true;
    }
    const bool is_lower_bound = (side == RowSide::kLower) == (coeff > 0.0);
    const auto [q_lb, q_ub] = QuotientBounds(rhs, coeff);
    double bound_value;
    if (is_integer && q_ub - q_lb <= 1.0) {
      // `q_ub` (`ExactQuotientUb`) is the smallest double `>= q = rhs / coeff`
      // and `q_lb` (`ExactQuotientLb`) is the largest double `<= q`. Whenever
      // `q_ub - q_lb <= 1.0` (which covers every exact quotient and every
      // `|q| <= 2^53`, because every integer in `[-2^53, 2^53]` is an exact
      // double), no integer lies strictly between `q_lb` and `q_ub`, so
      // `std::ceil(q_ub)` equals the exact `ceil(q)` and `std::floor(q_lb)`
      // equals the exact `floor(q)`. Adding `0.0` canonicalizes `-0.0` to
      // `+0.0`.
      bound_value =
          is_lower_bound ? std::ceil(q_ub) + 0.0 : std::floor(q_lb) + 0.0;
    } else {
      // For continuous variables, `q_lb` (`ExactQuotientLb`) is the largest
      // double `<= q` and `q_ub` (`ExactQuotientUb`) is the smallest double
      // `>= q`, which is bit-identical to `singleton.rs`'s `fl(rhs / a)` plus
      // one-step outward retry whenever `fl(rhs / a)` is finite. For integer
      // variables with `q_ub - q_lb > 1.0` (i.e., `|q| > 2^53` or overflow),
      // finite endpoints are already exact integers and non-double integers lie
      // strictly between `q_lb` and `q_ub`, so the outward endpoint cuts no
      // integer point.
      bound_value = is_lower_bound ? q_lb : q_ub;
    }
    // If the exact quotient overflows in the tightening direction,
    // `bound_value` is +/-DBL_MAX, which still cuts nothing. If it overflows in
    // the relaxing direction, `bound_value` is infinite: no bound is derived
    // and the side is kept.
    if (!std::isfinite(bound_value)) return false;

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
  ts.AddProd(a, bound);
  ts.Negate();
  ts.Add(rhs);
  const auto [lo, hi] = ts.TightBounds();
  if (lo == hi && std::isfinite(lo)) return lo;
  return std::nullopt;
}

// Sets `model`'s `objective_offset` while keeping unset default cleanliness on
// `0.0`.
void SetModelObjectiveOffset(sat::MPModelProtoWrapper* model,
                             const double new_offset) {
  if (new_offset == 0.0) {
    model->clear_objective_offset();
  } else {
    model->set_objective_offset(new_offset);
  }
}

// Fixes variable `col`'s bounds to `[value, value]` and clears its
// `objective_coefficient` to `0.0`.
void FixAndZeroCostVar(sat::MPModelProtoWrapper* model, const int col,
                       const double value) {
  sat::MipVariableProto* vm = model->mutable_variables(col);
  vm->set_lower_bound(value);
  vm->set_upper_bound(value);
  vm->clear_objective_coefficient();
}

// Updates constraint `row`'s bounds to `(new_lb, new_ub)`, clearing infinite
// bounds to proto defaults.
void UpdateRowBounds(sat::MPModelProtoWrapper* model, const int row,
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

// Zeroes coefficient `pos` of constraint `row`.
void ZeroRowCoeff(sat::MPModelProtoWrapper* model, const int row,
                  const int pos) {
  model->mutable_constraints(row)->set_coeffs(pos, 0.0);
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
                           sat::MPModelProtoWrapper* model,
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

// Tightens inequality row `row` into an equality at its upper bound (if
// `hits_upper`) or at its lower bound (otherwise).
void TightenRowToEquality(const int row, const bool hits_upper,
                          sat::MPModelProtoWrapper* model) {
  sat::EnforcedLinearConstraintProto* cm = model->mutable_constraints(row);
  if (hits_upper) {
    cm->set_lower_bound(cm->upper_bound());
  } else {
    cm->set_upper_bound(cm->lower_bound());
  }
}

// Returns true when a continuous variable has a non-trivial integrality
// distance restriction (`maximum_distance_to_integer != 0.5`).
bool HasFractionalIntegralityRestriction(const bool is_int,
                                         const double max_dist) {
  return !is_int && max_dist != 0.5;
}

// FIFO queue of indices in `[0, size)` in which each index is queued at most
// once at a time.
class SingletonIndexQueue {
 public:
  explicit SingletonIndexQueue(const int size) : queued_(size, false) {}

  // Appends `index` unless it is already queued.
  void Push(const int index) {
    if (queued_[index]) return;
    queued_[index] = true;
    items_.push_back(index);
  }

  bool empty() const { return head_ == items_.size(); }

  // Removes and returns the oldest queued index.
  int Pop() {
    DCHECK(!empty());
    const int index = items_[head_++];
    queued_[index] = false;
    return index;
  }

  // Number of indices appended so far (pushes of an already-queued index do
  // not count).
  int64_t num_pushes() const { return items_.size(); }

 private:
  std::vector<int> items_;
  size_t head_ = 0;
  std::vector<bool> queued_;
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
// 1. A FIFO row queue is initialized with all singleton rows and a FIFO column
//    queue with all singleton columns, both in increasing index order.
// 2. While the row queue is non-empty, its front row is popped and folded into
//    its variable's bounds (`ProcessRow()`). Only when the row queue is empty
//    is the front column of the column queue popped and processed
//    (`ProcessCol()`). The pass stops when both queues are empty.
// 3. A row is pushed when it becomes a singleton row (its next-to-last live
//    term is eliminated). A column is pushed when it becomes a singleton column
//    (a row containing it is removed), and after `ProcessRow()` changed its
//    bounds while it is a singleton column. Pushing an index that is already
//    queued is a no-op. When a removed row has several live terms, their
//    columns are pushed in increasing position order.
// 4. Removed terms are zeroed in place, so `(row, pos)` stays valid, and
//    removed rows are only marked. `Finalize()` then deletes the zeroed terms
//    of eliminated columns from the kept rows and deletes the removed rows,
//    preserving the relative order of the remaining terms and rows.
//
// Each column is eliminated at most once and each row is removed at most once.
// A row is pushed at most once (when its live-term count reaches 1, which only
// decreases), and a column at most once on reaching a live count of 1 plus once
// per `ProcessRow()`. Hence there are at most `num_constraints` row steps and
// `num_variables + num_constraints` column steps, and the pass runs in
// `O(num_variables + num_constraints + num_terms)` time.
class SingletonPresolver {
 public:
  explicit SingletonPresolver(sat::MPModelProtoWrapper* model)
      : model_(model),
        num_vars_(model->num_variables()),
        num_rows_(model->num_constraints()),
        col_count_(num_vars_, 0),
        sole_term_(num_vars_, Term{.row = -1, .pos = -1}),
        col_eliminated_(num_vars_, false),
        row_live_(num_rows_, 0),
        row_removed_(num_rows_, false),
        row_has_eliminated_term_(num_rows_, false),
        row_queue_(num_rows_),
        col_queue_(num_vars_) {}

  // Runs the pass to a fixed point and compacts `model`. On a non-`kReduced`
  // status, `model` is left in an unspecified state.
  MipPresolveStatus Run();

  const SingletonPresolveStats& stats() const { return stats_; }

 private:
  // A term `(row, pos)` of a column in a row's linear expression.
  struct Term {
    int row;
    int pos;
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
  // Folds singleton row `row` into the bounds of its variable, removing it if
  // both of its sides become redundant.
  SingletonStepOutcome ProcessRow(int row);
  // Tightens, fixes, or eliminates `col` if it is still a singleton column.
  SingletonStepOutcome ProcessCol(int col);
  // Eliminates singleton column `col` by fixing it to finite witness `b`. When
  // folding `b` into `objective_offset` or its row's bounds is not
  // representable in IEEE-754 double precision, still tightens the column's
  // bounds to `[b, b]` in place (which is exact with identity postsolve) so
  // later passes such as `PresolveTrivialRows()` and
  // `PresolveFixedVariables()` can exploit the fixed value.
  SingletonStepOutcome EliminateColAtWitness(int col, double b);
  // Deletes the zeroed terms of eliminated columns and the removed rows.
  void Finalize();

  sat::MPModelProtoWrapper* const model_;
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

  SingletonIndexQueue row_queue_;
  SingletonIndexQueue col_queue_;
};

void SingletonPresolver::Init() {
  std::vector<int> num_col_terms(num_vars_, 0);
  for (int row = 0; row < num_rows_; ++row) {
    const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
    for (const int ev : ct.enforcement_vars()) {
      col_count_[ev] += 2;
    }
    const int num_terms = ct.vars().size();
    for (int pos = 0; pos < num_terms; ++pos) {
      if (ct.coeffs(pos) == 0.0) continue;
      const int col = ct.vars(pos);
      ++col_count_[col];
      ++num_col_terms[col];
      ++row_live_[row];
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
  }
}

void SingletonPresolver::RemoveRow(const int row) {
  DCHECK(!row_removed_[row]);
  const sat::EnforcedLinearConstraintProto& ct = model_->constraints(row);
  DCHECK(ct.enforcement_vars().empty());
  row_removed_[row] = true;
  row_live_[row] = 0;
  ++stats_.num_removed_rows;
  const int num_terms = ct.vars().size();
  for (int pos = 0; pos < num_terms; ++pos) {
    if (ct.coeffs(pos) != 0.0) DecrementColCount(ct.vars(pos));
  }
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

  const double row_lb = constraint.lower_bound();
  const double row_ub = constraint.upper_bound();
  if (row_lb > row_ub) return SingletonStepOutcome::kInfeasible;
  const double tolerance = constraint.tolerance();

  const sat::MipVariableProto& variable = model_->variables(var);
  const bool is_integer = variable.is_integer();
  const double old_lb = variable.lower_bound();
  const double old_ub = variable.upper_bound();

  SingletonDomain domain{.lb = old_lb, .ub = old_ub};
  const bool lower_redundant =
      domain.Tighten(coeff, row_lb, tolerance, is_integer, RowSide::kLower);
  const bool upper_redundant =
      domain.Tighten(coeff, row_ub, tolerance, is_integer, RowSide::kUpper);
  if (domain.ub < domain.lb) return SingletonStepOutcome::kInfeasible;
  if (!(lower_redundant && upper_redundant) &&
      IsSingletonRowInfeasible(coeff, domain.lb, domain.ub, row_lb, row_ub)) {
    return SingletonStepOutcome::kInfeasible;
  }

  bool bounds_changed = false;
  if (domain.lb > old_lb) {
    model_->mutable_variables(var)->set_lower_bound(domain.lb);
    ++stats_.num_tightened_bounds;
    bounds_changed = true;
  }
  if (domain.ub < old_ub) {
    model_->mutable_variables(var)->set_upper_bound(domain.ub);
    ++stats_.num_tightened_bounds;
    bounds_changed = true;
  }
  if (lower_redundant && upper_redundant) RemoveRow(row);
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
  DCHECK_GE(b, var_proto.lower_bound());
  DCHECK_LE(b, var_proto.upper_bound());
  const double cost = var_proto.objective_coefficient();

  double new_offset = model_->objective_offset();
  if (cost != 0.0 && b != 0.0) {
    TightSum ts;
    ts.AddProd(cost, b);
    ts.Add(model_->objective_offset());
    const auto [lo, hi] = ts.TightBounds();
    if (lo != hi || !std::isfinite(lo)) {
      WriteRoundedVarBounds(col, b, b, model_, &stats_);
      return SingletonStepOutcome::kContinue;
    }
    new_offset = lo;
  }
  const std::optional<double> new_lb = ExactShiftedBound(row_lb, lb_free, a, b);
  const std::optional<double> new_ub = ExactShiftedBound(row_ub, ub_free, a, b);
  if (!new_lb.has_value() || !new_ub.has_value()) {
    WriteRoundedVarBounds(col, b, b, model_, &stats_);
    return SingletonStepOutcome::kContinue;
  }
  const int num_live_terms = row_live_[row];
  // `ProcessCol()` already rejected `row_lb > row_ub` and, when
  // `num_live_terms == 1`, any singleton row that is inner-infeasible on
  // `[eff_lb, eff_ub]`. Shifting by exact `a * b` therefore preserves
  // `new_lb <= new_ub`, and every witness `b` chosen by `ProcessCol()`
  // satisfies the finite side(s) of a 1-term row exactly.
  DCHECK_LE(*new_lb, *new_ub);
  if (num_live_terms == 1) {
    DCHECK_LE(*new_lb, 0.0);
    DCHECK_GE(*new_ub, 0.0);
  }
  if (cost != 0.0) {
    SetModelObjectiveOffset(model_, new_offset);
  }
  FixAndZeroCostVar(model_, col, b);
  DCHECK(!col_eliminated_[col]);
  col_eliminated_[col] = true;
  ++stats_.num_eliminated_cols;
  ZeroRowCoeff(model_, row, pos);
  col_count_[col] = 0;
  --row_live_[row];
  row_has_eliminated_term_[row] = true;
  if (num_live_terms == 1 || (lb_free && ub_free)) {
    RemoveRow(row);
    return SingletonStepOutcome::kContinue;
  }
  UpdateRowBounds(model_, row, *new_lb, *new_ub);
  if (row_live_[row] == 1) row_queue_.Push(row);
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
  const double row_lb = constraint.lower_bound();
  const double row_ub = constraint.upper_bound();
  if (row_lb > row_ub) return SingletonStepOutcome::kInfeasible;
  const bool lb_free = row_lb == -kInfinity;
  const bool ub_free = row_ub == kInfinity;

  const sat::MipVariableProto& var_proto = model_->variables(col);
  const bool is_int = var_proto.is_integer();
  const double max_dist = var_proto.maximum_distance_to_integer();
  const double old_lb = var_proto.lower_bound();
  const double old_ub = var_proto.upper_bound();
  const double cost = var_proto.objective_coefficient();
  if (HasFractionalIntegralityRestriction(is_int, max_dist)) {
    return SingletonStepOutcome::kContinue;
  }

  const double eff_lb = is_int ? (std::ceil(old_lb) + 0.0) : old_lb;
  const double eff_ub = is_int ? (std::floor(old_ub) + 0.0) : old_ub;
  if (eff_ub < eff_lb) return SingletonStepOutcome::kInfeasible;
  if (row_live_[row] == 1 &&
      IsSingletonRowInfeasible(a, eff_lb, eff_ub, row_lb, row_ub)) {
    return SingletonStepOutcome::kInfeasible;
  }
  WriteRoundedVarBounds(col, eff_lb, eff_ub, model_, &stats_);

  std::optional<double> b;
  if (eff_lb == eff_ub) {
    b = eff_lb;
  } else if (cost != 0.0) {
    const bool improving_up = cost < 0.0;
    const bool hits_upper = improving_up == (a > 0.0);
    const double var_limit = improving_up ? eff_ub : eff_lb;
    const bool target_free = hits_upper ? ub_free : lb_free;
    if (!std::isfinite(var_limit)) {
      if (target_free) return SingletonStepOutcome::kInfeasibleOrUnbounded;
      if (!is_int && row_lb < row_ub) {
        TightenRowToEquality(row, hits_upper, model_);
        ++stats_.num_tightened_equalities;
        return SingletonStepOutcome::kContinue;
      }
    } else if (target_free) {
      b = var_limit;
    }
  } else if (lb_free && ub_free) {
    b = std::isfinite(eff_lb) ? eff_lb : (std::isfinite(eff_ub) ? eff_ub : 0.0);
  } else if (lb_free || ub_free) {
    // Pick the bound that maximizes slack on the single finite row side.
    const double candidate = (lb_free == (a > 0.0)) ? eff_lb : eff_ub;
    if (std::isfinite(candidate)) b = candidate;
  }
  if (!b.has_value()) return SingletonStepOutcome::kContinue;
  return EliminateColAtWitness(col, *b);
}

void SingletonPresolver::Finalize() {
  std::vector<int> rows_to_remove;
  for (int row = 0; row < num_rows_; ++row) {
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
  DCHECK_LE(row_queue_.num_pushes(), num_rows_);
  DCHECK_LE(col_queue_.num_pushes(), int64_t{num_vars_} + num_rows_);
  Finalize();
  return MipPresolveStatus::kReduced;
}

}  // namespace

MipPresolveStatus PresolveSingletons(sat::MPModelProtoWrapper* model,
                                     SolverLogger* logger) {
  SingletonPresolver presolver(model);
  const MipPresolveStatus status = presolver.Run();
  if (status != MipPresolveStatus::kReduced) return status;

  const SingletonPresolveStats& stats = presolver.stats();
  if (logger != nullptr &&
      (stats.num_tightened_bounds > 0 || stats.num_removed_rows > 0 ||
       stats.num_eliminated_cols > 0 || stats.num_tightened_equalities > 0)) {
    SOLVER_LOG(logger, "[SingletonPresolve] Tightened ",
               FormatCounter(stats.num_tightened_bounds),
               " bounds, eliminated ", FormatCounter(stats.num_eliminated_cols),
               " singleton columns, tightened ",
               FormatCounter(stats.num_tightened_equalities),
               " rows to equalities, and removed ",
               FormatCounter(stats.num_removed_rows), " rows.");
  }
  return MipPresolveStatus::kReduced;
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
