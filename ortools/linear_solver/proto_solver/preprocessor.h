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
#include <variant>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/types/span.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/linear_solver/proto_solver/singleton_presolve.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mip_model_wrapper.h"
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
// Native MIP presolve passes on MipModelProtoWrapper
// --------------------------------------------------------
//
// All `MipModelProtoWrapper` passes below follow the `(F_in, F_out)` contract
// documented on `sat::MipModelProto` (`ortools/sat/mip_model.proto`):
// - Variable bounds are exact; only constraints carry a `tolerance` budget.
// - Passes must preserve `F_in` (up to dual reductions when allowed) and never
//   grow `F_out` (`F_out_new <= F_out_old` after postsolve).
// - Cutting solutions in `F_out \ F_in` or returning infeasible whenever `F_in`
//   is empty is always sound. Options named
//   `locally_consume_tolerance_to_avoid_infeasibility` are best-effort repairs
//   for numerical-noise conflicts when `F_in` is empty: they may narrow `F_out`
//   (never grow it) and may still return infeasible if the local repair fails.

// --------------------------------------------------------
// MakeBoundsInteger (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Tightens the bounds of integer variables inward to integers (with no outward
// relaxation), and snaps the bounds of constraints involving only integer
// variables with integer coefficients to integers (relaxing outward by at most
// `ct.tolerance()`), subtracting the exact outward relaxation spent from
// `ct.tolerance()`. Inward tightenings spend no budget.
//
// Returns false if the model is proven infeasible.
bool MakeBoundsInteger(sat::MipModelProtoWrapper* model,
                       SolverLogger* logger = nullptr);

// --------------------------------------------------------
// ExactBoundPropagate (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Uses sat::PropagateExactBounds() to tighten variable bounds using only exact
// bound computation.
//
// This relaxes constraint bounds (not variable bounds) by
// params.mip_tight_precision() before propagation, so it will never cut
// solutions that were feasible up to that constraint tolerance and not
// dominated via dual reasoning.
MipPresolveStatus ExactBoundPropagate(
    const sat::SatParameters& params,
    sat::MipModelProtoWrapper* mp_model_wrapper,
    SolverLogger* logger = nullptr);

// --------------------------------------------------------
// PresolveTrivialConstraints (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Exact enforcement-literal simplification and empty, free, and redundant
// (implied-free) constraint reductions, optionally followed by dual fixing of
// empty columns on `model`.
//
// Simplifies enforcement literals on fixed variables (removing literals that
// always hold and deleting constraints with a literal that can never hold),
// computes exact constraint activity bounds in TightSum arithmetic, detects
// unconditional constraints infeasible even within `ct.tolerance()`, relaxes
// constraint sides implied within `ct.tolerance()` (also on enforced
// constraints), deletes free constraints, and (when `allow_dual_reductions` is
// true) fixes variables absent from all remaining constraints by dual reasoning
// on the inner minimization objective (picking the value closest to zero when
// the cost is zero). Fixed variables are left in place without reindexing
// variables or modifying the objective (identity postsolve).
MipPresolveStatus PresolveTrivialConstraints(sat::MipModelProtoWrapper* model,
                                             SolverLogger* logger = nullptr,
                                             bool allow_dual_reductions = true);

