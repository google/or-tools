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

#ifndef ORTOOLS_SAT_PRESOLVE_PRESOLVE_CONTEXT_H_
#define ORTOOLS_SAT_PRESOLVE_PRESOLVE_CONTEXT_H_

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/declare.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/arena.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "ortools/base/base_export.h"
#include "ortools/sat/automaton.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_canonical_checker.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/presolve/solution_crush.pb.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/util.h"
#include "ortools/util/affine_relation.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

#ifndef SWIG
OR_DLL ABSL_DECLARE_FLAG(bool, cp_model_debug_postsolve);
#endif

namespace operations_research {
namespace sat {

// We use some special constraint index in our variable <-> constraint graph.
constexpr int kObjectiveConstraint = -1;
constexpr int kAffineRelationConstraint = -2;
constexpr int kAssumptionsConstraint = -3;

class PresolveContext;
class SharedResponseManager;

// When storing a reference to a literal, it is important not to forget when
// reading it back to take its representative. Otherwise, we might introduce
// literals that have already been removed, which will break invariants in a
// bunch of places.
class SavedLiteral {
 public:
  SavedLiteral() = default;
  explicit SavedLiteral(int ref) : ref_(ref) {}
  int Get(PresolveContext* context) const;

 private:
  int ref_ = 0;
};

// Same as SavedLiteral for variable.
//
// TODO(user): get rid of this, we don't have the notion of equivalent variable
// anymore, but the more general affine relation one. We just need to support
// general affine for the linear1 involving an absolute value.
class SavedVariable {
 public:
  SavedVariable() = default;
  explicit SavedVariable(int var) : var_(var) {}
  int Get() const;

 private:
  int var_ = 0;
};

// Scales `proto->floating_point_objective()` using the current variable domains
// and transforms it into `proto->objective()`. Returns true on success, or
// false if the objective cannot be scaled (e.g., infinite or out-of-range
// coefficients, making the model invalid).
[[nodiscard]] bool ScaleFloatingPointObjective(const SatParameters& params,
                                               SolverLogger* logger,
                                               CpModelProto* proto);

// Class responsible for maintaining the constraint <-> variable graph.
class LazyConstraintVariableGraph {
 public:
  LazyConstraintVariableGraph(const CpModelProto* cp_model,
                              const SolutionCrush* solution_crush,
                              TimeLimit* time_limit)
      : cp_model_(*cp_model),
        solution_crush_(*solution_crush),
        time_limit_(time_limit) {}

  // This must be called when new variables are created, BEFORE any other
  // functions here.
  void IncreaseNumVars(int num_vars) {
    DCHECK_GE(num_vars, var_to_constraints_.size());
    var_with_reduced_small_degree_.Resize(num_vars);
    vars_to_check_small_degree_.Resize(num_vars);
    var_to_constraints_.resize(num_vars);
    var_to_num_linear1_.resize(num_vars);
    var_was_removed_.resize(num_vars);
  }

  // This must be called each time a constraint is maybe mutated, BEFORE any
  // other functions here. Note that new constraints are handled automatically
  // and do not need this.
  void MarkForLazyUpdate(int c) {
    if (c < to_update_.size()) {
      to_update_.Set(c);
    }
  }

  // This lazily recomputes what needs to be recomputed.
  void LazyUpdate() {
    const int old_size = constraint_to_vars_.size();
    const int new_size = cp_model_.constraints_size();
    DCHECK_LE(old_size, new_size);
    CHECK_EQ(old_size, to_update_.size());

    if (new_size > old_size) {
      constraint_to_vars_.resize(new_size);
      constraint_to_type_.resize(new_size, ConstraintProto::CONSTRAINT_NOT_SET);
      constraint_to_linear1_var_.resize(new_size, -1);
      for (int c = old_size; c < new_size; ++c) {
        AddVariableUsage(c);
      }
    }

    // Note that the update assumes new constraints have already been handled,
    // so the order is important here.
    for (const int c : to_update_.PositionsSetAtLeastOnce()) {
      UpdateConstraintVariableUsage(c);
    }
    to_update_.ClearAndResize(new_size);
    if (!vars_to_check_small_degree_.PositionsSetAtLeastOnce().empty()) {
      for (const int v :
           vars_to_check_small_degree_.PositionsSetAtLeastOnce()) {
        if (!var_was_removed_[v] && var_to_constraints_[v].size() <= 3) {
          var_with_reduced_small_degree_.Set(v);
        }
      }
      vars_to_check_small_degree_.ResetAllToFalse();
    }
  }

  // Variable <-> constraint graph.
  // The vector list is sorted and contains unique elements.
  //
  // Important: To properly handle the objective, var_to_constraints[objective]
  // contains kObjectiveConstraint (i.e. -1) so that if the objective appears in
  // only one constraint, the constraint cannot be simplified.
  absl::Span<const int> ConstraintToVars(int c) {
    LazyUpdate();
    return constraint_to_vars_[c];
  }
  const absl::flat_hash_set<int>& VarToConstraints(int var) {
    LazyUpdate();
    return var_to_constraints_[var];
  }

  // Returns the active constraint indices of `type` in strictly increasing
  // order (after applying the pending lazy graph updates). `type` must not be
  // `CONSTRAINT_NOT_SET`.
  //
  // WARNING: The span is invalidated by any later call that runs a lazy graph
  // update (`ConstraintsOfType()`, `VarToConstraints()`, `ConstraintToVars()`,
  // `IntervalUsage()`, ...) after a constraint was added or modified: callers
  // that modify the model while iterating must copy the span first.
  absl::Span<const int> ConstraintsOfType(ConstraintProto::ConstraintCase type);

  int IntervalUsage(int c) {
    LazyUpdate();
    if (c >= interval_usage_.size()) return 0;
    return interval_usage_[c];
  }
  int VarToNumLinear1(int var) {
    LazyUpdate();
    return var_to_num_linear1_[var];
  }
  int ConstraintToLinear1Var(int c) {
    LazyUpdate();
    return constraint_to_linear1_var_[c];
  }

  const std::vector<int>& VarsWithReducedSmallDegree() {
    LazyUpdate();
    return var_with_reduced_small_degree_.PositionsSetAtLeastOnce();
  }
  void MarkVarWithReducedSmallDegree(int var) {
    LazyUpdate();
    var_with_reduced_small_degree_.Set(var);
  }
  void ClearVarWithReducedSmallDegree(int var) {
    LazyUpdate();
    var_with_reduced_small_degree_.Clear(var);
  }
  void ResetVarsWithReducedSmallDegree() {
    LazyUpdate();
    var_with_reduced_small_degree_.ResetAllToFalse();
  }

  void RegisterVariablesUsedInAssumptions() {
    assumptions_registered_ = true;
    for (const int ref : cp_model_.assumptions()) {
      var_to_constraints_[PositiveRef(ref)].insert(kAssumptionsConstraint);
    }
  }
  bool AssumptionsAreRegistered() const { return assumptions_registered_; }

  // Special constraints are still handled by the PresolveContext directly.
  void AddToAffineRelation(int var) {
    var_to_constraints_[var].insert(kAffineRelationConstraint);
  }
  void RemoveFromAffineRelation(int var) {
    EraseFromVarToConstraint(var, kAffineRelationConstraint);
  }
  void AddToObjective(int var) {
    var_to_constraints_[var].insert(kObjectiveConstraint);
  }
  void RemoveFromObjective(int var) {
    EraseFromVarToConstraint(var, kObjectiveConstraint);
  }
  void AddToAssumptions(int var) {
    var_to_constraints_[var].insert(kAssumptionsConstraint);
  }
  void RemoveFromAssumptions(int var) {
    EraseFromVarToConstraint(var, kAssumptionsConstraint);
  }

  // TODO(user): This is a bit hacky, fix.
  void RemoveAllVariablesFromAffineRelationConstraint() {
    DeterministicTimer<{.scale = 2.5e-08, .offset = 7.0e-07}> timer(
        time_limit_, var_to_constraints_.size());
    for (auto& ref_map : var_to_constraints_) {
      ref_map.erase(kAffineRelationConstraint);
    }
  }

  void Reset() {
    to_update_.ClearAndResize(0);
    constraint_to_vars_.clear();
    constraint_to_type_.clear();
    for (std::vector<int>& cts : type_to_constraints_) cts.clear();
    type_constraints_dirty_.fill(false);
    constraint_to_intervals_.clear();
    interval_usage_.clear();
    constraint_to_linear1_var_.clear();
    var_with_reduced_small_degree_.ResetAllToFalse();
    vars_to_check_small_degree_.ResetAllToFalse();
    var_to_constraints_.clear();
    var_to_num_linear1_.clear();
    var_was_removed_.clear();
    assumptions_registered_ = false;
  }

  // Clears constraint-indexed graph structures after constraint compaction
  // while preserving variable-sized vectors (`var_was_removed_` and negative
  // special-constraint markers in `var_to_constraints_`), so `LazyUpdate()` can
  // rebuild constraint edges lazily if queried afterwards. When
  // `preserve_small_degree_vars` is true (mid-presolve compaction), preserves
  // `var_with_reduced_small_degree_` and defers checking variables from
  // pending dirty constraints until the next `LazyUpdate()`.
  void ResetConstraintIndices(bool preserve_small_degree_vars = false) {
    if (preserve_small_degree_vars) {
      for (const int c : to_update_.PositionsSetAtLeastOnce()) {
        for (const int v : constraint_to_vars_[c]) {
          vars_to_check_small_degree_.Set(v);
        }
      }
    } else {
      var_with_reduced_small_degree_.ResetAllToFalse();
      vars_to_check_small_degree_.ResetAllToFalse();
    }
    to_update_.ClearAndResize(0);
    constraint_to_vars_.clear();
    constraint_to_type_.clear();
    for (std::vector<int>& cts : type_to_constraints_) cts.clear();
    type_constraints_dirty_.fill(false);
    constraint_to_intervals_.clear();
    interval_usage_.clear();
    constraint_to_linear1_var_.clear();
    std::fill(var_to_num_linear1_.begin(), var_to_num_linear1_.end(), 0);
    for (absl::flat_hash_set<int>& ref_map : var_to_constraints_) {
      if (ref_map.empty()) continue;
      const bool in_objective = ref_map.contains(kObjectiveConstraint);
      const bool in_affine = ref_map.contains(kAffineRelationConstraint);
      const bool in_assumptions = ref_map.contains(kAssumptionsConstraint);
      ref_map.clear();
      if (in_objective) ref_map.insert(kObjectiveConstraint);
      if (in_affine) ref_map.insert(kAffineRelationConstraint);
      if (in_assumptions) ref_map.insert(kAssumptionsConstraint);
    }
  }

