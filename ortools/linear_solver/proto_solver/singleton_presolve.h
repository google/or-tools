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

#ifndef ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SINGLETON_PRESOLVE_H_
#define ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SINGLETON_PRESOLVE_H_

#include <vector>

#include "absl/base/nullability.h"
#include "absl/types/span.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/util/logging.h"

namespace operations_research {

// --------------------------------------------------------
// PresolveSingletons (work on the MipModelProtoWrapper)
// --------------------------------------------------------

// Postsolve data returned by PresolveSingletons() for singleton columns
// substituted out of their rows. Each touched row's terms are stored
// once (removed terms in removal order followed by the remaining non-zero
// terms) so k substitutions in a row of length L take O(L + k) time and memory.
class SingletonColumnsPostsolve {
 public:
  SingletonColumnsPostsolve() = default;
  explicit SingletonColumnsPostsolve(int num_variables)
      : num_variables_(num_variables) {}

  bool empty() const { return substitutions_.empty(); }
  int num_variables() const { return num_variables_; }
  int num_substituted_columns() const { return substitutions_.size(); }

  // Allocates a shared row record and returns its index.
  int AddSavedRow();

  // Appends a non-zero term `(var, coeff)` to `saved_row`.
  void AddSavedRowTerm(int saved_row, int var, double coeff);

  // Records the substitution of column `col` (`coeff != 0`) out of
  // `row_lb <= coeff * col + rest <= row_ub` (stored in `saved_row`), appending
  // `(col, coeff)` to `saved_row`. Postsolve() targets `row_ub` if
  // `target_upper`, else `row_lb` (which must be finite). If `is_integer`
  // (which requires integer-valued `col_lb` and `col_ub`), Postsolve() sets
  // `col` to the integer closest to the target side among those satisfying it
  // exactly, clamped to `[col_lb, col_ub]`.
  void AddSubstitution(int col, double coeff, double row_lb, double row_ub,
                       double tolerance, double col_lb, double col_ub,
                       bool is_integer, bool target_upper, int saved_row);

  // Overwrites each substituted column in `solution` in reverse substitution
  // order. For a presolved solution satisfying variable bounds exactly and rows
  // within their tolerances, each restored value is finite, satisfies its
  // bounds exactly, and satisfies its original row within its tolerance.
  // Infeasible candidates get a best-effort value within the column bounds;
  // callers must verify them.
  void Postsolve(absl::Span<double> solution) const;

 private:
  struct SavedRow {
    std::vector<int> vars;
    std::vector<double> coeffs;
  };

  struct Substitution {
    int col;
    double coeff;
    double row_lb;
    double row_ub;
    double tolerance;
    double col_lb;
    double col_ub;
    bool is_integer;
    bool target_upper;
    int saved_row;
    // Index of `(col, coeff)` in `saved_rows_[saved_row]`.
    int removed_index;
  };

  int num_variables_ = 0;
  std::vector<SavedRow> saved_rows_;
  std::vector<Substitution> substitutions_;
};

// Exact worklist-based singleton-row and singleton-column MIP presolve on
// `model` (modifying it in-place without reindexing variables and ignoring
// zero-coefficient terms). Folds singleton rows into variable bounds, fixes
// dominated/free/one-sided singleton columns, and substitutes singleton
// columns out of rows within row tolerances and the `max_objective_error`
// budget on `model->objective_max_rounding_error()` (skipping costed columns
// whose row has >= 3 live terms unless the row is deleted or a ranged row
// becomes one-sided, to avoid bloating the objective). Substitutions are
// recorded in the required `postsolve` (overwritten), which callers must
// replay.
//
// Follows the `(F_in, F_out)` contract documented on `sat::MipModelProto`
// (`ortools/sat/mip_model.proto`). If an unenforced constraint would locally
// prove `F_in` empty (inverted bounds `row_lb > row_ub`, or a singleton row
// infeasible on its variable's domain), performs a best-effort repair by
// expanding the row's inner bounds outward by the minimum
// `double`-representable amount needed to restore local feasibility within the
// constraint's own `tolerance()`, subtracting the consumed amount from
// `tolerance()` so `F_out` never grows (returning `kInfeasible` if no such
// repair exists; shrinking `F_out \ F_in` or returning `kInfeasible` when
// `F_in` is empty is always sound).
//
// See `SatParameters::mip_allow_rational_postsolve` for the semantics of
// `allow_rational_postsolve` (exact callers requiring a guaranteed IEEE-754
// double `Postsolve()` within tolerances must pass `false`).
//
// When `preserve_singleton_row_tolerance > 0.0` (always capped per row by
// `ct.tolerance()`), singleton-row folding avoids discarding up to that inner
// constraint tolerance when converting a row into exact zero-tolerance variable
// bounds: integer singleton rows relax bounds outward by at most
// `min(preserve_singleton_row_tolerance, ct.tolerance())` before integer
// rounding, and locally feasible continuous singleton rows are kept in place
// whenever another row containing the variable could amplify such a residual
// beyond that other row's `tolerance()`.
MipPresolveStatus PresolveSingletons(
    sat::MipModelProtoWrapper* model, SolverLogger* logger,
    SingletonColumnsPostsolve* absl_nonnull postsolve,
    double max_objective_error, bool allow_rational_postsolve = false,
    double preserve_singleton_row_tolerance = 0.0);

}  // namespace operations_research

#endif  // ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SINGLETON_PRESOLVE_H_
