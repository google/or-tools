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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_PRESOLVE_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_PRESOLVE_H_

#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/types/span.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/cp_model_canonical_checker.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/util/bitset.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Presolves the initial content of presolved_model.
//
// This also creates a mapping model that encodes the correspondence between the
// two problems. This works as follows:
// - The first variables of mapping_model are in one-to-one correspondence with
//   the variables of the initial model.
// - The presolved_model variables are in one-to-one correspondence with the
//   variables at the indices given by postsolve_mapping in the mapping model.
// - Fixing one of the two sets of variables and solving the model will assign
//   the other set to a feasible solution of the other problem. Moreover, the
//   objective value of these solutions will be the same. Note that solving such
//   problems will take little time in practice because the propagation will
//   basically do all the work.
//
// NOTE(user): an optimization model can be transformed into a decision problem,
// if for instance the objective is fixed, or independent from the rest of the
// problem.
//
// TODO(user): Identify disconnected components and return a vector of
// presolved models? If we go this route, it may be nicer to store the indices
// inside the model. We can add an IntegerVariableProto::initial_index;
class CpModelPresolver {
 public:
  CpModelPresolver(PresolveContext* context,
                   std::vector<int>* postsolve_mapping);

  // We return the status of the problem after presolve:
  //  - UNKNOWN if everything was ok.
  //  - INFEASIBLE if the model was proven so during presolve
  //  - MODEL_INVALID if the model caused some issues, like if we are not able
  //    to scale a floating point objective with enough precision.
  CpSolverStatus Presolve();

  // Visible for testing.
  FeasibilityStatus DetectDuplicateColumns();
  FeasibilityStatus DetectDuplicateConstraints();

  // Detects variables that must take different values.
  FeasibilityStatus DetectDifferentVariables();

 private:
  // A simple helper that logs the rules applied so far and returns INFEASIBLE.
  CpSolverStatus InfeasibleStatus();

  // If there is a large proportion of fixed variables, remap the whole proto
  // before we start the presolve.
  FeasibilityStatus MaybeRemoveFixedVariables();

  struct FixPointState {
    // Active constraints waiting to be presolved in FIFO order, with
    // `in_queue[c]` tracking whether constraint `c` is currently in `queue`.
    std::vector<bool> in_queue;
    std::deque<int> queue;
    // This is used for constraint having unique variables in them (i.e. not
    // appearing anywhere else) to not call the presolve more than once for this
    // reason.
    absl::flat_hash_set<std::pair<int, int>> var_constraint_pair_already_called;
    int num_loops = 0;
    int num_dual_strengthening = 0;
    // We do at most 2 tests per PresolveToFixPoint() call since this can be
    // slow.
    int num_dominance_tests = 0;
    // Limit on number of operations.
    int64_t max_num_operations = std::numeric_limits<int64_t>::max();
  };

  // =========================================================================
  // Fixpoint loop passes
  // =========================================================================

  // Runs the inner loop of the presolver.
  FeasibilityStatus PresolveToFixPoint();

  void InitializeFixPointQueue(FixPointState* state);

  FeasibilityStatus DrainConstraintQueue(FixPointState* state);

  FeasibilityStatus ProcessSmallDegreeVariables(FixPointState* state);

  FeasibilityStatus ProcessEncodingOnlyVariables(FixPointState* state);

  FeasibilityStatus RunDualBoundStrengthening(FixPointState* state);

  FeasibilityStatus RunVarDomination(FixPointState* state);

  FeasibilityStatus PostFixPointConstraintSweep();

  FeasibilityStatus ProcessChangedVariables(std::vector<bool>* in_queue,
                                            std::deque<int>* queue);

  // =========================================================================
  // Top-level presolve passes
  // =========================================================================

  // Presolves all variable domains, affine relations, objective, and
  // assumptions once.
  FeasibilityStatus PresolveInitialVariableDomains();

