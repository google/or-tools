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

#ifndef ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_PREPROCESSOR_H_
#define ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_PREPROCESSOR_H_

#include <cmath>
#include <functional>
#include <utility>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/logging.h"

namespace operations_research {

// --------------------------------------------------------
// ImpliedIntegerPreprocessor
// --------------------------------------------------------

// In this preprocessor, we find continuous variables which can only take
// integer values and mark them as integer variables.
//
// There are two methods for detecting implied integer variables: 1) primal
// and 2) dual detection. If the variable appears in at least one equality
// constraint then we use primal detection otherwise we use dual detection.
class ImpliedIntegerPreprocessor : public glop::Preprocessor {
 public:
  explicit ImpliedIntegerPreprocessor(
      const glop::GlopParameters* parameters,
      glop::Fractional integer_solution_tolerance)
      : glop::Preprocessor(parameters),
        integer_solution_tolerance_(integer_solution_tolerance) {}

  ImpliedIntegerPreprocessor(const ImpliedIntegerPreprocessor&) = delete;
  ImpliedIntegerPreprocessor& operator=(const ImpliedIntegerPreprocessor&) =
      delete;
  ~ImpliedIntegerPreprocessor() override = default;

  // TODO(user): When some variable are detected to be implied integer, other
  // can in turn be detected as such. Change the code to reach a fixed point.
  // Calling this multiple time has a similar effect, but is a lot less
  // efficient and can require O(num_variables) calls to reach the fix point.
  Result Run(glop::LinearProgram* linear_program) override;

 private:
  void RecoverSolutionImpl(glop::SolveStatus&,
                           glop::ProblemSolution*) const final {}

  // Returns true if the given variable is implied integer. This method is used
  // for continuous variables appearing in at least one equality constraint.
  // This is sometimes called "primal" detection in the literature.
  //
  // For each equality constraint s in which the given continuous variable x_j
  // appears, this method checks the primal detection criteria by using
  // ConstraintSupportsImpliedIntegrality() method.
  bool AnyEqualityConstraintImpliesIntegrality(
      const glop::LinearProgram& linear_program, glop::ColIndex variable);

  // Returns true if given variable is implied integer variable. This method is
  // used for continuous variables for which primal detection is not applicable
  // i.e. all constraints containing the given variable are inequalities. This
  // is sometimes called "dual" detection in the literature.
  //
  // This method checks the following for the givan continuous variable x_j.
  // a) The lower and upper bound of x_j are integers or the variable has no
  //    cost and its domain contains an integer point.
  // b) For all constraint containing x_j, when treated as equality under primal
  //    detection, implies x_j as integer variable.
  // If both conditions are satisfied then the variable x_j is implied integer
  // variable.
  bool AllInequalityConstraintsImplyIntegrality(
      const glop::LinearProgram& linear_program, glop::ColIndex variable);

  // Returns true if the following conditions are satisfied.
  //
  // Let the constraint be lb_s <= \sum_{i=1..n}(a_si*x_i) + a_sj*x_j <= ub_s
  // a) lb_s / a_sj and ub_s / a_sj are integers.
  // b) a_si / a_sj is integer for all i.
  // c) x_i are all integer variables.
  bool ConstraintSupportsImpliedIntegrality(
      const glop::LinearProgram& linear_program, glop::ColIndex variable,
      glop::RowIndex row);

  // Returns true if the variable occurs in at least one equality constraint.
  bool VariableOccursInAtLeastOneEqualityConstraint(
      const glop::LinearProgram& linear_program, glop::ColIndex variable);

