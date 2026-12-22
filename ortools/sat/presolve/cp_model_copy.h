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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_COPY_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_COPY_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/arena.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/sat_clause.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/bitset.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Returned by model copy operations that finish copying without proving
// infeasibility (`kOk`), prove infeasibility (`kUnsat`), or abort early when
// the time limit is reached (`kCopyTimeLimitReached`).
class [[nodiscard]] CopyStatus {
 public:
  constexpr CopyStatus(UnsatStatus) : state_(State::kUnsat) {}
  constexpr CopyStatus(FeasibilityStatus status)
      : state_(status.unsat() ? State::kUnsat : State::kOk) {}
  static constexpr CopyStatus TimeLimitReached() {
    return CopyStatus(State::kTimeLimitReached);
  }
  constexpr bool ok() const { return state_ == State::kOk; }
  constexpr bool unsat() const { return state_ == State::kUnsat; }
  constexpr bool time_limit_reached() const {
    return state_ == State::kTimeLimitReached;
  }
  friend constexpr bool operator==(CopyStatus, CopyStatus) = default;

 private:
  enum class State : uint8_t {
    kOk,
    kUnsat,
    kTimeLimitReached,
  };
  explicit constexpr CopyStatus(State state) : state_(state) {}
  State state_;
};
inline constexpr CopyStatus kCopyTimeLimitReached =
    CopyStatus::TimeLimitReached();

// A variable which is removed from the model during copy.
// This can only be done if the variable is fixed.
constexpr int kNoVariableMapping = kint32min;

// Compact size summary of a CpModelProto used to estimate model copy
// deterministic time.
struct ModelStats {
  int64_t num_variables = 0;
  int64_t num_constraints = 0;
  int64_t num_enforcement_literals = 0;
  int64_t num_literals = 0;
  int64_t num_linear_expressions = 0;
  int64_t num_linear_terms = 0;
  int64_t num_intervals = 0;
  int64_t num_interval_references = 0;
  int64_t num_table_values = 0;
  int64_t num_automaton_transitions = 0;

  bool operator==(const ModelStats& other) const = default;
};

ModelStats ComputeModelStats(const CpModelProto& model_proto);
double EstimateCopyDeterministicTime(const ModelStats& stats);

// A simpler version of PresolveContext with just a few helpers to query and
// manipulate variable domains during the copy and handle remapping.
//
// Only visible for testing.
class ModelCopyHelper {
 public:
  explicit ModelCopyHelper(TimeLimit* time_limit) : time_limit_(time_limit) {}
  TimeLimit* time_limit() const { return time_limit_; }

  // IMPORTANT: Must be called before any other functions in this class.
  //
  // Takes list of num_input_vars domains of the "input" cp_model proto before
  // the mapping. The mapping can be empty or must be of the same size and will
  // remap [0, num_input_vars) into a potential smaller [0, num_output_vars)
  // dense space.
  //
  // More than one variable can be mapped to the same index, in which case these
  // are assumed to be equivalent. And input variables with kNoVariableMapping
  // must be fixed, that is InputIsFixed() should return true.
  FeasibilityStatus InitializeDomains(std::vector<Domain> domains,
                                      absl::Span<const int> mapping);

  // All Input*() functions accept variable indices in the input space. Note
  // however that the "fixed" status might reflect changes we did in the mapped
  // space as we perform the copy.
  bool InputIsFixed(int ref) const;
  bool InputFixedLiteralIsTrue(int ref) const;
  int64_t InputFixedValue(int var) const;
  std::optional<int64_t> InputFixedValueOrNullopt(
      const LinearExpressionProto& expr) const;

  struct FixedLinearArgument {
    int64_t target;
    std::vector<int64_t> exprs;
  };
  std::optional<FixedLinearArgument> InputFixedLinearArgumentOrNullopt(
      const LinearArgumentProto& linear_argument) const;

  // All the *Mapped*() functions work in the mapped space, after the mapping
  // has been applied. All the mutable functions are in this category.
  FeasibilityStatus IntersectMappedDomainWith(int var, const Domain& domain);

  FeasibilityStatus SetMappedLiteralToTrue(int ref) {
    const int value = RefIsPositive(ref) ? 1 : 0;
    return IntersectMappedDomainWith(PositiveRef(ref), Domain(value));
  }

  FeasibilityStatus SetMappedLiteralToFalse(int ref) {
    const int value = RefIsPositive(ref) ? 0 : 1;
    return IntersectMappedDomainWith(PositiveRef(ref), Domain(value));
  }