  // Extracts value encodings from linear constraints, expands the model if not
  // yet expanded, and cleans up affine relations / small-degree marks.
  FeasibilityStatus ExtractEncodingAndExpandModel();

  // Deduplicates columns and constraints, then detects symmetries (when
  // keep_symmetry_in_presolve is set) or exploits them directly.
  FeasibilityStatus SymmetryPresolve();

  // Extracts redundant at_most_one constraints from all linear constraints.
  FeasibilityStatus ExtractAtMostOneFromAllLinears();

  // Detects AMO-linear overlap and large vertical linear overlaps
  // (min_saved_nz = 1000).
  FeasibilityStatus FindBigLinearOverlapInitial();

  // Detects almost-identical linear constraints, AMO-linear overlap, and
  // vertical/horizontal linear overlaps.
  FeasibilityStatus FindBigLinearOverlapFull();

  // Filters symmetry orbits on unused or fixed variables.
  FeasibilityStatus FilterSymmetryOrbits();

  // Finalizes search strategy, objective, mapping model, and hints, then
  // removes unused variables, merges duplicate constants, and compacts empty
  // constraints.
  FeasibilityStatus FinalizeAndCompactVariables();

  // Syncs domains, initializes the mapping model, removes unused/removed
  // variables, remaps remaining variables (and LRAT proof handler if present),
  // and compacts empty constraints.
  FeasibilityStatus RemoveUnusedVariablesAndCompact();

  // Finalizes a model when presolve is disabled (runs expansion, moves mapping
  // constraints back to the working model, and writes hints/objective/domains).
  FeasibilityStatus FinalizeNoPresolveModel();

  // =========================================================================
  // Individual presolve rules and helpers
  // =========================================================================

  // Runs the probing.
  FeasibilityStatus Probe();

  // Runs the expansion and fix constraints that became non-canonical.
  FeasibilityStatus ExpandCpModelAndCanonicalizeConstraints();

  FeasibilityStatus CanonicalizeConstraintsLazily();

  // This detects and converts constraints of the form:
  // "X = sum Boolean * value", with "sum Boolean <= 1".
  //
  // Note that it is not super fast, so it shouldn't be called too often.
  FeasibilityStatus ExtractEncodingFromLinear();
  FeasibilityStatus ProcessEncodingFromLinear(
      int linear_encoding_ct_index,
      const ConstraintProto& at_most_or_exactly_one, int64_t* num_unique_terms,
      int64_t* num_multiple_terms);

  FeasibilityStatus DetectComplementaryLinMaxConstraints();
  FeasibilityStatus DetectDuplicateConstraintsWithDifferentEnforcements(
      const CpModelMapping* mapping = nullptr,
      BinaryImplicationGraph* implication_graph = nullptr,
      Trail* trail = nullptr);

  // A bit like DetectDuplicateConstraintsWithDifferentEnforcements() but
  // for linear constraints with different rhs.
  FeasibilityStatus DetectUnenforcedEnforcedLinearPair();

  // If var only appears in
  // literal => var \in domain
  // var + linear_terms \in other_domain which is trivial if var is relaxed.
  //
  // then we can remove var, and transform the constraint to
  // literal => linear_terms \in tighter_domain.
  FeasibilityStatus MaybeRemoveLinkingVariable(int var, int c_linear1,
                                               int c_linear);

  // Detects if a linear constraint is "included" in another one, and does
  // related presolve.
  FeasibilityStatus DetectDominatedLinearConstraints();

  // Detects linear constraints that are redundant once the activity bounds are
  // computed using one other "knapsack" linear constraint in addition to the
  // variable domains.
  //
  // For a constraint C: lb <= sum a_j x_j <= ub, and a constraint D with one
  // side reading sum b_i x_i <= K, the maximum of the activity of C subject to
  // D and the variable domains is bounded by the optimum of the continuous
  // single-constraint knapsack relaxation, computed greedily. If, with such
  // bounds, the activity of C is always in [lb, ub], then C is redundant and
  // is removed.
  //
  // The typical case is a dense constraint sum w_j x_j <= W over non-negative
  // variables together with a cardinality constraint sum x_j <= K where
  // K * max(w_j) <= W.
  FeasibilityStatus DetectLinearRedundantUnderKnapsack();