 private:
  const glop::Fractional integer_solution_tolerance_;
};

// --------------------------------------------------------
// ReduceCostOverExclusiveOrConstraintPreprocessor
// --------------------------------------------------------

// For an "exclusive or" constraint (sum Boolean = 1), if all the costs of the
// Boolean variables are positive, then we can subtract the cost of the one
// with minimum cost from the cost of all the others. We can do that for all
// such constraints one by one.
//
// ex: if x,y,z are Boolean variables with respective cost 1,2,1 and x+y+z=1,
// then we can change their costs to 0,1,0 and add 1 to the objective offset
// without changing the cost of any feasible solution.
//
// This seems pretty trivial, but can have a big impact depending on the
// technique we use to solve the MIP. It also makes the objective sparser which
// can only be a good thing.
//
// TODO(user): In more generality, in presence of an exclusive or constraint we
// can shift the cost by any value (even negative), so it may be good to
// maximize the number of coefficients at zero. To investigate.
class ReduceCostOverExclusiveOrConstraintPreprocessor
    : public glop::Preprocessor {
 public:
  explicit ReduceCostOverExclusiveOrConstraintPreprocessor(
      const glop::GlopParameters* mip_parameters)
      : glop::Preprocessor(mip_parameters) {}
  ReduceCostOverExclusiveOrConstraintPreprocessor(
      const ReduceCostOverExclusiveOrConstraintPreprocessor&) = delete;
  ReduceCostOverExclusiveOrConstraintPreprocessor& operator=(
      const ReduceCostOverExclusiveOrConstraintPreprocessor&) = delete;
  ~ReduceCostOverExclusiveOrConstraintPreprocessor() override = default;

  Result Run(glop::LinearProgram* linear_program) override;

 private:
  void RecoverSolutionImpl(glop::SolveStatus&,
                           glop::ProblemSolution*) const final {}
};

// --------------------------------------------------------
// MakeBoundsInteger (work on the MPModelProtoWrapper)
// --------------------------------------------------------

// Makes the bounds of integer variables integer (relaxing outward by at most
// `variable_tolerance`), and snaps the bounds of constraints involving only
// integer variables with integer coefficients to integers (relaxing outward by
// at most `min(constraint_tolerance, ct.tolerance())`), subtracting the exact
// outward relaxation spent from `ct.tolerance()`. Inward tightenings spend no
// budget, and passing `0.0` performs no outward relaxation and spends nothing.
//
// Returns false if the model is proven infeasible.
bool MakeBoundsInteger(double variable_tolerance, double constraint_tolerance,
                       sat::MPModelProtoWrapper* model,
                       SolverLogger* logger = nullptr);

// --------------------------------------------------------
// ClearTrivialConstraints (work on the MPModelProtoWrapper)
// --------------------------------------------------------

// Relaxes constraint bounds that are always satisfied within the variable
// bounds to +/-infinity, and clears constraints whose lower and upper bounds
// are both infinite. This also removes the enforcement literals that always
// hold, and clears the constraints with an enforcement literal that can never
// hold.
void ClearTrivialConstraints(sat::MPModelProtoWrapper* model,
                             SolverLogger* logger = nullptr);

// --------------------------------------------------------
// ExactPresolve (work on the MPModelProtoWrapper)
// --------------------------------------------------------

// Performs some basic presolving using only EXACT bound computation.
//
// This will relax variable/constraint bounds by params.mip_tight_precision()
// before propagation, so it will never cut solutions that were feasible up
// to that tolerance and not dominated via dual reasoning.
//
// Currently this combines ClearTrivialConstraints() and
// sat::PropagateExactBounds().
//
// TODO(user): Add more like enforcement extraction, but this is a bit trickier
// to explain what happens to updated constraint bounds if the update is not
// exact.
bool ExactPresolve(const sat::SatParameters& params,
                   sat::MPModelProtoWrapper* mp_model_wrapper,
                   SolverLogger* logger = nullptr);

// --------------------------------------------------------
// MergeExactDuplicateColumns (work on the MPModelProtoWrapper)
// --------------------------------------------------------

// Postsolve data returned by MergeExactDuplicateColumns() to split the value of
// each merged representative variable back across the original duplicate
// variables.
class DuplicateColumnsPostsolve {
 public:
  struct MergedVar {
    int var;
    double lb;
    double ub;
  };

  DuplicateColumnsPostsolve() = default;
  explicit DuplicateColumnsPostsolve(
      std::vector<std::vector<MergedVar>> classes)
      : classes_(std::move(classes)) {}

  bool empty() const { return classes_.empty(); }
  int num_classes() const { return classes_.size(); }

  // Recovers the values of absorbed duplicate variables in-place from the
  // value of each class's representative variable (`class_members[0].var`).
  void Postsolve(absl::Span<double> solution) const;

 private:
  std::vector<std::vector<MergedVar>> classes_;
};

// Merges non-fixed continuous variables that have identical objective
// coefficient and non-zero constraint coefficients into a single representative
// variable; integer and Boolean duplicate columns are left to CP-SAT's integer
// presolve.
//
// Summed bounds are computed via TightSum (`TightLowerBound()` /
// `TightUpperBound()`), relaxing outward by at most 1 ULP when the exact sum is
// not representable in IEEE-754 double precision so no feasible solution is
// cut (unless finite bounds would overflow double).
//
// Because MPModelProtoWrapper preserves variable indices, absorbed variables
// have their constraint entries and objective coefficient removed and become
// unused [0, 0] integer placeholders in `model`; their values within their
// original [lb, ub] bounds are recovered greedily via TightSum in
// DuplicateColumnsPostsolve::Postsolve().
//
// Does nothing when params.keep_all_feasible_solutions_in_presolve() or
// params.enumerate_all_solutions() is true.
DuplicateColumnsPostsolve MergeExactDuplicateColumns(
    const sat::SatParameters& params, sat::MPModelProtoWrapper* model,
    SolverLogger* logger = nullptr);

// --------------------------------------------------------
// ShiftVariableBounds (work on the MPModelProtoWrapper)
// --------------------------------------------------------

// Postsolve data returned by ShiftVariableBounds() and
// ShiftToZeroAndMarkAsIntegerUnusedVariables() to map shifted variable values
// back to their pre-shift domains.
class VariableShiftPostsolve {
 public:
  VariableShiftPostsolve() = default;
  VariableShiftPostsolve(std::vector<double> offsets,
                         std::vector<double> orig_lbs,
                         std::vector<double> orig_ubs);