  // The current variables domains in the mapped space.
  absl::Span<const Domain> MappedDomains() const { return mapped_domains_; }
  const Domain& MappedDomain(int var) const { return mapped_domains_[var]; }
  int64_t MappedMinOf(const LinearExpressionProto& expr) const;

  // Create a new mapped variable. This is only allowed if there is no mapping.
  int NewIntVar(const Domain& domain) {
    UpdateRuleStats("new variable during copy");
    CHECK(mapping_.empty());
    const int index = mapped_domains_.size();
    mapped_domains_.push_back(domain);
    solution_crush_.Resize(mapped_domains_.size());
    return index;
  }

  // Used to track what happened during the copy.
  // DisplaySummary() will list these statistics.
  void UpdateRuleStats(std::string_view name, int num_times = 1) {
    stats_by_rule_name_[name] += num_times;
  }
  void DisplaySummary(SolverLogger* logger) {
    absl::btree_map<std::string, int> sorted_rules(stats_by_rule_name_.begin(),
                                                   stats_by_rule_name_.end());
    for (const auto& entry : sorted_rules) {
      if (entry.second == 1) {
        SOLVER_LOG(logger, "  - rule '", entry.first, "' was applied 1 time.");
      } else {
        SOLVER_LOG(logger, "  - rule '", entry.first, "' was applied ",
                   FormatCounter(entry.second), " times.");
      }
    }
  }

  // This is used to update the solution hint as we create new variables.
  SolutionCrush* solution_crush() { return &solution_crush_; }

 private:
  TimeLimit* time_limit_ = nullptr;

  // We track which of the variable in the input proto was or is now fixed.
  // And for such fixed variable, its fixed value.
  //
  // This is mutable for speed as we can update that when a variable becomes
  // fixed lazily.
  mutable std::vector<bool> input_variable_is_fixed_;
  mutable std::vector<int64_t> input_variable_fixed_values_;

  // Mapping from the input proto indexing to the new one. Fixed variables do
  // not need to be mapped and can have a kNoVariableMapping entry. Note that
  // Boolean might be mapped to negative reference.
  std::vector<int> mapping_;

  // The domain in the output variable index space.
  std::vector<Domain> mapped_domains_;

  // This is used temporarily to transform the hint during copy.
  SolutionCrush solution_crush_;

  // Summary of the performed operations.
  absl::flat_hash_map<std::string, int> stats_by_rule_name_;
};

// This helper class performs copy with simplification from a CpModelProto and a
// partial assignment to another CpModelProto. The purpose is to minimize the
// size of the copied model, as well as to reduce the pressure on the memory
// sub-system.
//
// When first_copy is true, this is also responsible for canonicalizing the
// user-given model so that we don't have to handle all corner cases after this.
class ModelCopy {
 public:
  // If `variable_mapping` is not empty, it is applied to all variable
  // references in all the copied constraints.
  //
  // Fixed variables can be removed by setting their mapped value to
  // `kNoVariableMapping`. If some Boolean variables are fixed, at least one of
  // them must not be removed.
  //
  // Several variables can be mapped to the same variable. Moreover, for Boolean
  // only, we can map a Boolean to the negation of another by using a negated
  // reference.
  explicit ModelCopy(CpModelProto* out_proto, Model* model,
                     absl::Span<const int> variable_mapping = {});

  // Setup new variables from the ones in the given model.
  // The imported variables must be the ones before variable mapping, if any.
  // This must be done first before any other call here. Note that the actual
  // IntegerVariableProto will only be written to the out_model in FinishCopy().
  //
  // Returns kUnsat iff the model was infeasible. This can happen if we map
  // two incompatible variables to the same one, or if some domains were empty.
  FeasibilityStatus ImportVariables(const CpModelProto& in_model);

  // Same as ImportVariables() but from a vector of Domain instead.
  FeasibilityStatus CreateVariablesFromDomains(
      absl::Span<const Domain> domains);

  // This must be done before we import the constraints. The hint will be
  // adapted if we ever create new variables as we canonicalize constraints.
  // Note that the hint will only be written in FinishCopy().
  void ImportSolutionHint(const CpModelProto& in_model);