  // Detects encodings of the form:
  //   b1 => x \in Domain1
  //  ~b1 => x \in Domain1.Complement()
  //   b2 => x \in Domain2
  //  ~b2 => x \in Domain2.Complement()
  //   b3 => x \in Domain3
  //  ~b3 => x \in Domain3.Complement()
  //   ...
  //   bool_or(b1, b2, ..., bn, y, z, ...)

  // Where the bi do not appear in any other constraints. When we find this
  // pattern, we create a new boolean variable `l` and replace all the
  // constraints above by three new constraints:
  //   l => x \in Domain1 U Domain2 U ... U Domainn
  //  ~l => x \in (Domain1 U Domain2 U ... U Domainn).Complement()
  //   bool_or(l, y, z, ...),
  // Note that `l` is equivalent to at least one of the bi to be true, which is
  // a consequence that it is encoding a domain that is the union of the domains
  // of the bis.
  //
  // It does the same when bool_or is replaced by an at_most_one or exactly_one
  // but we need to add an extra constraint that
  //  x \notin (Domain_a U Domain_b) for all a != b.
  FeasibilityStatus DetectEncodedComplexDomains(PresolveContext* context);

  // Precomputes info about at most one, and uses it to presolve linear
  // constraints. It can be interesting to know for a given linear constraint
  // that a subset of its variables are in at most one relation.
  FeasibilityStatus ProcessAtMostOneAndLinear();
  FeasibilityStatus ProcessOneLinearWithAmo(int ct_index,
                                            ActivityBoundHelper* helper);

  // SetPPC is short for set packing, partitioning and covering constraints.
  // These are sum of booleans <=, = and >= 1 respectively.
  // We detect inclusion of these constraints which allows a few
  // simplifications.
  FeasibilityStatus ProcessSetPPC();

  // Detect if one constraint has a subset of enforcement of another.
  FeasibilityStatus DetectIncludedEnforcement();

  // Removes dominated constraints or fixes some variables for given pair of
  // setppc constraints included in each other.
  FeasibilityStatus ProcessSetPPCSubset(int subset_c, int superset_c,
                                        absl::flat_hash_set<int>* tmp_set,
                                        bool* remove_subset,
                                        bool* remove_superset,
                                        bool* stop_processing_superset);

  // Runs SAT specific presolve code.
  FeasibilityStatus PresolvePureSatPart();

  // Runs a simplified presolve code for pure SAT problems.
  FeasibilityStatus PresolvePureSatProblem();

  // Extracts AtMostOne constraint from Linear constraint.
  void ExtractAtMostOneFromLinear(int c);

  // Extracts cliques from bool_and and small at_most_one constraints and
  // transforms them into maximal cliques.
  FeasibilityStatus TransformIntoMaxCliques();

  // Checks if there are any clauses that can be transformed to an at-most-one
  // constraint.
  FeasibilityStatus TransformClausesToExactlyOne();

  // Use all the detected precedences to detect if a part of a no_overlap
  // constraint can only be executed after the rest and thus the no_overlap
  // constraint can be split into smaller no_overlap constraints.
  FeasibilityStatus SplitNoOverlapAndCumulativeConstraints();

  // Converts bool_or and at_most_one of size 2 to bool_and.
  FeasibilityStatus ConvertToBoolAnd();

  // Sometimes an upper bound on the objective can reduce the domains of many
  // variables. This "propagates" the objective like a normal linear constraint.
  FeasibilityStatus PropagateObjective();

  // Try to reformulate the objective in terms of "base" variables. This is
  // mainly useful for a core-based approach where having more terms in the
  // objective (but with a same trivial lower bound) should help.
  FeasibilityStatus ExpandObjective();