// --------------------------------------------------------
// MergeExactDuplicateRows (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Merges constraints with identical (up to exact sign flip or power-of-2
// scaling) non-zero linear expressions and enforcement literals. Terms on
// variables fixed at 0.0 are ignored when matching.
//
// Preserves the exact inner/outer feasibility semantics of `MipModelProto`:
// - The merged constraint's bounds `[max(lb1, lb2), min(ub1, ub2)]` preserve
//   the inner solution space `F_in` exactly.
// - The merged constraint's tolerance is set to the largest finite value
//   (capped by the input tolerances) such that its outer solution space `F_out`
//   is contained in the intersection of the original outer spaces.
// - When merging two unenforced duplicate constraints produces conflicting
//   bounds (`max(lb1, lb2) > min(ub1, ub2)`):
//   - If `locally_consume_tolerance_to_avoid_infeasibility` is false, returns
//     `MipPresolveStatus::kInfeasible`.
//   - If `locally_consume_tolerance_to_avoid_infeasibility` is true, performs a
//     best-effort repair under the `(F_in, F_out)` contract: checks whether the
//     outer intervals `[lb_i - tol_i, ub_i + tol_i]` intersect; returns
//     `MipPresolveStatus::kInfeasible` if they do not, otherwise repairs the
//     conflict by merging into an equality `[m, m]` in their intersection using
//     the minimum tolerance consumption (leaving them unmerged if the outer
//     intersection is non-empty in R but contains no representable `double`).
// - Conflicting enforced duplicates are always left unmerged.
// - Two opposite one-sided constraints whose merged bounds are strictly ranged
//   (`lb < ub`) are left unmerged, because forming a two-sided constraint here
//   currently prevents `ExtractEnforcementLiterals()` from extracting big-M
//   enforcement literals.
//
// If no infeasibility is detected, returns `MipPresolveStatus::kReduced` if any
// rows were merged and `MipPresolveStatus::kUnchanged` otherwise.
MipPresolveStatus MergeExactDuplicateRows(
    sat::MipModelProtoWrapper* model, SolverLogger* logger = nullptr,
    bool locally_consume_tolerance_to_avoid_infeasibility = false);

// --------------------------------------------------------
// PresolveFixedVariables (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Removes fixed variables (`lower_bound == upper_bound`) from constraints and
// objective in `model`, leaving the fixed variables themselves in place so
// variable indices stay unchanged (no postsolve needed). Integer variables
// fixed at a fractional value are skipped.
//
// Enforcement literals on fixed variables are decided exactly (satisfied
// literals are dropped and constraints with falsified literals are removed).
// Fixed linear terms are folded into constraint bounds using outward rounding
// in TightSum arithmetic whenever each row's `tolerance` budget covers the
// rounding error. Fixed objective terms are accumulated exactly into
// `exact_objective_offset()` whenever its tight double bounds remain finite,
// clearing each removed variable's `objective_coefficient`.
//
// Returns `MipPresolveStatus::kReduced` if any constraint, enforcement literal,
// or objective term was modified or removed, and
// `MipPresolveStatus::kUnchanged` otherwise.
MipPresolveStatus PresolveFixedVariables(sat::MipModelProtoWrapper* model,
                                         SolverLogger* logger = nullptr);

// --------------------------------------------------------
// SubstituteExactEquivalentVariables (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Postsolve data returned by SubstituteExactEquivalentVariables() to recover
// eliminated variables substituted as `var = scale * target_var` (`scale` in
// {+1.0, -1.0}).
class VariableSubstitutionPostsolve {
 public:
  struct Substitution {
    int var;
    int target_var;
    double scale;
  };

  VariableSubstitutionPostsolve() = default;
  explicit VariableSubstitutionPostsolve(
      std::vector<Substitution> substitutions)
      : substitutions_(std::move(substitutions)) {}

  bool empty() const { return substitutions_.empty(); }
  int num_substitutions() const { return substitutions_.size(); }

  // Replays substitutions in reverse order in-place.
  void Postsolve(absl::Span<double> solution) const;

 private:
  std::vector<Substitution> substitutions_;
};

