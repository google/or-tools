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

// Sifting algorithm for large wide Linear Programs (m << n).
//
// ============================================================================
// Overview & Literature References
// ============================================================================
//
// Consider a linear program with m constraints and n variables where n >> m
// (for example, set-covering / set-partitioning / crew-pairing LPs with
// thousands of rows and hundreds of thousands to millions of columns), written
// in Chvatal's (1983) notation where c, y, r are row vectors and x, A_j are
// column vectors (avoiding spurious transposes):
//
//   min (or max)  c x
//   subject to    l_r <= A x <= u_r,   l_c <= x <= u_c.
//
// 1. Pricing, Partial Pricing, and Sifting
// ----------------------------------------
// - *Pricing* in the simplex method is the step that scans non-basic columns j
//   to evaluate their reduced costs  rc_j = c_j - y A_j  (where y is the dual
//   row vector) and identifies columns that violate dual feasibility and can
//   therefore enter the basis to improve the objective. In dual simplex, the
//   analogous per-iteration cost is updating the pivot row (UpdateRow) and
//   running the dual ratio test across all n columns.
// - *Partial pricing* (Tomlin, 1974) reduces per-iteration work by scanning
//   only a subset (or cyclic block) of columns per pivot before selecting an
//   entering variable. While effective for primal simplex, partial pricing
//   still builds data structures over all n columns and does not reduce the
//   per-pivot work of dual simplex (UpdateRow + dual ratio test).
// - *Sifting* (Bixby, Gregory, Lustig, Marsten, and Shanno, 1992; Bixby, 2002)
//   is column generation applied to an explicit LP matrix. Rather than passing
//   all n columns to the simplex engine, sifting maintains a small *working
//   set* W of O(m) columns while fixing all excluded columns j not in W at a
//   finite bound. It alternates between:
//     (a) Solving the restricted sub-LP over W (size m x |W|) with
//         RevisedSimplex; and
//     (b) Pricing all excluded columns j not in W in a single sequential pass
//         against either the sub-LP's dual solution y (when OPTIMAL) or its
//         Farkas dual ray r (when PRIMAL_INFEASIBLE / DUAL_UNBOUNDED), adding
//         the most violating columns to W.
//   When a pricing pass finds zero violating excluded columns, the current
//   sub-LP solution (with excluded variables at their fixed bounds) is
//   certified OPTIMAL (or PRIMAL_INFEASIBLE) for the full n-column LP.
//
// 2. Design Choices & Solver Landscape
// ------------------------------------
// Historical precursors and production LP solvers:
// - *1970s partial & multiple pricing (MPSX/370, WHIZARD / Forrest & Tomlin)*:
//   Early large-scale commercial codes such as IBM's MPSX/370 and Ketron's
//   WHIZARD (Tomlin, 1974; Forrest & Tomlin) pioneered sectional/partial
//   pricing and multiple-pricing sub-optimization (selecting a small candidate
//   list of promising columns and pivoting within that list before re-pricing
//   the full matrix), paired with Harris's (1973) DEVEX weights.
// - *IBM OSL (Forrest & Tomlin, 1990s)*: Adopted explicit sifting ("sprint" /
//   column-subset simplex) for airline crew-pairing and wide LPs, iteratively
//   solving restricted subproblems and pricing out-of-subset columns.
// - *CPLEX, Gurobi, Xpress, SoPlex*: CPLEX (Bixby et al., 1992) popularized
//   outer sifting by solving a sequence of restricted primal/dual sub-LPs
//   (often seeded from a barrier or crash basis); Gurobi and FICO Xpress
//   similarly provide dedicated sifting algorithms (invoked automatically or
//   concurrently on very wide matrices, including barrier-to-sifting
//   workflows); SoPlex implements outer sifting over a restricted working
//   sub-LP.
// - *HiGHS and Clp*: Implement *internal active-column masking*, masking
//   excluded columns directly inside the simplex engine to avoid copying
//   columns into a separate sub-LP.
//
// This implementation uses *outer sifting* (separate compact m x |W| sub-LP
// solved by RevisedSimplex) so v1 requires zero changes to RevisedSimplex or
// VariablesInfo, keeps memory locality tight inside the sub-LP, and cleanly
// isolates fallback logic.
//   TODO(user): Consider representing the sub-LP via a column-indirection
//   view instead of copying into a separate LinearProgram in a follow-up CL.
//
// Key algorithmic choices in this implementation (and why they work):
// - *Upfront zero-bound shifting*: Every non-free variable is shifted once up
//   front so its finite bound of smallest magnitude lies at 0.0 (adjusting the
//   constraint bounds and objective offset accordingly). Excluded columns then
//   always sit at 0.0 in shifted space, so appending newly priced columns to
//   `sub_lp` never alters constraint bounds and automatically hits
//   RevisedSimplex's zero-factorization incremental column-addition path.
// - *O(m) initial working set*: Starts with all free variables, lowest-cost
//   singleton columns covering distinct rows, and lowest Euclidean-normalized
//   directed-cost columns up to 2*m.
// - *Dual on pass 0, Primal DEVEX thereafter*: Pass 0 uses dual simplex to
//   avoid severe primal degeneracy on the initial restricted sub-LP. All
//   subsequent rounds use primal simplex with DEVEX pricing (Harris, 1973;
//   Forrest & Goldfarb, 1992), because appending columns at 0.0 preserves
//   primal feasibility and warm-starts directly from the previous basis.
// - *Normalized pricing & Farkas-ray feasibility*: Violating columns are
//   scored by violation / max(1, ||A_j||_2) (Euclidean normalization) so
//   poorly scaled or dense columns do not dominate selection. If the sub-LP is
//   primal infeasible, pricing against the Farkas dual ray identifies excluded
//   columns that can break infeasibility (or proves full-LP infeasibility when
//   none exist).
//   TODO(user): Investigate whether rescaling `sub_lp_` specifically helps
//   when the working set has a narrower coefficient range than the full LP
//   (currently `LPSolver` scales the full LP once before calling sifting).
// - *Strictly-safe column eviction*: When |W| exceeds 6*m, non-basic columns
//   currently sitting at their inactive (zero-shifted) bound with strictly
//   positive reduced-cost slack are evicted down to 3*m, triggered by strict
//   objective improvement and capped at 10 compactions to prevent cycling.
//
// References:
// - R. E. Bixby, J. W. Gregory, I. J. Lustig, R. E. Marsten, D. F. Shanno
//   (1992), "Very Large-Scale Linear Programming: A Case Study in Combining
//   Interior Point and Simplex Methods", Operations Research 40(5):885-897.
// - R. E. Bixby (2002), "Solving Real-World Linear Programs: A Decade and More
//   of Progress", Operations Research 50(1):3-15.
// - V. Chvatal (1983), "Linear Programming", W. H. Freeman and Company.
// - J. J. Forrest and D. Goldfarb (1992), "Steepest-edge simplex algorithms
//   for linear programming", Mathematical Programming 57:341-374.
// - P. M. J. Harris (1973), "Pivot selection methods of the Devex LP code",
//   Mathematical Programming 5:1-28.
// - J. A. Tomlin (1974), "On pricing and backward transformation in linear
//   programming", Mathematical Programming 6:42-47.