  // Transforms unenforced `lin_max` constraints whose target variable only
  // appears in the objective (with matching optimization direction) into a
  // series of linear inequalities (`target >= expr_i`).
  FeasibilityStatus ExpandLinMaxInObjective();
  void RegisterExpandedLinMaxPostprocessor(absl::Span<const int> mapping);

  // This makes a big difference on the flatzinc mznc2017_aes_opt* problems.
  // Where, with this, the core-based approach can find small cores and close
  // them quickly.
  //
  // TODO(user): Is it by chance or is there an underlying deep reason? Try to
  // merge this with what ExpandObjective() is doing.
  FeasibilityStatus ShiftObjectiveWithExactlyOnes();

  FeasibilityStatus ProcessVariablesOnlyUsedInEncoding();

  FeasibilityStatus LookAtVariableWithDegreeTwo(int var);

  FeasibilityStatus PresolveVarOnlyInIntProdAndLinMax(int var,
                                                      int int_prod_ct_index,
                                                      int lin_max_ct_index);
  FeasibilityStatus PresolveVarOnlyInLinearAndLinear(int var,
                                                     int linear1_ct_index,
                                                     int linear2_ct_index);
  FeasibilityStatus PresolveVarOnlyInLinMaxAndLinear(int var,
                                                     int lin_max_ct_index,
                                                     int linear_ct_index);

  FeasibilityStatus ProcessVariableInTwoAtMostOrExactlyOne(int var);

  ModificationStatus MergeCliqueConstraintsHelper(
      std::vector<std::vector<Literal>>& cliques, std::string_view entry_name,
      ScopedTimeLogger& logger);
  FeasibilityStatus MergeNoOverlapConstraints();
  FeasibilityStatus MergeNoOverlap2DConstraints();

  // Assumes that all [constraint_index, multiple] in block are linear
  // constraints that contain multiple * common_part and performs the
  // substitution.
  //
  // Returns false if the substitution cannot be performed because the equation
  // common_part = new_variable is a linear equation with potential overflow.
  //
  // TODO(user): It would be great to change the overflow precondition so that
  // this cannot happen by maybe taking the rhs into account?
  bool RemoveCommonPart(
      const absl::flat_hash_map<int, int64_t>& common_var_coeff_map,
      absl::Span<const std::pair<int, int64_t>> block,
      ActivityBoundHelper* helper);

  // Try to identify many linear constraints that share a common linear
  // expression. We have two slightly different heuristics.
  //
  // TODO(user): consolidate them.
  FeasibilityStatus FindAlmostIdenticalLinearConstraints();
  FeasibilityStatus FindBigAtMostOneAndLinearOverlap(
      ActivityBoundHelper* helper);
  FeasibilityStatus FindBigHorizontalLinearOverlap(ActivityBoundHelper* helper);

  // Only blocks that reduce the number of non-zeros by at least min_saved_nz
  // are considered. We call this function early in the presolve with a large
  // threshold to catch big rectangles before other rules alter them.
  FeasibilityStatus FindBigVerticalLinearOverlap(ActivityBoundHelper* helper,
                                                 int64_t min_saved_nz = 30);

  // Heuristic to merge clauses that differ in only one literal.
  // The idea is to regroup a bunch of clauses into a single bool_and.
  // This serves a bunch of purposes:
  // - Smaller model.
  // - Stronger dual reasoning since less locks.
  // - If the negation of the rhs of the bool_and are in at most one, we will
  //   have a stronger LP relaxation.
  //
  // TODO(user): If the merge procedure is successful we might want to develop
  // a custom propagator for such bool_and. It should in theory be more
  // efficient than the two watcher literal scheme for clauses. Investigate!
  FeasibilityStatus MergeClauses();

  // Moves all remaining unused non-representative affine variables to
  // `mapping_model_` and clears `kAffineRelationConstraint` markers.
  FeasibilityStatus FinalizeAffineRelations();