  // Copies all constraints from in_model to working model of the context.
  //
  // During the process, it will read variable domains from the context, and
  // simplify constraints to minimize the size of the copied model.
  // Thus it is important that the context->working_model already has the
  // variables part copied. The hint must also be imported first so that it can
  // be updated during the simplification.
  //
  // Returns kUnsat if the model is proven infeasible, kCopyTimeLimitReached
  // if the time limit is reached, or kOk otherwise.
  //
  // It does not clear the constraints part of the working model of the context.
  //
  // NOTE(user): If first_copy is true, we will reorder the scheduling
  // constraints so that they only use references to previously defined
  // intervals. This allows being more efficient later in a few preprocessing
  // steps.
  CopyStatus ImportAndSimplifyConstraints(
      const CpModelProto& in_model, bool first_copy = false,
      const std::function<bool(int)>& active_constraints = nullptr);

  // Imports and writes the objective.
  FeasibilityStatus ImportObjective(const CpModelProto& in_model,
                                    bool clear_internal_fields);

  // Copies the non-constraint, non-variable part of the model. `copy_symmetry`
  // is only supported if there is no variable mapping.
  FeasibilityStatus ImportEverythingExceptVariablesConstraintsAndHint(
      const CpModelProto& in_model, bool clear_internal_fields,
      bool copy_symmetry = true);

  // This must be called to finish the copy. Note that variables proto will only
  // be filled at this stage in the out_model.
  //
  // Returns kUnsat iff the model was infeasible.
  FeasibilityStatus FinishCopy(const CpModelProto& in_model);

  // Advanced usage. When a model was copied, interval_mapping[i] will
  // contain for a copied interval with original index i, its new index.
  absl::Span<const int64_t> InternalIntervalMapping() const {
    return interval_mapping_;
  }

 private:
  // Write a summary of what happens to the logger_.
  void DisplaySummary();

  // Overwrites the out_model to be unsat. Returns kUnsat.
  // The arguments are used to log which constraint caused unsat.
  UnsatStatus CreateUnsatModel(int c, const ConstraintProto& ct);

  // Returns false if the constraint is never enforced and can be skipped.
  bool PrepareEnforcementCopy(const ConstraintProto& ct);
  bool PrepareEnforcementCopyWithDup(const ConstraintProto& ct);
  void FinishEnforcementCopy(ConstraintProto* ct);

  // All these functions return kUnsat if the constraint is found infeasible.

  // Copy a constraint that is always false, returning kUnsat if the enforcement
  // literals are empty or creating a constraint forcing at least one of them to
  // be false.
  FeasibilityStatus CopyFalseConstraint();

  // Copy a constraint that is either always or never satisfied.
  FeasibilityStatus CopyTrivialConstraint(bool is_always_satisfied) {
    if (is_always_satisfied) return kOk;
    return CopyFalseConstraint();
  }

  FeasibilityStatus CopyBoolOr(const ConstraintProto& ct);
  FeasibilityStatus CopyBoolOrWithDupSupport(const ConstraintProto& ct,
                                             int one_based_cnf_index);
  FeasibilityStatus FinishBoolOrCopy();

  FeasibilityStatus CopyBoolAnd(const ConstraintProto& ct);
  FeasibilityStatus CopyBoolAndWithDupSupport(const ConstraintProto& ct);

  FeasibilityStatus CopyAtMostOne(const ConstraintProto& ct);
  FeasibilityStatus CopyExactlyOne(const ConstraintProto& ct);
  FeasibilityStatus CopyBoolXor(const ConstraintProto& ct);

  FeasibilityStatus CopyElement(const ConstraintProto& ct);
  FeasibilityStatus CopyIntProd(const ConstraintProto& ct, bool ignore_names);
  FeasibilityStatus CopyIntDiv(const ConstraintProto& ct, bool ignore_names);
  FeasibilityStatus CopyIntMod(const ConstraintProto& ct, bool ignore_names);
  FeasibilityStatus CopyLinear(const ConstraintProto& ct, bool canonicalize);
  void CopyLinearExpression(
      const LinearExpressionProto& expr, LinearExpressionProto* dst,
      const absl::flat_hash_set<int>* mapped_enforcement_literals = nullptr);
  template <typename T>
  void CanonicalizeLinearExpression(
      const absl::flat_hash_set<int>* enforcement_literals,
      std::vector<std::pair<int, T>>& terms, T& offset);

  // This fills the non_fixed_terms_ field.
  template <typename T>
  int64_t FillNonFixedTermsAndReturnOffset(const T& proto_with_vars_and_coeffs,
                                           int64_t offset = 0);