#include "ortools/glop/sifting.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/types/span.h"
#include "ortools/algorithms/auto_radix_sort.h"
#include "ortools/algorithms/mode_free_rounding_ops.h"
#include "ortools/base/accurate_sum.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/revised_simplex.h"
#include "ortools/glop/variables_info.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/lp_utils.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace glop {
namespace {

// Maximum number of working-set compactions (evictions) allowed per solve to
// guarantee finite termination and prevent cycling.
constexpr int kMaxCompactions = 10;

// Deterministic time scale matching sparse vector dot-product pricing scans.
constexpr double kPricingDeterministicTimeScale = 1e-8;

struct ScoredColumn {
  ColIndex col;
  Fractional score;
};

struct ColumnState {
  // Shift subtracted from this variable's bounds so that its inactive bound
  // sits at 0.0 in the sub-LP: x_shifted = x_orig - col_shift.
  Fractional col_shift = 0.0;
  Fractional shifted_lb = 0.0;
  Fractional shifted_ub = 0.0;
  // 1 / max(1, ||A_j||_2), used to normalize pricing violations and initial
  // cost scores across columns of differing Euclidean norms.
  Fractional col_inv_norm = 1.0;
  // Non-basic status when excluded from the working set (always corresponds to
  // x_shifted == 0.0 for non-free variables).
  VariableStatus fixed_status = VariableStatus::FREE;
  bool in_working_set = false;
  bool is_free = false;
};

// Keeps at most `k` elements of `cols` with the largest (if `largest_first`) or
// smallest scores, breaking ties deterministically by column index.
void SelectTopK(std::vector<ScoredColumn>& cols, int k, bool largest_first) {
  if (k >= static_cast<int>(cols.size())) return;
  auto nth = cols.begin() + k;
  std::nth_element(
      cols.begin(), nth, cols.end(),
      [largest_first](const ScoredColumn& a, const ScoredColumn& b) {
        if (a.score != b.score) {
          return largest_first ? (a.score > b.score) : (a.score < b.score);
        }
        return a.col < b.col;
      });
  cols.resize(k);
}

// Returns the exact primal value for a non-basic variable at its original
// bound.
// TODO(user): Move ExactNonBasicValue to variables_info.{h,cc} (or
// lp_data_utils) so it can be reused across Glop.
Fractional ExactNonBasicValue(VariableStatus status, Fractional lower_bound,
                              Fractional upper_bound) {
  switch (status) {
    case VariableStatus::AT_LOWER_BOUND:
    case VariableStatus::FIXED_VALUE:
      return lower_bound;
    case VariableStatus::AT_UPPER_BOUND:
      return upper_bound;
    case VariableStatus::FREE:
    case VariableStatus::BASIC:
      return 0.0;
  }
  return 0.0;
}

// Encapsulates all state for a single outer-sifting solve on `lp`.
class SiftingSolver {
 public:
  SiftingSolver(const LinearProgram& lp, const GlopParameters& parameters,
                TimeLimit& time_limit, SolverLogger* absl_nullable logger)
      : lp_(lp),
        parameters_(parameters),
        time_limit_(time_limit),
        active_logger_(logger != nullptr ? logger : &silent_logger_),
        num_rows_(lp.num_constraints()),
        num_cols_(lp.num_variables()),
        opt_sign_(lp.IsMaximizationProblem() ? -1.0 : 1.0),
        shifted_constraint_lb_(lp.constraint_lower_bounds()),
        shifted_constraint_ub_(lp.constraint_upper_bounds()),
        shifted_objective_offset_(lp.objective_offset()),
        col_states_(num_cols_),
        dual_values_(num_rows_, 0.0),
        full_col_to_prev_sub_col_(num_cols_, kInvalidCol) {}

  std::optional<SiftingResult> Solve();

 private:
  // Computes per-column shifts so every non-free variable has its smallest-
  // magnitude finite bound at 0.0, adjusts constraint bounds and objective
  // offset accordingly, and returns false if too many free variables exist.
  bool InitializeColumnShifts();

  // Populates the initial O(m) working set `working_cols_`.
  void SelectInitialWorkingSet();

  // Appends `cols_to_append` (in shifted variable space) to `sub_lp_`.
  void AppendColumnsToSubLp(absl::Span<const ColIndex> cols_to_append);

  // Rebuilds `sub_lp_` from scratch over `working_cols_`.
  // TODO(user): Consider representing the sub-LP via a column-indirection
  // view instead of copying into a separate LinearProgram.
  void RebuildSubLp();

  // Expands the `sub_simplex_` solution over `working_cols_` (in shifted space)
  // back to a full `ProblemSolution` for `lp_`.
  // TODO(user): Consider expressing sifting expansion/unshifting as a
  // Postsolve phase.
  ProblemSolution ExpandSolution(const SolveStatus& solve_status) const;

  // Builds a warm-start `BasisState` for `next_working_cols` by transferring
  // basic/non-basic statuses from `prev_state` (indexed by `prev_working_cols`
  // followed by `num_rows_` slacks) and assigning newly added columns their
  // inactive `fixed_status`.
  BasisState BuildWarmStartState(absl::Span<const ColIndex> prev_working_cols,
                                 const BasisState& prev_state,
                                 absl::Span<const ColIndex> next_working_cols);

  // Prices all excluded non-fixed columns against `dual_values_` (for an
  // OPTIMAL sub-LP) and appends dual-infeasible columns to `violating_cols_`.
  // Returns deterministic time spent pricing.
  double PriceForOptimality(Fractional pricing_tol);

