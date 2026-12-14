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

#ifndef ORTOOLS_SAT_CUTS_H_
#define ORTOOLS_SAT_CUTS_H_

#include <stdint.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <limits>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/functional/any_invocable.h"
#include "absl/numeric/int128.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/bitset.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// A "cut" generator on a set of IntegerVariables.
//
// The generate_cuts() function can get the current LP solution with
// manager->LpValues(). Note that a CutGenerator should:
// - Only look at the lp_values positions that correspond to its 'vars' or
//   their negation.
// - Only add cuts in terms of the same variables or their negation.
struct CutGenerator {
  bool only_run_at_level_zero = false;
  std::vector<IntegerVariable> vars;
  absl::AnyInvocable<bool(LinearConstraintManager* manager)> generate_cuts;
};

// To simplify cut generation code, we use a more complex data structure than
// just a LinearConstraint to represent a cut with shifted/complemented
// variables and implied bound substitution.
struct CutTerm {
  bool IsBoolean() const { return bound_diff == 1; }
  bool IsSimple() const { return expr_coeffs[1] == 0; }
  bool HasRelevantLpValue() const { return lp_value > 1e-2; }
  bool IsFractional() const {
    return std::abs(lp_value - std::round(lp_value)) > 1e-4;
  }
  double LpDistToMaxValue() const {
    return static_cast<double>(bound_diff.value()) - lp_value;
  }

  std::string DebugString() const;

  // Do the substitution X -> (1 - X') and update the rhs.
  //
  // Our precondition on the sum of variable domains fitting an int64_t should
  // ensure that this can never overflow.
  void Complement(absl::int128* rhs);

  // This assumes bound_diff == 1. It replaces the inner expression by either
  // var or 1 - var depending on the positiveness of var.
  void ReplaceExpressionByLiteral(IntegerVariable var);

  // If the term corresponds to literal_view or (1 - literal_view), return the
  // integer variable representation of that literal. Returns kNoIntegerVariable
  // if this is not the case.
  IntegerVariable GetUnderlyingLiteralOrNone() const;

  // Each term is of the form coeff * X where X is a variable with given
  // lp_value and with a domain in [0, bound_diff]. Note X is always >= 0.
  double lp_value = 0.0;
  IntegerValue coeff = IntegerValue(0);
  IntegerValue bound_diff = IntegerValue(0);

  // X = the given LinearExpression.
  // We only support size 1 or 2 here which allows inlining the memory.
  // When a coefficient is zero, we don't care about the variable.
  //
  // TODO(user): We might want to store that elsewhere, as sorting CutTerm is a
  // bit slow and we don't need to look at that in most places. Same for the
  // cached_implied_lb/ub below.
  IntegerValue expr_offset = IntegerValue(0);
  std::array<IntegerVariable, 2> expr_vars;
  std::array<IntegerValue, 2> expr_coeffs;

  // Refer to cached_data_ in ImpliedBoundsProcessor.
  int cached_implied_lb = -1;
  int cached_implied_ub = -1;
};

// Our cuts are always of the form linear_expression <= rhs.
//
// Value of CutData::first_slack when the cut contains no LP slack variable.
const IntegerVariable kNoSlackVariable(
    std::numeric_limits<IntegerVariable::ValueType>::max());
struct CutData {
  // We need level zero bounds and LP relaxation values to fill a CutData.
  // Returns false if we encounter any integer overflow.
  bool FillFromLinearConstraint(
      const LinearConstraint& base_ct,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values,
      IntegerTrail* integer_trail);

  bool FillFromParallelVectors(IntegerValue ub,
                               absl::Span<const IntegerVariable> vars,
                               absl::Span<const IntegerValue> coeffs,
                               absl::Span<const double> lp_values,
                               absl::Span<const IntegerValue> lower_bounds,
                               absl::Span<const IntegerValue> upper_bounds);

  bool AppendOneTerm(IntegerVariable var, IntegerValue coeff, double lp_value,
                     IntegerValue lb, IntegerValue ub);

  // These functions transform the cut by complementation.
  bool AllCoefficientsArePositive() const;
  void ComplementForPositiveCoefficients();
  void ComplementForSmallerLpValues();
  void RemoveZeroTerms();

  // Computes and returns the cut violation.
  double ComputeViolation() const;
  double ComputeEfficacy() const;

  // This sorts terms by decreasing lp values and fills both
  // num_relevant_entries and max_magnitude.
  void SortRelevantEntries();

  // Terms whose variable is >= first_slack are LP row slacks that will be
  // substituted by their row when the cut is converted back to a linear
  // constraint. Returns the largest absolute coefficient that `term` can put
  // on a structural variable after this substitution, i.e. |expr_coeff| times
  // the infinity norm of the row for a slack and just |expr_coeff| otherwise.
  IntegerValue SubstitutedInfinityNorm(const CutTerm& term) const;

  std::string DebugString() const;

  // Note that we use a 128-bit rhs so we can freely complement variables
  // without running into overflow.
  absl::int128 rhs;
  std::vector<CutTerm> terms;

  // Only filled after SortRelevantEntries().
  IntegerValue max_magnitude;
  int num_relevant_entries;

