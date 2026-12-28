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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_CONSTRAINT_PRESOLVE_H_
#define ORTOOLS_SAT_PRESOLVE_CP_CONSTRAINT_PRESOLVE_H_

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/util.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Result of tilting a canonical 2-term linear constraint
//   lb <= a1 * x1 + a2 * x2 <= ub,  with x1 in [0, R1], x2 in [0, R2],
// into the equivalent constraint
//   best_lb <= new_a1 * x1 + new_a2 * x2 <= best_ub.
// When the constraint has no integer solutions, best_lb > best_ub.
struct TwoTermTilt {
  int64_t new_a1;
  int64_t new_a2;
  int64_t best_lb;
  int64_t best_ub;
};

// Finds the smallest positive integer coefficients (new_a1, new_a2) and
// tightest bounds [best_lb, best_ub] valid for all active one-sided bounds of
// lb <= a1 * x1 + a2 * x2 <= ub on [0, R1] x [0, R2]. For one-sided
// constraints (lb == 0 or ub == a1 * R1 + a2 * R2), this minimizes
// (new_a1, new_a2) globally; for two-sided constraints, it minimizes
// (new_a1, new_a2) over the monotone slope intersection V_ub ∩ V_lb (always
// with new_a1 <= a1 and new_a2 <= a2), returning best_lb > best_ub when
// infeasible.
//
// Preconditions: 0 < a1 < a2, R1 > 0, R2 > 0,
// 0 <= lb <= ub <= a1 * R1 + a2 * R2, at least one bound is active
// (lb > 0 || ub < a1 * R1 + a2 * R2), and a1 * R1 + a2 * R2 fits in int64_t.
// See go/cp-two-term-tilting for more details.
TwoTermTilt TiltTwoTermConstraint(int64_t a1, int64_t a2, int64_t lb,
                                  int64_t ub, int64_t R1, int64_t R2);

// Returns true if `ct` is a `lin_max` constraint with an affine target
// (+/- var) whose domain contains all possible values of max(exprs), and
// `target_var` does not appear differently in any RHS expression.
bool LinMaxAffineTargetCanBeEliminated(const ConstraintProto& ct,
                                       const PresolveContext& context);

// Presolves constraints of a CpModelProto one by one, in isolation.
class CpConstraintPresolver {
 public:
  explicit CpConstraintPresolver(PresolveContext* context);

  // Returns all the linear2 in the model or deduced by the presolve.
  BestBinaryRelationBounds& known_linear2() { return known_linear2_; }

  FeasibilityStatus PresolveOneConstraint(int c);

  // Regroups terms and substitutes affine relations.
  ModificationStatus CanonicalizeLinearExpression(const ConstraintProto& ct,
                                                  LinearExpressionProto* exp);

  // Propagates variable bounds from a temporary unenforced or singly-enforced
  // linear constraint (clearing `*temp_ct` if trivially satisfied).
  FeasibilityStatus PropagateDomainsInLinear(ConstraintProto* temp_ct);
  FeasibilityStatus PresolveSmallLinear(int c);

  FeasibilityStatus PresolveCumulative(int c);
  FeasibilityStatus PresolveNoOverlap(int c);
  FeasibilityStatus PresolveNoOverlap2D(int c);

  // Detects if a 2-term linear constraint (or constraint with 2 distinct
  // coefficient magnitudes) can be tilted to smaller integer coefficients (or
  // tighter bounds / infeasibility when two-sided) using continued fraction
  // convergents and the Euclidean algorithm.
  // See go/cp-two-term-tilting for more details.
  ChangeStatus DetectTwoTermTilting(
      int c, const PresolveContext::MergedLinearConstraintView& view);

  FeasibilityStatus TryToSimplifyDomain(int var);

  FeasibilityStatus PresolveAffineRelationIfAny(int var);

  // Marks constraint `c` as false (proving UNSAT if unenforced, or turning its
  // enforcement literals into a negated clause and marking `c` for
  // canonicalization).
  FeasibilityStatus MarkConstraintAsFalse(int c, std::string_view reason);

 private:
  // Presolve functions.
  //
  // Return-type convention:
  // - Presolve methods maintain lazy-canonicalization and constraint-graph
  //   marks for `c` internally and return `FeasibilityStatus` (or
  //   `ChangeStatus` when callers also inspect whether `c` was modified).
  //
  // Invariant about UNSAT: Any operation that may prove infeasibility returns a
  // `[[nodiscard]]` status (`UnsatStatus`, `FeasibilityStatus`, or
  // `ChangeStatus`) and callers abort immediately on `.unsat()` so we never
  // continue computing on an inconsistent state.
  FeasibilityStatus PresolveAllDiff(int c);
  FeasibilityStatus PresolveAutomaton(int c);
  FeasibilityStatus PresolveElement(int c);
  FeasibilityStatus PresolveIntDiv(int c);
  FeasibilityStatus PresolveIntMod(int c);
  FeasibilityStatus PresolveIntProd(int c);
  FeasibilityStatus PresolveInterval(int c);
  FeasibilityStatus PresolveInverse(const ConstraintProto& ct);
  FeasibilityStatus DivideLinMaxByGcd(int c);
  FeasibilityStatus PresolveLinMax(int c);
  FeasibilityStatus PresolveLinMaxWhenAllBoolean(int c);
  FeasibilityStatus PropagateAndReduceAffineMax(int c);
  FeasibilityStatus PropagateAndReduceIntAbs(int c);
  FeasibilityStatus PropagateAndReduceLinMax(int c);
  FeasibilityStatus PresolveTable(int c);
  ModificationStatus DetectDuplicateIntervals(absl::Span<const int> intervals);
  FeasibilityStatus PresolveReservoir(int c);