  // Prices all excluded non-fixed columns against the Farkas dual ray
  // `dual_ray` (always oriented for minimization by RevisedSimplex). Returns
  // std::nullopt if `dual_ray` is identically zero; otherwise returns the
  // deterministic time spent pricing.
  std::optional<double> PriceWithDualRay(const DenseColumn& dual_ray);

  // Evicts strongly non-binding non-basic columns (currently at their inactive
  // bound) down to `eviction_target_size`, appends `new_cols`, rebuilds
  // `sub_lp_`, and warm-starts `sub_simplex_`. Returns true if eviction ran.
  bool TryEvictAndRebuild(int eviction_target_size,
                          absl::Span<const ColIndex> new_cols);

  const LinearProgram& lp_;
  const GlopParameters& parameters_;
  TimeLimit& time_limit_;
  SolverLogger silent_logger_;
  SolverLogger* const active_logger_;

  const RowIndex num_rows_;
  const ColIndex num_cols_;
  // +1.0 for minimization, -1.0 for maximization; multiplying a reduced cost or
  // objective by `opt_sign_` converts it to minimization orientation.
  const Fractional opt_sign_;

  DenseColumn shifted_constraint_lb_;
  DenseColumn shifted_constraint_ub_;
  Fractional shifted_objective_offset_;

  StrictITIVector<ColIndex, ColumnState> col_states_;
  // Maps each sub-LP column index (0 .. working_cols_.size() - 1) to its
  // corresponding column index in the full LP `lp_`.
  std::vector<ColIndex> working_cols_;

  LinearProgram sub_lp_;
  RevisedSimplex sub_simplex_;

