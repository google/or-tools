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

#ifndef ORTOOLS_SAT_IMPLIED_BOUNDS_H_
#define ORTOOLS_SAT_IMPLIED_BOUNDS_H_

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/bitset.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// For each IntegerVariable, the ImpliedBound class allows listing all such
// entries.
//
// This is meant to be used in the cut generation code when it makes sense: if
// we have BoolVar => X >= bound, we can always lower bound the variable X by
// (bound - X_lb) * BoolVar + X_lb, and that can lead to stronger cuts.
struct ImpliedBoundEntry {
  // PositiveVariable(literal_view) is an integer variable in [0, 1].
  // If VariableIsPositive(literal_view), when at 1, then the IntegerVariable
  // corresponding to this entry must be greater or equal to the given lower
  // bound.
  //
  // If !VariableIsPositive(literal_view) then it is when
  // PositiveVariable(literal_view) is zero that the lower bound is valid.
  IntegerVariable literal_view = kNoIntegerVariable;
  IntegerValue lower_bound = IntegerValue(0);

  // These constructors are needed for OR-Tools.
  ImpliedBoundEntry(IntegerVariable lit, IntegerValue lb)
      : literal_view(lit), lower_bound(lb) {}

  ImpliedBoundEntry() : literal_view(kNoIntegerVariable), lower_bound(0) {}
};

// Maintains all the implications of the form Literal => IntegerLiteral. We
// collect these implications at model loading, during probing and during
// search.
//
// TODO(user): Each time we have literal => integer_literal we should avoid
// storing the same integer_literal for all other_literal for which
// other_literal => literal. For this we need to interact with the
// BinaryImplicationGraph.
//
// TODO(user): This is a bit of a duplicate with the Literal <=> IntegerLiteral
// stored in the IntegerEncoder class. However we only need one side here.
//
// TODO(user): Do like in the DomainDeductions class and allow processing
// clauses (or store them) to perform more level zero deductions. Note that this
// is again a slight duplicate with what we do there (except that we work at the
// Domain level in that presolve class).
//
// TODO(user): Add an implied bound cut generator to add these simple
// constraints to the LP when needed.
class ImpliedBounds {
 public:
  explicit ImpliedBounds(Model* model)
      : parameters_(*model->GetOrCreate<SatParameters>()),
        time_limit_(model->GetOrCreate<TimeLimit>()),
        sat_solver_(model->GetOrCreate<SatSolver>()),
        integer_trail_(model->GetOrCreate<IntegerTrail>()),
        integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
        shared_stats_(model->GetOrCreate<SharedStatistics>()) {}
  ~ImpliedBounds();

  // Adds literal => integer_literal to the repository.
  //
  // Note that it checks right away if there is another bound on the same
  // variable involving literal.Negated(), in which case we can improve the
  // level zero lower bound of the variable.
  bool Add(Literal literal, IntegerLiteral integer_literal);

  // Adds literal => var == value.
  void AddLiteralImpliesVarEqValue(Literal literal, IntegerVariable var,
                                   IntegerValue value);

  // Releases all stored `literal => var == value` entries and ignores future
  // ones. Called once element encoding extraction is finished (or skipped when
  // the model has no candidate constraints).
  void ClearAndDisableImpliedValues();

  // Returns whether `literal => var == value` entries are still being
  // collected for element encoding extraction.
  bool IsCollectingImpliedValues() const { return collect_implied_values_; }

  // Releases all stored implied bounds and ignores future Add() and
  // ProcessIntegerTrail() calls.
  void ClearAndDisable();

  // This must be called after first_decision has been enqueued and propagated.
  // It will inspect the trail and add all new implied bounds.
  //
  // Preconditions: The decision level must be one (CHECKed). And the decision
  // must be equal to first decision (we currently do not CHECK that).
  bool ProcessIntegerTrail(Literal first_decision);