  // Note that once a variable is removed, we DCHECK() that no constraint
  // introduces it again. This should only be called when
  // var_to_constraints_[var] is empty after LazyUpdate(), however we don't want
  // to call LazyUpdate() to check that.
  void MarkVariableAsRemoved(int var) {
    DCHECK_GE(var, 0);
    var_was_removed_[var] = true;
  }

  bool VariableWasRemoved(int var) const {
    DCHECK_GE(var, 0);
    return var_was_removed_[var];
  }

 private:
  void MaybeResizeIntervalData();
  void EraseFromVarToConstraint(int var, int c);
  void AddVariableUsage(int c);
  void UpdateLinear1Usage(const ConstraintProto& ct, int c);
  void UpdateConstraintVariableUsage(int c);

  // This can change behind the class back, but is never mutated here.
  const CpModelProto& cp_model_;
  const SolutionCrush& solution_crush_;
  TimeLimit* const time_limit_;

  // The constraints that need to be updated by LazyUpdate().
  // Note that any new constraint will also need update.
  SparseBitset<int> to_update_;

  // Constraints <-> Variables graph.
  std::vector<std::vector<int>> constraint_to_vars_;
  std::vector<absl::flat_hash_set<int>> var_to_constraints_;

  // Active constraint indices grouped by `ConstraintProto::ConstraintCase`.
  static constexpr int kNumConstraintTypes =
      static_cast<int>(kLargestConstraintType) + 1;
  std::vector<ConstraintProto::ConstraintCase> constraint_to_type_;
  std::array<std::vector<int>, kNumConstraintTypes> type_to_constraints_;
  std::array<bool, kNumConstraintTypes> type_constraints_dirty_{};

  // Number of constraints of the form [lit =>] var in domain.
  std::vector<int> constraint_to_linear1_var_;
  std::vector<int> var_to_num_linear1_;

  // We maintain how many times each interval is used.
  std::vector<std::vector<int>> constraint_to_intervals_;
  std::vector<int> interval_usage_;

  // This is mainly used for debug, to not reuse some cached variables that
  // are not used anymore in the model.
  std::vector<bool> var_was_removed_;

  // Each time the constraint <-> variable graph is updated, we update this.
  // A variable is added here iff its usage decreased and is now at most three.
  SparseBitset<int> var_with_reduced_small_degree_;

  // Variables whose incident constraints were dirty when
  // `ResetConstraintIndices(/*preserve_small_degree_vars=*/true)` ran, so the
  // next `LazyUpdate()` can mark any that now have degree <= 3.
  SparseBitset<int> vars_to_check_small_degree_;

  bool assumptions_registered_ = false;
};

// Dirty-tracking and Arena-matched scratch state for lazy constraint
// canonicalization.
struct ConstraintCanonicalizationState {
  explicit ConstraintCanonicalizationState(google::protobuf::Arena* arena)
      : owned_detached_ct(arena == nullptr ? std::make_unique<ConstraintProto>()
                                           : nullptr),
        detached_ct(
            arena != nullptr
                ? google::protobuf::Arena::Create<ConstraintProto>(arena)
                : owned_detached_ct.get()) {}

  void Reset() {
    constraints_to_canonicalize.ClearAndResize(0);
    num_dirty_constraints = 0;
    routes_with_dimensions.clear();
    DCHECK_EQ(detached_constraint_index, -1);
    DCHECK_EQ(active_modified_constraint_index, -1);
  }

  void MarkDirty(int c) {
    if (!constraints_to_canonicalize[c]) {
      constraints_to_canonicalize.Set(c);
      ++num_dirty_constraints;
    }
  }

  void ClearDirty(int c) {
    if (c < constraints_to_canonicalize.size() &&
        constraints_to_canonicalize[c]) {
      constraints_to_canonicalize.Clear(c);
      --num_dirty_constraints;
    }
  }

  // Constraints in [0, size()) marked dirty explicitly (via
  // MarkConstraintForCanonicalization) or via vars_invalidating_canonicality_.
  // Non-empty constraints in [size(), NumConstraints()) are newly appended and
  // implicitly need initial canonicalization.
  SparseBitset<int> constraints_to_canonicalize;
  int num_dirty_constraints = 0;

  // Indices of kRoutes constraints with non-empty dimensions, tracked
  // separately because UsedVariables() does not index variables appearing only
  // inside routes().dimensions().
  std::vector<int> routes_with_dimensions;

  // Reusable scratch buffer for sorting dirty constraint indices into
  // deterministic order during CanonicalizeConstraintsLazily().
  std::vector<int> tmp_dirty_constraints;

  // Index of the constraint currently swapped out of working_model_ during
  // CanonicalizeConstraintsLazily() (or -1 when none is detached), used to
  // DCHECK against re-entrant Constraint(c) / ModifyConstraint(c) access.
  int detached_constraint_index = -1;

  // Index of the constraint currently being mutated inside ModifyConstraint()
  // (or -1 when none is active), used to DCHECK against re-entrant
  // Constraint(c), ModifyConstraint(c, ...), or narrow-mutator access.
  int active_modified_constraint_index = -1;

  // Scratch ConstraintProto allocated on the same google::protobuf::Arena as
  // working_model_ (or heap-owned via owned_detached_ct when arena == nullptr)
  // so Swap() detaches and reattaches constraints in O(1).
  std::unique_ptr<ConstraintProto> owned_detached_ct;
  ConstraintProto* detached_ct = nullptr;
};

// Owns variable domains, dirty-domain tracking, and affine relations for a
// PresolveContext.
class DomainState {
 public:
  void Reset();
  void Resize(int num_vars);

  int size() const { return domains_.size(); }
  bool empty() const { return domains_.empty(); }

  absl::Span<const Domain> AllDomains() const { return domains_; }
  const std::vector<Domain>* domains_ptr() const { return &domains_; }

  const Domain& DomainOf(int var) const {
    DCHECK_GE(var, 0);
    DCHECK_LT(var, domains_.size());
    return domains_[var];
  }

  void SetInitialDomain(int var, Domain domain);

  // Intersects `domains_[var]` with `domain`. Returns true iff the domain was
  // modified (in which case `modified_` is marked, and
  // `vars_invalidating_canonicality_` is marked if `var` newly became fixed).
  bool IntersectDomain(int var, const Domain& domain);

  bool DomainIsEmpty(int var) const {
    DCHECK_GE(var, 0);
    DCHECK_LT(var, domains_.size());
    return domains_[var].IsEmpty();
  }

  int64_t DomainSize(int var) const {
    DCHECK_GE(var, 0);
    DCHECK_LT(var, domains_.size());
    return domains_[var].Size();
  }

  bool DomainOfVarIsIncludedIn(int var, const Domain& domain) const {
    DCHECK_GE(var, 0);
    DCHECK_LT(var, domains_.size());
    return domains_[var].IsIncludedIn(domain);
  }

  bool IsFixed(int ref) const {
    const int var = PositiveRef(ref);
    DCHECK_LT(var, domains_.size());
    DCHECK(!DomainIsEmpty(var));
    return domains_[var].IsFixed();
  }

  bool CanBeUsedAsLiteral(int ref) const {
    const int var = PositiveRef(ref);
    DCHECK_LT(var, domains_.size());
    return domains_[var].Min() >= 0 && domains_[var].Max() <= 1;
  }

  bool LiteralIsTrue(int lit) const;
  bool LiteralIsFalse(int lit) const;

  int64_t MinOf(int var) const {
    DCHECK(!DomainIsEmpty(var));
    return domains_[var].Min();
  }

  int64_t MaxOf(int var) const {
    DCHECK(!DomainIsEmpty(var));
    return domains_[var].Max();
  }

  int64_t FixedValue(int var) const {
    DCHECK(!DomainIsEmpty(var));
    CHECK(IsFixed(var));
    return domains_[var].Min();
  }

  // Modified-domain queue.
  const std::vector<int>& ModifiedDomains() const {
    return modified_.PositionsSetAtLeastOnce();
  }
  bool DomainWasModified(int var) const {
    DCHECK_GE(var, 0);
    return modified_[var];
  }
  void MarkModified(int var) {
    DCHECK_GE(var, 0);
    modified_.Set(var);
  }
  void ClearModifiedDomain(int var) {
    DCHECK_GE(var, 0);
    modified_.Clear(var);
  }
  void ResetModifiedDomains() { modified_.ResetAllToFalse(); }

  // Variables newly fixed or ceasing to be affine representatives since the
  // last CanonicalizeConstraintsLazily() pass.
  const std::vector<int>& VarsInvalidatingCanonicality() const {
    return vars_invalidating_canonicality_.PositionsSetAtLeastOnce();
  }
  bool HasVarsInvalidatingCanonicality() const {
    return !vars_invalidating_canonicality_.PositionsSetAtLeastOnce().empty();
  }
  void MarkInvalidatingCanonicality(int var);
  void ResetVarsInvalidatingCanonicality() {
    vars_invalidating_canonicality_.ResetAllToFalse();
  }

  // Affine relations.
  AffineRelation& MutableAffineRelations() { return affine_relations_; }
  const AffineRelation& AffineRelations() const { return affine_relations_; }
  AffineRelation::Relation GetAffineRelation(int var) const {
    DCHECK_GE(var, 0);
    return affine_relations_.Get(var);
  }
  bool VariableIsAffineRepresentative(int var) const {
    return RefIsPositive(var) && affine_relations_.IsRepresentative(var);
  }
  int NumAffineRelations() const { return affine_relations_.NumRelations(); }

 private:
  // The current domain of each variable.
  std::vector<Domain> domains_;

  // Each time a domain is modified this is set to true.
  SparseBitset<int> modified_;

  // Variables newly fixed or ceasing to be affine representatives since the
  // last CanonicalizeConstraintsLazily() pass.
  SparseBitset<int> vars_invalidating_canonicality_;

