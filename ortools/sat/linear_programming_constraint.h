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

#ifndef ORTOOLS_SAT_LINEAR_PROGRAMMING_CONSTRAINT_H_
#define ORTOOLS_SAT_LINEAR_PROGRAMMING_CONSTRAINT_H_

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/numeric/int128.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/revised_simplex.h"
#include "ortools/glop/variables_info.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_data_utils.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/flow_path_cuts.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/linear_propagation.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/sat/zero_half_cuts.h"
#include "ortools/util/rev.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Thread-safe coordination between a primal-simplex root LP worker and
// dual-simplex full-LP workers (linearization_level >= 2, no lazy constraints).
class SharedRootLpBasis {
 public:
  void RegisterDualSolvedAsLimit(TimeLimit* time_limit) {
    time_limit->RegisterSecondaryExternalBooleanAsLimit(&dual_solved_root_lp_);
  }

  void ClearDualSolvedAsLimit(TimeLimit* time_limit) {
    if (time_limit->SecondaryExternalBooleanAsLimit() ==
        &dual_solved_root_lp_) {
      time_limit->RegisterSecondaryExternalBooleanAsLimit(nullptr);
    }
  }

  void RegisterPrimalBasisAsLimit(bool has_symmetry, TimeLimit* time_limit) {
    time_limit->RegisterSecondaryExternalBooleanAsLimit(
        &primal_basis_available_[has_symmetry]);
  }

  bool DualSolvedRootLp() const { return dual_solved_root_lp_.load(); }
  void NotifyDualSolvedRootLp() { dual_solved_root_lp_.store(true); }

  bool HasBasis(bool has_symmetry) const {
    return primal_basis_available_[has_symmetry].load();
  }

  bool PrimalDone() const {
    absl::MutexLock lock(mutex_);
    return primal_done_;
  }
  void NotifyPrimalDone();

  void AddBasis(bool has_symmetry, bool all_components_optimal,
                std::vector<IntegerVariable> vars,
                std::vector<size_t> row_hashes, glop::BasisState state);

  std::optional<glop::BasisState> GetBasis(
      bool has_symmetry, absl::Span<const IntegerVariable> vars,
      absl::Span<const size_t> row_hashes) const;

 private:
  struct Entry {
    bool has_symmetry = false;
    std::vector<IntegerVariable> vars;
    std::vector<size_t> row_hashes;
    glop::BasisState state;
  };

  std::atomic<bool> dual_solved_root_lp_{false};
  std::array<std::atomic<bool>, 2> primal_basis_available_ = {false, false};

  mutable absl::Mutex mutex_;
  bool primal_done_ ABSL_GUARDED_BY(mutex_) = false;
  std::vector<Entry> bases_ ABSL_GUARDED_BY(mutex_);
};

// Simple class to combine linear expressions efficiently. First in a sparse
// way that switches to dense when the number of non-zeros grows.
class ScatteredIntegerVector {
 public:
  // This must be called with the correct size before any other functions are
  // used.
  void ClearAndResize(int size);

  // Does vector[col] += value and returns false in case of overflow.
  [[nodiscard]] bool Add(glop::ColIndex col, IntegerValue value);

  // Similar to Add() but for multiplier * terms.
  //
  // Returns false if we encountered any integer overflow. If the template bool
  // is false, we do not check for a bit of extra speed.
  template <bool check_overflow = true>
  bool AddLinearExpressionMultiple(IntegerValue multiplier,
                                   absl::Span<const glop::ColIndex> cols,
                                   absl::Span<const IntegerValue> coeffs,
                                   IntegerValue max_coeff_magnitude);

  // Converts the vector to "sum terms <= upper_bound", dividing the
  // coefficients and upper_bound by the GCD of the coefficients in 128-bit
  // arithmetic.
  //
  // This is not const only because non_zeros is sorted. Note that sorting the
  // non-zeros makes the result deterministic whether or not we were in sparse
  // mode.
  //
  // TODO(user): Ideally we should convert to IntegerVariable as late as
  // possible. Prefer to use GetTerms().
  LinearLE128 ConvertToLinearLE128(
      absl::Span<const IntegerVariable> col_to_integer_variable,
      absl::int128 upper_bound,
      std::optional<std::pair<IntegerVariable, IntegerValue>> extra_term =
          std::nullopt);

  // Same as ConvertToLinearLE128(), but narrows the reduced upper bound to
  // IntegerValue. Returns false if the reduced upper bound does not fit in
  // (kMinIntegerValue, kMaxIntegerValue).
  bool ConvertToLinearConstraint(
      absl::Span<const IntegerVariable> col_to_integer_variable,
      absl::int128 upper_bound, LinearConstraint* result);

  void ConvertToCutData(
      absl::int128 rhs,
      absl::Span<const IntegerVariable> col_to_integer_variable,
      absl::Span<const double> lp_solution, IntegerTrail* integer_trail,
      CutData* result);