  FeasibilityStatus PresolveCircuit(int c);
  FeasibilityStatus PresolveRoutes(int c);

  FeasibilityStatus PresolveEnforcementLiteral(int c);
  FeasibilityStatus PresolveAtMostOrExactlyOne(int c);
  FeasibilityStatus PresolveAtMostOne(int c);
  FeasibilityStatus PresolveExactlyOne(int c);
  FeasibilityStatus PresolveBoolAnd(int c);
  FeasibilityStatus PresolveBoolOr(int c);
  FeasibilityStatus PresolveBoolXor(int c);

  // For the linear constraints, we have more than one function.
  FeasibilityStatus SimplifyLinearRhsWithImpliedDomain(
      int c, const Domain& implied_rhs);
  FeasibilityStatus PropagateDomainsInLinear(int ct_index);
  FeasibilityStatus RemoveSingletonInLinear(int c, bool* modified);
  FeasibilityStatus PresolveLinearOfSizeOne(int c);
  FeasibilityStatus PresolveLinearOfSizeTwo(int c);
  FeasibilityStatus PresolveLinearOnBooleans(int c);
  FeasibilityStatus PresolveSmallLinearOnBooleans(int c);
  FeasibilityStatus PresolveDiophantine(int c);
  FeasibilityStatus AddVarAffineRepresentativeFromLinearEquality(
      int c, int target_index);
  FeasibilityStatus PresolveLinearEqualityWithModulo(int c);
  ChangeStatus PresolveLinear2NeCst(int c, int64_t rhs);
  ChangeStatus PresolveUnenforcedLinear2EqCst(int c, int64_t rhs);
  ChangeStatus PresolveEnforcedLinear2EqCst(int c, int64_t rhs);
  ChangeStatus PresolveLinear2WithBooleans(int c);

  // If a constraint is of the form "a * expr_X + expr_Y" and expr_Y can only
  // take small values compared to a, depending on the bounds, the constraint
  // can be equivalent to a constraint on expr_X only, or decouple into an
  // equality on expr_X and a big-M-free constraint on expr_Y (for example when
  // opposing big-M terms cancel out in an equality or narrow ranged
  // constraint).
  //
  // For instance "10'001 X + 9'999 Y <= 105'000, with X, Y in [0, 100]" can
  // be rewritten as X + Y <= 10 ! And "x + y + 100 b1 - 100 b2 == 1" on
  // Booleans decouples into "b1 - b2 == 0" and "x + y == 1".
  FeasibilityStatus TryToReduceCoefficientsOfLinearConstraint(
      int c, const PresolveContext::MergedLinearConstraintView& view);

  // Splits `*ct` (preserving enforcement literals) when all
  // terms with `|coeff| >= magnitude` (whose coefficients have GCD `big_gcd`)
  // are forced by `view` bounds to take the single shifted value `forced_big`,
  // leaving `max_error` as the total variation of the remaining
  // smaller-magnitude terms.
  FeasibilityStatus DecoupleForcedBigMSuffix(
      int c, const PresolveContext::MergedLinearConstraintView& view,
      int64_t magnitude, int64_t big_gcd, int64_t forced_big,
      int64_t max_error);

  // Detects if the given linear constraint is equivalent to sum vars \in
  // domain. This is a bit costly: O(n log n); but it does trigger often enough
  // that it seems worth it.
  //
  // TODO(user): We could probably handle other simple coefficient reduction
  // case. In particular, look at the case of only two different coefficient
  // magnitude.
  ChangeStatus DetectSimpleSum(
      int c, const PresolveContext::MergedLinearConstraintView& view);

  // Presolve a no_overlap_2d constraint where all the non-fixed rectangles are
  // framed by exactly four fixed rectangles and at most one single box can fit
  // inside the frame. This is a rather specific situation, but it is fast to
  // check and happens often in LNS problems.
  FeasibilityStatus PresolveNoOverlap2DFramed(
      int c, absl::Span<const Rectangle> fixed_boxes,
      absl::Span<const RectangleInRange> non_fixed_boxes);