  // This regroups all the affine relations between variables. Note that the
  // constraints used to detect such relations will be removed from the model at
  // detection time. But we mark all the variables in affine relations as part
  // of the kAffineRelationConstraint.
  AffineRelation affine_relations_;
};

// Stores full and half-reified var-value encodings (lit <=> var == value,
// lit => var == value, lit => var != value).
class EncodingState {
 public:
  std::optional<SavedLiteral> FindValueEncoding(int rep, int64_t value) const;

  void SetValueEncoding(int rep, int64_t value, SavedLiteral lit) {
    var_value_[rep][value] = lit;
  }

  void EraseValueEncoding(int rep, int64_t value);

  // Inserts `(value, lit)` into `var_value_[rep]` if absent; returns a pointer
  // to the entry and whether insertion took place.
  std::pair<SavedLiteral*, bool> TryInsertValueEncoding(int rep, int64_t value,
                                                        SavedLiteral lit) {
    auto [it, inserted] = var_value_[rep].insert({value, lit});
    return {&it->second, inserted};
  }

  int64_t NumEncodedValues(int rep) const {
    const auto it = var_value_.find(rep);
    return it == var_value_.end() ? 0 : it->second.size();
  }

  // Inserts `(literal, var) -> value` into `eq_half_` (when `imply_eq` is true)
  // or `neq_half_` (otherwise). Returns `{stored_value, inserted}`.
  std::pair<int64_t, bool> TryInsertHalfEncoding(int literal, int var,
                                                 int64_t value, bool imply_eq);

  std::optional<int64_t> FindHalfEncoding(int literal, int var,
                                          bool imply_eq) const;

 private:
  // Contains variables with some encoded value: `var_value_[i][v]` points to
  // the literal attached to the value `v` of the variable `i`.
  absl::flat_hash_map<int, absl::flat_hash_map<int64_t, SavedLiteral>>
      var_value_;

  // Contains the currently collected half value encodings:
  // `(literal, var) -> value`, i.e., `literal => var ==/!= value`.
  // The state is accumulated (adding `x => var == value` then `!x => var !=
  // value`) to deduce that `x` is equivalent to `var == value`.
  absl::flat_hash_map<std::tuple<int, int>, int64_t> eq_half_;
  absl::flat_hash_map<std::tuple<int, int>, int64_t> neq_half_;
};

// Internal hash-map representation of the model objective, along with its
// domain, scaling/offset metadata, and incremental overflow-precondition sums.
// During presolve, we first load the objective in this format in order to have
// more efficient substitution on large problems (also because the objective is
// often dense). At the end we convert it back to its proto form.
class ObjectiveState {
 public:
  void Reset();

  const Domain& ObjectiveDomain() const { return domain_; }
  const absl::flat_hash_map<int, int64_t>& Map() const { return map_; }
  int64_t Coeff(int var) const {
    DCHECK_GE(var, 0);
    const auto it = map_.find(var);
    return it == map_.end() ? 0 : it->second;
  }
  bool DomainIsConstraining() const { return domain_is_constraining_; }

  void ReadFromProto(const CpObjectiveProto& obj, const DomainState& domains,
                     LazyConstraintVariableGraph* graph, TimeLimit* time_limit);
  void WriteToProto(CpModelProto* working_model, TimeLimit* time_limit) const;

  bool AddToOffset(int64_t delta);
  int64_t IntegerBeforeOffset() const { return integer_before_offset_; }
  bool RestrictDomain(const Domain& domain);
  void DivideByGcd(int64_t gcd);

  // Replaces a fixed-domain objective with a constant objective, removing all
  // variables from `map_` and `graph` and collapsing the integer scaling factor
  // to 1.
  void FixToConstant(LazyConstraintVariableGraph* graph);

  void RemoveVariable(int var, LazyConstraintVariableGraph* graph);
  void AddToVariable(int var, int64_t value, const DomainState& domains,
                     LazyConstraintVariableGraph* graph);

  // Adds `delta` to `map_[var]` (without updating overflow sums) and updates
  // `graph`'s `kObjectiveConstraint` marker. Returns the new coefficient.
  int64_t AddTermRaw(int var, int64_t delta,
                     LazyConstraintVariableGraph* graph);

  // Updates `*sum_min` and `*sum_max`, which must be objective overflow sums
  // (see `overflow_sum_min_`), for a change of the objective coefficient of
  // `var` from `old_coeff` to `new_coeff`. Returns false if the result is not
  // exact, i.e. if a sum is or becomes saturated, which only happens if the
  // objective does not satisfy our overflow preconditions.
  bool UpdateOverflowSums(const DomainState& domains, int var,
                          int64_t old_coeff, int64_t new_coeff,
                          int64_t* sum_min, int64_t* sum_max) const;

  // Computes in `*sum_min` and `*sum_max` the objective overflow sums after
  // adding the given deltas to the objective coefficients of the given
  // (positive) variables and `offset_delta` to `integer_before_offset_`. A
  // variable can appear more than once. Returns false if the resulting
  // objective might not satisfy our overflow preconditions (including
  // `CheckOffset` with the updated `integer_before_offset_`), or if a
  // coefficient or offset might overflow. Note that this sorts `deltas`.
  bool ComputeOverflowSums(const DomainState& domains,
                           std::vector<std::pair<int, int64_t>>* deltas,
                           int64_t offset_delta, int64_t* sum_min,
                           int64_t* sum_max) const;

  // Recomputes `overflow_sum_min_` and `overflow_sum_max_` from `map_` and the
  // current domains.
  void RecomputeOverflowSums(const DomainState& domains);

  void UpdateOverflowSumsForTerm(const DomainState& domains, int var,
                                 int64_t old_coeff, int64_t new_coeff) {
    UpdateOverflowSums(domains, var, old_coeff, new_coeff, &overflow_sum_min_,
                       &overflow_sum_max_);
  }
  void SetOverflowSums(int64_t sum_min, int64_t sum_max) {
    overflow_sum_min_ = sum_min;
    overflow_sum_max_ = sum_max;
  }

  void MarkProtoStale() { proto_is_up_to_date_ = false; }
  void IntersectDomainWithImplied(const Domain& implied_domain,
                                  bool simplify_domain);
  void UpdateDomainIsConstraining(const Domain& implied_domain);
  void SetDomainIsConstraining(bool is_constraining) {
    domain_is_constraining_ = is_constraining;
  }
  void SetSingletonDomain(const Domain& domain);

  bool ExploitExactlyOne(absl::Span<const int> exactly_one,
                         const DomainState& domains,
                         LazyConstraintVariableGraph* graph,
                         TimeLimit* time_limit);
  bool ShiftCostInExactlyOne(absl::Span<const int> exactly_one, int64_t shift,
                             const DomainState& domains,
                             LazyConstraintVariableGraph* graph);

  std::vector<std::pair<int, int64_t>>& tmp_deltas() { return tmp_deltas_; }
  std::vector<std::pair<int, int64_t>>& tmp_entries() { return tmp_entries_; }

 private:
  int64_t PostsolveValue(int64_t value) const {
    return (value + integer_before_offset_) * integer_scaling_factor_ +
           integer_after_offset_;
  }

  mutable bool proto_is_up_to_date_ = false;
  absl::flat_hash_map<int, int64_t> map_;
  // The `sum_min` and `sum_max` computed by `LinearOverflowChecker` for the
  // terms of `map_` (without the offset; the offset is checked separately via
  // `CheckOffset(integer_before_offset_)`, like in `ValidateObjective()`).
  // Since
  // they are updated incrementally and domains can only shrink, these are only
  // a lower bound of the actual `sum_min` and an upper bound of the actual
  // `sum_max`. This is enough to make sure that the objective keeps satisfying
  // our overflow preconditions. They can only be saturated if the objective
  // does not satisfy these preconditions, in which case they are no longer
  // updated.
  int64_t overflow_sum_min_ = 0;
  int64_t overflow_sum_max_ = 0;
  std::vector<std::pair<int, int64_t>> tmp_deltas_;
  mutable std::vector<std::pair<int, int64_t>> tmp_entries_;
  bool domain_is_constraining_ = false;
  Domain domain_;
  double offset_ = 0.0;
  double scaling_factor_ = 1.0;
  int64_t integer_before_offset_ = 0;
  int64_t integer_after_offset_ = 0;
  int64_t integer_scaling_factor_ = 1;
};

// Wrap the CpModelProto we are presolving with extra data structures like the
// in-memory domain of each variable and the constraint variable graph.
class PresolveContext {
 public:
  PresolveContext(Model* model, CpModelProto* cp_model, CpModelProto* mapping,
                  SolutionCrushProto* solution_crush_proto = nullptr);

  // Helpers to add new variables to the presolved model.

  // Creates a new integer variable with the given domain.
  // WARNING: this does not set any hint value for the new variable.
  int NewIntVar(const Domain& domain);

  // Creates a new Boolean variable.
  // WARNING: this does not set any hint value for the new variable.
  int NewBoolVar(absl::string_view source);

  // Changes the name of a variable. This is just for debug, and we don't need
  // to notify anyone that a name changed.
  void SetVarName(int var, absl::string_view name) {
    working_model_->mutable_variables(var)->set_name(name);
  }

  // Creates a new integer variable with the given domain and definition.
  // By default this also creates the linking constraint new_var = definition.
  // Its hint value is set to the value of the definition. Returns -1 if we
  // couldn't create the definition due to overflow.
  int NewIntVarWithDefinition(
      const Domain& domain,
      absl::Span<const std::pair<int, int64_t>> definition,
      bool append_constraint_to_mapping_model = false);

  // Creates a new bool var.
  // Its hint value is set to the value of the given clause.
  int NewBoolVarWithClause(absl::Span<const int> clause);

  // Creates a new bool var.
  // Its hint value is set to the value of the given conjunction.
  int NewBoolVarWithConjunction(absl::Span<const int> conjunction);

  // Some expansion code uses a constant literal to be simpler to write. This
  // will create a NewBoolVar() the first time, but later calls will just return
  // it.
  int GetTrueLiteral();
  int GetFalseLiteral();

  // a => b.
  void AddImplication(int a, int b);

