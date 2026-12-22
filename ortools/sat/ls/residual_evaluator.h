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

#ifndef ORTOOLS_SAT_LS_RESIDUAL_EVALUATOR_H_
#define ORTOOLS_SAT_LS_RESIDUAL_EVALUATOR_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/ls/functional_dag.h"
#include "ortools/sat/util.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

// Result of evaluating a tentative set of variable deltas against the Residual
// Constraint Set R (constraints not owned by native scheduling/routing
// primitives and not derived by `FunctionalDag`).
struct ResidualEvaluation {
  int64_t violation_delta = 0;
  double weighted_violation_delta = 0.0;
  int64_t residual_obj_delta = 0;
  bool domains_valid = true;
};

// Lightweight, zero-allocation incremental constraint & Lagrangian-penalty
// evaluator compiled strictly over the Residual Constraint Set R.
//
// When R is empty (pure scheduling/routing models), `empty()` is true and the
// evaluator incurs zero compilation, memory, or per-move overhead.
//
// When R is non-empty (semi-pure models like `fzn_tpp`, `fzn_vrplc`,
// `fzn_mspsp`, `fzn_cargo`, `fzn_ship-schedule`, MIPLIB), every structural
// move passes only its touched `VarDelta`s (expanded through `FunctionalDag`
// when needed) and pays O(|touched residual constraints|) work.
class ResidualEvaluator {
 public:
  ResidualEvaluator() = default;

  // Compiles only the proto constraints marked `true` in `is_residual`.
  // `residual_obj_coeffs` (length `model.variables_size()`, or empty if none)
  // specifies any objective terms not already accounted for by native domain
  // objective evaluators.
  void Build(const CpModelProto& model, const std::vector<bool>& is_residual,
             absl::Span<const int64_t> residual_obj_coeffs = {});

  // Installs a full variable assignment and recomputes all cached activities,
  // violations, violated-constraint list, and residual objective from scratch.
  void LoadAssignment(absl::Span<const int64_t> values);

  // Side-effect-free trial evaluation of `deltas` (distinct `var` indices;
  // duplicates are merged safely with last-write-wins semantics). Zero heap
  // allocations in steady state.
  ResidualEvaluation EvaluateDeltas(absl::Span<const VarDelta> deltas) const;

  // Permanently commits `deltas` to `values_` and updates all cached row
  // activities, violations, and violated-constraint tracking in O(|touched|).
  void CommitDeltas(absl::Span<const VarDelta> deltas);

  // Augmented Lagrangian / breakout weight updates over currently violated
  // residual constraints.
  void BumpViolatedWeights(double factor);
  void DecayAllWeights(double factor, double min_weight = 1.0);
  void ResetWeights(double weight = 1.0);

  // Diagnostic self-check recomputing all residual violations from scratch.
  // Returns empty string on exact match.
  std::string VerifyIncrementalState() const;

  // --- Accessors ---
  bool empty() const { return num_compiled_ == 0 && !has_residual_obj_; }
  int num_constraints() const { return num_compiled_; }
  int num_linear_rows() const { return static_cast<int>(linear_rows_.size()); }
  int num_globals() const { return static_cast<int>(globals_.size()); }

  bool IsFeasible() const { return total_violation_ == 0; }
  int64_t total_violation() const { return total_violation_; }
  double weighted_violation() const { return weighted_violation_; }
  int64_t residual_objective() const { return residual_objective_; }
  absl::Span<const int64_t> values() const { return values_; }
  absl::Span<const int> violated_constraints() const {
    return violated_constraints_;
  }
  bool VarAppearsInResidual(int var) const {
    return !var_to_rows_[var].empty() || !var_to_globals_[var].empty() ||
           (has_residual_obj_ && residual_obj_coeffs_[var] != 0);
  }

  // Abstract incremental global residual constraint.
  class ResidualGlobal {
   public:
    virtual ~ResidualGlobal() = default;
    virtual int proto_index() const = 0;
    virtual absl::Span<const int> UsedVars() const = 0;
    virtual int64_t Evaluate(absl::Span<const int64_t> values) const = 0;
  };

 private:
  struct LinearRow {
    int proto_index = -1;
    std::vector<int> vars;
    std::vector<int64_t> coeffs;
    std::vector<int> enforcement_literals;  // Signed CP-SAT literals.
    Domain rhs;
    int64_t activity = 0;
    int num_false_enforcements = 0;
  };

  struct VarRowEntry {
    int row = -1;
    int64_t coeff = 0;    // 0 if enforcement-only.
    int8_t enf_sign = 0;  // +1 positive enf lit, -1 negated enf lit, 0 none.
  };

  void AddLinearRow(int proto_index, std::vector<int> vars,
                    std::vector<int64_t> coeffs, std::vector<int> enforcements,
                    Domain rhs);
  void UpdateViolatedSet(int c, int64_t old_viol, int64_t new_viol);
  static int64_t RowViolation(int64_t activity, int num_false_enf,
                              const Domain& rhs);

  const CpModelProto* model_ = nullptr;
  int num_vars_ = 0;
  int num_compiled_ = 0;
  std::vector<Domain> var_domains_;
  std::vector<int64_t> residual_obj_coeffs_;
  bool has_residual_obj_ = false;

  std::vector<LinearRow> linear_rows_;
  std::vector<std::unique_ptr<ResidualGlobal>> globals_;
  CompactVectorVector<int, VarRowEntry> var_to_rows_;
  CompactVectorVector<int> var_to_globals_;

  // Committed state.
  std::vector<int64_t> values_;
  std::vector<int64_t> violations_;
  std::vector<double> weights_;
  int64_t total_violation_ = 0;
  double weighted_violation_ = 0.0;
  int64_t residual_objective_ = 0;
  std::vector<int> violated_constraints_;
  std::vector<int> pos_in_violated_;

  // Epoch-stamped zero-allocation scratch buffers for trial evaluation.
  mutable uint32_t trial_epoch_ = 0;
  mutable std::vector<uint32_t> var_epoch_;
  mutable std::vector<int> var_delta_pos_;
  mutable std::vector<VarDelta> clean_deltas_;
  mutable std::vector<std::pair<int, int64_t>> saved_old_vals_;
  mutable std::vector<uint32_t> row_epoch_;
  mutable std::vector<int64_t> row_cand_activity_;
  mutable std::vector<int> row_cand_false_enf_;
  mutable std::vector<int> touched_rows_;
  mutable std::vector<uint32_t> global_epoch_;
  mutable std::vector<int> touched_globals_;
  // Scratch mutable copy of `values_` touched only during global evaluation and
  // immediately restored before returning from `EvaluateDeltas()`.
  mutable std::vector<int64_t> scratch_values_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_RESIDUAL_EVALUATOR_H_
