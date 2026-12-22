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

#ifndef ORTOOLS_SAT_CONSTRAINT_VIOLATION_H_
#define ORTOOLS_SAT_CONSTRAINT_VIOLATION_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/port/proto_utils.h"
#include "ortools/sat/automaton.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/bitset.h"
#include "ortools/util/dense_set.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

class LinearIncrementalEvaluator {
 public:
  LinearIncrementalEvaluator() = default;

  // Returns the index of the new constraint.
  int NewConstraint(Domain domain);

  // Incrementally build the constraint.
  //
  // In case of duplicate variables on the same constraint, the code assumes
  // constraints are built in-order as it checks for duplication.
  //
  // Note that the code assumes that a Boolean variable does not appear both in
  // the enforcement list and in the constraint. Otherwise the update will just
  // be wrong. This should be enforced by our presolve.
  void AddEnforcementLiteral(int ct_index, int lit);
  void AddLiteral(int ct_index, int lit, int64_t coeff = 1);
  void AddTerm(int ct_index, int var, int64_t coeff, int64_t offset = 0);
  void AddOffset(int ct_index, int64_t offset);
  void AddLinearExpression(int ct_index, const LinearExpressionProto& expr,
                           int64_t multiplier);

  // Important: this needs to be called after all constraints have been added
  // and before the class starts to be used. This is DCHECKed.
  void PrecomputeCompactView(absl::Span<const int64_t> var_max_variation);

  // Compute activities.
  void ComputeInitialActivities(absl::Span<const int64_t> solution);

  // Update the activities of each constraint.
  // Also update the current score for the given deltas.
  //
  // Note that the score of the changed variable will not be updated correctly!
  void UpdateVariableAndScores(
      int var, int64_t delta, absl::Span<const double> weights,
      absl::Span<const int64_t> jump_deltas, absl::Span<double> jump_scores,
      std::vector<int>* constraints_with_changed_violations);

  // Also for feasibility jump.
  void UpdateScoreOnWeightUpdate(int c, absl::Span<const int64_t> jump_deltas,
                                 absl::Span<double> var_to_score_change);

  // Variables whose score/jump might have changed since the last clear.
  //
  // Note that because we reason on a per-constraint basis, this is actually
  // independent of the set of positive constraint weight used.
  void ClearAffectedVariables();
  absl::Span<const int> VariablesAffectedByLastUpdate() const {
    return last_affected_variables_.PositionsSetAtLeastOnce();
  }

  // Query violation.
  int64_t Activity(int c) const;
  int64_t Violation(int c) const;
  bool IsViolated(int c) const;
  bool AppearsInViolatedConstraints(int var) const;

  // Used to DCHECK the state of the evaluator.
  bool VarIsConsistent(int var) const;

  // Intersect constraint bounds with [lb..ub].
  // The constraint must not have enforcement literals.
  // Sets reduced to true if a reduction of the domain took place.
  // Returns false if the domain becomes empty (meaning the model is UNSAT).
  bool ReduceBounds(int c, int64_t lb, int64_t ub, bool& reduced);

  // Model getters.
  int num_constraints() const { return num_constraints_; }

  // Returns the weighted sum of the violation.
  // Note that weights might have more entries than the number of constraints.
  double WeightedViolation(absl::Span<const double> weights) const;

  // Computes how much the weighted violation will change if var was changed
  // from its old value by += delta.
  double WeightedViolationDelta(absl::Span<const double> weights, int var,
                                int64_t delta) const;

  // The violation for each constraint is a piecewise linear function. This
  // computes and aggregates all the breakpoints for the given variable and its
  // domain.
  //
  // Note that if the domain contains fewer than two values, we return an empty
  // vector. This function is not meant to be used for such domains.
  std::vector<int64_t> SlopeBreakpoints(int var, int64_t current_value,
                                        const Domain& var_domain) const;

  // Checks if the jump value of a variable is always optimal.
  bool ViolationChangeIsConvex(int var) const;

  double DeterministicTime() const {
    return dtime_.GetElapsedDeterministicTime();
  }

  int64_t ObjectiveCoefficient(int var) const {
    if (var >= columns_.size()) return 0.0;
    const SpanData& data = columns_[var];
    if (data.num_linear_entries == 0) return 0.0;
    const int i = data.start + data.num_neg_literal + data.num_pos_literal;
    const int c = ct_buffer_[i];
    if (c != 0) return 0.0;
    return coeff_buffer_[data.linear_start];
  }