  // Similar to ConvertToLinearConstraint().
  std::vector<std::pair<glop::ColIndex, IntegerValue>> GetTerms();

  // We only provide the const [].
  IntegerValue operator[](glop::ColIndex col) const {
    return dense_vector_[col];
  }
  const IntegerValue* dense_data() const { return dense_vector_.data(); }

  bool IsSparse() const { return is_sparse_; }
  int num_non_zeros() const {
    return is_sparse_ ? non_zeros_.size() : dense_vector_.size();
  }

 private:
  // If is_sparse is true we maintain the non_zeros positions and bool vector
  // of dense_vector_. Otherwise we don't. Note that we automatically switch
  // from sparse to dense as needed.
  bool is_sparse_ = true;
  std::vector<glop::ColIndex> non_zeros_;
  util_intops::StrongVector<glop::ColIndex, bool> is_zeros_;

  // The dense representation of the vector.
  util_intops::StrongVector<glop::ColIndex, IntegerValue> dense_vector_;
};

// A SAT constraint that enforces a set of linear inequality constraints on
// integer variables using an LP solver.
//
// The propagator uses glop's revised simplex for feasibility and propagation.
// It uses the Reduced Cost Strengthening technique, a classic in mixed integer
// programming, for instance see the thesis of Tobias Achterberg,
// "Constraint Integer Programming", sections 7.7 and 8.8, algorithm 7.11.
// http://nbn-resolving.de/urn:nbn:de:0297-zib-11129
//
// Per-constraint bounds propagation is NOT done by this constraint,
// it should be done by redundant constraints, as reduced cost propagation
// may miss some filtering.
//
// Note that this constraint works with double floating-point numbers, so one
// could be worried that it may filter too much in case of precision issues.
// However, by default, we interpret the LP result by recomputing everything
// in integer arithmetic, so we are exact.
class LinearProgrammingDispatcher;

