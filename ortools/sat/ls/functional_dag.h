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

#ifndef ORTOOLS_SAT_LS_FUNCTIONAL_DAG_H_
#define ORTOOLS_SAT_LS_FUNCTIONAL_DAG_H_

#include <cstdint>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

// A single variable assignment delta used by incremental evaluators and
// functional propagation.
struct VarDelta {
  int var = -1;
  int64_t new_value = 0;
};

// One acyclic functional variable definition extracted from a presolved
// `CpModelProto`.
struct FunctionalDef {
  enum class Kind : uint8_t {
    // target = (const_rhs - sum_i coeffs[i] * x[vars[i]]) / target_coeff.
    kLinearEq = 0,
    // target = max_j (expr_consts[j] + sum_{k in expr_j} coeffs[k] *
    // x[vars[k]]).
    kLinMax = 1,
    // Lower-bounded objective variable: target >= expr_j for all j, with
    // positive objective coeff and no upper-bounding uses; optimal feasible
    // value is `max(min_val, max_j expr_j)`.
    kPiecewiseMinObj = 2,
    // Full or disjunctive-partitioned reified linear boolean:
    //   +b => (sum c_i x_i) in target_domain,
    //   ~b => (sum c_i x_i) in complement (or forbidden by caller).
    // Evaluates `b = ((sum c_i x_i) in target_domain) == (target_coeff > 0)`.
    kReifiedLinear = 3,
    // target = prod_j expr_j.
    kIntProd = 4,
    // target = expr_0 / expr_1 (truncated toward zero).
    kIntDiv = 5,
    // target = expr_0 % expr_1.
    kIntMod = 6,
  };

  int target_var = -1;
  int constraint_index = -1;
  // Additional proto constraints fully satisfied by this definition (e.g., the
  // complementary half of `kReifiedLinear` or all lower-bounding rows of
  // `kPiecewiseMinObj`).
  std::vector<int> extra_constraint_indices;
  Kind kind = Kind::kLinearEq;
  int64_t const_rhs = 0;
  int64_t target_coeff = 1;
  int64_t min_val = 0;   // Used by `kPiecewiseMinObj`.
  Domain target_domain;  // Used by `kReifiedLinear`.

  // Flat segmented linear expressions (`num_exprs = expr_offsets.size() - 1`).
  std::vector<int> vars;
  std::vector<int64_t> coeffs;
  std::vector<int> expr_offsets;
  std::vector<int64_t> expr_consts;

  // Distinct positive input variables referenced by this definition.
  std::vector<int> input_vars;
};

// Acyclic DAG of functionally determined variables in topological order
// (inputs strictly before dependents).
//
// Shared by both Scheduling and Routing constraint-up engines to:
//   1. Keep derived variables (`lin_max`, linear equalities, tardiness aux
//      vars, reified ordering booleans) automatically synchronized on writeback
//      and during incremental residual-constraint evaluation.
//   2. Mark consumed constraints as derived so they are excluded from the
//      Residual Constraint Set R.
class FunctionalDag {
 public:
  FunctionalDag() = default;

  // Extracts an acyclic `FunctionalDag` from `model`.
  //   - `forbidden_targets`: variables that must remain primary decision
  //     variables (never selected as `target_var`).
  //   - `skip_constraints`: proto constraint indices already owned by native
  //     primitives (ignored during extraction).
  //   - `allow_gap_reified_bools`: if true, allows a zero-objective degree-2
  //     boolean `b` with `{+b => lin in D1, ~b => lin in D2}` even when
  //     `D1 U D2` has a gap (caller guarantees structural constraints such as
  //     `no_overlap` forbid values in the gap, e.g., OpenShop ordering bools).
  void Build(const CpModelProto& model,
             const std::vector<bool>& forbidden_targets,
             const std::vector<bool>& skip_constraints,
             bool allow_gap_reified_bools = false);

  // Evaluates definition `def_idx` given current `values`. Returns false on
  // arithmetic overflow, division by zero, or non-exact `kLinearEq` division.
  bool EvaluateDef(int def_idx, absl::Span<const int64_t> values,
                   int64_t* out_value) const;

  // Recomputes all derived variables in topological order in `values`.
  // Returns false if any derived variable fails evaluation or falls outside its
  // proto domain.
  bool PropagateAll(absl::Span<int64_t> values) const;

  // Given primary variable changes `primary_deltas` applied conceptually on top
  // of `base_values`, computes the full list of changed variables (including
  // `primary_deltas` and all transitively affected derived variables) into
  // `out_deltas` without mutating `base_values`.
  // Returns false if any derived variable violates its proto domain.
  bool PropagateDeltas(absl::Span<const int64_t> base_values,
                       absl::Span<const VarDelta> primary_deltas,
                       std::vector<VarDelta>* out_deltas) const;

  int num_defs() const { return static_cast<int>(defs_.size()); }
  bool empty() const { return defs_.empty(); }
  absl::Span<const FunctionalDef> defs() const { return defs_; }
  int VarToDef(int var) const { return var_to_def_[var]; }
  bool IsDerivedVar(int var) const { return var_to_def_[var] >= 0; }
  bool IsConsumedConstraint(int ct_idx) const {
    return ct_idx >= 0 &&
           ct_idx < static_cast<int>(consumed_constraints_.size()) &&
           consumed_constraints_[ct_idx];
  }
  const std::vector<bool>& consumed_constraints() const {
    return consumed_constraints_;
  }
  const Domain& VarDomain(int var) const { return var_domains_[var]; }

 private:
  int num_vars_ = 0;
  std::vector<Domain> var_domains_;
  std::vector<FunctionalDef> defs_;
  std::vector<int> var_to_def_;
  CompactVectorVector<int> var_to_dependents_;
  std::vector<bool> consumed_constraints_;

  // Reusable epoch-stamped scratch buffers for `PropagateDeltas()`.
  mutable uint32_t prop_epoch_ = 0;
  mutable std::vector<uint32_t> var_stamp_;
  mutable std::vector<int64_t> var_scratch_;
  mutable std::vector<uint32_t> def_stamp_;
  mutable std::vector<int> dirty_defs_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_FUNCTIONAL_DAG_H_