  // Returns all the implied bounds stored for the given variable.
  // Note that only literals with an IntegerView are considered here.
  const std::vector<ImpliedBoundEntry>& GetImpliedBounds(IntegerVariable var);

  // Returns all the variables for which GetImpliedBounds(var) is not empty. Or
  // at least that were not empty at some point, because we lazily remove bounds
  // that become trivial as the search progresses.
  const std::vector<IntegerVariable>& VariablesWithImpliedBounds() const {
    return has_implied_bounds_.PositionsSetAtLeastOnce();
  }

  bool HasImpliedBounds(IntegerVariable var) const {
    return var >= 0 && var < has_implied_bounds_.size() &&
           has_implied_bounds_[var];
  }

  // Returns all the implied values stored for a given literal.
  const absl::flat_hash_map<IntegerVariable, IntegerValue>& GetImpliedValues(
      Literal literal) const {
    const auto it = literal_to_var_to_value_.find(literal.Index());
    return it != literal_to_var_to_value_.end() ? it->second
                                                : empty_var_to_value_;
  }

  // Returns [lb, ub] for a given variable implied by a literal.
  // Returns [kMinIntegerValue, kMaxIntegerValue] if no such bounds exist.
  std::pair<IntegerValue, IntegerValue> GetImpliedBounds(
      Literal literal, IntegerVariable var) const {
    std::pair<IntegerValue, IntegerValue> result = {kMinIntegerValue,
                                                    kMaxIntegerValue};
    const auto it = bounds_.find({literal.Index(), var});
    if (it != bounds_.end()) {
      result.first = it->second;
    }
    const auto it2 = bounds_.find({literal.Index(), NegationOf(var)});
    if (it2 != bounds_.end()) {
      result.second = -it2->second;
    }
    return result;
  }

  const absl::flat_hash_map<std::pair<LiteralIndex, IntegerVariable>,
                            IntegerValue>&
  GetModelImpliedBounds() const {
    return bounds_;
  }

  // Adds to the integer trail all the new level-zero deductions made here.
  // This can only be called at decision level zero. Returns false iff the model
  // is infeasible.
  bool EnqueueNewDeductions();

 private:
  const SatParameters& parameters_;
  TimeLimit* time_limit_;
  SatSolver* sat_solver_;
  IntegerTrail* integer_trail_;
  IntegerEncoder* integer_encoder_;
  SharedStatistics* shared_stats_;

  // TODO(user): Remove the need for this.
  std::vector<IntegerLiteral> tmp_integer_literals_;

  // For each (Literal, IntegerVariable) the best lower bound implied by this
  // literal. Note that there is no need to store any entries that do not
  // improve on the level zero lower bound.
  //
  // TODO(user): we could lazily remove old entries to save a bit of space if
  // many deductions were made at level zero.
  absl::flat_hash_map<std::pair<LiteralIndex, IntegerVariable>, IntegerValue>
      bounds_;

  // NOTE(user): This is currently only used during cut generation, so only the
  // literals with an IntegerView that can be used in the LP relaxation need to
  // be kept here.
  //
  // TODO(user): Use inlined vectors. Even better, we actually only process
  // all variables at once, so no need to organize it by IntegerVariable even
  // if that might be more friendly cache-wise.
  std::vector<ImpliedBoundEntry> empty_implied_bounds_;
  util_intops::StrongVector<IntegerVariable, std::vector<ImpliedBoundEntry>>
      var_to_bounds_;
  util_intops::StrongVector<IntegerVariable, IntegerValue>
      var_to_last_cleaned_lb_;
  SparseBitset<IntegerVariable> has_implied_bounds_;

  // Stores implied values per variable.
  bool disabled_ = false;
  bool collect_implied_values_ = true;
  absl::flat_hash_map<LiteralIndex,
                      absl::flat_hash_map<IntegerVariable, IntegerValue>>
      literal_to_var_to_value_;
  const absl::flat_hash_map<IntegerVariable, IntegerValue> empty_var_to_value_;