  absl::Span<const int> ConstraintToVars(int c) const {
    const SpanData& data = rows_[c];
    const int size =
        data.num_pos_literal + data.num_neg_literal + data.num_linear_entries;
    if (size == 0) return {};
    return absl::MakeSpan(&row_var_buffer_[data.start], size);
  }

 private:
  // Cell in the sparse matrix.
  struct Entry {
    int ct_index;
    int64_t coefficient;
  };

  // Column-view of the enforcement literals.
  struct LiteralEntry {
    int ct_index;
    bool positive;  // bool_var or its negation.
  };

  struct SpanData {
    int start = 0;
    int num_pos_literal = 0;
    int num_neg_literal = 0;
    int linear_start = 0;
    int num_linear_entries = 0;
  };

  absl::Span<const int> VarToConstraints(int var) const {
    if (var >= columns_.size()) return {};
    const SpanData& data = columns_[var];
    const int size =
        data.num_pos_literal + data.num_neg_literal + data.num_linear_entries;
    if (size == 0) return {};
    return absl::MakeSpan(&ct_buffer_[data.start], size);
  }

  void ComputeAndCacheDistance(int ct_index);

  // Incremental row-based update.
  void UpdateScoreOnNewlyEnforced(int c, double weight,
                                  absl::Span<const int64_t> jump_deltas,
                                  absl::Span<double> jump_scores);
  void UpdateScoreOnNewlyUnenforced(int c, double weight,
                                    absl::Span<const int64_t> jump_deltas,
                                    absl::Span<double> jump_scores);
  void UpdateScoreOfEnforcementIncrease(int c, double score_change,
                                        absl::Span<const int64_t> jump_deltas,
                                        absl::Span<double> jump_scores);
  void UpdateScoreOnActivityChange(int c, double weight, int64_t activity_delta,
                                   absl::Span<const int64_t> jump_deltas,
                                   absl::Span<double> jump_scores);

  // Constraint indexed data (static).
  int num_constraints_ = 0;
  std::vector<Domain> domains_;
  std::vector<int64_t> offsets_;

  // Variable indexed data.
  // Note that this is just used at construction and is replaced by a compact
  // view when PrecomputeCompactView() is called.
  bool creation_phase_ = true;
  std::vector<std::vector<Entry>> var_entries_;
  std::vector<std::vector<LiteralEntry>> literal_entries_;

  // Memory efficient column based data (static).
  std::vector<SpanData> columns_;
  std::vector<int> ct_buffer_;
  std::vector<int64_t> coeff_buffer_;

  // Memory efficient row based data (static).
  std::vector<SpanData> rows_;
  std::vector<int> row_var_buffer_;
  std::vector<int64_t> row_coeff_buffer_;

  // In order to avoid scanning long constraints we compute for each of them
  // the maximum activity variation of one variable (max-min) * abs(coeff).
  // If the current activity plus this is still feasible, then the constraint
  // does not need to be scanned.
  std::vector<int64_t> row_max_variations_;

  // Temporary data.
  std::vector<int> tmp_row_sizes_;
  std::vector<int> tmp_row_num_positive_literals_;
  std::vector<int> tmp_row_num_negative_literals_;
  std::vector<int> tmp_row_num_linear_entries_;

  // Constraint indexed data (dynamic).
  std::vector<bool> is_violated_;
  std::vector<int64_t> activities_;
  std::vector<int64_t> distances_;
  std::vector<int> num_false_enforcement_;

  SparseBitset<int> last_affected_variables_;

  // Used for tracking the deterministic time only.
  mutable TimeLimit dtime_;
};

// View of a generic (non-linear) constraint for the LsEvaluator.
class CompiledConstraint {
 public:
  CompiledConstraint() = default;
  virtual ~CompiledConstraint() = default;

  // Recomputes the violation of the constraint from scratch.
  void InitializeViolation(absl::Span<const int64_t> solution);

  // Updates the violation with the new value.
  virtual void PerformMove(int var, int64_t old_value,
                           absl::Span<const int64_t> solution_with_new_value);

  // Returns the delta if var changes from old_value to solution[var].
  virtual int64_t ViolationDelta(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value);

  // Returns the sorted vector of variables used by this constraint. This is
  // used to know when a violation might change, and is only called once during
  // initialization, so speed is not too much of a concern here.
  //
  // The global proto is needed to resolve interval variable references.
  virtual std::vector<int> UsedVariables(
      const CpModelProto& model_proto) const = 0;

  // The cached violation of this constraint.
  int64_t violation() const { return violation_; }

  virtual std::string DebugString() const = 0;

 protected:
  // Computes the violation of a constraint.
  //
  // This is called by InitializeViolation() and also the default implementation
  // of ViolationDelta().
  virtual int64_t ComputeViolation(absl::Span<const int64_t> solution) = 0;