  // Same as AddImplication(), except that this is a no-op and returns false if
  // a == b or if the same implication (or its contrapositive not(b) => not(a))
  // was already added by a previous call since the last ResetAfterCopy().
  // Returns true if the implication was added.
  //
  // WARNING: Only use this for optional strengthening implications where no
  // existing constraint is deleted or weakened under the assumption that the
  // implication is added. SAT and clique presolve passes clear and rewrite
  // bool_and constraints across iterations, so a previously seen implication
  // may no longer be syntactically present if an earlier constraint that made
  // it redundant is later rewritten.
  bool AddNeverSeenBeforeImplication(int a, int b);

  // b => (x ∈ domain).
  void AddImplyInDomain(int b, int x, const Domain& domain);

  // b => (expr ∈ domain).
  void AddImplyInDomain(int b, const LinearExpressionProto& expr,
                        const Domain& domain);

  // Helpers to query the current domain of a variable.
  bool DomainIsEmpty(int var) const;
  bool IsFixed(int ref) const;
  bool CanBeUsedAsLiteral(int ref) const;
  bool LiteralIsTrue(int lit) const;
  bool LiteralIsFalse(int lit) const;
  int64_t MinOf(int var) const;
  int64_t MaxOf(int var) const;
  int64_t FixedValue(int var) const;

  // Check if the domain contains the given value. Note that this is stronger
  // than DomainOf(var).Contains(value) since here we will use the affine
  // representative if any.
  bool VarCanTakeValue(int var, int64_t value) const;

  const Domain& DomainOf(int var) const { return domains_.DomainOf(var); }
  int64_t DomainSize(int var) const { return domains_.DomainSize(var); }
  absl::Span<const Domain> AllDomains() const { return domains_.AllDomains(); }

  // Helper to query the state of an interval.
  bool IntervalIsConstant(int ct_ref) const;
  int64_t StartMin(int ct_ref) const;
  int64_t StartMax(int ct_ref) const;
  int64_t SizeMin(int ct_ref) const;
  int64_t SizeMax(int ct_ref) const;
  int64_t EndMin(int ct_ref) const;
  int64_t EndMax(int ct_ref) const;
  std::string IntervalDebugString(int ct_ref) const;

  // Helpers to query the current domain of a linear expression.
  // This doesn't check for integer overflow, but our linear expression
  // should be such that this cannot happen (tested at validation).
  int64_t MinOf(const LinearExpressionProto& expr) const;
  int64_t MaxOf(const LinearExpressionProto& expr) const;
  bool IsFixed(const LinearExpressionProto& expr) const;
  int64_t FixedValue(const LinearExpressionProto& expr) const;

  // Computes a [sum_min, sum_max] superset of the activity of `vars * coeffs`
  // using the live variable domains in `domains_`, or returns std::nullopt if
  // the linear terms do not satisfy our overflow preconditions.
  std::optional<std::pair<int64_t, int64_t>>
  ComputeMinMaxActivityIfOverflowSafe(absl::Span<const int> vars,
                                      absl::Span<const int64_t> coeffs) const;

  // Same as sat::PossibleIntegerOverflow(), but uses the live variable domains
  // in `domains_` rather than the potentially stale domains in
  // `working_model_`.
  bool PossibleIntegerOverflow(
      absl::Span<const int> vars, absl::Span<const int64_t> coeffs,
      int64_t offset = 0,
      int64_t limit = std::numeric_limits<int64_t>::max() / 2) const;

  struct LinearStats {
    int64_t min_activity = 0;
    int64_t max_activity = 0;
    int64_t max_coeff_magnitude = 0;
    int64_t min_coeff_magnitude = std::numeric_limits<int64_t>::max();
  };

  // Accepts any proto with two parallel vector .vars() and .coeffs(), like
  // LinearConstraintProto or ObjectiveProto or LinearExpressionProto, but
  // beware that this ignores any offset.
  template <typename ProtoWithVarsAndCoeffs>
  LinearStats ComputeLinearStats(const ProtoWithVarsAndCoeffs& proto) const {
    LinearStats stats;
    const int num_vars = proto.vars().size();
    DeterministicTimer<{.scale = 1.2e-08, .offset = 5.0e-08}> timer(time_limit_,
                                                                    num_vars);
    for (int i = 0; i < num_vars; ++i) {
      const int var = proto.vars(i);
      const int64_t coeff = proto.coeffs(i);
      if (coeff > 0) {
        stats.min_coeff_magnitude = std::min(stats.min_coeff_magnitude, coeff);
        stats.max_coeff_magnitude = std::max(stats.max_coeff_magnitude, coeff);
        stats.min_activity += coeff * MinOf(var);
        stats.max_activity += coeff * MaxOf(var);
      } else {
        stats.min_coeff_magnitude = std::min(stats.min_coeff_magnitude, -coeff);
        stats.max_coeff_magnitude = std::max(stats.max_coeff_magnitude, -coeff);
        stats.min_activity += coeff * MaxOf(var);
        stats.max_activity += coeff * MinOf(var);
      }
    }
    return stats;
  }

  template <typename ProtoWithVarsAndCoeffs>
  std::pair<int64_t, int64_t> ComputeMinMaxActivity(
      const ProtoWithVarsAndCoeffs& proto) const {
    const LinearStats stats = ComputeLinearStats(proto);
    return {stats.min_activity, stats.max_activity};
  }

  struct CanonicalTerm {
    int64_t range;
    int64_t magnitude;

    bool operator==(const CanonicalTerm& other) const {
      return range == other.range && magnitude == other.magnitude;
    }
  };

  // Projects a linear constraint into: lb <= sum_k magnitude_k * X_k <= ub
  // with X_k in [0, range_k] (range_k > 0), sorted by increasing magnitude and
  // with equal-magnitude terms merged. Terms with range == 0 are absorbed into
  // `lb` and `ub` and omitted from `terms`. Additionally, `max_variation` is
  // `max_activity - min_activity`, and `lb` and `ub` are clamped to
  // `[0, max_variation]`.
  struct MergedLinearConstraintView {
    std::vector<CanonicalTerm> terms;
    int64_t lb = 0;
    int64_t ub = 0;
    int64_t max_variation = 0;
  };

  // Projects the given constraint into a MergedLinearConstraintView.
  // Returns an infeasible view `lb = 1 < 0 = ub` if min/max activity proves
  // infeasibility.
  //
  // Precondition: the rhs of the input constraint should be "simple" with a
  // domain of size exactly 2.
  MergedLinearConstraintView BuildMergedLinearConstraintView(
      const LinearConstraintProto& linear) const;

  // Utility function.
  void CappedUpdateMinMaxActivity(int var, int64_t coeff, int64_t* min_activity,
                                  int64_t* max_activity) {
    if (coeff > 0) {
      *min_activity = CapAdd(*min_activity, CapProd(coeff, MinOf(var)));
      *max_activity = CapAdd(*max_activity, CapProd(coeff, MaxOf(var)));
    } else {
      *min_activity = CapAdd(*min_activity, CapProd(coeff, MaxOf(var)));
      *max_activity = CapAdd(*max_activity, CapProd(coeff, MinOf(var)));
    }
  }

  // Canonicalizes a linear expression using affine relations, enforcement
  // literals, and fixed/duplicate term merging.
  ModificationStatus CanonicalizeLinearExpression(
      absl::Span<const int> enforcements, LinearExpressionProto* expr);

  // Canonicalizes constraint `c` in `working_model_` and, if mutated, marks it
  // for lazy variable-graph update.
  ChangeStatus CanonicalizeConstraint(int c);

  // Canonicalizes `ct`, which must not be a constraint of `working_model_`
  // (e.g. a constraint being built before being added to the model). Note that,
  // like CanonicalizeConstraint(int c), this can change the variable domains.
  ChangeStatus CanonicalizeDetachedConstraint(ConstraintProto* ct);

  // Canonicalizes constraint `c` after an in-place modification and marks it
  // for lazy variable-graph update.
  FeasibilityStatus CanonicalizeModifiedConstraint(int c);

  // Rewrites expressions in `working_model_->search_strategy()` using affine
  // representatives, removes fixed expressions, and deduplicates variables
  // across strategies.
  void CanonicalizeSearchStrategy();

  // Rewrites literals in `working_model_->assumptions()` using affine
  // representatives, removes fixed-true assumptions, deduplicates equivalent
  // literals, and updates `kAssumptionsConstraint` markers and
  // `original_assumptions_` in lockstep.
  FeasibilityStatus CanonicalizeAssumptions();

  // Lazy pass-entry canonicalization of all dirty constraints, cascading until
  // quiescence or UNSAT.
  bool NeedsCanonicalization() const;
  FeasibilityStatus CanonicalizeConstraintsLazily();

  // Marks constraint `c` as potentially non-canonical and needing lazy
  // variable-graph update. Empty (cleared) constraints are already canonical
  // and only update the variable graph.
  void MarkConstraintForCanonicalization(int c) {
    graph_.MarkForLazyUpdate(c);
    if (c < canonicalization_.constraints_to_canonicalize.size() &&
        !ConstraintIsEmpty(c)) {
      canonicalization_.MarkDirty(c);
    } else {
      canonicalization_.ClearDirty(c);
    }
  }

  // Debug/test wrappers around `canonical_checker_`.
  bool ConstraintIsCanonical(const ConstraintProto& ct,
                             bool check_sorted = true) const {
    return canonical_checker_.ConstraintIsCanonical(ct, check_sorted);
  }
  bool ConstraintIsCanonical(int c, bool check_sorted = true) const {
    return ConstraintIsCanonical(Constraint(c), check_sorted);
  }
  bool ModelProtoIsCanonical(bool check_sorted = true) const;

  // This method only works for affine expressions (checked).
  bool DomainContains(const LinearExpressionProto& expr, int64_t value) const;

  // Return a super-set of the domain of the linear expression.
  Domain DomainSuperSetOf(const LinearExpressionProto& expr) const;

  // Returns true iff the expr is of the form a * literal + b.
  // The other function can be used to get the literal that achieves MaxOf().
  bool ExpressionIsAffineBoolean(const LinearExpressionProto& expr) const;
  int LiteralForExpressionMax(const LinearExpressionProto& expr) const;

  // Returns true iff the expr is a literal (x or not(x)).
  bool ExpressionIsALiteral(const LinearExpressionProto& expr,
                            int* literal = nullptr) const;

  bool DomainOfVarIsIncludedIn(int var, const Domain& domain) {
    return domains_.DomainOfVarIsIncludedIn(var, domain);
  }