  // Stats.
  int64_t num_deductions_ = 0;
  int64_t num_enqueued_in_var_to_bounds_ = 0;
  int64_t num_promoted_to_equivalence_ = 0;
  int max_changed_domain_complexity_ = 0;
};

class ElementEncodings {
 public:
  ElementEncodings() = default;

  // Register the fact that var = sum literal * value with sum literal == 1.
  // Note that we call this an "element" encoding because a value can appear
  // more than once.
  // The key must be unique for a given exactly_one constraint (implicit or
  // explicit).
  // Note that we can exploit the fact in the element_encoding, that one or more
  // encodings of different variables come from the same exactly_one, and are
  // thus "parallel". This can happen for duration/demands on cumulative for
  // instance.
  void Add(IntegerVariable var, const std::vector<ValueLiteralPair>& encoding,
           int key);

  // Returns an empty map if there is no such encoding.
  const absl::btree_map<int, std::vector<ValueLiteralPair>>& Get(
      IntegerVariable var);

  // Get an unsorted set of variables appearing in element encodings.
  const std::vector<IntegerVariable>& GetElementEncodedVariables() const;

 private:
  absl::btree_map<IntegerVariable,
                  absl::btree_map<int, std::vector<ValueLiteralPair>>>
      var_to_index_to_element_encodings_;
  const absl::btree_map<int, std::vector<ValueLiteralPair>>
      empty_element_encoding_;
  std::vector<IntegerVariable> element_encoded_variables_;
};

// Helper class to express a product as a linear constraint.
class ProductDecomposer {
 public:
  explicit ProductDecomposer(Model* model)
      : integer_trail_(model->GetOrCreate<IntegerTrail>()),
        element_encodings_(model->GetOrCreate<ElementEncodings>()),
        integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
        implications_(model->GetOrCreate<BinaryImplicationGraph>()) {}

  // Tries to decompose a product left * right into a list of constant
  // alternatives left_value * right_value controlled by literals in an exactly
  // one relationship. We construct this by using literals from the full
  // encoding or element encodings of the variables of the two affine
  // expressions. If it fails, it returns an empty vector.
  std::vector<LiteralValueValue> TryToDecompose(const AffineExpression& left,
                                                const AffineExpression& right);

  // Looks at value encodings and detects if the product of two variables can be
  // linearized.
  //
  // On true, the builder will be cleared to contain the linearization. On
  // false, it might be in an undefined state.
  //
  // In the returned encoding, note that all the literals will be unique and in
  // exactly one relation, and that the values can be duplicated. This is what
  // we call an "element" encoding. The expressions will also be canonical.
  bool TryToLinearize(const AffineExpression& left,
                      const AffineExpression& right,
                      LinearConstraintBuilder* builder);

 private:
  IntegerTrail* integer_trail_;
  ElementEncodings* element_encodings_;
  IntegerEncoder* integer_encoder_;
  BinaryImplicationGraph* implications_;
};

// Class used to detect and hold all the information about a variable being the
// product of two others. This class is meant to be used by LP relaxation and
// cuts.
class ProductDetector {
 public:
  explicit ProductDetector(Model* model);
  ~ProductDetector();

  // Internally, a Boolean product is encoded in a linear fashion:
  // p = a * b becomes:
  // 1/ a and b => p, i.e.  a clause (not(a), not(b), p).
  // 2/ p => a and p => b, which is a clause (not(p), a) and (not(p), b).
  //
  // In particular if we have a+b+c==1 then we have a=b*c, b=a*c, and c=a*b !!
  //
  // For the detection to work, we must load all ternary clauses first, then the
  // implications.
  void ProcessTernaryClause(absl::Span<const Literal> ternary_clause);
  void ProcessTernaryExactlyOne(absl::Span<const Literal> ternary_exo);
  void ProcessBinaryClause(absl::Span<const Literal> binary_clause);

  // Utility function to process a bunch of implications all at once.
  void ProcessImplicationGraph(BinaryImplicationGraph* graph);
  void ProcessTrailAtLevelOne();