  int64_t violation_;
};

// Intermediate class for all constraints that store directly their proto as
// part of their implementation.
class CompiledConstraintWithProto : public CompiledConstraint {
 public:
  explicit CompiledConstraintWithProto(const ConstraintProto& ct_proto);
  ~CompiledConstraintWithProto() override = default;

  const ConstraintProto& ct_proto() const { return ct_proto_; }

  int64_t ComputeViolation(absl::Span<const int64_t> solution) final;

  // Returns the delta if var changes from old_value to solution[var].
  int64_t ViolationDelta(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value) final;

  // This just returns the variables used by the stored ct_proto_.
  std::vector<int> UsedVariables(const CpModelProto& model_proto) const final;

  std::string DebugString() const override {
    return absl::StrCat("CompiledConstraintWithProto: ",
                        ProtobufShortDebugString(ct_proto_));
  }

 protected:
  // Updates any necessary internal state for a new solution when unenforced.
  virtual void UpdateStateWhenUnenforced(absl::Span<const int64_t> solution) {}

  // Computes the violation of a constraint when it is enforced.
  virtual int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) = 0;

  // Returns the delta if var changes from old_value to solution[var], assuming
  // that the constraint was and stays enforced after the change.
  virtual int64_t ViolationDeltaWhenEnforced(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value);

 private:
  const ConstraintProto& ct_proto_;
};

// Evaluation container for the local search.
//
// TODO(user): Ideas for constraint generated moves or sequences of moves?

// NOTE(user): This class does not handle ALL constraints yet. So it is not
// because there is no violation here that the solution will be feasible. It is
// important to check feasibility once this is used. Note that in practice, we
// can be lucky, and feasible on a subset of hard constraints is enough.
struct AutomatonLsGraph;

class LsEvaluator {
 public:
  // The cp_model must outlive this class.
  LsEvaluator(const CpModelProto& cp_model, const SatParameters& params,
              TimeLimit* time_limit);
  // If not null, `automaton_cache` is used to share compiled automata with
  // other evaluators and with the automaton propagators.
  LsEvaluator(const CpModelProto& cp_model, const SatParameters& params,
              const std::vector<bool>& ignored_constraints,
              absl::Span<const ConstraintProto> additional_constraints,
              TimeLimit* time_limit,
              SharedAutomatonCache* automaton_cache = nullptr);

  // Intersects the domain of the objective with [lb..ub].
  // Sets reduced to true if a reduction of the domain took place.
  // Returns false if the objective domain becomes empty.
  bool ReduceObjectiveBounds(int64_t lb, int64_t ub, bool& reduced);

  // Recomputes the violations of all constraints (resp only non-linear ones).
  void ComputeAllViolations(absl::Span<const int64_t> solution);
  void ComputeAllNonLinearViolations(absl::Span<const int64_t> solution);

  // Recomputes the violations of all impacted non-linear constraints.
  void UpdateNonLinearViolations(int var, int64_t old_value,
                                 absl::Span<const int64_t> new_solution);

  // Function specific to the linear only feasibility jump.
  void UpdateLinearScores(int var, int64_t old_value, int64_t new_value,
                          absl::Span<const double> weights,
                          absl::Span<const int64_t> jump_deltas,
                          absl::Span<double> jump_scores);

  // Must be called after UpdateLinearScores() / UpdateNonLinearViolations()
  // in order to update the ViolatedConstraints().
  void UpdateViolatedList();

  absl::Span<const int> VariablesAffectedByLastLinearUpdate() const {
    return linear_evaluator_.VariablesAffectedByLastUpdate();
  }

  // Simple summation metric for the constraint and objective violations.
  int64_t SumOfViolations();

  // Returns the objective activity in the current state.
  int64_t ObjectiveActivity() const;

  bool IsObjectiveConstraint(int c) const {
    return cp_model_.has_objective() && c == 0;
  }

  int64_t ObjectiveCoefficient(int var) const {
    return cp_model_.has_objective()
               ? linear_evaluator_.ObjectiveCoefficient(var)
               : 0;
  }

  // The number of "internal" constraints in the evaluator. This might not
  // be the same as the number of initial constraints of the model.
  int NumLinearConstraints() const;
  int NumNonLinearConstraints() const;
  int NumEvaluatorConstraints() const;
  int NumInfeasibleConstraints() const;

  // Returns the weighted sum of violation. The weights must have the same
  // size as NumEvaluatorConstraints().
  int64_t Violation(int c) const;
  bool IsViolated(int c) const;
  std::string ConstraintDebugString(int c) const;
  double WeightedViolation(absl::Span<const double> weights) const;