class LinearProgrammingConstraint : public PropagatorInterface,
                                    ReversibleInterface {
 public:
  typedef glop::RowIndex ConstraintIndex;

  // Each linear programming constraint works on a fixed set of variables.
  // We expect the set of variables to be sorted in increasing order.
  LinearProgrammingConstraint(Model* model,
                              absl::Span<const IntegerVariable> vars);

  ~LinearProgrammingConstraint() override;

  // Add a new linear constraint to this LP.
  void AddLinearConstraint(LinearConstraint ct);

  // Set the coefficient of the variable in the objective. Calling it twice will
  // overwrite the previous value.
  void SetObjectiveCoefficient(IntegerVariable ivar, IntegerValue coeff);

  // The main objective variable should be equal to the linear sum of
  // the arguments passed to SetObjectiveCoefficient().
  void SetMainObjectiveVariable(IntegerVariable ivar) {
    CHECK(!integer_objective_.empty());
    objective_cp_ = ivar;
    objective_cp_is_part_of_lp_ = false;
    for (const IntegerVariable var : integer_variables_) {
      // TODO(user): it is possible that var == NegationOf(objective_cp_).
      // Try to handle this case properly, which would remove the need to
      // be careful with the extra_term in ConvertToLinearConstraint().
      if (var == objective_cp_) {
        objective_cp_is_part_of_lp_ = true;
        break;
      }
    }
  }
  IntegerVariable ObjectiveVariable() const { return objective_cp_; }

  // Register a new cut generator with this constraint.
  void AddCutGenerator(CutGenerator generator);

  // Returns the LP value and reduced cost of a variable in the current
  // solution. These functions should only be called when HasSolution() is true.
  //
  // Note that this solution is always an OPTIMAL solution of an LP above or
  // at the current decision level. We "erase" it when we backtrack over it.
  bool HasSolution() const { return lp_solution_is_set_; }
  double GetSolutionValue(IntegerVariable variable) const;
  bool SolutionIsInteger() const { return lp_solution_is_integer_; }

  // Returns a valid lp lower bound for the current branch, and indicates if
  // the latest LP solve in that branch was solved to optimality or not.
  // During normal operation, we will always propagate the LP, so this should
  // not refer to an optimality status lower in that branch.
  bool AtOptimal() const { return lp_at_optimal_; }
  double ObjectiveLpLowerBound() const { return lp_objective_lower_bound_; }

  // PropagatorInterface API.
  bool Propagate() override;
  bool IncrementalPropagate(absl::Span<const int> watch_indices) override;
  void RegisterWith(Model* model);

  // ReversibleInterface API.
  void SetLevel(int level) override;

  // From outside, the lp should be seen as containing all extended variables.
  int NumVariables() const {
    return static_cast<int>(extended_integer_variables_.size());
  }
  const std::vector<IntegerVariable>& integer_variables() const {
    return extended_integer_variables_;
  }

  std::string DimensionString() const;

  // Returns an IntegerLiteral guided by the underlying LP constraints.
  //
  // This computes the mean of reduced costs over successive calls,
  // and tries to fix the variable which has the highest reduced cost.
  // Tie-breaking is done using the variable natural order.
  std::function<IntegerLiteral()> HeuristicLpReducedCostAverageBranching();

  // Average number of nonbasic variables with zero reduced costs.
  double average_degeneracy() const {
    return average_degeneracy_.CurrentAverage();
  }

  // Stats.
  int64_t total_num_simplex_iterations() const {
    return total_num_simplex_iterations_;
  }
  int64_t total_num_cut_propagations() const {
    return total_num_cut_propagations_;
  }
  int64_t total_num_eq_propagations() const {
    return total_num_eq_propagations_;
  }
  int64_t num_solves() const { return num_solves_; }
  int64_t num_adjusts() const { return num_adjusts_; }
  int64_t num_cut_overflows() const { return num_cut_overflows_; }
  int64_t num_bad_cuts() const { return num_bad_cuts_; }
  int64_t num_scaling_issues() const { return num_scaling_issues_; }

  // This can serve as a timestamp to know if a saved basis is out of date.
  int64_t num_lp_changes() const { return num_lp_changes_; }

  const std::vector<int64_t>& num_solves_by_status() const {
    return num_solves_by_status_;
  }

  const LinearConstraintManager& constraint_manager() const {
    return constraint_manager_;
  }

  // Important: this is only temporarily valid.
  IntegerSumLE128* LatestOptimalConstraintOrNull() const {
    if (optimal_constraints_.empty()) return nullptr;
    return optimal_constraints_.back().get();
  }

  const std::vector<std::unique_ptr<IntegerSumLE128>>& OptimalConstraints()
      const {
    return optimal_constraints_;
  }

  // This api allows temporarily disabling the LP propagator which can be
  // costly during probing or other heavy propagation phases.
  void EnablePropagation(bool enable) {
    if (enabled_ == enable) return;
    enabled_ = enable;
    if (enable) {
      watcher_->CallOnNextPropagate(watcher_id_);
    }
  }
  bool PropagationIsEnabled() const { return enabled_; }

  const glop::BasisState& GetBasisState() const { return state_; }
  void LoadBasisState(const glop::BasisState& state) {
    state_ = state;
    simplex_.LoadStateForNextSolve(state_);
  }

 private:
  // Helper method to fill reduced cost / dual ray reason in 'integer_reason'.
  // Generates a set of IntegerLiterals explaining why the best solution cannot
  // be improved using reduced costs. This is used to generate explanations for
  // both infeasibility and bounds deductions.
  void FillReducedCostReasonIn(const glop::DenseRow& reduced_costs,
                               std::vector<IntegerLiteral>* integer_reason);

  // Reinitialize the LP from a potentially new set of constraints.
  // This fills all data structures and properly rescales the underlying LP.
  //
  // Returns false if the problem is UNSAT (it can happen when presolve is off
  // and some LP constraints are trivially false).
  bool CreateLpFromConstraintManager();

  // Solve the LP, returns false if something went wrong in the LP solver.
  bool SolveLp();

  // Analyzes the result of an LP Solution. Returns false on conflict.
  bool AnalyzeLp();

  // Does some basic preprocessing of a cut candidate. Returns false if we
  // should abort processing this candidate.
  bool PreprocessCut(IntegerVariable first_slack, CutData* cut);

  // Add a "MIR" cut obtained by first taking the linear combination of the
  // row of the matrix according to "integer_multipliers" and then trying
  // some integer rounding heuristic.
  //
  // Return true if a new cut was added to the cut manager.
  bool AddCutFromConstraints(
      absl::string_view name,
      absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
          integer_multipliers,
      TopNCuts* cut_pool = nullptr);

  // Expands `cut` (substituting LP slack variables `>= first_slack` via
  // `tmp_slack_rows_`), divides by GCD, and writes the resulting constraint to
  // `*result`. Returns false on insufficient violation, integer overflow, or
  // when `max_cut_size > 0` and the expanded cut exceeds `max_cut_size`.
  bool ConvertCutToLinearConstraint(absl::string_view name,
                                    absl::string_view info,
                                    IntegerVariable first_slack,
                                    const CutData& cut, int max_cut_size,
                                    LinearConstraint* result);

  // Second half of AddCutFromConstraints().
  bool PostprocessAndAddCut(const std::string& name, const std::string& info,
                            IntegerVariable first_slack, const CutData& cut,
                            int max_cut_size = 0, TopNCuts* cut_pool = nullptr);

  // DEBUG only. Logs the cut, its generator and the base constraint when the
  // cut is violated by the loaded debug solution.
  void LogCutViolatedByDebugSolution(absl::string_view name,
                                     absl::string_view info,
                                     IntegerVariable first_slack,
                                     const CutData& cut) const;

  // Computes and adds the corresponding type of cuts.
  // This can currently only be called at the root node.
  void AddObjectiveCut();
  void AddCGCuts();
  void AddMirCuts();
  void AddZeroHalfCuts();
  void AddFlowPathCuts();

  // Updates the bounds of the LP variables from the CP bounds.
  void UpdateBoundsOfLpVariables();

  // Use the dual optimal lp values to compute an EXACT lower bound on the
  // objective. Fills its reason and performs reduced cost strengthening.
  // Returns false in case of conflict.
  bool PropagateExactLpReason();

  // Same as FillDualRayReason() but performs the computation EXACTLY. Returns
  // false in the case that the problem is not provably infeasible with exact
  // computations, true otherwise.
  bool PropagateExactDualRay();

  // Called by PropagateExactLpReason() and PropagateExactDualRay() to finish
  // propagation.
  bool PropagateLpConstraint(LinearLE128 ct);

  // Returns true if the "optimal constraints" kept for the current branch (the
  // LP explanations, see `PropagateLpConstraint()`) use too much memory, in
  // which case we should not run the LP propagation until we backtrack.
  bool OptimalConstraintsUseTooMuchMemory() const;

  // Returns the number of non-fixed non-basic variables with zero reduced costs
  // and sets num_cols to the number of non-fixed columns in the LP.
  int64_t CalculateDegeneracy(int64_t* num_cols = nullptr);

  // Scales a set of LP row multipliers (at CP scale) to integers by multiplying
  // by a power of two 2^shift, rounding to nearest, and dividing by their GCD.
  // When take_objective_into_account is true, returns the non-negative integer
  // multiplier for the objective (can be zero); otherwise returns 0.
  //
  // Uses outward-rounded IEEE-754 bounds to guarantee that the resulting
  // integer multipliers cannot overflow int64_t coefficients or absl::int128
  // RHS in ComputeNewLinearConstraint<false>() or
  // AddLinearExpressionMultiple<false>(). On scaling failure, leaves output
  // empty and returns 0.
  IntegerValue ScaleMultipliers(
      absl::Span<const std::pair<glop::RowIndex, double>> lp_multipliers,
      bool take_objective_into_account,
      std::vector<std::pair<glop::RowIndex, IntegerValue>>* output) const;

  void IgnoreTrivialConstraintMultipliers(
      std::vector<std::pair<glop::RowIndex, double>>* lp_multipliers);

  // Computes from an integer linear combination of the integer rows of the LP a
  // new constraint of the form "sum terms <= upper_bound". All computations are
  // exact here.
  //
  // Returns false if we encountered any integer overflow. If the template bool
  // is false, we do not check for a bit of extra speed.
  template <bool check_overflow = true>
  bool ComputeNewLinearConstraint(
      absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
          integer_multipliers,
      ScatteredIntegerVector* scattered_vector,
      absl::int128* upper_bound) const;

  // Heuristic to minimize upper_bound - ImpliedLB(terms) by adjusting the
  // integer row multipliers. This makes the new constraint tighter and
  // corrects rounding imprecision from ScaleMultipliers(). If fixed_col is
  // valid, rows touching fixed_col are left unchanged so its coefficient stays
  // constant.
  void AdjustNewLinearConstraint(
      absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
          integer_multipliers,
      ScatteredIntegerVector* scattered_vector, absl::int128* upper_bound,
      glop::ColIndex fixed_col = glop::kInvalidCol) const;

  // Converts a dense representation of a linear constraint to a sparse one
  // expressed in terms of IntegerVariable.
  void ConvertToLinearConstraint(
      const util_intops::StrongVector<glop::ColIndex, IntegerValue>&
          dense_vector,
      IntegerValue upper_bound, LinearConstraint* result);

  // Compute the implied lower bound of the given linear expression using the
  // current variable bounds.
  absl::int128 GetImpliedLowerBound(const LinearLE128& terms) const;

  // Fills the deductions vector with reduced cost deductions that can be made
  // from the current state of the LP solver. The given delta should be the
  // difference between the cp objective upper bound and lower bound given by
  // the lp.
  void ReducedCostStrengtheningDeductions(double cp_objective_delta);

  // Returns the variable value on the same scale as the CP variable value.
  glop::Fractional GetVariableValueAtCpScale(glop::ColIndex var);

  // Gets an LP variable that mirrors a CP variable.
  // The variable should be a positive reference.
  glop::ColIndex GetMirrorVariable(IntegerVariable positive_variable);

  // This must be called on an OPTIMAL LP and will update the data for
  // LPReducedCostAverageDecision().
  void UpdateAverageReducedCosts();

  // Callback underlying LPReducedCostAverageBranching().
  IntegerLiteral LPReducedCostAverageDecision();

  // Updates the simplex iteration limit for the next visit.
  // As per current algorithm, we use a limit which is dependent on size of the
  // problem and drop it significantly if degeneracy is detected. We use
  // DUAL_FEASIBLE status as a signal to correct the prediction. The next limit
  // is capped by 'min_iter' and 'max_iter'. Note that this is enabled only for
  // linearization level 2 and above.
  void UpdateSimplexIterationLimit(int64_t min_iter, int64_t max_iter);

  // Returns the col/coeff of integer_lp_[row].
  absl::Span<const glop::ColIndex> IntegerLpRowCols(glop::RowIndex row) const;
  absl::Span<const IntegerValue> IntegerLpRowCoeffs(glop::RowIndex row) const;

  void ComputeIntegerLpScalingFactors();
  void FillLpData();

  // When all discrete variables are integer in the LP solution but naive
  // rounding of continuous variables is infeasible, solves a standalone
  // continuous-only LP over all non-deletable constraints in
  // constraint_manager_ (with discrete variables substituted out and
  // inequalities nudged inward by half the continuous L1 norm without crossing
  // 0) and rounds the result.
  void MaybeTryCompleteContinuousLpSolution();

  // For debugging. Dump the current integer_lp as a MPModelProto in
  // "/tmp/integer_lp_i.pb".
  void DumpIntegerLp();

  std::vector<size_t> CurrentLpRowHashes() const;
  bool MaybeLoadSharedRootBasis();

  // For ComputeIntegerLpScalingFactors().
  std::vector<double> row_factors_;
  std::vector<double> col_factors_;
  std::vector<double> col_max_;
  std::vector<double> col_min_;

  // True if the last call to ComputeIntegerLpScalingFactors() kept the column
  // scaling factors of the previous LP, in which case the scaled rows that
  // did not change are exactly the same as in the previous LP.
  bool lp_scaling_is_incremental_ = false;
  int num_rows_at_last_full_scaling_ = 0;
  double max_row_ratio_at_last_full_scaling_ = 1.0;

  // This epsilon is related to the precision of the value/reduced_cost returned
  // by the LP once they have been scaled back into the CP domain. So for large
  // domain or cost coefficient, we may have some issues.
  static constexpr double kCpEpsilon = 1e-4;

  // Same but at the LP scale.
  static constexpr double kLpEpsilon = 1e-6;

  // Anything coming from the LP with a magnitude below that will be assumed to
  // be zero.
  static constexpr double kZeroTolerance = 1e-12;

  // Class responsible for managing all possible constraints that may be part
  // of the LP.
  LinearConstraintManager constraint_manager_;

  // We do not want to add too many cuts during each generation round.
  TopNCuts top_n_cuts_ = TopNCuts(10);

  // Initial problem in integer form.
  // We always sort the inner vectors by increasing glop::ColIndex.
  struct LinearConstraintInternal {
    IntegerValue lb;
    IntegerValue ub;

    // Point in integer_lp_cols_/integer_lp_coeffs_ for the actual data.
    int start_in_buffer;
    int num_terms;

    bool lb_is_trivial = false;
    bool ub_is_trivial = false;
  };
  std::vector<glop::ColIndex> integer_lp_cols_;
  std::vector<IntegerValue> integer_lp_coeffs_;

  std::vector<glop::ColIndex> tmp_cols_;
  std::vector<IntegerValue> tmp_coeffs_;
  std::vector<IntegerVariable> tmp_vars_;

  std::vector<std::pair<glop::ColIndex, IntegerValue>> integer_objective_;
  IntegerValue integer_objective_offset_ = IntegerValue(0);
  IntegerValue objective_infinity_norm_ = IntegerValue(0);
  util_intops::StrongVector<glop::RowIndex, LinearConstraintInternal>
      integer_lp_;
  util_intops::StrongVector<glop::RowIndex, IntegerValue> infinity_norms_;
  util_intops::StrongVector<glop::RowIndex, int64_t> row_max_step_;

  // Underlying LP solver API.
  glop::GlopParameters simplex_params_;
  glop::BasisState state_;
  glop::DenseRow obj_with_slack_;
  glop::RevisedSimplex simplex_;

  int64_t next_simplex_iter_ = 500;

  // For the scaling.
  glop::LpScalingHelper scaler_;

  // Temporary data for cuts.
  bool problem_proven_infeasible_by_cuts_ = false;
  CutData base_ct_;

  ScatteredIntegerVector tmp_scattered_vector_;

  std::vector<double> tmp_lp_values_;
  std::vector<IntegerValue> tmp_var_lbs_;
  std::vector<IntegerValue> tmp_var_ubs_;
  std::vector<glop::RowIndex> tmp_slack_rows_;
  std::vector<std::pair<glop::ColIndex, IntegerValue>> tmp_terms_;

  // Used by ScaleMultipliers(). Holds outward-rounded upper bounds on a sum of
  // exact terms (`scaled`, multiplied by 2^shift) and the L1 sum (`unscaled`,
  // 2x the 0.5-per-term rounding-error bound) of rounded row terms.
  struct ScaleBound {
    double scaled = 0.0;
    double unscaled = 0.0;

    bool IsFinite() const;
    void AddObjectiveTerm(int64_t abs_value);
    void AddRowTerm(double abs_mult, int64_t abs_value);
    void AddRowTermUb(double abs_mult, double abs_value_ub);
    int MaxShift(double cap) const;
  };
  std::vector<std::pair<glop::RowIndex, double>> tmp_lp_multipliers_;
  std::vector<std::pair<glop::RowIndex, double>> tmp_cg_multipliers_;
  std::vector<std::pair<glop::RowIndex, IntegerValue>> tmp_integer_multipliers_;
  mutable std::vector<ScaleBound> tmp_col_scale_bounds_;
  mutable std::vector<int> tmp_touched_cols_;

  // Used by AdjustNewLinearConstraint().
  struct AdjustKink {
    int64_t q;
    absl::int128 partial_jump;
    absl::int128 full_jump;
  };
  struct ColBounds {
    int64_t lb;
    int64_t ub;
  };
  bool AdjustSingleRow(int idx, bool allow_sign_change,
                       glop::ColIndex fixed_col,
                       absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
                           integer_multipliers,
                       ScatteredIntegerVector* scattered_vector,
                       absl::int128* upper_bound,
                       bool* blocked_by_sign_change) const;
  mutable std::vector<AdjustKink> tmp_kinks_;
  mutable std::vector<ColBounds> tmp_col_bounds_;
  mutable std::vector<IntegerValue> tmp_adjust_multipliers_;

  // Structures used for mirroring IntegerVariables inside the underlying LP
  // solver: an integer variable var is mirrored by mirror_lp_variable_[var].
  // Note that these indices are dense in [0, integer_variables.size()] so
  // they can be used as vector indices.
  std::vector<IntegerVariable> integer_variables_;
  std::vector<IntegerVariable> extended_integer_variables_;

  // This is only used if we use symmetry folding.
  // Refer to relevant orbit in the LinearConstraintSymmetrizer.
  std::vector<int> orbit_indices_;

  // We need to remember what to optimize if an objective is given, because
  // then we will switch the objective between feasibility and optimization.
  bool objective_is_defined_ = false;
  bool objective_cp_is_part_of_lp_ = false;
  IntegerVariable objective_cp_;

  // Singletons from Model.
  //
  // TODO(user): ObjectiveDefinition and SharedResponseManager are only needed
  // to report the objective bounds during propagation, find a better way to
  // avoid some of these dependencies?
  const SatParameters& parameters_;
  Model* model_;
  TimeLimit* time_limit_;
  IntegerTrail* integer_trail_;
  Trail* trail_;
  SatSolver* sat_solver_;
  GenericLiteralWatcher* watcher_;
  ProductDetector* product_detector_;
  ObjectiveDefinition* objective_definition_;
  SharedStatistics* shared_stats_;
  SharedResponseManager* shared_response_manager_;
  CpModelMapping* cp_model_mapping_;
  absl::BitGenRef random_;
  LinearConstraintSymmetrizer* symmetrizer_;
  LinearPropagator* linear_propagator_;

  int watcher_id_;

  // Cut helpers.
  ZeroHalfCutHelper zero_half_cut_helper_;
  FlowPathCutHelper flow_path_cut_helper_;
  CoverCutHelper cover_cut_helper_;
  IntegerRoundingCutHelper integer_rounding_cut_helper_;
  BoolRLTCutHelper rlt_cut_helper_;

  // Used while deriving cuts.
  ImpliedBoundsProcessor* implied_bounds_processor_;

  // The dispatcher for all LP propagators of the model, allows to find which
  // LinearProgrammingConstraint has a given IntegerVariable.
  LinearProgrammingDispatcher* dispatcher_;

  std::vector<IntegerLiteral> integer_reason_;
  std::vector<IntegerLiteral> deductions_;
  std::vector<IntegerLiteral> deductions_reason_;

  // Repository of IntegerSumLE128 that needs to be kept around for the lazy
  // reasons. Those are new integer constraints that are created each time we
  // solve the LP to a dual-feasible solution. Propagating these constraints
  // both improves the objective lower bound and performs reduced cost
  // fixing.
  int rev_optimal_constraints_size_ = 0;
  std::vector<std::unique_ptr<IntegerSumLE128>> optimal_constraints_;
  std::vector<int64_t> cumulative_optimal_constraint_sizes_;

  // Last OPTIMAL solution found by a call to the underlying LP solver.
  // On IncrementalPropagate(), if the bound updates do not invalidate this
  // solution, Propagate() will not find domain reductions, no need to call it.
  int lp_solution_level_ = 0;
  bool lp_solution_is_set_ = false;
  bool lp_solution_is_integer_ = false;
  std::vector<double> lp_solution_;
  std::vector<double> lp_reduced_cost_;

  // Last objective lower bound found by the LP Solver.
  // We erase this on backtrack.
  int previous_level_ = 0;
  bool lp_at_optimal_ = false;
  double lp_objective_lower_bound_;

  // If non-empty, this is the last known optimal lp solution at root-node. If
  // the variable bounds changed, or cuts were added, it is possible that this
  // solution is no longer optimal though.
  std::vector<double> level_zero_lp_solution_;

  // True if the last time we solved the exact same LP at level zero, no cuts
  // and no lazy constraints were added.
  bool lp_at_level_zero_is_final_ = false;
  int num_force_lp_call_on_next_propagate_ = 0;

  // Same as lp_solution_ but this vector is indexed by IntegerVariable.
  ModelLpVariableMapping& mirror_lp_variable_;
  ModelLpValues& expanded_lp_solution_;
  ModelReducedCosts& expanded_reduced_costs_;

  // Linear constraints cannot be created or modified after this is registered.
  bool lp_constraint_is_registered_ = false;

  std::vector<CutGenerator> cut_generators_;

  // Store some statistics for HeuristicLPReducedCostAverage().
  bool compute_reduced_cost_averages_ = false;
  int num_calls_since_reduced_cost_averages_reset_ = 0;
  std::vector<double> sum_cost_up_;
  std::vector<double> sum_cost_down_;
  std::vector<int> num_cost_up_;
  std::vector<int> num_cost_down_;
  std::vector<double> rc_scores_;

  // All the entries before rev_rc_start_ in the sorted positions correspond
  // to fixed variables and can be ignored.
  int rev_rc_start_ = 0;
  RevRepository<int> rc_rev_int_repository_;
  std::vector<std::pair<double, int>> positions_by_decreasing_rc_score_;

  // Defined as average number of nonbasic variables with zero reduced costs.
  IncrementalAverage average_degeneracy_;
  bool is_degenerate_ = false;

  // Sum of all simplex iterations performed by this class. This is useful to
  // test the incrementality and compare to other solvers.
  int64_t total_num_simplex_iterations_ = 0;

  // As we form candidate cuts, sometimes we can propagate level zero
  // bounds with them.
  FirstFewValues<10> reachable_;
  int64_t total_num_cut_propagations_ = 0;
  int64_t total_num_eq_propagations_ = 0;

  // The number of times we changed the LP.
  int64_t num_lp_changes_ = 0;

  // Some stats on the LP statuses encountered.
  int64_t num_solves_ = 0;
  mutable int64_t num_adjusts_ = 0;
  mutable int64_t num_cut_overflows_ = 0;
  mutable int64_t num_bad_cuts_ = 0;
  mutable int64_t num_scaling_issues_ = 0;
  std::vector<int64_t> num_solves_by_status_;

  // We might temporarily disable the LP propagation.
  bool enabled_ = true;

  // We set that to true if all proto variables are in the LP relaxation and
  // we are at a high enough relaxation level.
  bool integer_solution_are_likely_feasible_ = false;
  int num_infeasible_integer_lp_solutions_ = 0;

  // Logic to throttle level zero calls.
  int64_t num_root_level_skips_ = 0;
  int64_t num_root_level_solves_ = 0;
  double last_root_level_deterministic_duration_ = 0.0;
  double last_root_level_deterministic_time_ = 0.0;

  // Adaptive throttling for non-root LP calls when there is no objective and
  // LP infeasibility (DUAL_UNBOUNDED) rarely occurs.
  int64_t num_non_root_lp_solves_ = 0;
  int64_t num_non_root_dual_unbounded_ = 0;
  int64_t non_root_lp_skip_period_ = 1;
  int64_t non_root_lp_skip_counter_ = 0;

  // Fills the lp solution/reduced costs of the variables substituted by the
  // constraint manager (see LinearConstraintManager::GetSubstitution()). Such
  // columns are empty in the LP, so their values are not meaningful.
  void FillLpValuesOfSubstitutedVariables();

  // Rewrites integer_objective_ using the current substitution of the
  // constraint manager, so that substituted columns have a zero cost.
  void SubstituteEquivalentVariablesInObjective();

  // Used by heuristic to decide if an LP solution seems like a fully feasible
  // solution of the whole problem.
  std::vector<bool> is_continuous_col_;
  int num_continuous_cols_ = 0;
  SharedIncompleteSolutionManager* incomplete_solutions_ = nullptr;
  SharedNearFeasibleSolutionRepository* near_feasible_ = nullptr;
  int num_pushed_incomplete_solutions_ = 0;
  int num_infeasible_continuous_rounding_ = 0;
  std::optional<size_t> last_incomplete_solution_hash_;
  bool pending_continuous_completion_ = false;
  int num_continuous_completions_ = 0;
  int num_continuous_completion_solutions_ = 0;
  std::optional<size_t> last_completion_discrete_hash_;

  int64_t num_trivial_infeasible_lp_constraints_ = 0;
  int64_t num_exact_lp_reason_aborts_ = 0;
  int64_t num_exact_dual_ray_reason_aborts_ = 0;
  int64_t num_exact_dual_ray_not_infeasible_ = 0;

  int dump_index_ = 0;

  const bool use_primal_simplex_;
  SharedRootLpBasis* shared_root_basis_ = nullptr;
  bool has_loaded_shared_basis_ = false;
};