  // Reusable scratch buffers across sifting rounds.
  DenseColumn dual_values_;
  std::vector<ScoredColumn> violating_cols_;
  std::vector<ColIndex> cols_to_add_;
  // Temporary map from full-LP ColIndex to its previous sub-LP ColIndex
  // (kInvalidCol when not present in `prev_working_cols`). Always restored to
  // all `kInvalidCol` before `BuildWarmStartState()` returns.
  StrictITIVector<ColIndex, ColIndex> full_col_to_prev_sub_col_;
};

bool SiftingSolver::InitializeColumnShifts() {
  const DenseRow& orig_lbs = lp_.variable_lower_bounds();
  const DenseRow& orig_ubs = lp_.variable_upper_bounds();
  const DenseRow& orig_obj = lp_.objective_coefficients();

  // Accumulate per-row shift deltas and the objective offset with Neumaier
  // summation so large cancelling shifts (e.g., +1e20, +1.0, -1e20) do not
  // lose smaller shifts to floating-point cancellation.
  StrictITIVector<RowIndex, NeumaierSum<Fractional>> row_shift_sums(num_rows_);
  NeumaierSum<Fractional> objective_offset_sum;
  objective_offset_sum.Add(lp_.objective_offset());

  int num_free_cols = 0;
  for (ColIndex col(0); col < num_cols_; ++col) {
    ColumnState& state = col_states_[col];
    const Fractional lb = orig_lbs[col];
    const Fractional ub = orig_ubs[col];
    const SparseColumn& sparse_col = lp_.GetSparseColumn(col);

    if (lb == -kInfinity && ub == kInfinity) {
      // Free variables have no finite bound to fix them at, so they must stay
      // in the working set for the entire solve.
      state.is_free = true;
      state.in_working_set = true;
      state.shifted_lb = -kInfinity;
      state.shifted_ub = kInfinity;
      state.fixed_status = VariableStatus::FREE;
      working_cols_.push_back(col);
      ++num_free_cols;
    } else {
      // Choose the finite bound of smallest magnitude as the inactive shift so
      // numerical cancellation in `shifted_constraint_{lb,ub}` is minimized.
      Fractional shift = 0.0;
      if (lb == ub) {
        shift = lb;
        state.fixed_status = VariableStatus::FIXED_VALUE;
      } else if (lb > -kInfinity &&
                 (ub == kInfinity || std::abs(lb) <= std::abs(ub))) {
        shift = lb;
        state.fixed_status = VariableStatus::AT_LOWER_BOUND;
      } else {
        DCHECK(ub < kInfinity);
        shift = ub;
        state.fixed_status = VariableStatus::AT_UPPER_BOUND;
      }
      state.col_shift = shift;
      // Round shifted variable bounds outward so floating-point rounding never
      // shrinks the feasible interval; +-kInfinity propagates unchanged.
      state.shifted_lb = SubRoundDown(lb, shift);
      state.shifted_ub = SubRoundUp(ub, shift);
      // Bail out on finite overflow (e.g., +DBL_MAX - (-DBL_MAX) -> +inf).
      if ((std::isfinite(lb) && !std::isfinite(state.shifted_lb)) ||
          (std::isfinite(ub) && !std::isfinite(state.shifted_ub))) {
        return false;
      }

      // Accumulate `shift * A_col` per row and `shift * c_col` into the
      // objective offset so excluded columns fixed at 0.0 in shifted space
      // contribute their exact original bound values.
      if (shift != 0.0) {
        for (const SparseColumn::Entry e : sparse_col) {
          row_shift_sums[e.row()].Add(shift * e.coefficient());
        }
        objective_offset_sum.Add(shift * orig_obj[col]);
      }
    }

    const Fractional norm = std::sqrt(SquaredNorm(sparse_col));
    state.col_inv_norm = Fractional(1.0) / std::max(Fractional(1.0), norm);
  }

  // Apply compensated Neumaier sums to constraint bounds and objective offset,
  // bailing out cleanly if any sum or shifted bound becomes non-finite.
  shifted_objective_offset_ = objective_offset_sum.Value();
  if (!std::isfinite(shifted_objective_offset_)) return false;
  for (RowIndex row(0); row < num_rows_; ++row) {
    const Fractional row_shift = row_shift_sums[row].Value();
    if (!std::isfinite(row_shift)) return false;
    if (std::isfinite(shifted_constraint_lb_[row])) {
      shifted_constraint_lb_[row] =
          SubRoundDown(shifted_constraint_lb_[row], row_shift);
      // Bail out on finite overflow (e.g., -DBL_MAX - DBL_MAX -> -inf).
      if (!std::isfinite(shifted_constraint_lb_[row])) return false;
    }
    if (std::isfinite(shifted_constraint_ub_[row])) {
      shifted_constraint_ub_[row] =
          SubRoundUp(shifted_constraint_ub_[row], row_shift);
      // Bail out on finite overflow (e.g., +DBL_MAX - (-DBL_MAX) -> +inf).
      if (!std::isfinite(shifted_constraint_ub_[row])) return false;
    }
  }

  // Bail out if too many free variables exist (they cannot be excluded).
  // TODO(user): Return the specific reason for not performing sifting.
  if (num_free_cols >= num_cols_.value() / 2) return false;
  if (parameters_.use_sifting() == GlopParameters::LET_SOLVER_DECIDE &&
      num_free_cols * 10 > num_rows_.value()) {
    return false;
  }
  return true;
}

void SiftingSolver::SelectInitialWorkingSet() {
  const DenseRow& orig_obj = lp_.objective_coefficients();
  const int target_initial_size =
      std::max(1, std::min(num_cols_.value() / 2, 2 * num_rows_.value()));

  // First, pick at most one lowest-directed-cost singleton column per row to
  // provide cheap initial feasibility coverage without dense fill-in.
  if (static_cast<int>(working_cols_.size()) < target_initial_size) {
    RowToColMapping row_singleton(num_rows_, kInvalidCol);
    DenseColumn row_singleton_score(num_rows_, kInfinity);
    for (ColIndex col(0); col < num_cols_; ++col) {
      const ColumnState& state = col_states_[col];
      if (state.in_working_set ||
          state.fixed_status == VariableStatus::FIXED_VALUE) {
        continue;
      }
      const SparseColumn& sparse_col = lp_.GetSparseColumn(col);
      if (sparse_col.num_entries() != EntryIndex(1)) continue;
      const RowIndex row = sparse_col.EntryRow(EntryIndex(0));
      const Fractional minimization_obj = opt_sign_ * orig_obj[col];
      const Fractional directed_obj =
          state.fixed_status == VariableStatus::AT_LOWER_BOUND
              ? minimization_obj
              : -minimization_obj;
      const Fractional score = directed_obj * state.col_inv_norm;
      if (score < row_singleton_score[row]) {
        row_singleton_score[row] = score;
        row_singleton[row] = col;
      }
    }
    for (RowIndex row(0); row < num_rows_; ++row) {
      if (static_cast<int>(working_cols_.size()) >= target_initial_size) break;
      const ColIndex col = row_singleton[row];
      if (col != kInvalidCol && !col_states_[col].in_working_set) {
        col_states_[col].in_working_set = true;
        working_cols_.push_back(col);
      }
    }
  }

  // Fill the remainder up to `target_initial_size` with the lowest
  // Euclidean-normalized directed-cost columns.
  const int num_to_pick =
      std::max(0, target_initial_size - static_cast<int>(working_cols_.size()));
  if (num_to_pick > 0) {
    std::vector<ScoredColumn> initial_candidates;
    initial_candidates.reserve(num_cols_.value());
    for (ColIndex col(0); col < num_cols_; ++col) {
      const ColumnState& state = col_states_[col];
      if (state.in_working_set ||
          state.fixed_status == VariableStatus::FIXED_VALUE) {
        continue;
      }
      const Fractional minimization_obj = opt_sign_ * orig_obj[col];
      const Fractional directed_obj =
          state.fixed_status == VariableStatus::AT_LOWER_BOUND
              ? minimization_obj
              : -minimization_obj;
      initial_candidates.push_back({col, directed_obj * state.col_inv_norm});
    }
    SelectTopK(initial_candidates, num_to_pick, /*largest_first=*/false);
    for (const ScoredColumn& sc : initial_candidates) {
      col_states_[sc.col].in_working_set = true;
      working_cols_.push_back(sc.col);
    }
  }

  // Sort working_cols_ in ascending column order for cache-friendly matrix
  // copying and deterministic sub-LP construction.
  RangeRadixSort(0, num_cols_.value(), working_cols_,
                 [](ColIndex col) { return col.value(); });
}

void SiftingSolver::AppendColumnsToSubLp(
    absl::Span<const ColIndex> cols_to_append) {
  const DenseRow& obj = lp_.objective_coefficients();
  for (const ColIndex full_lp_col : cols_to_append) {
    const ColumnState& state = col_states_[full_lp_col];
    const ColIndex sub_col = sub_lp_.CreateNewVariable();
    sub_lp_.SetObjectiveCoefficient(sub_col, obj[full_lp_col]);
    sub_lp_.SetVariableBounds(sub_col, state.shifted_lb, state.shifted_ub);
    *sub_lp_.GetMutableSparseColumn(sub_col) = lp_.GetSparseColumn(full_lp_col);
  }
  sub_lp_.NotifyThatColumnsAreClean();
}

void SiftingSolver::RebuildSubLp() {
  sub_lp_.Clear();
  sub_lp_.SetMaximizationProblem(lp_.IsMaximizationProblem());
  sub_lp_.SetObjectiveOffset(shifted_objective_offset_);
  sub_lp_.SetObjectiveScalingFactor(lp_.objective_scaling_factor());
  for (RowIndex row(0); row < num_rows_; ++row) {
    sub_lp_.CreateNewConstraint();
    sub_lp_.SetConstraintBounds(row, shifted_constraint_lb_[row],
                                shifted_constraint_ub_[row]);
  }
  AppendColumnsToSubLp(working_cols_);
}

ProblemSolution SiftingSolver::ExpandSolution(
    const SolveStatus& solve_status) const {
  const DenseRow& orig_lbs = lp_.variable_lower_bounds();
  const DenseRow& orig_ubs = lp_.variable_upper_bounds();
  ProblemSolution solution(num_rows_, num_cols_, solve_status.problem_status());

  // Initialize every column to its excluded (inactive) bound value and status.
  for (ColIndex col(0); col < num_cols_; ++col) {
    const VariableStatus status = col_states_[col].fixed_status;
    solution.variable_statuses[col] = status;
    solution.primal_values[col] =
        ExactNonBasicValue(status, orig_lbs[col], orig_ubs[col]);
  }

  // Overwrite active working-set columns with their unshifted sub-LP values.
  for (ColIndex sub_col(0); sub_col < working_cols_.size(); ++sub_col) {
    const ColIndex full_lp_col = working_cols_[sub_col.value()];
    const VariableStatus status = sub_simplex_.GetVariableStatus(sub_col);
    solution.variable_statuses[full_lp_col] = status;
    if (status == VariableStatus::BASIC) {
      solution.primal_values[full_lp_col] =
          sub_simplex_.GetVariableValue(sub_col) +
          col_states_[full_lp_col].col_shift;
    } else {
      solution.primal_values[full_lp_col] = ExactNonBasicValue(
          status, orig_lbs[full_lp_col], orig_ubs[full_lp_col]);
    }
  }

  // Dual values and constraint statuses are invariant under variable shifting,
  // except when floating-point rounding collapses a narrow ranged constraint's
  // shifted bounds to equal values, causing `sub_simplex_` to report
  // `FIXED_VALUE`. Map that back to `AT_LOWER_BOUND` / `AT_UPPER_BOUND` using
  // the dual sign so `LPSolver::IsProblemSolutionConsistent` accepts it.
  const DenseColumn& orig_ct_lbs = lp_.constraint_lower_bounds();
  const DenseColumn& orig_ct_ubs = lp_.constraint_upper_bounds();
  for (RowIndex row(0); row < num_rows_; ++row) {
    const Fractional dual = sub_simplex_.GetDualValue(row);
    solution.dual_values[row] = dual;
    ConstraintStatus ct_status = sub_simplex_.GetConstraintStatus(row);
    if (ct_status == ConstraintStatus::FIXED_VALUE &&
        orig_ct_lbs[row] != orig_ct_ubs[row]) {
      ct_status = (opt_sign_ * dual >= 0.0) ? ConstraintStatus::AT_LOWER_BOUND
                                            : ConstraintStatus::AT_UPPER_BOUND;
    }
    solution.constraint_statuses[row] = ct_status;
  }

  // Transfer unboundedness/infeasibility certificates (rays).
  if (solve_status.Is<SolveStatus::PrimalUnbounded>() ||
      solve_status.Is<SolveStatus::DualInfeasible>()) {
    const DenseRow& sub_primal_ray = sub_simplex_.GetPrimalRay();
    solution.primal_ray.emplace(num_cols_, 0.0);
    for (ColIndex sub_col(0); sub_col < working_cols_.size(); ++sub_col) {
      (*solution.primal_ray)[working_cols_[sub_col.value()]] =
          sub_primal_ray[sub_col];
    }
  } else if (solve_status.Is<SolveStatus::DualUnbounded>() ||
             solve_status.Is<SolveStatus::PrimalInfeasible>()) {
    solution.dual_ray = sub_simplex_.GetDualRay();
    if (!lp_.IsMaximizationProblem()) {
      ChangeSign(&*solution.dual_ray);
    }
  }

  return solution;
}

BasisState SiftingSolver::BuildWarmStartState(
    absl::Span<const ColIndex> prev_working_cols, const BasisState& prev_state,
    absl::Span<const ColIndex> next_working_cols) {
  const ColIndex prev_num_cols(static_cast<int>(prev_working_cols.size()));
  const ColIndex next_num_cols(static_cast<int>(next_working_cols.size()));

  // Record where each column from the previous sub-LP lived in `prev_state`.
  for (ColIndex prev_sub_col(0); prev_sub_col < prev_num_cols; ++prev_sub_col) {
    full_col_to_prev_sub_col_[prev_working_cols[prev_sub_col.value()]] =
        prev_sub_col;
  }

  // Populate statuses for the rebuilt sub-LP:
  // - Columns retained from the previous working set keep their previous
  //   status (preserving the entire basis).
  // - Newly entered columns start non-basic at their inactive zero-shifted
  //   bound (`fixed_status`), which preserves primal feasibility.
  BasisState next_state;
  next_state.statuses.resize(next_num_cols + RowToColIndex(num_rows_));
  for (ColIndex next_sub_col(0); next_sub_col < next_num_cols; ++next_sub_col) {
    const ColIndex full_lp_col = next_working_cols[next_sub_col.value()];
    const ColIndex prev_sub_col = full_col_to_prev_sub_col_[full_lp_col];
    next_state.statuses[next_sub_col] =
        prev_sub_col != kInvalidCol ? prev_state.statuses[prev_sub_col]
                                    : col_states_[full_lp_col].fixed_status;
  }

  // Slack variable statuses sit immediately after structural columns in
  // `BasisState` and transfer 1-to-1 by row index.
  for (RowIndex row(0); row < num_rows_; ++row) {
    next_state.statuses[next_num_cols + RowToColIndex(row)] =
        prev_state.statuses[prev_num_cols + RowToColIndex(row)];
  }

  // Restore the scratch map to all `kInvalidCol` in O(|prev_working_cols|).
  for (const ColIndex full_lp_col : prev_working_cols) {
    full_col_to_prev_sub_col_[full_lp_col] = kInvalidCol;
  }
  return next_state;
}

double SiftingSolver::PriceForOptimality(Fractional pricing_tol) {
  const DenseRow& obj = lp_.objective_coefficients();
  int64_t operations = 0;

  // Scan every excluded non-fixed column j and compute its reduced cost
  //   rc_j = c_j - dual_values A_j.
  // In minimization orientation (`min_rc = opt_sign * rc_j`):
  // - A column fixed at its lower bound (x_j = l_j) can increase and improve
  //   the objective iff min_rc < 0 (violation = -min_rc > 0).
  // - A column fixed at its upper bound (x_j = u_j) can decrease and improve
  //   the objective iff min_rc > 0 (violation = +min_rc > 0).
  // If no column exceeds `allowed_err`, the current sub-LP dual solution is
  // dual-feasible for the full LP, certifying global optimality.
  for (ColIndex col(0); col < num_cols_; ++col) {
    const ColumnState& state = col_states_[col];
    if (state.in_working_set ||
        state.fixed_status == VariableStatus::FIXED_VALUE) {
      continue;
    }
    const SparseColumn& sparse_col = lp_.GetSparseColumn(col);
    operations += sparse_col.num_entries().value() + 1;

    const Fractional cost = obj[col];
    const Fractional rc = cost - ScalarProduct(dual_values_, sparse_col);
    const Fractional min_rc = opt_sign_ * rc;
    const Fractional violation =
        (state.fixed_status == VariableStatus::AT_LOWER_BOUND) ? -min_rc
                                                               : min_rc;

    // Relative tolerance scaled by max(1, |c_j|), matching Glop's dual
    // feasibility check in `LPSolver::LoadAndVerifySolutionInternal`.
    const Fractional allowed_err =
        pricing_tol * std::max(Fractional(1.0), std::abs(cost));
    if (violation > allowed_err) {
      // Normalize by column Euclidean norm (steepest-edge / Bixby et al.
      // scaling) so columns with large coefficients do not crowd out better
      // unit-step improvements.
      violating_cols_.push_back({col, violation * state.col_inv_norm});
    }
  }

  const double dtime =
      kPricingDeterministicTimeScale * static_cast<double>(operations);
  time_limit_.AdvanceDeterministicTime(dtime);
  return dtime;
}

std::optional<double> SiftingSolver::PriceWithDualRay(
    const DenseColumn& dual_ray) {
  const Fractional ray_norm = InfinityNorm(dual_ray);
  if (ray_norm == 0.0) return std::nullopt;
  const Fractional dual_feas_tol = parameters_.dual_feasibility_tolerance();

  // When the restricted sub-LP is primal infeasible, RevisedSimplex returns a
  // Farkas dual ray r (always oriented for minimization) certifying that no
  // feasible point exists over W. An excluded column j can break this Farkas
  // certificate iff moving x_j away from its fixed bound reduces the Farkas
  // infeasibility, i.e., -r A_j > 0 (when at lower bound) or +r A_j > 0
  // (when at upper bound).
  //
  // Compute the numerical tolerance per column from the products actually
  // touched by the column:
  //   col_tol = dual_feas_tol * abs_dot + ray_noise_tol * ray_norm *
  //   col_l1_norm
  // where:
  //   - `dual_feas_tol * abs_dot` (with `abs_dot = sum_i |r_i * a_{ij}|`)
  //     bounds floating-point cancellation error in the dot product `r A_j`;
  //   - `ray_noise_tol * ray_norm * col_l1_norm` (with `ray_noise_tol =
  //     2^6 * eps ≈ 1.42e-14`, `ray_norm = ||r||_inf`, `col_l1_norm =
  //     ||A_j||_1`) bounds the contribution of entrywise numerical noise
  //     (~O(eps * ||r||_inf)) in `dual_ray` to `r A_j`.
  //
  // Why not a simpler threshold?
  // - A global scaled tolerance (`dual_feas_tol * ||r||_inf`) suppresses valid
  //   columns that only touch smaller entries of `dual_ray` or have small
  //   coefficients with large/infinite opposite bounds, risking a false
  //   infeasibility certificate.
  // - A fixed unscaled epsilon (`dual_feas_tol`) avoids the `||r||_inf`
  //   blow-up, but still misses valid columns when `|r_i * a_{ij}| <
  //   dual_feas_tol` (e.g., `||r||_inf = 1` with `|r_0| = 1e-8`) and can
  //   falsely activate columns on pure dot-product cancellation noise when
  //   `||r||_inf` is large (e.g., `+1e9 - 1e9` leaving `1e-6` rounding error).
  // - This per-column tolerance handles all three regimes (disparate ray
  //   entries, small coefficients, and cancellation/entrywise ray noise). If no
  //   excluded column violates its per-column tolerance, the Farkas ray
  //   certifies infeasibility of the full LP.
  constexpr Fractional kRayNoiseFactor =
      Fractional{1 << 6} * std::numeric_limits<Fractional>::epsilon();
  int64_t operations = 0;
  for (ColIndex col(0); col < num_cols_; ++col) {
    const ColumnState& state = col_states_[col];
    if (state.in_working_set ||
        state.fixed_status == VariableStatus::FIXED_VALUE) {
      continue;
    }
    const SparseColumn& sparse_col = lp_.GetSparseColumn(col);
    operations += sparse_col.num_entries().value() + 1;
    Fractional dot = 0.0;
    Fractional abs_dot = 0.0;
    Fractional col_l1_norm = 0.0;
    for (const SparseColumn::Entry e : sparse_col) {
      const Fractional coeff = e.coefficient();
      const Fractional prod = dual_ray[e.row()] * coeff;
      dot += prod;
      abs_dot += std::abs(prod);
      col_l1_norm += std::abs(coeff);
    }
    const Fractional violation =
        (state.fixed_status == VariableStatus::AT_LOWER_BOUND) ? -dot : dot;
    const Fractional col_tol =
        // Cancellation error bound on the dot product `sum_i r_i * a_{ij}`.
        dual_feas_tol * abs_dot +
        // Entrywise numerical noise floor on `dual_ray` (~2^6 * eps *
        // ||r||_inf) propagated through `||A_j||_1`.
        kRayNoiseFactor * ray_norm * col_l1_norm;
    if (violation > col_tol) {
      violating_cols_.push_back({col, violation * state.col_inv_norm});
    }
  }

  const double dtime =
      kPricingDeterministicTimeScale * static_cast<double>(operations);
  time_limit_.AdvanceDeterministicTime(dtime);
  return dtime;
}

bool SiftingSolver::TryEvictAndRebuild(int eviction_target_size,
                                       absl::Span<const ColIndex> new_cols) {
  const int max_evict =
      static_cast<int>(working_cols_.size()) - eviction_target_size;
  if (max_evict <= 0) return false;

  // Collect non-basic columns that are currently sitting at their inactive
  // (zero-shifted) bound with strictly positive reduced-cost slack. Evicting
  // only such columns preserves primal feasibility of the current basis.
  std::vector<ScoredColumn> evictable;
  for (ColIndex sub_col(0); sub_col < working_cols_.size(); ++sub_col) {
    const ColIndex full_lp_col = working_cols_[sub_col.value()];
    const ColumnState& state = col_states_[full_lp_col];
    if (state.is_free) continue;
    const VariableStatus sub_var_status =
        sub_simplex_.GetVariableStatus(sub_col);
    if (sub_var_status != state.fixed_status) continue;

    const Fractional min_rc = opt_sign_ * sub_simplex_.GetReducedCost(sub_col);
    const Fractional slack =
        (sub_var_status == VariableStatus::AT_LOWER_BOUND) ? min_rc : -min_rc;
    // Only evict columns whose reduced-cost slack exceeds the configured
    // threshold scaled by max(1, |c_j|), so columns near zero reduced cost
    // (likely to re-enter on the next round) remain in the working set.
    const Fractional threshold =
        parameters_.sifting_eviction_reduced_cost_threshold() *
        std::max(Fractional(1.0),
                 std::abs(lp_.objective_coefficients()[full_lp_col]));
    if (slack > threshold) {
      evictable.push_back({sub_col, slack});
    }
  }
  if (evictable.empty()) return false;

  // Evict the columns with the largest reduced-cost slack first.
  SelectTopK(evictable, max_evict, /*largest_first=*/true);

  const BasisState prev_state = sub_simplex_.GetState();
  const std::vector<ColIndex> prev_working_cols = working_cols_;

  std::vector<bool> sub_col_evicted(working_cols_.size(), false);
  for (const ScoredColumn& sc : evictable) {
    sub_col_evicted[sc.col.value()] = true;
    col_states_[working_cols_[sc.col.value()]].in_working_set = false;
  }

  int new_size = 0;
  for (int i = 0; i < working_cols_.size(); ++i) {
    if (!sub_col_evicted[i]) {
      working_cols_[new_size++] = working_cols_[i];
    }
  }
  working_cols_.resize(new_size);

  for (const ColIndex full_lp_col : new_cols) {
    col_states_[full_lp_col].in_working_set = true;
    working_cols_.push_back(full_lp_col);
  }

  RebuildSubLp();
  sub_simplex_.LoadStateForNextSolve(
      BuildWarmStartState(prev_working_cols, prev_state, working_cols_));
  return true;
}

std::optional<SiftingResult> SiftingSolver::Solve() {
  if (!InitializeColumnShifts()) return std::nullopt;
  SelectInitialWorkingSet();
  RebuildSubLp();

  SolverLogger sub_logger;
  sub_logger.EnableLogging(VLOG_IS_ON(2));
  sub_logger.SetLogToStdOut(false);
  sub_simplex_.SetLogger(&sub_logger);

  SOLVER_LOG(active_logger_, "Starting sifting on ", num_rows_.value(), "x",
             num_cols_.value(),
             " LP (initial working set: ", working_cols_.size(), " columns).");

  // Pricing tolerance derivation:
  // Start from the tighter of `dual_feasibility_tolerance` (default 1e-7) and
  // `solution_feasibility_tolerance` (default 1e-6), add a 0.5 safety margin
  // to absorb minor postsolve/unscaling drift, and divide by
  // `max(1, |objective_scaling_factor|)` so that excluded columns remain
  // dual-feasible even after `LPSolver` unscales the objective back to the
  // original problem. Clamped at 2^16 * eps (≈ 1.46e-11 for IEEE-754 double)
  // to stay well above machine epsilon.
  constexpr Fractional kMinPricingTol =
      Fractional{1 << 16} * std::numeric_limits<Fractional>::epsilon();
  const Fractional obj_scale =
      std::max(Fractional(1.0), std::abs(lp_.objective_scaling_factor()));
  const Fractional pricing_tol = std::max(
      kMinPricingTol, std::min(parameters_.dual_feasibility_tolerance(),
                               parameters_.solution_feasibility_tolerance()) *
                          0.5 / obj_scale);

  const int max_cols_to_add = std::max(1, num_rows_.value() / 2);
  const int64_t eviction_trigger_size =
      6 * static_cast<int64_t>(num_rows_.value());
  const int eviction_target_size = 3 * num_rows_.value();
  const int64_t max_working_set_size =
      (static_cast<int64_t>(num_cols_.value()) * 3) / 4;
  const int max_rounds = std::max(1, parameters_.sifting_max_rounds());

  int total_iterations = 0;
  int num_compactions = 0;
  double pricing_dtime = 0.0;
  // Use dual simplex on pass 0 (even when the caller requested primal simplex)
  // to avoid primal degeneracy on the initial sub-LP, then switch to primal
  // simplex with DEVEX pricing on subsequent rounds so incremental column
  // additions preserve primal feasibility.
  bool use_primal_next = false;
  bool has_prev_optimal_obj = false;
  Fractional last_eviction_min_obj = kInfinity;

  for (int round = 0; round < max_rounds; ++round) {
    if (const std::optional<InterruptionCause> cause =
            TimeLimitStateToCause(time_limit_);
        cause.has_value()) {
      const SolveStatus status = InitSolveStatus(*cause);
      return SiftingResult{
          status,
          ProblemSolution(num_rows_, num_cols_, status.problem_status()),
          total_iterations, pricing_dtime + sub_simplex_.DeterministicTime()};
    }

    GlopParameters sub_params = parameters_;
    sub_params.set_use_sifting(GlopParameters::NEVER_DO);
    sub_params.set_use_dual_simplex(!use_primal_next);
    if (use_primal_next) {
      sub_params.set_feasibility_rule(GlopParameters::DEVEX);
      sub_params.set_optimization_rule(GlopParameters::DEVEX);
    }
    if (parameters_.max_number_of_iterations() >= 0) {
      const int64_t remaining =
          parameters_.max_number_of_iterations() - total_iterations;
      if (remaining <= 0) {
        const SolveStatus status =
            InitSolveStatus(InterruptionCause::kIterationLimit);
        return SiftingResult{
            status,
            ProblemSolution(num_rows_, num_cols_, status.problem_status()),
            total_iterations, pricing_dtime + sub_simplex_.DeterministicTime()};
      }
      sub_params.set_max_number_of_iterations(remaining);
    }

    sub_simplex_.SetParameters(sub_params);
    const SolveStatus sub_status = sub_simplex_.Solve(sub_lp_, time_limit_);
    total_iterations += static_cast<int>(sub_simplex_.GetNumberOfIterations());

    VLOG(1) << "Sifting round " << round << ": |W|=" << working_cols_.size()
            << "/" << num_cols_.value()
            << ", status=" << GetSolveStatusString(sub_status)
            << ", iters=" << sub_simplex_.GetNumberOfIterations()
            << " (total=" << total_iterations << ")";

    if (sub_status.Is<SolveStatus::Abnormal>() ||
        sub_status.Is<SolveStatus::Imprecise>()) {
      SOLVER_LOG(active_logger_, "Sifting sub-LP returned ",
                 GetSolveStatusString(sub_status),
                 "; falling back to full RevisedSimplex.");
      return std::nullopt;
    }

    if (sub_status.Is<SolveStatus::PrimalUnbounded>() ||
        sub_status.Is<SolveStatus::DualInfeasible>()) {
      SOLVER_LOG(active_logger_, "Sifting finished in ", round + 1, " rounds (",
                 GetSolveStatusString(sub_status),
                 ", working set: ", working_cols_.size(), "/",
                 num_cols_.value(), ", total iterations: ", total_iterations,
                 ").");
      return SiftingResult{sub_status, ExpandSolution(sub_status),
                           total_iterations,
                           pricing_dtime + sub_simplex_.DeterministicTime()};
    }

    if (sub_status.Is<SolveStatus::Init>() ||
        sub_status.Is<SolveStatus::PrimalFeasible>() ||
        sub_status.Is<SolveStatus::DualFeasible>()) {
      // A primal-feasible sub-LP solution is also primal-feasible for the full
      // LP, whereas a dual-feasible sub-LP solution is not necessarily
      // dual-feasible for excluded columns.
      if (sub_status.Is<SolveStatus::PrimalFeasible>()) {
        return SiftingResult{sub_status, ExpandSolution(sub_status),
                             total_iterations,
                             pricing_dtime + sub_simplex_.DeterministicTime()};
      }
      const InterruptionCause cause =
          sub_status.Is<SolveStatus::DualFeasible>()
              ? std::get<SolveStatus::DualFeasible>(sub_status.value).cause
              : std::get<SolveStatus::Init>(sub_status.value).cause;
      const SolveStatus init_status = InitSolveStatus(cause);
      return SiftingResult{
          init_status,
          ProblemSolution(num_rows_, num_cols_, init_status.problem_status()),
          total_iterations, pricing_dtime + sub_simplex_.DeterministicTime()};
    }

    // Price excluded columns against the sub-LP dual solution (if OPTIMAL) or
    // Farkas dual ray (if PRIMAL_INFEASIBLE / DUAL_UNBOUNDED).
    violating_cols_.clear();
    const bool is_optimal = sub_status.Is<SolveStatus::Optimal>();
    if (is_optimal) {
      for (RowIndex row(0); row < num_rows_; ++row) {
        dual_values_[row] = sub_simplex_.GetDualValue(row);
      }
      pricing_dtime += PriceForOptimality(pricing_tol);
    } else if (sub_status.Is<SolveStatus::PrimalInfeasible>() ||
               sub_status.Is<SolveStatus::DualUnbounded>()) {
      const std::optional<double> ray_dtime =
          PriceWithDualRay(sub_simplex_.GetDualRay());
      if (!ray_dtime.has_value()) {
        return std::nullopt;
      }
      pricing_dtime += *ray_dtime;
    } else {
      return std::nullopt;
    }

    if (violating_cols_.empty()) {
      SOLVER_LOG(active_logger_, "Sifting finished in ", round + 1, " rounds (",
                 GetSolveStatusString(sub_status),
                 ", final working set: ", working_cols_.size(), "/",
                 num_cols_.value(), ", total iterations: ", total_iterations,
                 ").");
      return SiftingResult{sub_status, ExpandSolution(sub_status),
                           total_iterations,
                           pricing_dtime + sub_simplex_.DeterministicTime()};
    }

    SelectTopK(violating_cols_, max_cols_to_add, /*largest_first=*/true);
    cols_to_add_.clear();
    cols_to_add_.reserve(violating_cols_.size());
    for (const ScoredColumn& sc : violating_cols_) {
      cols_to_add_.push_back(sc.col);
    }
    RangeRadixSort(0, num_cols_.value(), cols_to_add_,
                   [](ColIndex col) { return col.value(); });

    const int64_t next_working_size =
        static_cast<int64_t>(working_cols_.size()) +
        static_cast<int64_t>(cols_to_add_.size());

    // Optionally evict strongly non-binding non-basic columns when the working
    // set grows large, triggered by strict objective improvement and capped at
    // `kMaxCompactions` to prevent cycling. Divide out
    // `objective_scaling_factor()` so that preprocessed maximization LPs (where
    // `ToMinimizationPreprocessor` negates `objective_scaling_factor()`) have
    // the right sign and unscaled magnitude.
    if (is_optimal && num_compactions < kMaxCompactions) {
      const Fractional obj_scaling = lp_.objective_scaling_factor() != 0.0
                                         ? lp_.objective_scaling_factor()
                                         : 1.0;
      const Fractional current_min_obj =
          (opt_sign_ / obj_scaling) * sub_simplex_.GetObjectiveValue();
      const bool obj_strictly_improved =
          !has_prev_optimal_obj ||
          current_min_obj < last_eviction_min_obj -
                                parameters_.dual_feasibility_tolerance() *
                                    std::max(Fractional(1.0),
                                             std::abs(last_eviction_min_obj));
      if (next_working_size > eviction_trigger_size && obj_strictly_improved &&
          TryEvictAndRebuild(eviction_target_size, cols_to_add_)) {
        ++num_compactions;
        last_eviction_min_obj = current_min_obj;
        has_prev_optimal_obj = true;
        use_primal_next = true;
        continue;
      }
    }

    if (next_working_size > max_working_set_size) {
      SOLVER_LOG(active_logger_, "Sifting working set exceeded ",
                 max_working_set_size, "/", num_cols_.value(),
                 " columns; falling back to full RevisedSimplex.");
      return std::nullopt;
    }

    for (const ColIndex full_lp_col : cols_to_add_) {
      col_states_[full_lp_col].in_working_set = true;
      working_cols_.push_back(full_lp_col);
    }
    AppendColumnsToSubLp(cols_to_add_);

    // Since all excluded variables are shifted to 0, appending columns never
    // modifies constraint bounds, so RevisedSimplex takes its
    // zero-factorization incremental column-addition path automatically.
    use_primal_next = true;
  }

  SOLVER_LOG(active_logger_, "Sifting reached ", max_rounds,
             " rounds; falling back to full RevisedSimplex.");
  return std::nullopt;
}

}  // namespace