  // Computes the delta in weighted violation if solution[var] += delta.
  // We need a temporary mutable solution to evaluate the violation of generic
  // constraints. If linear_only is true, only the linear violation will be
  // used.
  double WeightedViolationDelta(bool linear_only,
                                absl::Span<const double> weights, int var,
                                int64_t delta,
                                absl::Span<int64_t> mutable_solution) const;

  const LinearIncrementalEvaluator& LinearEvaluator() {
    return linear_evaluator_;
  }

  LinearIncrementalEvaluator* MutableLinearEvaluator() {
    return &linear_evaluator_;
  }

  // List of the currently violated constraints.
  // - It is initialized by RecomputeViolatedList()
  // - And incrementally maintained by UpdateVariableValue()
  //
  // The order depends on the algorithm used and shouldn't be relied on.
  void RecomputeViolatedList(bool linear_only);
  absl::Span<const int> ViolatedConstraints() const {
    return violated_constraints_.values();
  }

  // Returns the number of constraints in ViolatedConstraints containing `var`.
  int NumViolatedConstraintsForVarIgnoringObjective(int var) const {
    return num_violated_constraint_per_var_ignoring_objective_[var];
  }

  // Indicates if the computed jump value is always the best choice.
  bool VariableOnlyInLinearConstraintWithConvexViolationChange(int var) const;

  const std::vector<int>& last_update_violation_changes() const {
    return last_update_violation_changes_;
  }

  absl::Span<const int> ConstraintToVars(int c) const {
    if (c < NumLinearConstraints()) {
      return linear_evaluator_.ConstraintToVars(c);
    }
    return absl::MakeConstSpan(constraint_to_vars_[c - NumLinearConstraints()]);
  }

  // Note that the constraint indexing is different here than in the other
  // functions.
  absl::Span<const int> VarToGeneralConstraints(int var) const {
    return var_to_constraints_[var];
  }
  absl::Span<const int> GeneralConstraintToVars(int general_c) const {
    return constraint_to_vars_[general_c];
  }

  // TODO(user): Properly account all big time consumers.
  double DeterministicTime() const {
    return linear_evaluator_.DeterministicTime() +
           dtime_.GetElapsedDeterministicTime();
  }

 private:
  void CompileConstraintsAndObjective(
      const std::vector<bool>& ignored_constraints,
      absl::Span<const ConstraintProto> additional_constraints);

  void CompileOneConstraint(const ConstraintProto& ct_proto);
  void BuildVarConstraintGraph();
  void UpdateViolatedList(int c);

  const CpModelProto& cp_model_;
  const SatParameters& params_;
  CpModelProto expanded_constraints_;
  LinearIncrementalEvaluator linear_evaluator_;
  std::vector<std::unique_ptr<CompiledConstraint>> constraints_;
  // The compiled automata, shared by constraints with the same automaton, and
  // the remaining number of costs these constraints may cache. The budget is
  // the total size of the transition lists of the model, so the caches use at
  // most as much memory as the model itself.
  std::unique_ptr<SharedAutomatonCache> owned_automaton_cache_;
  SharedAutomatonCache* automaton_cache_ = nullptr;
  AutomatonMemo automaton_memo_;
  absl::flat_hash_map<const CompiledAutomaton*,
                      std::shared_ptr<AutomatonLsGraph>>
      automaton_graphs_;
  int64_t automaton_cost_memory_budget_ = 0;
  CompactVectorVector<int> var_to_constraints_;
  std::vector<uint64_t> var_to_violation_delta_work_estimate_;
  CompactVectorVector<int> constraint_to_vars_;
  std::vector<bool> jump_value_optimal_;

  UnsafeDenseSet<int> violated_constraints_;
  std::vector<int> num_violated_constraint_per_var_ignoring_objective_;

  // Constraint index with changed violations.
  std::vector<int> last_update_violation_changes_;

  TimeLimit* time_limit_;

  // Used for tracking the deterministic time without updating time_limit_.
  mutable TimeLimit dtime_;
};

// ================================
// Individual compiled constraints.
// ================================

// The violation of a bool_xor constraint is 0 or 1.
class CompiledBoolXorConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledBoolXorConstraint(const ConstraintProto& ct_proto);
  ~CompiledBoolXorConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
  int64_t ViolationDeltaWhenEnforced(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value) override;
};

// The violation of a lin_max constraint is:
// - the sum(max(0, expr_value - target_value) forall expr). This part will be
//   maintained by the linear part.
// - target_value - max(expressions) if positive.
class CompiledLinMaxConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledLinMaxConstraint(const ConstraintProto& ct_proto);
  ~CompiledLinMaxConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
};