  // Returns true if this ref only appears in one constraint.
  bool VariableIsUnique(int ref) const;
  bool VariableIsUniqueAndRemovable(int ref) const;

  // Returns true if this ref no longer appears in the model.
  bool VariableIsNotUsedAnymore(int ref) const;

  // Functions to make sure that once we remove a variable, we no longer reuse
  // it.
  void MarkVariableAsRemoved(int var);
  bool VariableWasRemoved(int var) const {
    return graph_.VariableWasRemoved(var);
  }

  // Same as VariableIsUniqueAndRemovable() except that in this case the
  // variable also appears in the objective in addition to a single constraint.
  bool VariableWithCostIsUnique(int ref) const;
  bool VariableWithCostIsUniqueAndRemovable(int ref) const;

  // Returns true if an integer variable is only appearing in the rhs of
  // constraints of the form lit => var in domain. When this is the case, then
  // we can usually remove this variable and replace these constraints with
  // the proper constraints on the enforcement literals.
  bool VariableIsOnlyUsedInEncodingAndMaybeInObjective(int var) const;

  // Similar to VariableIsOnlyUsedInEncodingAndMaybeInObjective() for the case
  // where we have one extra constraint instead of the objective. Sometimes it
  // is possible to transfer the linear1 domain restrictions to another
  // variable. For instance if the other constraint is of the form Y = abs(X) or
  // Y = X^2, then a domain restriction on Y can be transferred to X. We can
  // then move the extra constraint to the mapping model and remove one
  // variable. This happens on the flatzinc celar problems for instance.
  bool VariableIsOnlyUsedInLinear1AndOneExtraConstraint(int var) const;

  // Returns `kUnsat` if the new domain is empty. Sets 'domain_modified' (if
  // provided) to true iff the domain is modified, otherwise does not change it.
  FeasibilityStatus IntersectDomainWith(int var, const Domain& domain,
                                        bool* domain_modified = nullptr);

  // Returns `kUnsat` if 'lit' doesn't have the desired value in the domain.
  FeasibilityStatus SetLiteralToFalse(int lit);
  FeasibilityStatus SetLiteralToTrue(int lit);

  // Same as IntersectDomainWith() but take a linear expression as input.
  // If this expression is of size > 1, this does nothing for now, so it will
  // only propagate for constant and affine expressions.
  FeasibilityStatus IntersectDomainWith(const LinearExpressionProto& expr,
                                        const Domain& domain,
                                        bool* domain_modified = nullptr);

  // Returns true iff there exist values in the current variable domains of
  // affine expressions `a` and `b` such that `a == b`.
  [[nodiscard]] bool IntersectionOfAffineExprsIsNotEmpty(
      const LinearExpressionProto& a, const LinearExpressionProto& b);

  UnsatStatus NotifyUnsat(absl::string_view message = "") {
    // TODO(user): Report any explanation for the client in a nicer way?
    SOLVER_LOG(logger_, "INFEASIBLE: '", message, "'");
    return kUnsat;
  }

  // Stores a description of a rule that was just applied to have a summary of
  // what the presolve did at the end.
  void UpdateRuleStats(std::string_view name, int num_times = 1);

  // Number of "rules" applied. This should be equal to the sum of all numbers
  // in stats_by_rule_name. This is used to decide if we should do one more pass
  // of the presolve or not. Note that depending on the presolve transformation,
  // a rule can correspond to a tiny change or a big change. Because of that,
  // this isn't a perfect proxy for the efficacy of the presolve.
  int64_t num_presolve_operations() const { return num_presolve_operations_; }

  const absl::flat_hash_map<std::string, int>& stats_by_rule_name() const {
    return stats_by_rule_name_;
  }

  // Queue of variables whose domains (or half-encodings / affine
  // representatives) were modified since the last clear/reset. Returns a
  // reference to the underlying vector so index-based loops remain valid when
  // new variables are marked during iteration.
  const std::vector<int>& ModifiedDomains() const {
    return domains_.ModifiedDomains();
  }
  bool DomainWasModified(int var) const {
    return domains_.DomainWasModified(var);
  }
  void ClearModifiedDomain(int var) { domains_.ClearModifiedDomain(var); }
  void ResetModifiedDomains() { domains_.ResetModifiedDomains(); }

  // Queue of variables whose degree in the constraint <-> variable graph
  // decreased to a small value. Returns a reference to the underlying vector so
  // index-based loops remain valid when new variables are marked during
  // iteration.
  const std::vector<int>& VarsWithReducedSmallDegree() {
    return graph_.VarsWithReducedSmallDegree();
  }
  void MarkVarWithReducedSmallDegree(int var) {
    DCHECK_GE(var, 0);
    graph_.MarkVarWithReducedSmallDegree(var);
  }
  void ClearVarWithReducedSmallDegree(int var) {
    DCHECK_GE(var, 0);
    graph_.ClearVarWithReducedSmallDegree(var);
  }
  void ResetVarsWithReducedSmallDegree() {
    graph_.ResetVarsWithReducedSmallDegree();
  }

  // Returns true if our current constraints <-> variables graph is ok.
  // This is meant to be used in DEBUG mode only.
  bool ConstraintVariableUsageIsConsistent() const;

  // Loop over all variables and return true if one of them is only used in
  // affine relations and is not a representative. This is in O(num_vars) and
  // only meant to be used in DCHECKs.
  bool HasUnusedAffineVariable() const;

  // A "canonical domain" always has a MinOf() equal to zero.
  // If needed we introduce a new variable with such canonical domain and
  // add the relation X = Y + offset.
  //
  // This is useful in some corner cases to avoid overflow.
  //
  // TODO(user): When we can always get rid of affine relations, it might be
  // good to do a final pass to canonicalize all domains in a model after
  // presolve.
  void CanonicalizeVariable(int var);

  // Given the relation (X * coeff % mod = rhs % mod), this creates a new
  // variable so that X = mod * Y + cte.
  //
  // This requires mod != 0 and coeff != 0.
  //
  // Note that the new variable will have a canonical domain (i.e. min == 0).
  // We also do not create anything if this fixes the given variable or the
  // relation simplifies. Returns `kUnsat` if the model is infeasible.
  FeasibilityStatus CanonicalizeAffineVariable(int var, int64_t coeff,
                                               int64_t mod, int64_t rhs);

  // Returns true iff expressing a variable with bounds [min_val, max_val] as
  // `coeff * new_var + offset` (where `new_var` starts at 0, so `coeff *
  // new_var` has span `max_val - min_val`) satisfies PossibleIntegerOverflow()
  // for `1 * var - coeff * new_var == offset`.
  static bool DomainBoundsCanBeAffineCanonicalized(int64_t min_val,
                                                   int64_t max_val);
  bool CanCanonicalizeDomainWithoutOverflow(int var) const;

  // Returns true iff `StoreAffineRelation(var_x, var_y, coeff, offset)` will
  // preserve the PossibleIntegerOverflow() invariant on `affine_relations_`.
  bool CanStoreAffineRelationWithoutOverflow(int var_x, int var_y,
                                             int64_t coeff) const;

  // Adds the relation (var_x = coeff * var_y + offset) to the repository.
  // Returns `kUnsat` if we detect infeasibility because of this.
  //
  // Once the relation is added, it doesn't need to be enforced by a constraint
  // in the model proto, since we will propagate such relations directly and add
  // them to the proto at the end of the presolve.
  //
  // Note that this should always add a relation, even though it might need to
  // create a new representative for both var_x and var_y in some cases. Like if
  // x = 3z and y = 5t are already added, if we add x = 2y, we have 3z = 10t and
  // can only resolve this by creating a new variable r such that z = 10r and t
  // = 3r.
  //
  // All involved variables will be marked to appear in the special
  // kAffineRelationConstraint. This will allow to identify when a variable is
  // no longer needed (only appears there and is not a representative).
  FeasibilityStatus StoreAffineRelation(int var_x, int var_y, int64_t coeff,
                                        int64_t offset,
                                        bool debug_no_recursion = false);

  // Adds the fact that ref_a == ref_b using StoreAffineRelation() above.
  // Returns `kUnsat` if this makes the problem infeasible.
  FeasibilityStatus StoreBooleanEqualityRelation(int ref_a, int ref_b);

  // Returns the representative of a literal. `ref` and its affine
  // representative must both satisfy `CanBeUsedAsLiteral`, linked with
  // (coeff = 1, offset = 0) or (coeff = -1, offset = 1) (CHECKed). This always
  // holds if `ref` is its own affine representative or was already in [0, 1]
  // when its affine relation was added, whereas a non-representative integer
  // variable whose domain later shrank into [0, 1] may need its representative
  // canonicalized first.
  int GetLiteralRepresentative(int ref) const;

  // Returns true if `PositiveRef(ref)` is unfixed, has not been removed, and is
  // its own affine representative.
  bool VariableIsUnfixedRepresentative(int ref) const {
    const int var = PositiveRef(ref);
    return !IsFixed(var) && !VariableWasRemoved(var) &&
           VariableIsAffineRepresentative(var);
  }

  // Used for statistics.
  int NumAffineRelations() const { return domains_.NumAffineRelations(); }

  // Returns the representative of var under the affine relations.
  AffineRelation::Relation GetAffineRelation(int var) const {
    return domains_.GetAffineRelation(var);
  }

  // To facilitate debugging.
  std::string VarDebugString(int var) const;
  std::string AffineRelationDebugString(int var) const;

  // Makes sure the domain of ref and of its representative (ref = coeff * rep +
  // offset) are in sync. Returns `kUnsat` on unsat.
  FeasibilityStatus PropagateAffineRelation(int var);
  FeasibilityStatus PropagateAffineRelation(int var, int rep, int64_t coeff,
                                            int64_t offset);

  // Creates the internal structure for any new variables in working_model_.
  FeasibilityStatus InitializeNewDomains();

  // This is a bit hacky. Clear some fields. See call site.
  //
  // TODO(user): The ModelCopier should probably not depend on the full context
  // it only needs to read/write domains and call UpdateRuleStats(), so we might
  // want to split that part out so that we can just initialize the full context
  // later. Alternatively, we could just move more complex parts of the context
  // out, like the graph, the encoding, the affine representative, and so on to
  // individual and easier to manage classes.
  void ResetAfterCopy();