  void MaybePermuteVariablesRandomly(std::vector<int>& mapping);
  CpSolverStatus LogAndValidatePresolvedModel();

  std::vector<int>* postsolve_mapping_;
  PresolveContext* context_;
  SolutionCrush& solution_crush_;
  std::unique_ptr<CpConstraintPresolver> constraint_presolver_;
  SolverLogger* logger_;
  TimeLimit* time_limit_;

  // fixed_postsolve_mapping_[i] will contain the original index of the variable
  // that will be at position i after MaybeRemoveFixedVariables(). If the
  // mapping is left empty, it will be set to the identity mapping later by
  // InitializeMappingModelVariables().
  //
  // TODO(user): Integrate this with first copy of the main model instead ? It
  // needs a bit more work since we don't currently canonicalize and remap at
  // the same time. This will also break our computation of the true objective
  // lower bound if the integer objective in the mapping model do not refer to
  // original variable indices.
  std::vector<int> fixed_postsolve_mapping_;

  // Used by CanonicalizeLinearExpressionInternal().
  std::vector<std::pair<int, int64_t>> tmp_terms_;

  // Used by DetectAndProcessAtMostOneInLinear().
  std::vector<std::array<int64_t, 2>> conditional_mins_;
  std::vector<std::array<int64_t, 2>> conditional_maxs_;

  // Used by ProcessSetPPCSubset() and DetectAndProcessAtMostOneInLinear() to
  // propagate linear with an at_most_one or exactly_one included inside.
  absl::flat_hash_map<int, int> temp_map_;
  absl::flat_hash_set<int> temp_set_;
  ConstraintProto temp_ct_;

  // Used by ProcessOneLinearWithAmo().
  std::vector<int> tmp_enforcement_;

  // Reusable scratch buffers for in-place constraint updates.
  std::vector<int> tmp_kept_literals_;
  std::vector<std::pair<int, int64_t>> tmp_replacement_terms_;

  // Used by ProcessVariablesOnlyUsedInEncoding()
  int encoding_tmp_num_vars_ = 0;
  std::vector<int> encoding_tmp_vars_;

  // LinMax constraints relaxed into precedences by ExpandLinMaxInObjective()
  // (in pre-compaction working_model variable indices), used to register a
  // presolved-solution postprocessor in FinalizeAndCompactVariables().
  std::vector<LinearArgumentProto> expanded_objective_lin_max_;

  // Scratch storage for DetectIncludedEnforcement(), MergeClauses(), and
  // ProcessVariableInTwoAtMostOrExactlyOne().
  absl::flat_hash_set<int> tmp_literal_set_;
  std::vector<int> tmp_literals_;
};

// Convenient wrapper to call the full presolve.
CpSolverStatus PresolveCpModel(PresolveContext* context,
                               std::vector<int>* postsolve_mapping);

// Returns the index of duplicate constraints in the given proto in the first
// element of each pair. The second element of each pair is the "representative"
// that is the first constraint in the proto in a set of duplicate constraints.
//
// Empty constraints are ignored. We also do a bit more:
// - We ignore names when comparing constraints.
// - For linear constraints, we ignore the domain if ignore_linear_domain is
//   true. This is because we can just merge them if the constraints are the
//   same.
// - We return the special kObjectiveConstraint (< 0) representative if a linear
//   constraint is parallel to the objective and has no enforcement literals.
//   The domain of such constraints can just be merged with the objective
//   domain.
//
// If ignore_enforcement is true, we ignore enforcement literals. This allows
// covering some other cases like:
// - enforced constraint duplicate of non-enforced one.
// - Two enforced constraints with singleton enforcement (vpphard).
//
// Visible here for testing. This is meant to be called at the end of the
// presolve where constraints have been canonicalized.
std::vector<std::pair<int, int>> FindDuplicateConstraints(
    const CpModelProto& model_proto, bool ignore_enforcement,
    bool ignore_linear_domain, bool ignore_target_of_expression,
    TimeLimit* time_limit);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_PRESOLVE_H_