// The violation of an int_prod constraint is
//     abs(value(target) - prod(value(expr)).
class CompiledIntProdConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledIntProdConstraint(const ConstraintProto& ct_proto);
  ~CompiledIntProdConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
};

// The violation of an int_div constraint is
//     abs(value(target) - value(expr0) / value(expr1)).
class CompiledIntDivConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledIntDivConstraint(const ConstraintProto& ct_proto);
  ~CompiledIntDivConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
};

// The violation of an int_mod constraint `target == expr0 % expr1` is the
// minimum L1 change |target' - target| + |expr0' - expr0| needed to satisfy the
// constraint (with fixed non-zero modulo expr1):
//
// Let rhs_value = value(expr0) % value(expr1).
// If target and expr0 have the same sign:
//   min(
//     // Stay in the same period [0, |expr1| - 1] (or (-|expr1|, 0]):
//     abs(target - rhs_value),
//     // Wrap expr0 to the next multiple of expr1 (rhs' = 0, target' = 0):
//     abs(target) + (abs(expr1) - abs(rhs_value)),
//     // Wrap expr0 past 0 (|rhs'| = |expr1| - 1, |target'| <= |expr1| - 1):
//     (abs(rhs_value) + 1) + abs((abs(expr1) - 1) - abs(target))
//   )
//
// If target and expr0 have different signs:
//   abs(target) + abs(expr0)
class CompiledIntModConstraint : public CompiledConstraintWithProto {
 public:
  explicit CompiledIntModConstraint(const ConstraintProto& ct_proto);
  ~CompiledIntModConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;
};

// The violation of an all_diff is the number of unordered pairs of expressions
// with the same value.
class CompiledAllDiffConstraint : public CompiledConstraintWithProto {
 public:
  CompiledAllDiffConstraint(const ConstraintProto& ct_proto,
                            TimeLimit* time_limit);
  ~CompiledAllDiffConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;

 private:
  std::vector<int64_t> values_;
  TimeLimit* time_limit_;
};

// This is more compact and faster to destroy than storing a
// LinearExpressionProto.
struct ViewOfAffineLinearExpressionProto {
  explicit ViewOfAffineLinearExpressionProto(
      const LinearExpressionProto& proto) {
    if (!proto.vars().empty()) {
      DCHECK_EQ(proto.vars().size(), 1);
      var = proto.vars(0);
      coeff = proto.coeffs(0);
    }
    offset = proto.offset();
  }

  void AppendVarTo(std::vector<int>& result) const {
    if (coeff != 0) result.push_back(var);
  }

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const ViewOfAffineLinearExpressionProto& expr) {
    absl::Format(&sink, "%d*I%d+%d", expr.coeff, expr.var, expr.offset);
  }

  int var = 0;
  int64_t coeff = 0;
  int64_t offset = 0;
};

// The compiled layered DAG of an automaton (see CompileAutomaton()) used by
// CompiledAutomatonConstraint. It is shared by all the constraints with the
// same automaton.
struct AutomatonLsGraph {
  explicit AutomatonLsGraph(
      std::shared_ptr<const CompiledAutomaton> compiled_automaton)
      : automaton(std::move(compiled_automaton)),
        tmp_forward_costs(automaton->total_nodes) {}

  const std::shared_ptr<const CompiledAutomaton> automaton;
  // Scratch buffer for the forward costs, shared by all constraints.
  std::vector<int32_t> tmp_forward_costs;
};

// The violation of an automaton constraint is the minimum number of
// expressions to change to obtain an accepted tuple, i.e. the Hamming distance
// to the closest root -> sink path of its compiled automaton (num_exprs + 1 if
// the automaton accepts nothing).
//
// It is computed in O(num_nodes + num_edges) by dynamic programming. Since
// every node of a compiled automaton is on a root -> sink path, all costs are
// finite. To compute the violation delta of a variable that appears at a single
// level faster, the forward (root -> node) and backward (node -> sink) costs of
// the current solution are cached, but only if the memory budget allows it,
// since many constraints can share the same large automaton.
class CompiledAutomatonConstraint : public CompiledConstraintWithProto {
 public:
  // `cost_memory_budget` is the remaining number of cached costs allowed. It is
  // decreased by 2 * num_nodes if this constraint caches its costs.
  CompiledAutomatonConstraint(const ConstraintProto& ct_proto,
                              std::shared_ptr<AutomatonLsGraph> graph,
                              int64_t* cost_memory_budget);
  ~CompiledAutomatonConstraint() override = default;