  // Clears the "rules" statistics.
  void ClearStats();

  // Inserts the given literal to encode var == value.
  // If an encoding already exists, it adds the two implications between
  // the previous encoding and the new encoding.
  //
  // Returns `kUnsat` if the model becomes UNSAT.
  //
  // TODO(user): This function is not always correct if
  // !context->DomainOf(var).contains(value), we could make it correct but it
  // might be a bit expensive to do so. For now we just have a DCHECK().
  FeasibilityStatus InsertVarValueEncoding(int literal, int var, int64_t value);

  // Gets the associated literal if it is already created. Otherwise
  // create it, add the corresponding constraints and return it.
  int GetOrCreateVarValueEncoding(int var, int64_t value);

  // Gets the associated literal if it is already created. Otherwise
  // create it, add the corresponding constraints and return it.
  int GetOrCreateAffineValueEncoding(const LinearExpressionProto& expr,
                                     int64_t value);

  // If not already done, adds a Boolean to represent any integer variables that
  // take only two values. Make sure all the relevant affine and encoding
  // relations are updated.
  //
  // Note that this might create a new Boolean variable.
  FeasibilityStatus CanonicalizeDomainOfSizeTwo(int var);

  // Returns true if a literal attached to var == value exists.
  // It assigns the corresponding literal to `literal` if non null.
  // This function will check that the value is in the domain of var.
  bool HasVarValueEncoding(int var, int64_t value, int* literal = nullptr);

  // Returns true if a literal attached to expr == value exists.
  // It assigns the corresponding literal to `literal`. This method checks that
  // the expression has exactly one variable.
  //
  // This method checks that the value is in the domain of the expression.
  bool HasAffineValueEncoding(const LinearExpressionProto& expr, int64_t value,
                              int* literal = nullptr);

  // Returns true if we have literal <=> var = value for all values of var.
  //
  // TODO(user): If the domain was shrunk, we can have a false positive.
  // Still it means that the number of values removed is greater than the number
  // of values not encoded.
  bool IsFullyEncoded(int var) const;

  // This method only works for affine expressions (checked).
  // It returns true iff the expression is constant or its one variable is fully
  // encoded.
  bool IsFullyEncoded(const LinearExpressionProto& expr) const;

  // TODO(user): If the domain was shrunk, we can have a false positive.
  // Still it means that the number of values removed is greater than the number
  // of values not encoded.
  bool IsMostlyFullyEncoded(int var) const;

  // Returns the number of values encoded for the given variable.
  int64_t GetValueEncodingSize(int var) const;

  // Stores the fact that literal implies var == value. Marks `var` in
  // `ModifiedDomains()` and returns `kModified` if that information is new,
  // `kUnchanged` if already present or trivial, or `kUnsat` on infeasibility.
  ChangeStatus StoreLiteralImpliesVarEqValue(int literal, int var,
                                             int64_t value);

  // Stores the fact that literal implies var != value. Marks `var` in
  // `ModifiedDomains()` and returns `kModified` if that information is new,
  // `kUnchanged` if already present or trivial, or `kUnsat` on infeasibility.
  ChangeStatus StoreLiteralImpliesVarNeValue(int literal, int var,
                                             int64_t value);

  // Domain deductions (literal => var \in domain). All passed literals must
  // already be canonical representatives (checked via DCHECK).
  void AddDeduction(int literal, int var, const Domain& domain);
  Domain ImpliedDomain(int literal, int var) const;
  std::vector<std::pair<int, Domain>> ProcessClauseDeductions(
      absl::Span<const int> clause);
  void MarkDeductionProcessingAsDoneForNow() {
    deductions_.MarkProcessingAsDoneForNow();
  }
  int NumDeductions() const { return deductions_.NumDeductions(); }

  // Syncs variable domains to `working_model_`, snapshots the floating-point
  // objective and variable bounds into `mapping_model_` (if non-null), scales
  // `working_model_->floating_point_objective()` into an integer `objective()`,
  // and copies the resulting integer `objective()` into `mapping_model_` (if
  // non-null). Returns false if the floating-point objective cannot be scaled
  // with enough precision.
  [[nodiscard]] bool ScaleFloatingPointObjective();

  // Objective handling functions. We load it at the beginning so that during
  // presolve we can work on the more efficient hash_map representation.
  //
  // Note that ReadObjectiveFromProto() makes sure that var_to_constraints of
  // all the variables that appear in the objective contains -1. This is later
  // enforced by all the functions modifying the objective.
  //
  // NOTE(user): Because we process affine relations only in
  // CanonicalizeObjective(), it is possible that when processing a
  // canonicalized linear constraint, we don't detect that a variable in affine
  // relation is in the objective. For now this is fine, because when this is
  // the case, we also have an affine linear constraint, so we can't really do
  // anything with that variable since it appears in at least two constraints.
  void ReadObjectiveFromProto();

  // Adds `delta` to the integer objective offset and shifts
  // `objective_domain_`. Returns true on success (including when `delta == 0`),
  // or false without modifying the offset if adding `delta` would overflow
  // `int64_t`.
  bool AddToObjectiveOffset(int64_t delta);

  FeasibilityStatus RestrictObjectiveDomain(const Domain& domain);
  FeasibilityStatus CanonicalizeOneObjectiveVariable(int var);
  FeasibilityStatus CanonicalizeObjective(bool simplify_domain = true);
  void WriteObjectiveToProto() const;

  // When the objective is a singleton, we can always restrict the domain of var
  // so that the current objective domain is non-constraining. Returns `kUnsat`
  // on UNSAT.
  FeasibilityStatus RecomputeSingletonObjectiveDomain();

  // Some functions need the domain to be up to date in the proto.
  // This makes sure our in-memory domains are written back to the proto.
  void WriteVariableDomainsToProto() const;

  // Checks if the given exactly_one is included in the objective, and simplify
  // the objective by adding a constant value to all the exactly one terms.
  //
  // Returns true if every literal appears in the objective and shifting by the
  // minimum coefficient succeeds without overflow, or false otherwise.
  bool ExploitExactlyOneInObjective(absl::Span<const int> exactly_one);

  // We can always add a multiple of sum X - 1 == 0 to the objective.
  // Returns true if shifting by `shift` succeeds (including as a no-op when
  // `shift == 0`), or false without modifying the objective if the shift would
  // break our overflow preconditions.
  bool ShiftCostInExactlyOne(absl::Span<const int> exactly_one, int64_t shift);

  // Allows manipulating the objective coefficients.
  void RemoveVariableFromObjective(int var);
  void AddToObjective(int var, int64_t value);
  void AddLiteralToObjective(int ref, int64_t value);

  // Given a variable defined by the given inequality that also appears in the
  // objective, remove it from the objective by transferring its cost to other
  // variables in the equality.
  //
  // Returns `kUnsat` if the model becomes UNSAT, `kUnchanged` if doing the
  // substitution would result in an objective that does not satisfy our
  // overflow preconditions, or `kModified` if the substitution was performed.
  // Note that `kUnsat` can only happen if the substituted variable is not
  // implied free (i.e. if its domain is smaller than the implied domain from
  // the equality).
  ChangeStatus SubstituteVariableInObjective(
      int var_in_equality, int64_t coeff_in_equality,
      const ConstraintProto& equality,
      bool substitution_does_not_change_objective_domain = false);

  // Read-only pre-check for substituting `var` in the objective with the value
  // encoding equality `var = base_value + sum_{v in encoded_values} (v -
  // base_value) * b_v`, before creating any missing value encoding literals or
  // constraints. Returns false if `SubstituteVariableInObjective()` would
  // reject the substitution due to coefficient, activity, or offset overflow.
  bool CanSubstituteEncodedVariableInObjective(
      int var, int64_t base_value, absl::Span<const int64_t> encoded_values);

  // Objective getters.
  const Domain& ObjectiveDomain() const { return objective_.ObjectiveDomain(); }
  const absl::flat_hash_map<int, int64_t>& ObjectiveMap() const {
    return objective_.Map();
  }
  int64_t ObjectiveCoeff(int var) const { return objective_.Coeff(var); }

  // Returns false if the variables in the objective with a positive (resp.
  // negative) coefficient can freely decrease (resp. increase) within their
  // domain (if we ignore the other constraints). Otherwise, returns true.
  bool ObjectiveDomainIsConstraining() const {
    return objective_.DomainIsConstraining();
  }

  // If var is an unused variable in an affine relation and is not a
  // representative, we can remove it from the model. Note that this requires
  // the variable usage graph to be up to date.
  void RemoveNonRepresentativeAffineVariableIfUnused(int var);

  // Advanced usage. This should be called when a variable can be removed from
  // the problem, so we don't count it as part of an affine relation anymore.
  void RemoveVariableFromAffineRelation(int var);
  void RemoveAllVariablesFromAffineRelationConstraint();

  // Appends the canonical 2-variable equality `var - r.coeff * r.representative
  // == r.offset` to `working_model_` during `FinalizeAffineRelations()` for
  // variables pinned by test-only `kDummyConstraint`.
  void AddAffineRelationConstraint(int var, const AffineRelation::Relation& r);

  // Variable <-> constraint graph.
  // The vector list is sorted and contains unique elements.
  //
  // Important: To properly handle the objective, var_to_constraints[objective]
  // contains kObjectiveConstraint (i.e. -1) so that if the objective appears in
  // only one constraint, the constraint cannot be simplified.
  absl::Span<const int> ConstraintToVars(int c) const {
    return graph_.ConstraintToVars(c);
  }
  const absl::flat_hash_set<int>& VarToConstraints(int var) const {
    return graph_.VarToConstraints(var);
  }
  // See `LazyConstraintVariableGraph::ConstraintsOfType()`.
  absl::Span<const int> ConstraintsOfType(
      ConstraintProto::ConstraintCase type) const {
    return graph_.ConstraintsOfType(type);
  }
  int IntervalUsage(int c) const { return graph_.IntervalUsage(c); }

  // Checks if a constraint contains an enforcement literal set to false,
  // or if it has been cleared.
  bool ConstraintIsInactive(int ct_index) const;

  // Checks if a constraint contains an enforcement literal not fixed, and
  // no enforcement literals set to false.
  bool ConstraintIsOptional(int ct_ref) const;