  FeasibilityStatus CopyAutomaton(const CpModelProto& in_model,
                                  const ConstraintProto& ct);
  FeasibilityStatus CopyTable(const CpModelProto& in_model,
                              const ConstraintProto& ct);
  // Remaps a shared array index of `in_model` to working_model_, copying the
  // array on first use.
  void MapSharedArrayIndex(const CpModelProto& in_model, int* index);
  FeasibilityStatus CopyAllDiff(const ConstraintProto& ct);
  FeasibilityStatus CopyLinMax(const ConstraintProto& ct);
  FeasibilityStatus CopyCircuit(const ConstraintProto& ct);
  FeasibilityStatus CopyRoutes(const ConstraintProto& ct);
  FeasibilityStatus CopyInverse(const ConstraintProto& ct);
  FeasibilityStatus CopyReservoir(const ConstraintProto& ct);

  // If we "copy" an interval for a first time, we make sure to create the
  // linear constraint between the start, size and end. This allows simplifying
  // the input proto and client side code. If there are more than one
  // enforcement literals, we replace them with a new one, made equal to their
  // conjunction with two new constraints.
  FeasibilityStatus CopyInterval(const ConstraintProto& ct, int c,
                                 bool ignore_names);
  FeasibilityStatus AddLinearConstraintForInterval(const ConstraintProto& ct);
  int GetOrCreateVariableForConjunction(std::vector<int>* literals);

  // These functions remove unperformed intervals. Note that they require
  // intervals to appear before (validated) as they test unperformed by testing
  // if interval_mapping_ is empty.
  void CopyAndMapNoOverlap(const ConstraintProto& ct);
  void CopyAndMapNoOverlap2D(const ConstraintProto& ct);
  FeasibilityStatus CopyAndMapCumulative(const ConstraintProto& ct);

  FeasibilityStatus CopyObjective(const CpObjectiveProto& objective,
                                  bool clear_internal_fields);
  void CopyFloatingPointObjective(const FloatObjectiveProto& objective);

  // Expands linear expressions with more than one variable in constraints which
  // internally only support affine expressions (such as all_diff, element,
  // interval, reservoir, table, etc). This creates new variables for each such
  // expression, and replaces the original expressions with the new variables in
  // the constraints.
  void ExpandNonAffineExpressions();
  // Replaces the expression sum a_i * x_i + c with gcd * y + c, where y is a
  // new variable defined with an additional constraint y = sum a_i / gcd * x_i.
  void MaybeExpandNonAffineExpression(LinearExpressionProto* expr);
  void MaybeExpandNonAffineExpressions(LinearArgumentProto* linear_argument);

  int MapLiteralEvenIfFixed(int lit) {
    if (variable_mapping_.empty()) return lit;
    if (helper_.InputIsFixed(lit)) {
      const int true_mapped_lit = GetTrueMappedLiteral();
      return helper_.InputFixedLiteralIsTrue(lit) ? true_mapped_lit
                                                  : NegatedRef(true_mapped_lit);
    }
    return MapLiteral(lit);
  }

  // `lit` must not have a fixed value, otherwise it might have no mapping.
  // Use MapLiteralEvenIfFixed() if unsure.
  int MapLiteral(int lit) const {
    DCHECK(!helper_.InputIsFixed(lit));
    if (variable_mapping_.empty()) return lit;
    const int mapped_ref = variable_mapping_[PositiveRef(lit)];
    DCHECK_NE(mapped_ref, kNoVariableMapping);
    return RefIsPositive(lit) ? mapped_ref : NegatedRef(mapped_ref);
  }

  // Normalizes `ref` to a positive reference, replaces fixed terms with an
  // updated `offset` and a 0 `coeff`, and remaps the variable if a variable
  // mapping is present.
  template <typename T>
  void MapTerm(int& ref, T& coeff, T& offset) const;

  // Helper to convert old proto format (single var) into new
  // LinearExpressionProto format.
  void ConvertSingleVarFormatToExpr(int var, LinearExpressionProto* expr);

  int GetTrueMappedLiteral();

  // A positive only index for mapped literals. Useful for storing literals in
  // bitsets.
  DEFINE_STRONG_INDEX_TYPE(PositiveOnlyLitIndex);

  PositiveOnlyLitIndex GetPositiveRefIndex(int lit) {
    return PositiveOnlyLitIndex(PositiveRef(lit) * 2 +
                                (RefIsPositive(lit) ? 0 : 1));
  }