  void PerformMove(int var, int64_t old_value,
                   absl::Span<const int64_t> solution_with_new_value) override;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;

 protected:
  void UpdateStateWhenUnenforced(absl::Span<const int64_t> solution) override {
    costs_are_valid_ = false;
  }

  int64_t ViolationDeltaWhenEnforced(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value) override;

 private:
  // Returns the index of `value` in the values of `layer`, or -1.
  int32_t ValueIndex(int layer, int64_t value) const;

  // Fills layer_value_indices_ with the value indices of the expressions,
  // using `old_value` for `var` (if var >= 0).
  void ComputeLayerValueIndices(absl::Span<const int64_t> solution, int var,
                                int64_t old_value);

  // Computes the forward costs from layer_value_indices_ in `forward` and
  // returns the violation. The compiled automaton must be non-empty with at
  // least one layer.
  int64_t ComputeForwardCosts(absl::Span<int32_t> forward) const;

  const std::shared_ptr<AutomatonLsGraph> graph_;
  const CompiledAutomaton& automaton_;
  std::vector<ViewOfAffineLinearExpressionProto> exprs_;
  // Sorted (var, layer) pairs.
  std::vector<std::pair<int, int>> var_layers_;
  std::vector<int32_t> layer_value_indices_;
  // Empty if the costs are not cached.
  std::vector<int32_t> forward_costs_;
  std::vector<int32_t> backward_costs_;
  bool costs_are_valid_ = false;
};

// Special constraint for no overlap between two intervals.
// We usually expand small no-overlap in n^2 such constraints, so we want to
// be compact and efficient here.
template <bool has_enforcement = true>
class CompiledNoOverlapWithTwoIntervals : public CompiledConstraint {
 public:
  struct Interval {
    explicit Interval(const ConstraintProto& x)
        : start(x.interval().start()), end(x.interval().end()) {}
    ViewOfAffineLinearExpressionProto start;
    ViewOfAffineLinearExpressionProto end;
  };

  CompiledNoOverlapWithTwoIntervals(absl::Span<const int> enforcement_literals,
                                    const ConstraintProto& x1,
                                    const ConstraintProto& x2)
      : interval1_(x1), interval2_(x2) {
    if (has_enforcement) {
      enforcements_.assign(enforcement_literals.begin(),
                           enforcement_literals.end());
      enforcements_.insert(enforcements_.end(),
                           x1.enforcement_literal().begin(),
                           x1.enforcement_literal().end());
      enforcements_.insert(enforcements_.end(),
                           x2.enforcement_literal().begin(),
                           x2.enforcement_literal().end());
      gtl::STLSortAndRemoveDuplicates(&enforcements_);
    }
  }

  ~CompiledNoOverlapWithTwoIntervals() final = default;

  std::string DebugString() const final {
    return absl::StrCat("CompiledNoOverlapWithTwoIntervals: (",
                        interval1_.start, " - ", interval1_.end, "), (",
                        interval2_.start, " - ", interval2_.end, ")");
  }

  int64_t ComputeViolation(absl::Span<const int64_t> solution) final {
    // Optimization hack: If we create a ComputeViolationInternal() that we call
    // from here and in ViolationDelta(), then the latter is not inlined below
    // in ViolationDelta() where it matters a lot for performance.
    violation_ = 0;
    violation_ = ViolationDelta(0, 0, solution);
    return violation_;
  }

  int64_t ViolationDelta(
      int /*var*/, int64_t /*old_value*/,
      absl::Span<const int64_t> solution_with_new_value) final;

  std::vector<int> UsedVariables(const CpModelProto& model_proto) const final;

 private:
  std::vector<int> enforcements_;
  const Interval interval1_;
  const Interval interval2_;
};

class CompiledNoOverlap2dConstraint : public CompiledConstraintWithProto {
 public:
  CompiledNoOverlap2dConstraint(const ConstraintProto& ct_proto,
                                const CpModelProto& cp_model);
  ~CompiledNoOverlap2dConstraint() override = default;

  int64_t ComputeViolationWhenEnforced(
      absl::Span<const int64_t> solution) override;

  int64_t ViolationDeltaWhenEnforced(
      int var, int64_t old_value,
      absl::Span<const int64_t> solution_with_new_value) override;

  void PerformMove(int var, int64_t old_value,
                   absl::Span<const int64_t> solution_with_new_value) override;

 private:
  Rectangle ComputeRectangle(int box_index,
                             absl::Span<const int64_t> solution) const;
  bool IsRectangleActive(int box_index,
                         absl::Span<const int64_t> solution) const;