  // See SubstitutedInfinityNorm(). slack_infinity_norms[(var - first_slack) /
  // 2] is the infinity norm of the LP row of the slack variable `var`. By
  // default there are no slacks.
  IntegerVariable first_slack = kNoSlackVariable;
  absl::InlinedVector<IntegerValue, 8> slack_infinity_norms;
};

// Stores temporaries used to build or manipulate a CutData.
class CutDataBuilder {
 public:
  // Returns false if we encounter an integer overflow.
  bool ConvertToLinearConstraint(const CutData& cut, LinearConstraint* output);

  // These functions allow merging entries corresponding to the same variable
  // and complementation. That is, (X - lb) and (ub - X) are NOT merged and kept
  // as separate terms. Note that we currently only merge Booleans since this
  // is the only case we need.
  //
  // Return num_merges.
  int AddOrMergeBooleanTerms(absl::Span<CutTerm> terms, CutData* cut);

 private:
  bool MergeIfPossible(CutTerm& to_add, CutTerm& target);

  absl::flat_hash_map<IntegerVariable, int> bool_index_;
  absl::flat_hash_map<IntegerVariable, int> secondary_bool_index_;
  absl::btree_map<IntegerVariable, IntegerValue> tmp_map_;
};

// Given an upper-bounded linear relation (sum terms <= ub), this algorithm
// inspects the integer variables appearing in the sum and tries to replace each
// of them by a tight lower bound (>= coeff * binary + lb) using the implied
// bound repository. By tight, we mean that it will take the same value under
// the current LP solution.
//
// We use a class to reuse memory of the tmp terms.
class ImpliedBoundsProcessor {
 public:
  explicit ImpliedBoundsProcessor(Model* model)
      : integer_trail_(model->GetOrCreate<IntegerTrail>()),
        implied_bounds_(model->GetOrCreate<ImpliedBounds>()),
        integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
        implications_(model->GetOrCreate<BinaryImplicationGraph>()),
        trail_(model->GetOrCreate<Trail>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {}

  // Convenience constructor for tests with a fixed set of LP variables.
  ImpliedBoundsProcessor(absl::Span<const IntegerVariable> lp_vars,
                         IntegerTrail* integer_trail,
                         ImpliedBounds* implied_bounds)
      : default_lp_vars_(lp_vars.begin(), lp_vars.end()),
        integer_trail_(integer_trail),
        implied_bounds_(implied_bounds) {}

  // Recomputes the implied-bound cache for the LP variables in `lp_vars` and
  // separates any implied-bound equations violated by `lp_values` into the IB
  // cut pool.
  //
  // Important: This must be called before processing any constraints with a
  // different LP component, `lp_values`, or level-zero bounds.
  void RecomputeCacheAndSeparateSomeImpliedBoundCuts(
      absl::Span<const IntegerVariable> lp_vars,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values);

  void RecomputeCacheAndSeparateSomeImpliedBoundCuts(
      const util_intops::StrongVector<IntegerVariable, double>& lp_values) {
    RecomputeCacheAndSeparateSomeImpliedBoundCuts(default_lp_vars_, lp_values);
  }

  // This assumes the term is simple: expr[0] = var - LB / UB - var. We use an
  // implied lower bound on this expr, independently of the term.coeff sign.
  //
  // If possible, returns true and expresses X = bool_term + slack_term.
  // If coeff of X is positive, then all coeffs will be positive here.
  bool DecomposeWithImpliedLowerBound(const CutTerm& term, CutTerm& bool_term,
                                      CutTerm& slack_term);

  // This assumes the term is simple: expr[0] = var - LB / UB - var. We use
  // an implied upper bound on this expr, independently of term.coeff sign.
  //
  // If possible, returns true and expresses X = bool_term + slack_term.
  // If coeff of X is positive, then bool_term will have a positive coeff but
  // slack_term will have a negative one.
  bool DecomposeWithImpliedUpperBound(const CutTerm& term, CutTerm& bool_term,
                                      CutTerm& slack_term);

  // We are about to apply the super-additive function f() to the CutData. Use
  // implied bound information to eventually substitute and make the cut
  // stronger. Returns the number of {lb_ib, ub_ib, merges} applied.
  //
  // This should lead to stronger cuts even if the norms might be worse.
  std::tuple<int, int, int> PostprocessWithImpliedBound(
      const std::function<IntegerValue(IntegerValue)>& f, CutData* cut,
      IntegerValue max_safe_coeff =
          IntegerValue(std::numeric_limits<int64_t>::max()));

  // Precomputes quantities used by all cut generation.
  // This allows doing that once rather than 6 times.
  // Return false if there are no exploitable implied bounds.
  bool CacheDataForCut(IntegerVariable first_slack, CutData* cut);

  // Returns an upper bound on the integer value X can reach when any fractional
  // implied-bound Boolean active in the LP is rounded up to its bound while
  // keeping its non-negative implied-bound slack fixed.
  IntegerValue ImpliedRoundedUpValue(const CutTerm& term) const;

  bool TryToExpandWithLowerImpliedbound(bool complement, CutTerm* term,
                                        absl::int128* rhs,
                                        std::vector<CutTerm>* new_bool_terms);

  bool TryToExpandWithImpliedBound(bool try_tight_upper_ib, bool complement,
                                   CutTerm* term, absl::int128* rhs,
                                   std::vector<CutTerm>* new_bool_terms);

  // This can be used to share the hash-map memory.
  CutDataBuilder* MutableCutBuilder() { return &cut_builder_; }

  // This can be used as a temporary storage for
  // TryToExpandWithLowerImpliedbound().
  std::vector<CutTerm>* ClearedMutableTempTerms() {
    tmp_terms_.clear();
    return &tmp_terms_;
  }

  // Once RecomputeCacheAndSeparateSomeImpliedBoundCuts() has been called,
  // we can get the best implied bound for each variable.
  //
  // Note that because the variable level zero lower bound might change since
  // the time this was cached, we just store the implied bound here.
  struct BestImpliedBoundInfo {
    double var_lp_value = 0.0;
    double bool_lp_value = 0.0;
    IntegerValue implied_bound;

    // When VariableIsPositive(bool_var) then it is when this is one that the
    // bound is implied. Otherwise it is when this is zero.
    IntegerVariable bool_var = kNoIntegerVariable;

    double SlackLpValue(IntegerValue lb) const {
      const double bool_term =
          static_cast<double>((implied_bound - lb).value()) * bool_lp_value;
      return var_lp_value - static_cast<double>(lb.value()) - bool_term;
    }

    std::string DebugString() const {
      return absl::StrCat("var - lb == (", implied_bound.value(),
                          " - lb) * bool(", bool_lp_value, ") + slack.");
    }
  };
  BestImpliedBoundInfo GetCachedImpliedBoundInfo(IntegerVariable var) const;

  // As we compute the best implied bounds for each variable, we add violated
  // single-literal ("IB") and AMO-combined ("IB_AMO") implied-bound cuts into
  // separate pools so they do not compete for Top-N slots.
  TopNCuts& IbCutPool() { return ib_cut_pool_; }
  TopNCuts& AmoIbCutPool() { return amo_ib_cut_pool_; }

 private:
  struct ActiveIbEntry {
    Literal literal = Literal(kNoLiteralIndex);
    IntegerVariable literal_view = kNoIntegerVariable;
    IntegerValue diff = IntegerValue(0);
    double bool_lp = 0.0;
  };

  bool HasLpVariable(IntegerVariable var) const {
    return var >= 0 && var < lp_vars_.size() && lp_vars_[var];
  }

  // Must only be called on an unfixed [0, 1] literal view at level zero.
  LiteralIndex GetLiteralIndexForView(IntegerVariable literal_view);

  // Separates AMO-combined implied-bound cuts ("IB_AMO") for `var` at decision
  // level zero using the active entries in `tmp_active_entries_`.
  //
  // Given level-zero bound `var >= lb` and implied lower bounds
  // `l_i => var >= lb + diff_i` (diff_i > 0) for literals {l_1, ..., l_k}
  // belonging to a stored At-Most-One constraint (sum_i l_i <= 1):
  //   - If all l_i == 0, then var >= lb.
  //   - If l_j == 1 (all other l_i == 0), then var >= lb + diff_j.
  // Hence the combined inequality
  //   var >= lb + sum_{i=1..k} diff_i * l_i   (sum_i diff_i * l_i - var <= -lb)
  // is valid for all integer solutions and strictly dominates each individual
  // implied-bound cut `var >= lb + diff_i * l_i` whenever multiple l_i are
  // positive in the LP. Passing `var = NegationOf(x)` covers implied upper
  // bounds on `x` identically.
  //
  // We only emit a cut when the AMO itself is respected by the current LP
  // solution (`sum_i lp(l_i) <= 1 + tol`), so that LP violations of the AMO
  // itself are left to clique/AMO cuts rather than turned into weak IB_AMO
  // cuts.
  void SeparateAmoImpliedBoundCuts(
      IntegerVariable var, IntegerValue lb,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values);

  BestImpliedBoundInfo ComputeBestImpliedBound(
      IntegerVariable var,
      const util_intops::StrongVector<IntegerVariable, double>& lp_values);

  std::vector<IntegerVariable> default_lp_vars_;
  SparseBitset<IntegerVariable> lp_vars_;
  util_intops::StrongVector<IntegerVariable, BestImpliedBoundInfo> cache_;
  SparseBitset<IntegerVariable> is_cached_;

  // Temporary data used by CacheDataForCut().
  std::vector<CutTerm> tmp_terms_;
  CutDataBuilder cut_builder_;
  std::vector<BestImpliedBoundInfo> cached_data_;

  TopNCuts ib_cut_pool_ = TopNCuts(50);
  TopNCuts amo_ib_cut_pool_ = TopNCuts(50);

  // Cached PositiveOnlyIndex -> LiteralIndex mapping and reusable scratch
  // buffers for SeparateAmoImpliedBoundCuts().
  util_intops::StrongVector<PositiveOnlyIndex, LiteralIndex>
      var_to_literal_index_;
  std::vector<ActiveIbEntry> tmp_active_entries_;
  std::vector<std::pair<int, int>> tmp_amo_entries_;
  std::vector<std::pair<IntegerVariable, IntegerValue>> tmp_cut_terms_;
  int64_t amo_ib_work_in_call_ = 0;

  // Data from the constructor.
  IntegerTrail* integer_trail_;
  ImpliedBounds* implied_bounds_;
  IntegerEncoder* integer_encoder_ = nullptr;
  BinaryImplicationGraph* implications_ = nullptr;
  Trail* trail_ = nullptr;
  TimeLimit* time_limit_ = nullptr;
};

// Visible for testing. Returns a function f on integers such that:
// - f is non-decreasing.
// - f is super-additive: f(a) + f(b) <= f(a + b)
// - 1 <= f(divisor) <= max_scaling
// - For all x, f(x * divisor) = x * f(divisor)
// - For all x, f(x * divisor + remainder) = x * f(divisor)
//
// Preconditions:
// - 0 <= remainder < divisor.
// - 1 <= max_scaling.
//
// This is used in IntegerRoundingCut() and is responsible for "strengthening"
// the cut. Just taking f(x) = x / divisor results in the non-strengthened cut
// and using any function that strictly dominates this one is better.
//
// Algorithm:
// - We first scale by a factor t so that rhs_remainder >= divisor / 2.
// - Then, if max_scaling == 2, we use the function described
//   in "Strengthening Chvatal-Gomory cuts and Gomory fractional cuts", Adam N.
//   Letchford, Andrea Lodi.
// - Otherwise, we use a generalization of this which is a discretized version
//   of the classical MIR rounding function that only takes the values of the
//   form "an_integer / max_scaling". As max_scaling goes to infinity, this
//   converges to the real-valued MIR function.
//
// Note that for each value of max_scaling we will get a different function.
// And that there is no dominance relation between any of these functions. So
// it could be nice to try to generate a cut using different values of
// max_scaling.
IntegerValue GetFactorT(IntegerValue rhs_remainder, IntegerValue divisor);
std::function<IntegerValue(IntegerValue)> GetSuperAdditiveRoundingFunction(
    IntegerValue rhs_remainder, IntegerValue divisor, IntegerValue t,
    IntegerValue max_scaling);

// If we have an equation sum ci.Xi >= rhs with everything positive, and all
// ci are >= min_magnitude then any ci >= rhs can be set to rhs. Also if
// some ci are in [rhs - min, rhs) then they can be strengthened to rhs - min.
//
// If we apply this to the negated equation (sum -ci.Xi + sum cj.Xj <= -rhs)
// with potentially positive terms, this reduces to applying a super-additive
// function:
//
// Plot looks like:
//            x=-rhs   x=0
//              |       |
// y=0 :        |       ---------------------------------
//              |    ---
//              |   /
//              |---
// y=-rhs -------
//
// TODO(user): Extend it for ci >= max_magnitude, we can probably "lift" such
// coefficient.
std::function<IntegerValue(IntegerValue)> GetSuperAdditiveStrengtheningFunction(
    IntegerValue positive_rhs, IntegerValue min_magnitude);

// Similar to above but with scaling of the linear part to just have at most
// scaling values.
std::function<IntegerValue(IntegerValue)>
GetSuperAdditiveStrengtheningMirFunction(IntegerValue positive_rhs,
                                         IntegerValue scaling);

// Given a super-additive non-decreasing function f(), we periodically extend
// its restriction from [-period, 0] to Z. Such extension is not always
// super-additive and it is up to the caller to know when this is true or not.
inline std::function<IntegerValue(IntegerValue)> ExtendNegativeFunction(
    std::function<IntegerValue(IntegerValue)> base_f, IntegerValue period) {
  const IntegerValue m = -base_f(-period);
  return [m, period, base_f](IntegerValue v) {
    const IntegerValue q = FloorRatio(v, period);
    const IntegerValue r = PositiveRemainder(v, period);
    const IntegerValue b = base_f(r - period);
    return q >= 0 ? q * m + (m + b) : (q + 1) * m + b;
  };
}

struct CutPostprocessingStats {
  int64_t num_lb_ibs = 0;
  int64_t num_ub_ibs = 0;
  int64_t num_merges = 0;
  int64_t num_lifts = 0;
  int64_t num_gubs = 0;
  int64_t num_bumps = 0;