bool ShouldUseSifting(const LinearProgram& lp,
                      const GlopParameters& parameters) {
  if (parameters.use_sifting() == GlopParameters::NEVER_DO) return false;
  if (parameters.objective_lower_limit() > -kInfinity ||
      parameters.objective_upper_limit() < kInfinity) {
    return false;
  }
  if (parameters.use_sifting() == GlopParameters::ALWAYS_DO) return true;
  const int64_t num_rows = lp.num_constraints().value();
  const int64_t num_cols = lp.num_variables().value();
  if (num_rows < parameters.sifting_min_rows() ||
      num_cols < parameters.sifting_min_columns()) {
    return false;
  }
  return static_cast<double>(num_cols) >=
         parameters.sifting_min_col_to_row_ratio() *
             static_cast<double>(num_rows);
}

std::optional<SiftingResult> SolveWithSifting(
    const LinearProgram& lp, const GlopParameters& parameters,
    TimeLimit& time_limit, SolverLogger* absl_nullable logger) {
  DCHECK(lp.IsCleanedUp());
  if (lp.num_constraints() <= 0 || lp.num_variables() <= 0) return std::nullopt;
  SiftingSolver solver(lp, parameters, time_limit, logger);
  return solver.Solve();
}

}  // namespace glop
}  // namespace operations_research