// Eliminates variables in-place via exact unit substitutions `X = +/-Y` (zero
// coefficient, RHS, or objective rounding error; no tolerance budget spent):
// - From any unenforced 2-term equality `a*X + b*Y == 0` with `|a| == |b|`
//   (for any combination of integer and continuous variables; if one is integer
//   and the other continuous, the continuous variable is eliminated).
// - When `allow_dual_reductions` is true, from a continuous variable `X` with a
//   single lock in its improving objective direction whose sole blocking
//   constraint is an unenforced 2-term inequality `a*X + b*Y >= 0` or `<= 0`
//   with `|a| == |b|` and `X`'s bounds covering `+/-Y`'s domain.
//
// Substitutions are skipped whenever combining objective or constraint
// coefficients (`c_Y + scale * c_X`) is not bit-exact in IEEE-754 double.
// Substituted variables become unused [0, 0] integer placeholders in `model`
// and are restored by `postsolve->Postsolve()`.
//
// When `locally_consume_tolerance_to_avoid_infeasibility` is false, a bound
// conflict within an equivalence class returns `kInfeasible`. When it is true,
// performs a best-effort repair under the `MipModelProto` `(F_in, F_out)`
// contract: if an equivalence class has conflicting bounds (or no integer in
// the intersected domain of an integer representative), the pass tries to
// absorb the gap along the spanning-tree path of equality rows between the
// conflicting variables within their `tolerance()` budgets: if it cannot, it
// returns `kInfeasible` (sound because `F_in` is empty); otherwise it expands
// the affected equality rows' `[0, 0]` bounds outward by the minimum needed
// amount, deducts that amount from their `tolerance()` so `F_out` never grows,
// and leaves the conflicting class unmerged for that round.
//
// If no infeasibility is detected, returns `MipPresolveStatus::kReduced` if any
// substitution or feasibility repair was performed, and
// `MipPresolveStatus::kUnchanged` otherwise.
MipPresolveStatus SubstituteExactEquivalentVariables(
    sat::MipModelProtoWrapper* absl_nonnull model,
    VariableSubstitutionPostsolve* absl_nonnull postsolve,
    SolverLogger* logger = nullptr,
    bool locally_consume_tolerance_to_avoid_infeasibility = false,
    bool allow_dual_reductions = true);

// --------------------------------------------------------
// MergeExactDuplicateColumns (work on the MipModelProtoWrapper)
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
// Because MipModelProtoWrapper preserves variable indices, absorbed variables
// have their constraint entries and objective coefficient removed and become
// unused [0, 0] integer placeholders in `model`; their values within their
// original [lb, ub] bounds are recovered greedily via TightSum in
// DuplicateColumnsPostsolve::Postsolve().
//
// Does nothing when params.keep_all_feasible_solutions_in_presolve() is true.
DuplicateColumnsPostsolve MergeExactDuplicateColumns(
    const sat::SatParameters& params, sat::MipModelProtoWrapper* model,
    SolverLogger* logger = nullptr);

// --------------------------------------------------------
// ShiftVariableBounds (work on the MipModelProtoWrapper)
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
    sat::MipModelProtoWrapper* model, SolverLogger* logger,
    double max_objective_error);

// Fixes unused variables (not appearing in any constraint) whose optimal bound
// in the objective direction is finite, shifts their domain to [0, 0], and
// marks them as integer. Returns a `VariableShiftPostsolve` (empty if no
// variable was shifted) to recover their fixed pre-shift values.
VariableShiftPostsolve ShiftToZeroAndMarkAsIntegerUnusedVariables(
    const sat::SatParameters& params, double max_objective_error,
    sat::MipModelProtoWrapper* model, SolverLogger* logger = nullptr);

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

// --------------------------------------------------------
// MipPostsolveChain
// --------------------------------------------------------

// Ordered sequence of native MIP presolve postsolve steps, applied in reverse
// order to map a presolved primal solution back to the original variable space.
class MipPostsolveChain {
 public:
  using Step =
      std::variant<DuplicateColumnsPostsolve, VariableShiftPostsolve,
                   SingletonColumnsPostsolve, VariableSubstitutionPostsolve>;

  MipPostsolveChain() = default;

  // Appends `step` to the chain. No-op when `step` is empty.
  void Add(Step step);

  bool empty() const { return steps_.empty(); }
  int num_steps() const { return steps_.size(); }

  // Applies all recorded steps in reverse order to `values` in-place. Expects
  // `values` to satisfy the presolved model within its per-constraint
  // tolerances.
  void Postsolve(absl::Span<double> values) const;

 private:
  std::vector<Step> steps_;
};

// --------------------------------------------------------
// ExactPresolve (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Runs exact MIP presolve passes on `mp_model_wrapper`, appending any
// non-empty postsolve steps to `*postsolve`.
//
// We only apply "dual" reductions that can remove feasible solutions if
// `params.keep_all_feasible_solutions_in_presolve()` is false.
//
// TODO(user): Add more passes such as enforcement extraction.
MipPresolveStatus ExactPresolve(
    const sat::SatParameters& params,
    sat::MipModelProtoWrapper* absl_nonnull mp_model_wrapper,
    MipPostsolveChain* absl_nonnull postsolve, double max_objective_error,
    SolverLogger* logger = nullptr);

}  // namespace operations_research

#endif  // ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_PREPROCESSOR_H_