  // We also detect product of Boolean with IntegerVariable.
  // After presolve, a product P = l * X should be encoded with:
  //      l => P = X
  // not(l) => P = 0
  //
  // TODO(user): Generalize to a * X + b = l * (Y + c) since these are also
  // easy to linearize if we see l * Y.
  void ProcessConditionalEquality(Literal l, IntegerVariable x,
                                  IntegerVariable y);
  void ProcessConditionalZero(Literal l, IntegerVariable p);

  // Query function mainly used for testing.
  LiteralIndex GetProduct(Literal a, Literal b) const;
  IntegerVariable GetProduct(Literal a, IntegerVariable b) const;

  // Query Functions. LinearizeProduct() should only be called if
  // ProductIsLinearizable() is true.
  bool ProductIsLinearizable(IntegerVariable a, IntegerVariable b) const;

  // TODO(user): Implement!
  LinearExpression LinearizeProduct(IntegerVariable a, IntegerVariable b);

  // Returns an expression that is always lower or equal to the product a * b.
  // This uses the exact LinearizeProduct() if ProductIsLinearizable() otherwise
  // it uses the simple McCormick lower bound.
  //
  // TODO(user): Implement!
  LinearExpression ProductLowerBound(IntegerVariable a, IntegerVariable b);

  // Experimental. Find violated inequalities of the form l1 * l2 <= l3.
  // And set-up data structure to query this efficiently.
  void InitializeBooleanRLTCuts(
      absl::Span<const IntegerVariable> lp_vars,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values);

  // Returns true if there are some candidates.
  bool HasSomeCandidates() const { return !dense_index_to_var_.empty(); }

  // BoolRLTCandidates(var) contains the list of factor for which we have
  // a violated upper bound on lit(var) * lit(factor).
  absl::Span<const IntegerVariable> BoolRLTCandidates(IntegerVariable var) {
    if (var >= var_to_dense_index_.size()) return {};
    const int index = var_to_dense_index_[var];
    if (index == -1) return {};
    return dense_to_rlt_candidate_[index];
  }

  // Returns if there exists an integer variable u such that lit(a) * lit(b) <=
  // lit(u). All integer variables must be boolean, a positive variable means
  // positive literal, and a negative variable means negative literal. Returns
  // kNoIntegerVariable if there are none.
  IntegerVariable LiteralProductUpperBound(IntegerVariable a,
                                           IntegerVariable b) const {
    if (b < a) std::swap(a, b);
    const auto it = bool_rlt_ubs_.find({a, b});
    if (it == bool_rlt_ubs_.end()) return kNoIntegerVariable;
    return it->second;
  }

  // This one is "slow", so we have a work limit in place since the last
  // InitializeBooleanRLTCuts(), and once reached, we just always return
  // kNoIntegerVariable.
  //
  // TODO(user): Improve the heuristic, maybe cache identical (a, b) calls.
  // Note that we already cache some data for consecutive calls with the same a.
  IntegerVariable LiteralProductLowerBound(IntegerVariable a,
                                           IntegerVariable b);

 private:
  std::array<LiteralIndex, 2> GetKey(LiteralIndex a, LiteralIndex b) const;
  void ProcessNewProduct(LiteralIndex p, LiteralIndex a, LiteralIndex b);
  void ProcessNewProduct(IntegerVariable p, Literal l, IntegerVariable x);
  void ProcessTernaryClauseForRLT(absl::Span<const Literal> clause);

  // Returns kNoIntegerVariable if this literal has no view. Otherwise return an
  // IntegerVariable where a negated IntegerVariable is interpreted as (1 -
  // IntegerVariable).
  //
  // TODO(user): Clean this up, it is quite messy.
  IntegerVariable LiteralView(Literal literal) const;

  // Process a relation lit(var1) * lit(var2) <= lit(bound_var).
  void UpdateRLTMaps(
      const util_intops::StrongVector<IntegerVariable, double>& lp_values,
      IntegerVariable var1, double lp1, IntegerVariable var2, double lp2,
      IntegerVariable bound_var, double bound_lp);