  // Detects when the space where items of a no_overlap_2d constraint can be
  // placed is disjoint (ie., fixed boxes split the domain). When it is the
  // case, we can introduce a boolean for each pair <item, component> encoding
  // whether the item is in the component or not. Then we replace the original
  // no_overlap_2d constraint by one no_overlap_2d constraint for each
  // component, with the new booleans as the enforcement_literal of the
  // intervals. This is equivalent to expanding the original no_overlap_2d
  // constraint into a bin packing problem with each connected component being a
  // bin.
  FeasibilityStatus ExpandEncoded2DBinPacking(
      int c, absl::Span<const Rectangle> fixed_boxes,
      absl::Span<const RectangleInRange> non_fixed_boxes);

  // Extracts enforcement literals from one-sided linear constraints, or
  // strengthens oversized coefficients when extraction does not apply.
  ChangeStatus ExtractEnforcementLiteralFromLinearConstraint(int c);

  // Fixes variables whose coefficient magnitude exceeds the active upper- or
  // lower-bound slack on an unenforced linear constraint. If any domain is
  // modified, re-canonicalizes `c` to remove the fixed variables, marks `c`
  // infeasible or clears it if it becomes trivial, and updates `*view` in place
  // (if constraint `c` remains an active linear constraint).
  FeasibilityStatus FixVariablesExceedingRhs(
      int c, PresolveContext::MergedLinearConstraintView* view);

  // Strengthens or reduces coefficients of a one-sided linear constraint (with
  // at least 3 distinct coefficient magnitudes) when large terms force all
  // other terms to their bounds (a "partial at-most-one" structure). Updates
  // `*view` in place.
  FeasibilityStatus LowerThanCoeffStrengthening(
      int c, PresolveContext::MergedLinearConstraintView* view);

  FeasibilityStatus RunPropagatorsForConstraint(const ConstraintProto& ct);

  // Replaces constraint `c` (keeping the same enforcement literals) with
  // `expr \in domain`.
  FeasibilityStatus MarkConstraintAsEquivalentToLinear(
      int c, const LinearExpressionProto& expr, const Domain& domain,
      std::string_view reason);
  // Fixes the enforcement literal of optional interval constraint `c` to false
  // and canonicalizes `c`.
  FeasibilityStatus MarkOptionalIntervalAsFalse(int c);
  // Same as MarkConstraintAsFalse(), but only converts a resulting clause of
  // size 2 into an implication instead of fully presolving it.
  ChangeStatus MarkConstraintAsFalseInternal(int c, std::string_view reason);

  ChangeStatus AddLinear2ToModel(const LinearExpression2& linear2, int64_t lb,
                                 int64_t ub);

  PresolveContext* context_;
  SolutionCrush& solution_crush_;
  SolverLogger* logger_;
  TimeLimit* time_limit_;

  // Used by RunPropagatorsForConstraint().
  CpModelProto tmp_model_;

  // Used by LowerThanCoeffStrengthening() and
  // TryToReduceCoefficientsOfLinearConstraint().
  std::vector<int64_t> rd_magnitudes_;
  std::vector<int64_t> rd_lbs_;
  std::vector<int64_t> rd_ubs_;
  std::vector<int64_t> rd_divisors_;
  MaxBoundedSubsetSum lb_feasible_;
  MaxBoundedSubsetSum lb_infeasible_;
  MaxBoundedSubsetSum ub_feasible_;
  MaxBoundedSubsetSum ub_infeasible_;

  // We have a hash map of known relations between two variables.
  // In particular, this will include all known precedences a <= b.
  //
  // We reuse an IntegerVariable/IntegerValue based class via
  // GetLinearExpression2FromProto() only visible in the .cc.
  //
  // We have two append-only versions of this map: `known_model_linear2_`
  // records unenforced linear2 constraints seen or added in the model, and
  // `known_linear2_` also records any linear2 deduced by presolve (e.g., via
  // probing). Neither map is invalidated when a constraint is later rewritten
  // or deleted, so `known_model_linear2_` is only safe to rely on when no pass
  // can delete the relation as redundant with the constraint being simplified
  // (as in PresolveLinMax()).
  BestBinaryRelationBounds known_linear2_;
  BestBinaryRelationBounds known_model_linear2_;

  // Used by DetectDuplicateIntervals(). Note that changing the interval
  // constraints of the model will change the hash and invalidate this hash map.
  absl::flat_hash_map<int, int, IntervalConstraintHash, IntervalConstraintEq>
      interval_representative_;
  // Scratch storage for PresolveAtMostOrExactlyOne(),
  // PresolveLinearOnBooleans(), and PropagateDomainsInLinear().
  std::vector<int> tmp_literals_;
  std::vector<Domain> tmp_term_domains_;
  std::vector<Domain> tmp_left_domains_;

  // Reusable scratch buffers for in-place constraint compaction.
  std::vector<int> tmp_kept_ints_;
  std::vector<int> tmp_kept_ints2_;
  std::vector<std::pair<int, int64_t>> tmp_linear_terms_;
  std::vector<std::pair<int, int>> tmp_interval_rewrites_;
  LinearArgumentProto tmp_int_prod_;
  ConstraintProto tmp_constraint_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_CONSTRAINT_PRESOLVE_H_