  bool empty() const { return offsets_.empty(); }
  absl::Span<const double> offsets() const { return offsets_; }

  // Maps shifted variable values back to their pre-shift domains in-place.
  void Postsolve(absl::Span<double> values) const;

 private:
  std::vector<double> offsets_;
  std::vector<double> orig_lbs_;
  std::vector<double> orig_ubs_;
};

// For each variable, computes a shift with `get_var_shift` and applies it.
// Some variables may be left unshifted (offset 0).
//
// Returns a `VariableShiftPostsolve` (empty if no variable was shifted) whose
// `offsets()` satisfy `new_bound[i] = initial_bound[i] - offsets[i]` and whose
// `Postsolve()` maps shifted variable values back to their pre-shift domains.
// If a solution_hint is present in the model, it is also shifted accordingly.
//
// The shift is exact in the following sense (in internal minimization form):
//   - Every solution of the original model satisfying its exact constraints
//     (without tolerances), shifted by `offsets` in exact real arithmetic,
//     satisfies the shifted model's exact constraints (without tolerances)
//     with objective at most the original objective (so dual bounds stay
//     valid).
//   - Every double solution of the shifted model that is feasible within its
//     constraint tolerances is mapped by `Postsolve()` to a double solution of
//     the original model that is feasible within the original tolerances, with
//     objective differing by at most the increase in
//     `objective_max_rounding_error()`.
//   - Whenever `objective_max_rounding_error()` increases, its updated value
//     is finite and at most `max_objective_error`.
// If this cannot be guaranteed, the model is left unchanged and an empty
// postsolver is returned.
VariableShiftPostsolve ShiftVariableBounds(
    const std::function<double(const sat::MipVariableProto&)>& get_var_shift,
    sat::MPModelProtoWrapper* model, SolverLogger* logger,
    double max_objective_error);

// Fixes unused variables (not appearing in any constraint) whose optimal bound
// in the objective direction is finite, shifts their domain to [0, 0], and
// marks them as integer. Returns a `VariableShiftPostsolve` (empty if no
// variable was shifted) to recover their fixed pre-shift values.
VariableShiftPostsolve ShiftToZeroAndMarkAsIntegerUnusedVariables(
    const sat::SatParameters& params, double max_objective_error,
    sat::MPModelProtoWrapper* model, SolverLogger* logger = nullptr);

// Returns a shift function for ShiftVariableBounds() that moves bounded
// domains not containing zero towards zero, such that the shifted bounds
// `lb - offset` and `ub - offset` are exactly representable.
//
// Fixed variables are shifted to [0, 0], even if their value is not integer.
// Otherwise the shift is an integer, so that rounding to integer in CP-SAT
// matches the original user space, which is also important for detected
// implied integers. Unbounded or empty domains, and domains containing zero,
// are not shifted.
std::function<double(const sat::MipVariableProto&)> IntegerShifts();

// This one should be done just before the final conversion to CP-SAT, see
// sat::FinalCpSatShiftValue().
inline std::function<double(const sat::MipVariableProto& mp_var)>
FinalCpSatShift(double tolerance) {
  return [tolerance](const sat::MipVariableProto& var) {
    return sat::FinalCpSatShiftValue(var.lower_bound(), var.upper_bound(),
                                     var.is_integer(), tolerance);
  };
}

// When we are going to scale floating point variables, it makes sense to shift
// one bound to 0.0 if the domain does not contain zero.
inline double ShiftBeforeScalingValue(double lb, double ub, bool is_integer) {
  if (!is_integer) {
    if (std::isfinite(lb) && lb > 0.0) return lb;
    if (std::isfinite(ub) && ub < 0.0) return ub;
  } else {
    if (std::isfinite(lb) && lb > 0.0) return std::ceil(lb);
    if (std::isfinite(ub) && ub < 0.0) return std::floor(ub);
  }
  return 0.0;
}
inline std::function<double(const sat::MipVariableProto& mp_var)>
ShiftBeforeScaling() {
  return [](const sat::MipVariableProto& var) {
    return ShiftBeforeScalingValue(var.lower_bound(), var.upper_bound(),
                                   var.is_integer());
  };
}

}  // namespace operations_research

#endif  // ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_PREPROCESSOR_H_