  void RecomputeActiveBoxes() {
    active_boxes_.clear();
    active_boxes_.reserve(box_is_active_.size());
    for (int i = 0; i < box_is_active_.size(); ++i) {
      if (box_is_active_[i]) {
        active_boxes_.push_back(i);
      }
    }
  }

  const CpModelProto& cp_model_;
  CompactVectorVector<int> var_to_boxes_;
  std::vector<Rectangle> rectangles_;
  std::vector<bool> box_is_active_;
  std::vector<int> active_boxes_;
};

template <bool has_enforcement = true>
class CompiledNoOverlap2dWithTwoBoxes : public CompiledConstraint {
 public:
  struct Box {
    Box(const ConstraintProto& x, const ConstraintProto& y)
        : x_min(x.interval().start()),
          x_max(x.interval().end()),
          y_min(y.interval().start()),
          y_max(y.interval().end()) {}
    ViewOfAffineLinearExpressionProto x_min;
    ViewOfAffineLinearExpressionProto x_max;
    ViewOfAffineLinearExpressionProto y_min;
    ViewOfAffineLinearExpressionProto y_max;
  };

  CompiledNoOverlap2dWithTwoBoxes(absl::Span<const int> enforcement_literals,
                                  const ConstraintProto& x1,
                                  const ConstraintProto& y1,
                                  const ConstraintProto& x2,
                                  const ConstraintProto& y2)
      : box1_(x1, y1), box2_(x2, y2) {
    if (has_enforcement) {
      enforcements_.assign(enforcement_literals.begin(),
                           enforcement_literals.end());
      enforcements_.insert(enforcements_.end(),
                           x1.enforcement_literal().begin(),
                           x1.enforcement_literal().end());
      enforcements_.insert(enforcements_.end(),
                           y1.enforcement_literal().begin(),
                           y1.enforcement_literal().end());
      enforcements_.insert(enforcements_.end(),
                           x2.enforcement_literal().begin(),
                           x2.enforcement_literal().end());
      enforcements_.insert(enforcements_.end(),
                           y2.enforcement_literal().begin(),
                           y2.enforcement_literal().end());
      gtl::STLSortAndRemoveDuplicates(&enforcements_);
    }
  }

  ~CompiledNoOverlap2dWithTwoBoxes() final = default;

  std::string DebugString() const final {
    return absl::StrCat("CompiledNoOverlap2dWithTwoBoxes: (", box1_.x_min,
                        " - ", box1_.x_max, ")x(", box1_.y_min, " - ",
                        box1_.y_max, "), (", box2_.x_min, " - ", box2_.x_max,
                        ")x(", box2_.y_min, " - ", box2_.y_max, ")");
  }

  int64_t ComputeViolation(absl::Span<const int64_t> solution) final {
    // Optimization hack: If we create a ComputeViolationInternal() that we call
    // from here and in ViolationDelta(), then the latter is not inlined below
    // in ViolationDelta() where it matters a lot for performance.
    violation_ = 0;
    violation_ = ViolationDelta(0, 0, solution);
    return violation_;
  }

  // NOTE(user): this is the same implementation as the base one, but it
  // avoids one virtual call!
  int64_t ViolationDelta(
      int /*var*/, int64_t /*old_value*/,
      absl::Span<const int64_t> solution_with_new_value) final;

  std::vector<int> UsedVariables(const CpModelProto& model_proto) const final;

 private:
  std::vector<int> enforcements_;
  const Box box1_;
  const Box box2_;
};

// This can be used to encode reservoir or cumulative constraints for LS. We
// have a set of event times, and we use for overall violation the sum of
// overload over time.
//
// This version supports an incremental computation when just a few events
// change, which is roughly O(n) instead of O(n log n) which makes it
// significantly faster than recomputing and sorting the profile on each
// ViolationDelta().
class CompiledReservoirConstraint : public CompiledConstraint {
 public:
  CompiledReservoirConstraint(std::vector<int> enforcement_literals,
                              LinearExpressionProto capacity,
                              std::vector<std::optional<int>> is_active,
                              std::vector<LinearExpressionProto> times,
                              std::vector<LinearExpressionProto> demands,
                              TimeLimit* time_limit)
      : enforcement_literals_(std::move(enforcement_literals)),
        capacity_(std::move(capacity)),
        is_active_(std::move(is_active)),
        times_(std::move(times)),
        demands_(std::move(demands)),
        time_limit_(time_limit) {
    const int num_events = times_.size();
    time_values_.resize(num_events, 0);
    demand_values_.resize(num_events, 0);
    InitializeDenseIndexToEvents();
  }