  // Snapshots the initial (pre-presolve) literals of
  // `working_model_->assumptions()` so they can be written to
  // `mapping_model_->assumptions()` in lockstep with presolved assumptions.
  // Must be called before any variable remapping (such as
  // `MaybeRemoveFixedVariables()`).
  void InitializeOriginalAssumptions() {
    original_assumptions_.assign(working_model_->assumptions().begin(),
                                 working_model_->assumptions().end());
  }

  // Make sure we never delete an "assumption" literal by using a special
  // constraint for that.
  void RegisterVariablesUsedInAssumptions() {
    CHECK_EQ(original_assumptions_.size(), working_model_->assumptions_size());
    graph_.RegisterVariablesUsedInAssumptions();
  }

  // The "expansion" phase should be done once and allows transforming complex
  // constraints into basic ones (see cp_model_expand.h). Some presolve rules
  // need to know if the expansion was run before being applied.
  bool ModelIsExpanded() const { return model_is_expanded_; }
  void NotifyThatModelIsExpanded() { model_is_expanded_ = true; }

  // The following helper adds the following constraint:
  //    result <=> (time_i <= time_j && active_i is true && active_j is true)
  // and returns the (cached) literal result.
  //
  // Note that this cache should just be used temporarily and then cleared
  // with ClearPrecedenceCache() because there is no mechanism to update the
  // cached literals when literal equivalences are detected.
  int GetOrCreateReifiedPrecedenceLiteral(const LinearExpressionProto& time_i,
                                          const LinearExpressionProto& time_j,
                                          int active_i, int active_j);

  std::tuple<int, int64_t, int, int64_t, int64_t, int, int>
  GetReifiedPrecedenceKey(const LinearExpressionProto& time_i,
                          const LinearExpressionProto& time_j, int active_i,
                          int active_j);

  // Clear the precedence cache.
  void ClearPrecedenceCache();

  // Logs stats to the logger.
  void LogInfo();

  // This should be called only once after InitializeNewDomains() to load
  // the hint, in order to maintain it as best as possible during presolve.
  // Hint values outside the domain of their variable are adjusted to the
  // nearest value in this domain. Missing hint values are completed when
  // possible (e.g. for the model proto's fixed variables).
  //
  // At the end of presolve, one should call WriteHintInProto() to update it.
  void LoadAndClampSolutionHint();
  void WriteHintToProto();

  SolutionCrush& solution_crush() { return solution_crush_; }

  // This is slow O(problem_size) but can be used to debug presolve, either by
  // pinpointing the transition from feasible to infeasible or the other way
  // around if for some reason the presolve drops constraints that it shouldn't.
  // Returns true iff the current crushed hint assigns all variables and
  // satisfies `working_model_`.
  bool DebugTestHintFeasibility();

  LratProofHandler* lrat_proof_handler() const { return lrat_proof_handler_; }
  SharedResponseManager* shared_response_manager() const {
    return shared_response_manager_;
  }
  SharedAutomatonCache* automaton_cache() const { return automaton_cache_; }
  SolverLogger* logger() const { return logger_; }
  const SatParameters& params() const { return params_; }
  TimeLimit* time_limit() const { return time_limit_; }
  absl::BitGenRef random() { return *random_; }

  // CpModelProto const accessors.
  const CpModelProto& WorkingModel() const { return *working_model_; }

  // Returns the index of an entry of the working model int64_arrays() with the
  // given content, appending a new one if there is none. Shared arrays are
  // immutable during presolve: a rewrite of a constraint that references one
  // must store its result elsewhere, for instance in the array returned by
  // this function, which deduplicates identical rewrites.
  int GetOrAddSharedArray(absl::Span<const int64_t> values);

  // Removes the shared arrays that no constraint references anymore. Since
  // arrays are never modified, rewritten ones accumulate until this is called.
  void RemoveUnusedSharedArrays();

  // Returns the compiled layered DAG of an automaton constraint of the working
  // model, computed once per distinct automaton (see AutomatonMemo and
  // SharedAutomatonCache).
  std::shared_ptr<const CompiledAutomaton> GetCompiledAutomaton(
      const AutomatonConstraintProto& proto) {
    return automaton_memo_.GetOrCompile(*working_model_, proto,
                                        automaton_cache_);
  }

  int NumConstraints() const { return working_model_->constraints().size(); }
  int NumVariables() const { return working_model_->variables().size(); }
  const ConstraintProto& Constraint(int c) const {
    DCHECK_NE(c, canonicalization_.detached_constraint_index);
    DCHECK_NE(c, canonicalization_.active_modified_constraint_index);
    return working_model_->constraints(c);
  }

  // Appends a new constraint to `working_model_`, invokes `callback` via
  // `ModifyConstraint` to populate it, and returns its constraint index.
  //
  // While `callback` is executing, calling any canonicalization method,
  // adding/mutating any other constraint, or reading the new constraint via
  // `Constraint(c)` is forbidden (DCHECKed).
  int AddConstraint(absl::FunctionRef<void(ConstraintProto*)> callback) {
    const int c = working_model_->constraints_size();
    working_model_->add_constraints();
    ++num_empty_constraints_;
    ModifyConstraint(c, callback);
    return c;
  }

  int AddEnforcedConstraint(absl::Span<const int> enforcement_literals,
                            absl::FunctionRef<void(ConstraintProto*)> callback);
  int AddEnforcedConstraint(const ConstraintProto& ct,
                            absl::FunctionRef<void(ConstraintProto*)> callback);

  // Invokes `callback` with a mutable pointer to constraint `c` and calls
  // `MarkConstraintForCanonicalization(c)` (which marks `c` for lazy
  // variable-graph update and, unless `c` was cleared, lazy canonicalization).
  //
  // While `callback` is executing, calling any canonicalization method,
  // adding/mutating any constraint, or reading constraint `c` via
  // `Constraint(c)` is forbidden (DCHECKed).
  void ModifyConstraint(int c,
                        absl::FunctionRef<void(ConstraintProto*)> callback);

  // Clears constraint `c`, marks it for lazy variable-graph update, and clears
  // its lazy-canonicalization dirty bit. The return type allows callers
  // returning a `ChangeStatus` or a `FeasibilityStatus` to just use
  // `return context_->ClearConstraint(c);`.
  class ClearedConstraintStatus {
   public:
    constexpr operator ChangeStatus() const { return kModified; }
    constexpr operator FeasibilityStatus() const { return kOk; }
    friend constexpr bool operator==(ClearedConstraintStatus,
                                     ClearedConstraintStatus) = default;
  };
  ClearedConstraintStatus ClearConstraint(int c) {
    if (Constraint(c).constraint_case() !=
        ConstraintProto::CONSTRAINT_NOT_SET) {
      ++num_empty_constraints_;
    }
    MutableConstraintInternal(c)->Clear();
    graph_.MarkForLazyUpdate(c);
    canonicalization_.ClearDirty(c);
    return ClearedConstraintStatus{};
  }

  // =========================================================================
  // Narrow mutators of constraint `c`. They mark `c` for lazy
  // canonicalization and/or lazy variable-graph update if needed.
  // =========================================================================

  // Replaces constraint `c` with `ct`. `ct` must not alias `c` (DCHECK'ed).
  void ReplaceConstraint(int c, const ConstraintProto& ct);
  // Swaps constraints `c1` and `c2`. `c1 == c2` is a no-op.
  void SwapConstraints(int c1, int c2);
  // Sets the (non-empty) domain of the linear constraint `c`. Does not mark `c`
  // for canonicalization or variable-graph update.
  void SetLinearDomain(int c, const Domain& domain);
  // Replaces the body of constraint `c` with a kBoolOr, kBoolAnd, kAtMostOne or
  // kExactlyOne constraint (depending on `type`) over `literals`, keeping its
  // enforcement literals and name. `literals` may alias into constraint `c`.
  void SetTypeAndBoolArgument(int c, ConstraintProto::ConstraintCase type,
                              absl::Span<const int> literals);
  // Replaces the enforcement literals of constraint `c` with `literals`.
  // `literals` may alias into constraint `c`.
  void SetEnforcementLiterals(int c, absl::Span<const int> literals);

  // Replaces constraint `c` with the clause "not(enforcement)" and
  // canonicalizes it, or returns UNSAT if `c` is not enforced. `reason` is
  // used for the rule statistics.
  FeasibilityStatus MarkConstraintAsFalse(int c, std::string_view reason);

  // Remaps all variable and literal references in `working_model_` according to
  // `mapping` (extending `mapping` and `reverse_mapping` if any `mapping[v] <
  // 0` variable is still referenced) and resets internal domain, graph, and
  // objective state.
  void RemapVariablesAndReset(absl::Span<int> mapping,
                              std::vector<int>* reverse_mapping);

  // Compacts out empty/dummy constraints, unperformed or duplicate intervals,
  // and emptied NoOverlap/NoOverlap2D constraints, remapping interval indices
  // and updating the constraint-variable graph and canonicalization state.
  void RemoveEmptyConstraints();

  // Mid-presolve compaction of cleared (`CONSTRAINT_NOT_SET`) slots when empty
  // slots are abundant or adding `num_to_add` constraints would otherwise grow
  // the `RepeatedPtrField` backing array (or cross its fixed array-bounds
  // limit). Preserves relative constraint order, dummy constraints, and all
  // interval constraints (remapping interval references), while keeping
  // cleared `ConstraintProto` slots in the repeated field's pool for reuse.
  //
  // Callers must not hold constraint indices across this call.
  void MaybeCompactEmptyConstraints(int64_t num_to_add = 0);

  // TODO(user): Remove MutableWorkingModelSymmetry().
  SymmetryProto* MutableWorkingModelSymmetry() {
    return working_model_->mutable_symmetry();
  }

  const CpModelProto& MappingModel() const {
    DCHECK_NE(mapping_model_, nullptr);
    return *mapping_model_;
  }

  // Helpers for postsolve mapping_model_ setup and finalization.
  void InitializeMappingModelVariables(
      std::vector<int>* fixed_postsolve_mapping);
  void FixMappingModelVariable(int mapping_var, int64_t value);
  void SnapshotVariablesToMappingModel();
  void MoveMappingConstraintsToWorkingModel();

  // Deduplicates `working_model_->assumptions()` in lockstep with
  // `original_assumptions_` (e.g. if fixed-false assumption variables were
  // merged by constant deduplication during final remapping or duplicated in
  // the input) and writes the parallel original literals to
  // `mapping_model_->assumptions()`.
  void FinalizeMappingModelAssumptions();