// Solves a standalone continuous-only LP to complete an LP relaxation solution
// whose discrete variables are already integer.
//
// Discrete/fixed columns are substituted out at their rounded values,
// 1-continuous-term constraints tighten column bounds directly, and remaining
// multi-term constraints are nudged inward by half the L1 norm of their
// continuous coefficients (without crossing 0) so nearest-integer rounding of
// the continuous solution stays feasible, with a single warm-started fallback
// pass to exact bounds if inward margins cause infeasibility.
class ContinuousLpCompleter {
 public:
  // Partitions `vars` into unfixed continuous columns (`is_continuous[c]` and
  // current lb < ub) and fixed/discrete columns (clamped round(lp_values[c])).
  // Returns false if there are no unfixed continuous columns or the discrete
  // assignment matches `last_discrete_hash` (updated on return).
  bool Init(absl::Span<const IntegerVariable> vars,
            const std::vector<bool>& is_continuous,
            absl::Span<const double> lp_values,
            const IntegerTrail& integer_trail,
            std::optional<size_t>& last_discrete_hash);

  // Adds one linear constraint over column indices in [0, vars.size()).
  // Returns false immediately if the discrete assignment violates the
  // constraint or empties a continuous column's domain.
  bool AddConstraint(
      IntegerValue lb, IntegerValue ub, bool lb_is_trivial, bool ub_is_trivial,
      absl::Span<const std::pair<glop::ColIndex, IntegerValue>> terms);