  // Fixed at creation time.
  const bool enabled_;
  const bool rlt_enabled_;
  TimeLimit* time_limit_;
  SatSolver* sat_solver_;
  Trail* trail_;
  IntegerTrail* integer_trail_;
  BinaryImplicationGraph* implications_;
  IntegerEncoder* integer_encoder_;
  ModelLpValues& lp_values_;
  SharedStatistics* shared_stats_;

  // No need to process implication a => b if a was never seen.
  util_intops::StrongVector<LiteralIndex, bool> seen_;

  // For each clause of size 3 (l0, l1, l2) and a permutation of index (i, j, k)
  // we set bitset[i] to true if lj => not(lk) and lk => not(lj).
  //
  // The key is sorted.
  absl::flat_hash_map<std::array<LiteralIndex, 3>, std::bitset<3>> detector_;

  // For each (l0, l1) we list all the l2 such that (l0, l1, l2) is a 3 clause.
  absl::flat_hash_map<std::array<LiteralIndex, 2>, std::vector<LiteralIndex>>
      candidates_;

  // Products (a, b) -> p such that p == a * b. The key is sorted.
  absl::flat_hash_map<std::array<LiteralIndex, 2>, LiteralIndex> products_;

  // Same keys as in products_ but canonicalized so we capture all 4 products
  // a * b, (1 - a) * b, a * (1 - b) and (1 - a) * (1 - b) with one query.
  absl::flat_hash_set<std::array<LiteralIndex, 2>> has_product_;

  // For bool * int detection. Note that we only use positive IntegerVariable
  // in the key part.
  absl::flat_hash_set<std::pair<LiteralIndex, IntegerVariable>>
      conditional_zeros_;
  absl::flat_hash_map<std::pair<LiteralIndex, IntegerVariable>,
                      std::vector<IntegerVariable>>
      conditional_equalities_;

  // Stores l * X = P.
  absl::flat_hash_map<std::pair<LiteralIndex, IntegerVariable>, IntegerVariable>
      int_products_;

  // Cache of var => implies_cache_[var];
  IntegerVariable var_last_used_for_caching_ = kNoIntegerVariable;
  util_intops::StrongVector<IntegerVariable, IntegerVariable> implies_cache_;

  // For BoolRLTCandidates().
  util_intops::StrongVector<IntegerVariable, int> var_to_dense_index_;
  std::vector<IntegerVariable> dense_index_to_var_;
  CompactVectorVectorBuilder<int, IntegerVariable>
      dense_to_rlt_candidate_builder_;
  CompactVectorVector<int, IntegerVariable> dense_to_rlt_candidate_;

  // For LiteralProductUpperBound().
  absl::flat_hash_map<std::pair<IntegerVariable, IntegerVariable>,
                      IntegerVariable>
      bool_rlt_ubs_;

  // Stores ternary clauses which have an IntegerVariable view.
  // We only consider BooleanVariable == IntegerVariable, and store not(literal)
  // as NegatedVariable(). This is a flat vector of size a multiple of 3.
  std::vector<IntegerVariable> ternary_clauses_with_view_;

  std::vector<IntegerVariable> vars_in_lp_;
  Bitset64<IntegerVariable> is_in_lp_vars_;

  int64_t work_spend_scanning_implications_ = 0;

  // Stats.
  int64_t num_products_ = 0;
  int64_t num_int_products_ = 0;
  int64_t num_trail_updates_ = 0;
  int64_t num_processed_binary_ = 0;
  int64_t num_processed_ternary_ = 0;
  int64_t num_processed_exo_ = 0;
  int64_t num_conditional_zeros_ = 0;
  int64_t num_conditional_equalities_ = 0;
  int64_t num_product_lbs_ = 0;
  int64_t total_product_lbs_work_ = 0;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_IMPLIED_BOUNDS_H_