  void Add(const CutPostprocessingStats& other) {
    num_lb_ibs += other.num_lb_ibs;
    num_ub_ibs += other.num_ub_ibs;
    num_merges += other.num_merges;
    num_lifts += other.num_lifts;
    num_gubs += other.num_gubs;
    num_bumps += other.num_bumps;
  }

  void AppendToStats(
      absl::string_view prefix,
      std::vector<std::pair<std::string, int64_t>>* stats) const {
    stats->push_back({absl::StrCat(prefix, "num_implied_lb"), num_lb_ibs});
    stats->push_back({absl::StrCat(prefix, "num_implied_ub"), num_ub_ibs});
    stats->push_back({absl::StrCat(prefix, "num_merges"), num_merges});
    stats->push_back({absl::StrCat(prefix, "num_lifting"), num_lifts});
    stats->push_back({absl::StrCat(prefix, "num_gubs"), num_gubs});
    stats->push_back({absl::StrCat(prefix, "num_bumps"), num_bumps});
  }
};

// Before applying the super-additive rounding function f() (built by
// GetSuperAdditiveRoundingFunction() for the given divisor, t and max_scaling)
// to a cut, this relaxes negative coefficients k * divisor - eps up to the
// exact multiple k * divisor (dropping the term when k == 0). Each relaxation
// increases the rhs by eps * bound_diff, and we only do it while the function
// rebuilt for the new rhs remainder keeps the same value as f() on the divisor
// and on all the terms with a non-zero LP value (and while at least half of the
// remaining rhs slack below the next multiple is kept). Since f(k * divisor) >
// f(k * divisor - eps), this strengthens and sparsifies the rounded cut with
// zero loss of LP violation.
//
// Returns the number of adjusted terms, and replaces *f by the function rebuilt
// for the new rhs remainder when this number is positive.
class ZeroLossCoefficientAdjuster {
 public:
  int Adjust(IntegerValue divisor, IntegerValue factor_t,
             IntegerValue max_scaling, CutData* cut,
             std::function<IntegerValue(IntegerValue)>* f);