  // Solves the continuous-only LP and writes all column values (discrete +
  // completed continuous) into `col_values` (size vars.size()).
  // Returns false if the LP cannot be solved to a primal-feasible point.
  bool Solve(absl::Span<const std::pair<glop::ColIndex, IntegerValue>>
                 integer_objective,
             TimeLimit* time_limit, absl::BitGenRef random,
             std::vector<int64_t>* col_values,
             int64_t* num_simplex_iterations = nullptr);

  bool IsContinuousCol(int col) const {
    return col >= 0 && col < lp_col_of_col_.size() &&
           lp_col_of_col_[col] != glop::kInvalidCol;
  }

  int num_continuous_cols() const { return col_lb_.size(); }
  int num_lp_constraints() const { return lp_.num_constraints().value(); }

 private:
  struct NudgedRow {
    glop::RowIndex row;
    double original_lb;
    double original_ub;
  };
  struct ExactRow {
    int64_t lb;
    int64_t ub;
    bool lb_trivial;
    bool ub_trivial;
    std::vector<std::pair<int, int64_t>> terms;
  };

  // Attempts to fix small rounding violations in exact int64_t arithmetic.
  // Returns the number of remaining violated rows (0 if all rows are feasible).
  int RepairRoundedSolution(std::vector<int64_t>* continuous_values) const;

  int num_cols_ = 0;
  std::vector<glop::ColIndex> lp_col_of_col_;
  std::vector<IntegerValue> discrete_values_;
  std::vector<IntegerValue> col_lb_;
  std::vector<IntegerValue> col_ub_;
  std::vector<NudgedRow> nudged_rows_;
  std::vector<ExactRow> exact_rows_;
  std::vector<std::pair<glop::ColIndex, IntegerValue>> continuous_terms_;
  glop::LinearProgram lp_;
};

// A class that stores which LP propagator is associated to each variable.
// We need to give the hash_map a name so it can be used as a singleton in our
// model.
//
// Important: only positive variables appear here.
class LinearProgrammingDispatcher
    : public absl::flat_hash_map<IntegerVariable,
                                 LinearProgrammingConstraint*> {};

// A class that stores the collection of all LP constraints in a model.
class LinearProgrammingConstraintCollection
    : public std::vector<LinearProgrammingConstraint*> {
 public:
  explicit LinearProgrammingConstraintCollection(Model* model)
      : std::vector<LinearProgrammingConstraint*>() {}
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LINEAR_PROGRAMMING_CONSTRAINT_H_