  // Adds a new constraint to the mapping proto. The version with the base
  // constraint will copy that constraint to the new constraint.
  //
  // If the flag --cp_model_debug_postsolve is set, we will use the caller
  // file/line number to add debug info in the constraint name() field.
  ConstraintProto* NewMappingConstraint(absl::string_view file, int line);
  ConstraintProto* NewMappingConstraint(const ConstraintProto& base_ct,
                                        absl::string_view file, int line);

 private:
  class ConstraintCanonicalizer {
   public:
    ConstraintCanonicalizer(PresolveContext* context, ConstraintProto* ct)
        : context_(context), ct_(ct) {}

    ChangeStatus Canonicalize();

   private:
    FeasibilityStatus DivideLinearByGcd();
    FeasibilityStatus CanonicalizeLinear();
    FeasibilityStatus CanonicalizeBoolOr();
    FeasibilityStatus CanonicalizeBoolAnd();
    FeasibilityStatus CanonicalizeAtMostOrExactlyOne();
    FeasibilityStatus CanonicalizeAtMostOne();
    FeasibilityStatus CanonicalizeExactlyOne();
    FeasibilityStatus CanonicalizeBoolXor();
    void CanonicalizeLinMax();
    template <typename GraphProto>
    FeasibilityStatus CanonicalizeGraph(bool is_routes, GraphProto* proto);
    FeasibilityStatus CanonicalizeReservoir();

    // Shared helpers.
    void ExploitEquivalenceRelations();
    // Canonicalizes `ct_->enforcement_literal()` (removing true and duplicate
    // literals, and sorting). Returns true if the constraint remains active and
    // type-specific canonicalization should proceed, or false if an enforcement
    // literal is false or contradictory (in which case the constraint is
    // cleared or marked as an unperformed interval).
    bool CanonicalizeEnforcementLiterals();
    void MarkOptionalIntervalAsFalse();
    void RemoveConstraint();
    FeasibilityStatus MarkConstraintAsFalse(absl::string_view reason);
    void CanonicalizeAllExprs();
    void SortExpressions(
        google::protobuf::RepeatedPtrField<LinearExpressionProto>* exprs);

    PresolveContext* const context_;
    ConstraintProto* const ct_;
    bool changed_ = false;
  };

  CanonicalizationChecker::Options MakeCanonicalCheckerOptions() const;

  bool ConstraintIsEmpty(int c) const {
    const ConstraintProto& ct = Constraint(c);
    return ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET &&
           ct.enforcement_literal().empty();
  }

  // Compacts `working_model_->constraints()` in place while preserving relative
  // order. When `finalize` is true, also drops dummy constraints, unperformed
  // or duplicate intervals, and emptied NoOverlap/NoOverlap2D constraints.
  void CompactConstraintsInternal(bool finalize);

  // Helper to add an affine relation x = c.y + o to the given repository.
  // Returns true if the relation was added to `repo`, or false if `x` and `y`
  // were already related in `repo` (or neither representative was allowed).
  bool AddRelation(int x, int y, int64_t c, int64_t o, AffineRelation* repo);

  // Returns true if an integer variable is its own affine representative.
  bool VariableIsAffineRepresentative(int var) const {
    return domains_.VariableIsAffineRepresentative(var);
  }

  // Note that this function does not update the constraint graph; it assumes
  // this is done elsewhere.
  FeasibilityStatus MarkConstraintAsFalse(ConstraintProto* ct,
                                          std::string_view reason);

  // Graph-free structural canonicalization of a single constraint using
  // current domains and affine relations. Returns `kModified` if `*ct` was
  // mutated in a way that may change its variable usage or structure.
  ChangeStatus CanonicalizeConstraint(ConstraintProto* ct);
  ChangeStatus CanonicalizeConstraintInternal(int c,
                                              bool force_variable_usage_update);

  // Expands `canonicalization_.constraints_to_canonicalize` to
  // `NumConstraints()` (marking newly appended non-empty constraints dirty and
  // registering new `kRoutes` constraints with dimensions) and marks all
  // constraints referencing variables in `vars_invalidating_canonicality_`
  // dirty, clearing `vars_invalidating_canonicality_`. Returns an estimate of
  // the deterministic work performed.
  int64_t PropagateDirtyStateToConstraints();

  bool VariableIsActiveRepresentative(int ref) const;
  bool ConstraintVariablesAreActiveRepresentatives(
      const ConstraintProto& ct) const;
  bool LinearConstraintDoesNotOverflow(const ConstraintProto& ct) const;

  // Direct mutable accessor for internal use by PresolveContext methods.
  ConstraintProto* MutableConstraintInternal(int c) {
    DCHECK_NE(c, canonicalization_.detached_constraint_index);
    DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
    return working_model_->mutable_constraints(c);
  }

  // Makes sure we only insert encoding about the current representative.
  //
  // Returns false if var cannot take the given value (it might not have been
  // propagated yet).
  bool CanonicalizeEncoding(int* var, int64_t* value) const;

  // Inserts a half reified var value encoding (literal => var ==/!= value).
  // Returns `kModified` if the new state is different from the old state,
  // `kUnchanged` if already present, or `kUnsat` on infeasibility.
  // Note that if imply_eq is false, the literal will be stored in its negated
  // form.
  //
  // Thus, if you detect literal <=> var == value, then two calls must be made:
  //     InsertHalfVarValueEncoding(literal, var, value, true);
  //     InsertHalfVarValueEncoding(NegatedRef(literal), var, value, false);
  ChangeStatus InsertHalfVarValueEncoding(int literal, int var, int64_t value,
                                          bool imply_eq);

  // Insert fully reified var-value encoding.
  // Returns `kUnsat` if this makes the problem infeasible.
  FeasibilityStatus InsertVarValueEncodingInternal(int literal, int var,
                                                   int64_t value,
                                                   bool add_constraints);

  CpModelProto* const mapping_model_ = nullptr;

  // Used for the LRAT proof of inferred clauses during model copy and, if
  // applicable, during the pure SAT presolve.
  LratProofHandler* const lrat_proof_handler_ = nullptr;
  SharedResponseManager* const shared_response_manager_ = nullptr;
  SharedAutomatonCache* const automaton_cache_ = nullptr;

  SolverLogger* logger_;
  const SatParameters& params_;
  TimeLimit* time_limit_;
  ModelRandomGenerator* random_;

  // The model we are modifying during presolve.
  CpModelProto* working_model_ = nullptr;

  // Maps the content of the first num_indexed_shared_arrays_ entries of
  // working_model_->int64_arrays() to their index. The keys point into the
  // (immutable) arrays themselves.
  absl::flat_hash_map<absl::Span<const int64_t>, int> shared_array_to_index_;
  int num_indexed_shared_arrays_ = 0;
  // Cleared when the shared arrays are remapped.
  AutomatonMemo automaton_memo_;

  // Constraint-side lazy canonicalization state.
  ConstraintCanonicalizationState canonicalization_;

  // Variable domains, dirty-domain tracking, and affine relations.
  DomainState domains_;

  // Advanced presolve: literal-implied variable domain deductions.
  DomainDeductions deductions_;

  // Used to maintain the hint during presolve.
  SolutionCrush solution_crush_;

  // Store the variable <-> constraint graph on top of the working_model_.
  // This is mutable for the lazy update.
  mutable LazyConstraintVariableGraph graph_;

  // Internal representation of the objective.
  ObjectiveState objective_;

  // Used by GetTrueLiteral()/GetFalseLiteral().
  bool true_literal_is_defined_ = false;
  int true_literal_;

  // Full and half-reified var-value encodings.
  EncodingState encoding_;

  // Cache for the reified precedence literals created during the expansion of
  // the reservoir constraint. This cache is only valid during the expansion
  // phase, and is cleared afterwards.
  absl::flat_hash_map<std::tuple<int, int64_t, int, int64_t, int64_t, int, int>,
                      SavedLiteral>
      reified_precedences_cache_;

  mutable std::vector<int> debug_tmp_vars_;
  mutable std::vector<int> debug_tmp_lits_;

  // Canonical (a, b) pairs for implications added via
  // AddNeverSeenBeforeImplication(), cleared in ResetAfterCopy().
  absl::flat_hash_set<std::pair<int, int>> added_implications_;

  // Just used to display statistics on the presolve rules that were used.
  int64_t num_presolve_operations_ = 0;
  absl::flat_hash_map<std::string, int> stats_by_rule_name_;

  // Used by CanonicalizeLinearExpressionInternal().
  std::vector<std::pair<int, int64_t>> tmp_terms_;

  // Scratch storage used inside ConstraintCanonicalizer.
  std::vector<int> tmp_literals_;
  absl::flat_hash_set<int> tmp_literal_set_;

  // Used by SetTypeAndBoolArgument() and SetEnforcementLiterals() to support
  // aliased arguments.
  std::vector<int> tmp_set_literals_;

  // Original (pre-presolve) literal reference corresponding to each entry of
  // `working_model_->assumptions()`. Maintained in lockstep as assumptions are
  // canonicalized, deduplicated, or dropped, and written to
  // `mapping_model_->assumptions()` at the end of presolve so
  // `sufficient_assumptions_for_infeasibility` can be mapped back accurately.
  std::vector<int> original_assumptions_;
  bool model_is_expanded_ = false;

  // Number of constraints in `working_model_` with
  // `constraint_case() == CONSTRAINT_NOT_SET`.
  int num_empty_constraints_ = 0;

  CanonicalizationChecker canonical_checker_;
};

// Utility function to load the current problem into an in-memory representation
// that will be used for probing. Returns `kUnsat` if UNSAT.
FeasibilityStatus LoadModelForProbing(PresolveContext* context,
                                      Model* local_model);

FeasibilityStatus LoadModelForPresolve(const CpModelProto& model_proto,
                                       SatParameters params,
                                       PresolveContext* context,
                                       Model* local_model,
                                       absl::string_view name_for_logging);

void CreateValidModelWithSingleConstraint(const ConstraintProto& ct,
                                          const PresolveContext* context,
                                          std::vector<int>* variable_mapping,
                                          CpModelProto* mini_model);
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_PRESOLVE_CONTEXT_H_