 private:
  std::vector<IntegerValue> remainders_;
  std::vector<IntegerValue> best_rs_;
  std::vector<std::pair<int, IntegerValue>> adjusts_;
};

// Exploit AtMostOne from the model to derive stronger cuts.
// In the MIP community, using amo in this context is known as GUB (generalized
// upper bound).
class GUBHelper {
 public:
  explicit GUBHelper(Model* model)
      : implications_(model->GetOrCreate<BinaryImplicationGraph>()),
        integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
        integer_trail_(model->GetOrCreate<IntegerTrail>()),
        shared_stats_(model->GetOrCreate<SharedStatistics>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {}
  ~GUBHelper();

  // Applies implied-bound substitutions, applies f() to all terms and the RHS,
  // and strengthens the cut using GUB (at-most-one) lifting and Boolean
  // bumping. Returns true if the resulting cut has violation >=
  // kMinCutViolation.
  bool ApplyWithPostprocessing(
      const std::function<IntegerValue(IntegerValue)>& f, IntegerValue divisor,
      ImpliedBoundsProcessor* ib_processor, CutData* cut);

  // Stats on the last call to ApplyWithPostprocessing().
  const CutPostprocessingStats& last_stats() const { return last_stats_; }

 private:
  // Extracts simple Boolean terms that appear in at-most-one (AMO) constraints
  // into literals_, counts uncomplemented occurrences per AMO in amo_count_,
  // sorts complemented terms first (then by decreasing |original_coeff|), and
  // deduplicates literals.
  void ExtractAndSortAmoLiterals(const CutData& cut);

  // Partitions AMO literals around a complemented "representative" 1 - X:
  // if X + Y <= 1, we can rewrite -a(1 - X) + b*Y as -a(1 - X - Y) + (b - a)Y
  // before applying f(), replacing f(b) with -f(-a) + f(b - a) >= f(b) by
  // super-additivity. Also handles pairs of complemented literals in the same
  // AMO by uncomplementing the second literal when beneficial.
  void ApplyGubLifting(const std::function<IntegerValue(IntegerValue)>& f,
                       IntegerValue divisor, IntegerValue f_divisor,
                       absl::int128* original_rhs, CutData* cut);

  // Strengthens the coefficient of a single Boolean term (or all Boolean terms
  // in a single AMO simultaneously) by combining the two cuts derived from case
  // analysis on X = 0 and X = 1:
  //   terms + a * X <= b  =>  terms <= b (if X == 0), terms <= b - a (if X ==
  //   1)
  // Applying f() to both and recombining gives:
  //   f(terms) + (f(b) - f(b - a)) * X <= f(b),
  // which improves the coefficient of X from f(a) to f(b) - f(b - a) >= f(a).
  void ApplyBump(const std::function<IntegerValue(IntegerValue)>& f,
                 IntegerValue divisor, IntegerValue f_divisor,
                 absl::int128 original_rhs, CutData* cut);

  BinaryImplicationGraph* implications_;
  IntegerEncoder* integer_encoder_;
  IntegerTrail* integer_trail_;
  SharedStatistics* shared_stats_;
  TimeLimit* time_limit_;

  struct LiteralInCut {
    int index;
    Literal literal;
    IntegerValue original_coeff;
    bool complemented;
    bool can_bump = true;
    int lifted_amo = -1;
    IntegerValue bumped_coeff = 0;
  };

  // One call stats.
  CutPostprocessingStats last_stats_;

  // Tmp data.
  std::vector<IntegerValue> initial_coeffs_;
  std::vector<bool> used_in_gub_;
  std::vector<LiteralInCut> literals_;
  absl::flat_hash_set<Literal> already_seen_;
  absl::flat_hash_map<int, int> amo_count_;
  absl::flat_hash_map<int, double> amo_score_;

  // Stats.
  int64_t num_improvements_ = 0;
  int64_t num_duplicates_ = 0;
  int64_t num_both_complements_ = 0;
};

// Given an upper bounded linear constraint, this function tries to transform it
// to a valid cut that violates the given LP solution using integer rounding.
// Note that the returned cut might not always violate the LP solution, in which
// case it can be discarded.
//
// What this does is basically take the integer division of the constraint by an
// integer. If the coefficients were doubles, this would be the same as scaling
// the constraint and then rounding. We choose the coefficient of the most
// fractional variable (rescaled by its coefficient) as the divisor, but there
// are other possible alternatives.
//
// Note that if the constraint is tight under the given lp solution, and if
// there is a unique variable not at one of its bounds and fractional, then we
// are guaranteed to generate a cut that violates the current LP solution. This
// should be the case for Chvatal-Gomory base constraints modulo our loss of
// precision while doing exact integer computations.
//
// Precondition:
// - We assume that the given initial constraint is tight using the given lp
//   values. This could be relaxed, but for now it should always be the case, so
//   we log a message and abort if not, to ease debugging.
// - The IntegerVariables of the cuts are not used here. We assume that the
//   first three vectors are in one-to-one correspondence with the initial order
//   of the variables in the cut.
//
// TODO(user): There is a bunch of heuristics involved here, and we could spend
// more effort tuning them. In particular, one can try many heuristics and keep
// the best looking cut (or more than one). This is not on the critical code
// path, so we can spend more effort in finding good cuts.
struct RoundingOptions {
  IntegerValue max_scaling = IntegerValue(60);
  bool use_ib_before_heuristic = true;
  bool prefer_positive_ib = true;
  bool use_tight_upper_ib = true;
};
class IntegerRoundingCutHelper {
 public:
  explicit IntegerRoundingCutHelper(Model* model)
      : gub_helper_(model),
        shared_stats_(model->GetOrCreate<SharedStatistics>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {}

  ~IntegerRoundingCutHelper();

  // Returns true on success. The cut can be accessed via cut().
  bool ComputeCut(RoundingOptions options, const CutData& base_ct,
                  ImpliedBoundsProcessor* ib_processor = nullptr);

  // If successful, info about the last generated cut.
  const CutData& cut() const { return cut_; }

  // Single line of text that we append to the cut log line.
  std::string Info() const { return absl::StrCat("ib_lift=", num_ib_used_); }

 private:
  // Lazily caches unscaled safety terms for `cut_` and returns the largest safe
  // unscaled scaling in [1, size], or 0 when none exceeds `max_scaling`.
  IntegerValue GetCachedUnscaledOrSafeScaling(IntegerValue divisor,
                                              IntegerValue size,
                                              IntegerValue max_scaling);

  double GetScaledViolation(IntegerValue divisor, IntegerValue max_scaling,
                            IntegerValue remainder_threshold,
                            bool unscaled_neg_slack, const CutData& cut);

  GUBHelper gub_helper_;
  ZeroLossCoefficientAdjuster zero_loss_adjuster_;
  SharedStatistics* shared_stats_;
  TimeLimit* time_limit_;

  // The helper is just here to reuse the memory for these vectors.
  std::vector<IntegerValue> divisors_;
  std::vector<IntegerValue> remainders_;
  std::vector<IntegerValue> rs_;
  std::vector<IntegerValue> best_rs_;

  // Positions of the terms of cut_ that are not simple Booleans (the only ones
  // that can be large-domain negative terms or implied-bound slacks). Filled
  // once after SortRelevantEntries() and valid until postprocessing since
  // complementation and coefficient adjustments do not reorder cut_.terms.
  std::vector<int> large_domain_indices_;

  // Divisor-independent 128-bit bounds on cut_.terms for
  // ComputeMaxSafeUnscaledScaling(), computed lazily in GetScaledViolation()
  // while unscaled_terms_span_ < 0 (and set > kMaxSafeCutInt128 on overflow).
  absl::int128 unscaled_terms_max_mag_ = 0;
  absl::int128 unscaled_terms_span_ = -1;
  absl::int128 unscaled_terms_var_span_ = 0;

  int64_t num_ib_used_ = 0;
  CutData cut_;

  std::vector<std::pair<int, IntegerValue>> adjusted_coeffs_;
  std::vector<std::pair<int, IntegerValue>> best_adjusted_coeffs_;

  // Overall stats.
  int64_t total_num_dominating_f_ = 0;
  int64_t total_num_post_complements_ = 0;
  int64_t total_num_coeff_adjust_ = 0;
  int64_t total_num_zero_loss_adjust_ = 0;
  int64_t total_num_initial_ibs_ = 0;
  int64_t total_num_initial_merges_ = 0;
  CutPostprocessingStats postprocessing_stats_;
};

// Helper to find knapsack cover cuts.
class CoverCutHelper {
 public:
  explicit CoverCutHelper(Model* model)
      : parameters_(*model->GetOrCreate<SatParameters>()),
        gub_helper_(model),
        shared_stats_(model->GetOrCreate<SharedStatistics>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {}

  ~CoverCutHelper();

  // Try to find a cut with a knapsack heuristic. This assumes an input with all
  // coefficients positive. If this returns true, you can get the cut via cut().
  //
  // This uses a lifting procedure similar to what is described in "Lifting the
  // Knapsack Cover Inequalities for the Knapsack Polytope", Adam N. Letchford,
  // Georgia Souli. In particular, the section "Lifting via mixed-integer
  // rounding".
  bool TrySimpleKnapsack(const CutData& input_ct,
                         ImpliedBoundsProcessor* ib_processor = nullptr);

  // Applies the lifting procedure described in "On Lifted Cover Inequalities: A
  // New Lifting Procedure with Unusual Properties", Adam N. Letchford, Georgia
  // Souli. This assumes an input with all coefficients positive.
  //
  // The algo is pretty simple: given a cover C for a given rhs, we compute
  // a rational weight p/q so that sum_C min(w_i, p/q) = rhs. Note that q is
  // pretty small (lower or equal to the size of C). The generated cut is then
  // of the form
  //  sum X_i in C for which w_i <= p / q
  //  + sum gamma_i X_i for the other variables  <= |C| - 1.
  //
  // gamma_i being the smallest k such that w_i <= sum of the k + 1 largest
  // min(w_i, p/q) for i in C. In particular, it is zero if w_i <= p/q.
  //
  // Note that this accepts a general constraint that has been canonicalized to
  // sum coeff_i * X_i <= base_rhs. Each coeff_i >= 0 and each X_i >= 0.
  //
  // TODO(user): Generalize to non-Boolean, or use a different cover heuristic
  // for this:
  // - We want a Boolean-only cover currently.
  // - We can always use implied bounds for this, since there is more chance
  //   for a Bool-only cover.
  // - Also, f() should be super-additive on the value <= rhs, i.e. f(a + b) >=
  //   f(a) + f(b), so it is always good to use implied bounds of the form X =
  //   bound * B + Slack.
  bool TryWithLetchfordSouliLifting(
      const CutData& input_ct, ImpliedBoundsProcessor* ib_processor = nullptr);

  // It turns out that what FlowCoverCutHelper is doing is really just finding a
  // cover and generating a cut via coefficient strengthening instead of MIR
  // rounding. This more generic version should just always outperform our old
  // code.
  bool TrySingleNodeFlow(const CutData& input_ct,
                         ImpliedBoundsProcessor* ib_processor = nullptr);

  // If successful, info about the last generated cut.
  const CutData& cut() const { return cut_; }

  // Single line of text that we append to the cut log line.
  std::string Info() const { return absl::StrCat("lift=", num_lifting_); }

  void ClearCache() { has_bool_base_ct_ = false; }

 private:
  void InitializeCut(const CutData& input_ct);

  // This looks at base_ct_ and reorders the terms so that the first ones are in
  // the cover. Returns zero if no interesting cover was found.
  template <class CompareAdd, class CompareRemove>
  int GetCoverSize(int relevant_size,
                   const ImpliedBoundsProcessor* ib_processor);

  // Same as GetCoverSize() but only look at Booleans, and use a different
  // heuristic.
  int GetCoverSizeForBooleans();

  template <class Compare>
  int MinimizeCover(int cover_size, absl::int128 slack);

  const SatParameters& parameters_;
  GUBHelper gub_helper_;
  ZeroLossCoefficientAdjuster zero_loss_adjuster_;
  SharedStatistics* shared_stats_;
  TimeLimit* time_limit_;

  // Here to reuse memory, cut_ is both the input and the output.
  CutData cut_;
  CutData temp_cut_;
  std::vector<int> large_domain_indices_;

  // Hack to not sort twice.
  bool has_bool_base_ct_ = false;
  CutData bool_base_ct_;
  int bool_cover_size_ = 0;

  // Stats.
  int64_t num_lifting_ = 0;

  // Stats for the various types of cuts generated here.
  struct CutStats {
    int64_t num_cuts = 0;
    int64_t num_initial_ibs = 0;
    int64_t num_overflow_aborts = 0;
    int64_t num_zero_loss_adjusts = 0;
    CutPostprocessingStats postprocessing_stats;
  };
  CutStats flow_stats_;
  CutStats cover_stats_;
  CutStats ls_stats_;
};

// Separate RLT cuts.
//
// See for instance "Efficient Separation of RLT Cuts for Implicit and Explicit
// Bilinear Products", Ksenia Bestuzheva, Ambros Gleixner, Tobias Achterberg,
// https://arxiv.org/abs/2211.13545
class BoolRLTCutHelper {
 public:
  explicit BoolRLTCutHelper(Model* model)
      : product_detector_(model->GetOrCreate<ProductDetector>()),
        shared_stats_(model->GetOrCreate<SharedStatistics>()),
        lp_values_(model->GetOrCreate<ModelLpValues>()),
        time_limit_(model->GetOrCreate<TimeLimit>()) {};
  ~BoolRLTCutHelper();