  int GetRefFromPositiveIndex(PositiveOnlyLitIndex index) {
    return (index.value() & 1) ? NegatedRef(index.value() / 2)
                               : index.value() / 2;
  }

  PositiveOnlyLitIndex GetMaxIndex() {
    return PositiveOnlyLitIndex(helper_.MappedDomains().size() * 2);
  }

  ModelCopyHelper helper_;
  const SatParameters& params_;
  TimeLimit* time_limit_;
  SolverLogger* logger_;
  CpModelProto* working_model_;

  absl::Span<const int> variable_mapping_;

  // If some original Boolean variables are fixed at least one of them must not
  // be removed by the variable mapping, from which we compute this always true
  // mapped literal.
  std::optional<int> true_mapped_literal_;
  LratProofHandler* lrat_proof_handler_;

  // Temp vectors.
  std::vector<std::pair<int, int64_t>> non_fixed_terms_;
  std::vector<int64_t> interval_mapping_;
  int starting_constraint_index_ = 0;

  // Maps the shared array indices of the model being imported by
  // ImportAndSimplifyConstraints() to their index in working_model_, or -1 if
  // they were not copied yet. Only referenced arrays are copied, once each.
  std::vector<int> shared_array_mapping_;

  // These contain mapped literals.
  std::vector<int> temp_enforcement_literals_;
  absl::flat_hash_set<int> temp_enforcement_literals_set_;
  SparseBitset<PositiveOnlyLitIndex> temp_literals_;

  ConstraintProto tmp_constraint_;

  // Temp vectors used for LRAT.
  std::vector<Literal> temp_clause_;
  std::vector<Literal> temp_simplified_clause_;
  std::vector<ClausePtr> temp_proof_;

  // Map used in GetOrCreateVariableForConjunction() to avoid creating duplicate
  // variables for identical sets of literals.
  absl::flat_hash_map<std::vector<int>, int> boolean_product_encoding_;
  // Map used in ExpandNonAffineExpressions() to avoid creating duplicate
  // variables for the identical non affine expressions.
  absl::flat_hash_map<std::vector<std::pair<int, int64_t>>, int>
      non_affine_expression_to_new_var_;
};

// Copy in_proto to out_proto.
// It performs on the fly simplification, and returns kUnsat if the
// model is proved infeasible. It reads the parameters 'ignore_names' and keeps
// or deletes variables and constraints names accordingly.
//
// This should only be called on the first copy of the user given model.
// Note that this reorders all constraints that use intervals last. We lose the
// user-defined order, but hopefully that should not matter too much.
FeasibilityStatus CopyModel(const CpModelProto& in_proto,
                            bool clear_internal_fields, CpModelProto* out_proto,
                            Model* model);

// Same as CopyModel() except that variable domains are read from domains and
// constraints might be filtered. Returns kUnsat if the model is infeasible,
// kCopyTimeLimitReached if the time limit is reached, or kOk otherwise.
CopyStatus CopyModelAdvanced(const CpModelProto& in_proto,
                             bool clear_internal_fields,
                             absl::Span<const Domain> domains,
                             const std::function<bool(int)>& active_constraints,
                             std::vector<int>* interval_mapping,
                             CpModelProto* out_proto, Model* model);

// Accessing Domain can be expensive, so we maintain a vector of bool for the
// hot spots.
class VariableDomains {
 public:
  void Reset(int num_vars);

  absl::Span<const Domain> AsSpan() const { return domains_; }
  Domain operator[](int var) const { return domains_[var]; }
  size_t size() const { return domains_.size(); }

  bool HasTwoValues(int var) const { return has_two_values_[var]; }
  bool IsFixed(int var) const { return is_fixed_[var]; }

  absl::Span<const int> FixedVariables() const { return fixed_vars_; }

  void Set(int var, Domain d);

 private:
  // Depends on domain updates.
  std::vector<Domain> domains_;
  std::vector<bool> has_two_values_;
  std::vector<bool> is_fixed_;
  std::vector<int> fixed_vars_;
};

// A CpModelProto copy where fixed and non-representative variables are removed,
// which can be dynamically updated when new bounds or equivalences are found.
//
// Non-fixing bound updates are applied incrementally in place to
// `var_domains()`, while `proto()` is rebuilt once the fraction of unfixed
// variables newly fixed or merged by equivalences reaches
// `min_variable_reduction_ratio`.
class DenseModelCopy {
 public:
  // active_constraints() will be used when copying input_model_proto into the
  // dense model.
  DenseModelCopy(absl::string_view name, const CpModelProto& input_model_proto,
                 SharedBoundsManager* shared_bounds,
                 SharedClausesManager* shared_clauses,
                 std::function<bool(int)> active_constraints = nullptr);