  int64_t ComputeViolation(absl::Span<const int64_t> solution) final;

  void PerformMove(int /*var*/, int64_t /*old_value*/,
                   absl::Span<const int64_t> solution_with_new_value) final {
    // TODO(user): we could probably be more incremental here, but it is a bit
    // tricky to get right and not too important since the time is dominated by
    // evaluating moves, not taking them.
    ComputeViolation(solution_with_new_value);
  }

  int64_t ViolationDelta(
      int var, int64_t /*old_value*/,
      absl::Span<const int64_t> solution_with_new_value) final {
    return IncrementalViolation(var, solution_with_new_value) - violation_;
  }

  std::vector<int> UsedVariables(const CpModelProto& model_proto) const final;

  std::string DebugString() const final {
    return absl::StrCat("CompiledReservoirConstraint, capacity=", capacity_);
  }

 private:
  // This works in O(n log n).
  int64_t BuildProfileAndReturnViolation(absl::Span<const int64_t> solution);

  // This works in O(n) + O(d log d) where d is the number of modified events
  // compared to the base solution. In most situations it should be O(1).
  int64_t IncrementalViolation(int var, absl::Span<const int64_t> solution);

  // This is used to speed up IncrementalViolation().
  void InitializeDenseIndexToEvents();
  void AppendVariablesForEvent(int i, std::vector<int>* result) const;

  // The const data from the constructor.
  // Note that is_active_ might be empty if all events are mandatory.
  const std::vector<int> enforcement_literals_;
  const LinearExpressionProto capacity_;
  const std::vector<std::optional<int>> is_active_;
  const std::vector<LinearExpressionProto> times_;
  const std::vector<LinearExpressionProto> demands_;

  // Remap all UsedVariables() to a dense index in [0, num_used_vars).
  absl::flat_hash_map<int, int> var_to_dense_index_;
  CompactVectorVector<int, int> dense_index_to_events_;

  struct Event {
    int64_t time;
    int64_t demand;
    bool operator<(const Event& o) const { return time < o.time; }
  };
  std::vector<Event> profile_;
  std::vector<Event> profile_delta_;

  // This is filled by BuildProfileAndReturnViolation() and corresponds to the
  // value in the current solution.
  bool is_enforced_ = false;
  int64_t capacity_value_ = 0;
  std::vector<int64_t> time_values_;
  std::vector<int64_t> demand_values_;
  TimeLimit* time_limit_;
};

// This encodes a scalar product constraint:
//   min_value <= sum(x_i * y_i) <= max_value
// where x_i and y_i are each linear expressions.
class CompiledScalarProductConstraint : public CompiledConstraint {
 public:
  CompiledScalarProductConstraint(std::vector<int> enforcement_literals,
                                  std::vector<LinearExpressionProto> x,
                                  std::vector<LinearExpressionProto> y,
                                  int64_t min_value, int64_t max_value)
      : enforcement_literals_(std::move(enforcement_literals)),
        x_(std::move(x)),
        y_(std::move(y)),
        min_value_(min_value),
        max_value_(max_value) {
    value_products_.resize(x_.size(), 0);
    InitializeDenseIndexToPositions();
  }

  ~CompiledScalarProductConstraint() final = default;

  std::string DebugString() const final {
    return absl::StrCat("CompiledScalarProductConstraint, domain=[", min_value_,
                        ", ", max_value_, "]");
  }

  int64_t ComputeViolation(absl::Span<const int64_t> solution) final;

  void PerformMove(int /*var*/, int64_t /*old_value*/,
                   absl::Span<const int64_t> solution_with_new_value) final {
    ComputeViolation(solution_with_new_value);
  }

  int64_t ViolationDelta(
      int var, int64_t /*old_value*/,
      absl::Span<const int64_t> solution_with_new_value) final {
    return IncrementalViolation(var, solution_with_new_value) - violation_;
  }

  std::vector<int> UsedVariables(const CpModelProto& model_proto) const final;

 private:
  int64_t IncrementalViolation(int var, absl::Span<const int64_t> solution);
  void InitializeDenseIndexToPositions();
  void AppendVariablesForPosition(int p, std::vector<int>* result) const;

  const std::vector<int> enforcement_literals_;
  const std::vector<LinearExpressionProto> x_;
  const std::vector<LinearExpressionProto> y_;
  const int64_t min_value_;
  const int64_t max_value_;

  absl::flat_hash_map<int, int> var_to_dense_index_;
  CompactVectorVector<int, int> dense_index_to_positions_;

  int64_t current_sum_ = 0;
  std::vector<int64_t> value_products_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_VIOLATION_H_