  // Precompute data according to the current lp relaxation.
  // This also restricts any Boolean to be currently appearing in the LP.
  void Initialize(absl::Span<const IntegerVariable> lp_vars);

  // Tries RLT separation of the input constraint. Returns true on success.
  bool TrySimpleSeparation(const CutData& input_ct);

  // If successful, this contains the last generated cut.
  const CutData& cut() const { return cut_; }

  // Single line of text that we append to the cut log line.
  std::string Info() const { return ""; }

 private:
  // LP value of a literal encoded as an IntegerVariable.
  // That is lit(X) = X if X positive or 1 - X otherwise.
  double GetLiteralLpValue(IntegerVariable var) const;

  // Multiplies input by lit(factor) and linearizes in the best possible way.
  // The result will be stored in cut_.
  bool TryProduct(IntegerVariable factor, const CutData& input);

  bool enabled_ = false;
  CutData filtered_input_;
  CutData cut_;

  ProductDetector* product_detector_;
  SharedStatistics* shared_stats_;
  ModelLpValues* lp_values_;
  TimeLimit* time_limit_;

  int64_t num_tried_ = 0;
  int64_t num_tried_factors_ = 0;
};

// A cut generator for z = x * y (x and y >= 0).
CutGenerator CreatePositiveMultiplicationCutGenerator(AffineExpression z,
                                                      AffineExpression x,
                                                      AffineExpression y,
                                                      int linearization_level,
                                                      Model* model);

// Above hyperplane for square = x * x (also for x negative):
// square should be below the line
//     (x_lb, x_lb ^ 2) to (x_ub, x_ub ^ 2).
// The slope of that line is (ub^2 - lb^2) / (ub - lb) = ub + lb.
//     square <= (x_lb + x_ub) * x - x_lb * x_ub
LinearConstraint ComputeHyperplanAboveSquare(AffineExpression x,
                                             AffineExpression square,
                                             IntegerValue x_lb,
                                             IntegerValue x_ub);

// Below hyperplane for square = x * x (also for x negative):
//
// square should be above the line
//     (x_value, x_value ^ 2) to (x_value + 1, (x_value + 1) ^ 2)
// The slope of that line is 2 * x_value + 1
//     square >= below_slope * (x - x_value) + x_value ^ 2
//     square >= below_slope * x - x_value ^ 2 - x_value
LinearConstraint ComputeHyperplanBelowSquare(AffineExpression x,
                                             AffineExpression square,
                                             IntegerValue x_value);

// A cut generator for y = x ^ 2.
// It will dynamically add a linear inequality to push y closer to the parabola.
CutGenerator CreateSquareCutGenerator(AffineExpression y, AffineExpression x,
                                      int linearization_level, Model* model);

// A cut generator for all_diff(xi). Let the united domain of all xi be D. The
// sum of any k-sized subset of xi needs to be greater than or equal to the sum
// of the smallest k values in D and less than or equal to the sum of the
// largest k values in D. The cut generator first sorts the variables based on
// LP values and adds cuts of the form described above if they are violated by
// the LP solution. Note that all fixed variables are ignored while generating
// cuts.
CutGenerator CreateAllDifferentCutGenerator(
    absl::Span<const AffineExpression> exprs, Model* model);

// Consider the Lin Max constraint with d expressions and n variables in the
// form: target = max {exprs[k] = Sum (wki * xi + bk)}. k in {1,..,d}.
//   Li = lower bound of xi
//   Ui = upper bound of xi.
// Let zk be in {0,1} for all k in {1,..,d}.
// The target = exprs[k] when zk = 1.
//
// The following is a valid linearization for Lin Max.
//   target >= exprs[k], for all k in {1,..,d}
//   target <= Sum (wli * xi) + Sum((Nlk + bk) * zk), for all l in {1,..,d}
// Where Nlk is a large number defined as:
//   Nlk = Sum (max((wki - wli)*Li, (wki - wli)*Ui))
//       = Sum (max corner difference for variable i, target expr l, max expr k)
//
// Consider a partition of variables xi into set {1,..,d} as I.
// i.e. I(i) = j means xi is mapped to jth index.
// The following inequality is valid and sharp cut for the lin max constraint
// described above.
//
// target <= Sum(i=1..n)(wI(i)i * xi + Sum(k=1..d)(MPlusCoefficient_ki * zk))
//           + Sum(k=1..d)(bk * zk) ,
// Where MPlusCoefficient_ki = max((wki - wI(i)i) * Li,
//                                 (wki - wI(i)i) * Ui)
//                           = max corner difference for variable i,
//                             target expr I(i), max expr k.
//
// For a detailed proof of validity, refer to:
// Reference: "Strong mixed-integer programming formulations for trained neural
// networks" by Ross Anderson et al. (https://arxiv.org/pdf/1811.01988.pdf).
//
// In the cut generator, we compute the most violated partition I by computing
// the rhs value (wI(i)i * lp_value(xi) + Sum(k=1..d)(MPlusCoefficient_ki * zk))
// for each variable for each partition index. We choose the partition index
// that gives the lowest rhs value for a given variable.
//
// Note: This cut generator requires all expressions to contain only positive
// vars.
CutGenerator CreateLinMaxCutGenerator(IntegerVariable target,
                                      absl::Span<const LinearExpression> exprs,
                                      absl::Span<const IntegerVariable> z_vars,
                                      Model* model);

// Helper for the affine max constraint.
//
// This function will reset the bounds of the builder.
bool BuildMaxAffineUpConstraint(
    const LinearExpression& target, IntegerVariable var,
    absl::Span<const std::pair<IntegerValue, IntegerValue>> affines,
    Model* model, LinearConstraintBuilder* builder);

// By definition, the Max of affine functions is convex. The linear polytope is
// bounded by all affine functions on the bottom, and by a single hyperplane
// that joins the two points at the extremes of the var domain, and their
// y-values of the max of the affine functions.
CutGenerator CreateMaxAffineCutGenerator(
    LinearExpression target, IntegerVariable var,
    std::vector<std::pair<IntegerValue, IntegerValue>> affines,
    std::string cut_name, Model* model);

// Extracts the variables that have a Literal view from base variables and
// creates a generator that will return constraints of the form "at_most_one"
// between such literals.
CutGenerator CreateCliqueCutGenerator(
    absl::Span<const IntegerVariable> base_variables, Model* model);

// Utility class for the AllDiff cut generator.
class SumOfAllDiffLowerBounder {
 public:
  void Clear();
  void Add(const AffineExpression& expr, int num_expr,
           const IntegerTrail& integer_trail);

  // Return int_max if the sum overflows.
  IntegerValue SumOfMinDomainValues();
  IntegerValue SumOfDifferentMins();
  IntegerValue GetBestLowerBound(std::string& suffix);

  int size() const { return expr_mins_.size(); }

 private:
  absl::btree_set<IntegerValue> min_values_;
  std::vector<IntegerValue> expr_mins_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CUTS_H_