  // Sets the time limit used to account the deterministic time of this class,
  // and advances it by the deterministic time spent in the constructor.
  void SetTimeLimit(TimeLimit* time_limit);

  // The timestamps of the shared bounds and equivalences used at the last full
  // model build. Incremental domain updates do not change these timestamps.
  int64_t bounds_timestamp() const { return bounds_timestamp_; }
  int64_t equivalences_timestamp() const { return equivalences_timestamp_; }

  // The dense model proto and the domains of its variables.
  const CpModelProto& proto() const {
    return model_proto_ != nullptr ? *model_proto_ : input_model_proto_;
  }
  const VariableDomains& var_domains() const { return var_domains_; }

  // Updates `var_domains()` incrementally with the latest shared bounds and,
  // when the fraction of unfixed variables newly fixed or merged by
  // equivalences is at least `min_variable_reduction_ratio` (or on the first
  // call when `active_constraints` is set), rebuilds `proto()` to remove fixed
  // and equivalent variables. Pass `min_variable_reduction_ratio > 1.0` to
  // update domains in place without rebuilding. Returns kUnsat if the model is
  // proven infeasible. Sets `updated` to true iff `proto()` and the variable
  // mapping were rebuilt.
  FeasibilityStatus MaybeUpdate(bool& updated,
                                double min_variable_reduction_ratio = 0.0);

  // Maps a solution from the input model to the dense model, and vice versa.
  std::vector<int64_t> MapSolution(
      absl::Span<const int64_t> input_solution) const;
  std::vector<int64_t> ReverseMapSolution(
      absl::Span<const int64_t> solution) const;

  // Maps an inner objective value from the input model to the dense model.
  int64_t MapInnerObjectiveValue(int64_t input_inner_objective_value) const;

 private:
  // Updates `input_var_domains_` and `var_domains_` in place from
  // `shared_bounds_`. Returns kUnsat if any domain becomes empty (UNSAT).
  FeasibilityStatus UpdateFromSharedBounds();
  bool ShouldRebuild(double min_variable_reduction_ratio) const;

  // Computes and applies a dense mapping of the variables which removes fixed
  // and non-representative variables. Returns kUnsat if UNSAT.
  FeasibilityStatus ComputeVariableMapping(
      absl::Span<const int> input_var_representatives);
  FeasibilityStatus ApplyVariableMapping();
  void ResetVarDomains();

  const CpModelProto& input_model_proto_;
  SharedClausesManager* const shared_clauses_;
  SharedBoundsManager* const shared_bounds_;
  const std::function<bool(int)> active_constraints_;
  const int shared_bounds_id_;
  // Used until SetTimeLimit() is called.
  TimeLimit default_time_limit_;
  TimeLimit* time_limit_ = &default_time_limit_;

  bool first_update_ = true;
  bool is_unsat_ = false;

  // Timestamps of the data used at the last full model rebuild.
  int64_t bounds_timestamp_ = -1;
  int64_t latest_bounds_timestamp_ = -1;
  int64_t equivalences_timestamp_ = -1;
  int64_t fixed_vars_at_last_rebuild_ = 0;

  // A dense `input_model_proto_` copy, with fixed and non-representative
  // variables removed. Allocated lazily on `arena_` once the first rebuild
  // occurs. Unless stated otherwise with an explicit mention to the 'input'
  // model, the fields, methods, and method parameters in this class operate on
  // the variables and constraints of `proto()`.
  std::unique_ptr<google::protobuf::Arena> arena_;
  CpModelProto* model_proto_ = nullptr;

  // A mapping from the `input_model_proto_` to `proto()` variables, which
  // removes the fixed and non-representative variables. Removed variables are
  // "mapped" to `kNoVariableMapping`.
  std::vector<int> input_var_mapping_;
  // The reverse mapping from the dense to the input variables.
  std::vector<int> reverse_mapping_;

  // The domains of the `input_model_proto_` variables.
  std::vector<Domain> input_var_domains_;
  // The domains of the `proto()` variables.
  VariableDomains var_domains_;

  // Temporary data for UpdateFromSharedBounds().
  std::vector<int> tmp_variables_;
  std::vector<int64_t> tmp_new_lower_bounds_;
  std::vector<int64_t> tmp_new_upper_bounds_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_COPY_H_
