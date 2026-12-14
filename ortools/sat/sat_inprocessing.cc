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

#include "ortools/sat/sat_inprocessing.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/numeric/bits.h"
#include "absl/types/span.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/timer.h"
#include "ortools/base/types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/drat_checker.h"
#include "ortools/sat/linear_programming_constraint.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/probing.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_clause.h"
#include "ortools/sat/sat_decision.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/integer_pq.h"
#include "ortools/util/logging.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

bool SomeLiteralAreAssigned(const VariablesAssignment& assignment,
                            absl::Span<const Literal> literals) {
  return absl::c_any_of(
      literals, [&](Literal l) { return assignment.LiteralIsAssigned(l); });
}

}  // namespace

void PostsolveClauses::AddClauseWithSpecialLiteral(
    Literal literal, absl::Span<const Literal> clause) {
  bool found = false;
  clauses.emplace_back(clause.begin(), clause.end());
  for (int i = 0; i < clause.size(); ++i) {
    if (clause[i] == literal) {
      found = true;
      std::swap(clauses.back()[0], clauses.back()[i]);
      break;
    }
  }
  CHECK(found);
}

#define RETURN_IF_FALSE(f) \
  if (!(f)) return false;

bool Inprocessing::PresolveLoop(SatPresolveOptions options) {
  WallTimer wall_timer;
  wall_timer.Start();

  // Mainly useful for development.
  double probing_time = 0.0;
  const bool log_round_info = VLOG_IS_ON(2);

  // In the presolve, we run this first as some preprocessing techniques might
  // change the problem clauses in such a way that makes our heuristic gate
  // detection miss some gates. Also, when this applies, the reduction in
  // problem size is huge, so it is just faster to run this early.
  //
  // TODO(user): If we remove fixed variables, on some problems like:
  // ~/SAT24/f0426369f61595aee97055965ee7e6a3-hwmcc12miters-xits-iso-6s111.sanitized.cnf.xz
  // we don't detect as many equivalences... Understand why. I suspect it is due
  // to the heuristic for ITE gates that combines two clauses of size 3 to get a
  // truth table on 4 variables. If one of them becomes of size 2, we might miss
  // it. Still we should be more robust to stuff like this.
  RETURN_IF_FALSE(congruence_closure_->DoOneRound(log_round_info));

  // We currently do the transformations in a given order and restart each time
  // we did something to make sure that the earlier step cannot strengthen more.
  // This might not be the best, but it is really good during development phase
  // to make sure each individual function is as incremental and as fast as
  // possible.
  const double start_dtime = time_limit_->GetElapsedDeterministicTime();
  const double stop_dtime = start_dtime + options.deterministic_time_limit;
  while (!time_limit_->LimitReached() &&
         time_limit_->GetElapsedDeterministicTime() <= stop_dtime) {
    CHECK_EQ(sat_solver_->CurrentDecisionLevel(), 0);
    if (!LevelZeroPropagate()) return false;

    // This one is fast since only new implications or new fixed variables are
    // considered.
    RETURN_IF_FALSE(implication_graph_->RemoveDuplicatesAndFixedVariables());

    // This also prepares the stamping below so that we do that on a DAG and do
    // not consider potential new implications added by
    // RemoveFixedAndEquivalentVariables().
    RETURN_IF_FALSE(DetectEquivalencesAndStamp(options.use_transitive_reduction,
                                               log_round_info));

    // TODO(user): This should/could be integrated with the stamping since it
    // seems better to do just one loop instead of two over all clauses. Because
    // of memory access, it isn't that clear though.
    RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));

    // IMPORTANT: Since we only run this on a pure SAT problem, we can just
    // get rid of equivalent variables right away and do not need to keep them
    // in the implication_graph_ for propagation.
    //
    // This is needed for the correctness of the bounded variable elimination.
    implication_graph_->RemoveAllRedundantVariables(&postsolve_->clauses);

    RETURN_IF_FALSE(stamping_simplifier_->DoOneRound(log_round_info));

    // We wait for the fix-point to be reached before doing the other
    // simplifications below.
    if (MoreFixedVariableToClean() || MoreRedundantVariableToClean() ||
        !implication_graph_->IsDag()) {
      continue;
    }

    RETURN_IF_FALSE(SubsumeAndStrenghtenRound(log_round_info));
    if (MoreFixedVariableToClean() || MoreRedundantVariableToClean() ||
        !implication_graph_->IsDag()) {
      continue;
    }

    // SAT sweeping has a small dtime limit, so do it before other heuristics
    // exhaust our budget.
    if (options.use_equivalence_sat_sweeping &&
        stop_dtime > time_limit_->GetElapsedDeterministicTime()) {
      auto inner_model_inprocessing = [&](Model* inner_model) {
        inner_model->GetOrCreate<SatParameters>()
            ->set_inprocessing_use_sat_sweeping(false);
        inner_model->GetOrCreate<Inprocessing>()->InprocessingRound();
      };
      RETURN_IF_FALSE(LevelZeroPropagate());
      RETURN_IF_FALSE(
          equivalence_sat_sweeping_->DoOneRound(inner_model_inprocessing));
      RETURN_IF_FALSE(LevelZeroPropagate());
      implication_graph_->RemoveAllRedundantVariables(&postsolve_->clauses);
    }

    // TODO(user): Combine the two? this way we don't create a full literal
    // <-> clause graph twice. It might make sense to reach the BCE fixed
    // point which is unique before each variable elimination.
    if (!params_.fill_tightened_domains_in_response()) {
      blocked_clause_simplifier_->DoOneRound(log_round_info);
    }

    // TODO(user): this breaks some binary graph invariants. Fix!
    RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
    RETURN_IF_FALSE(bounded_variable_elimination_->DoOneRound(log_round_info));
    RETURN_IF_FALSE(LevelZeroPropagate());

    // Probing.
    const double saved_wtime = wall_timer.Get();
    const double time_left =
        stop_dtime - time_limit_->GetElapsedDeterministicTime();
    if (time_left <= 0) break;
    ProbingOptions probing_options;
    probing_options.log_info = log_round_info;
    probing_options.deterministic_limit = time_left;
    probing_options.extract_binary_clauses =
        options.extract_binary_clauses_in_probing;
    RETURN_IF_FALSE(failed_literal_probing_->DoOneRound(probing_options));
    probing_time += wall_timer.Get() - saved_wtime;

    if (MoreFixedVariableToClean() || MoreRedundantVariableToClean() ||
        !implication_graph_->IsDag()) {
      continue;
    }

    break;
  }

  // Tricky: It is important to clean-up any potential equivalence left in
  // case we aborted early due to the limit.
  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
  if (!LevelZeroPropagate()) return false;

  // TODO(user): Maintain the total number of literals in the watched clauses.
  SOLVER_LOG(
      logger_, "[Pure SAT presolve]",
      " num_fixed: ", FormatCounter(trail_->Index()), " num_equiv: ",
      FormatCounter(implication_graph_->num_redundant_literals() / 2), "/",
      FormatCounter(sat_solver_->NumVariables()), " num_implications: ",
      FormatCounter(implication_graph_->ComputeNumImplicationsForLog()),
      " num_watched_clauses: ",
      FormatCounter(clause_manager_->num_watched_clauses()),
      " dtime: ", time_limit_->GetElapsedDeterministicTime() - start_dtime, "/",
      options.deterministic_time_limit, " wtime: ", wall_timer.Get(),
      " non-probing time: ", (wall_timer.Get() - probing_time));
  return true;
}

bool Inprocessing::InprocessingRound() {
  DCHECK_EQ(sat_solver_->CurrentDecisionLevel(), 0);
  if (sat_solver_->ModelIsUnsat()) return false;
  WallTimer wall_timer;
  wall_timer.Start();

  const bool log_info = VLOG_IS_ON(2);
  const bool log_round_info = VLOG_IS_ON(3);
  const double start_dtime = time_limit_->GetElapsedDeterministicTime();

  // Mainly useful for development.
  double probing_time = 0.0;

  // Store the dtime of the first call (first restart) and wait for the next
  // restart.
  if (time_limit_->LimitReached()) return true;
  if (first_inprocessing_call_) {
    reference_dtime_ = start_dtime;
    first_inprocessing_call_ = false;
    return true;
  }

  // Try to spend a given ratio of time in the inprocessing.
  //
  // TODO(user): Tune the heuristic, in particular, with the current code we
  // start some inprocessing before the first search.
  const double diff = start_dtime - reference_dtime_;
  if (total_dtime_ > params_.inprocessing_dtime_ratio() * diff) {
    return true;
  }

  // LP Propagation during inprocessing can be really slow, so we temporarily
  // disable it.
  //
  // TODO(user): The LP and incremental structure will still be called though,
  // which can take some time, try to disable it more cleanly.
  std::vector<std::pair<LinearProgrammingConstraint*, bool>> saved_state;
  for (LinearProgrammingConstraint* lp : *all_lp_constraints_) {
    saved_state.push_back({lp, lp->PropagationIsEnabled()});
    lp->EnablePropagation(false);
  }
  auto cleanup = absl::MakeCleanup([&saved_state, this]() {
    for (const auto [lp, old_value] : saved_state) {
      lp->EnablePropagation(old_value);
    }
    decision_policy_->MaybeEnablePhaseSaving(/*save_phase=*/true);
  });

  // We make sure we do not "pollute" the current saved polarities. We will
  // restore them at the end.
  //
  // TODO(user): We should probably also disable the variable/clauses activity
  // updates.
  decision_policy_->MaybeEnablePhaseSaving(/*save_phase=*/false);

  RETURN_IF_FALSE(implication_graph_->RemoveDuplicatesAndFixedVariables());
  RETURN_IF_FALSE(DetectEquivalencesAndStamp(
      params_.inprocessing_use_transitive_reduction(), log_round_info));
  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
  RETURN_IF_FALSE(LevelZeroPropagate());
  if (time_limit_->LimitReached()) return true;

  // Probing.
  //
  // TODO(user): right now we can't run probing if the solver is configured
  // with assumptions. Fix.
  if (params_.inprocessing_probing_dtime() > 0.0 &&
      sat_solver_->AssumptionLevel() == 0) {
    const double saved_wtime = wall_timer.Get();
    ProbingOptions probing_options;
    probing_options.log_info = log_round_info;
    // Tuning for solving very easy problems very fast: do not spend more than
    // 10% of the total elapsed time in this single probing round.
    probing_options.deterministic_limit =
        std::min(params_.inprocessing_probing_dtime(),
                 time_limit_->GetElapsedDeterministicTime() / 10);
    probing_options.extract_binary_clauses = true;
    RETURN_IF_FALSE(failed_literal_probing_->DoOneRound(probing_options));
    probing_time += wall_timer.Get() - saved_wtime;
  }
  if (time_limit_->LimitReached()) return LevelZeroPropagate();

  RETURN_IF_FALSE(DetectEquivalencesAndStamp(
      params_.inprocessing_use_transitive_reduction(), log_round_info));
  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
  RETURN_IF_FALSE(LevelZeroPropagate());
  if (time_limit_->LimitReached()) return true;

  RETURN_IF_FALSE(stamping_simplifier_->DoOneRound(log_round_info));
  if (time_limit_->LimitReached()) return LevelZeroPropagate();
  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
  RETURN_IF_FALSE(LevelZeroPropagate());
  if (time_limit_->LimitReached()) return true;

  if (params_.inprocessing_minimization_dtime() > 0.0) {
    RETURN_IF_FALSE(vivifier_->MinimizeByPropagation(
        log_round_info,
        std::min(params_.inprocessing_minimization_dtime(),
                 time_limit_->GetElapsedDeterministicTime() / 10)));
  }
  if (time_limit_->LimitReached()) return LevelZeroPropagate();

  // TODO(user): Think about the right order in this function.
  if (params_.inprocessing_use_congruence_closure()) {
    RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
    RETURN_IF_FALSE(implication_graph_->RemoveDuplicatesAndFixedVariables());
    RETURN_IF_FALSE(congruence_closure_->DoOneRound(log_round_info));
  }
  if (time_limit_->LimitReached()) return LevelZeroPropagate();

  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));
  RETURN_IF_FALSE(SubsumeAndStrenghtenRound(log_round_info));
  RETURN_IF_FALSE(RemoveFixedAndEquivalentVariables(log_round_info));

  // TODO(user): try to enable these? The problem is that we can only remove
  // variables not used in the non-pure SAT part of a model.
  if (/*DISABLES_CODE*/ (false)) {
    blocked_clause_simplifier_->DoOneRound(log_round_info);
    RETURN_IF_FALSE(bounded_variable_elimination_->DoOneRound(log_round_info));
  }
  RETURN_IF_FALSE(LevelZeroPropagate());
  if (time_limit_->LimitReached()) return true;

  if (params_.inprocessing_use_sat_sweeping()) {
    auto inner_model_inprocessing = [&](Model* inner_model) {
      inner_model->GetOrCreate<SatParameters>()
          ->set_inprocessing_use_sat_sweeping(false);
      inner_model->GetOrCreate<Inprocessing>()->InprocessingRound();
    };
    RETURN_IF_FALSE(
        equivalence_sat_sweeping_->DoOneRound(inner_model_inprocessing));
    RETURN_IF_FALSE(LevelZeroPropagate());
  }
  sat_solver_->AdvanceDeterministicTime(time_limit_);
  total_dtime_ += time_limit_->GetElapsedDeterministicTime() - start_dtime;
  if (log_info) {
    const int num_fixed = trail_->Index();
    const int num_equiv = implication_graph_->num_current_equivalences() / 2;

    FORCED_SOLVER_LOG(
        logger_, "Inprocessing.", " fixed:", FormatCounter(trail_->Index()),
        " equiv:", FormatCounter(num_equiv), " left:",
        FormatCounter(sat_solver_->NumVariables() - num_fixed - num_equiv),
        " binary:",
        FormatCounter(implication_graph_->ComputeNumImplicationsForLog()),
        " clauses:",
        FormatCounter(clause_manager_->num_watched_clauses() -
                      clause_manager_->num_removable_clauses()),
        "|", FormatCounter(clause_manager_->num_removable_clauses()), "|",
        FormatCounter(sat_solver_->counters().num_deleted_clauses), "|",
        FormatCounter(sat_solver_->num_failures()),
        " minimization:", FormatCounter(vivifier_->last_num_vivified()), "|",
        FormatCounter(vivifier_->last_num_literals_removed()),
        " dtime:", time_limit_->GetElapsedDeterministicTime() - start_dtime,
        " wtime:", wall_timer.Get(),
        " np_wtime:", (wall_timer.Get() - probing_time));
  }

  DCHECK_EQ(sat_solver_->CurrentDecisionLevel(), 0);
  return true;
}

#undef RETURN_IF_FALSE

bool Inprocessing::MoreFixedVariableToClean() const {
  const int64_t new_num_fixed_variables = trail_->Index();
  return last_num_fixed_variables_ < new_num_fixed_variables;
}

bool Inprocessing::MoreRedundantVariableToClean() const {
  const int64_t new_num_redundant_literals =
      implication_graph_->num_redundant_literals();
  return last_num_redundant_literals_ < new_num_redundant_literals;
}

bool Inprocessing::LevelZeroPropagate() {
  CHECK_EQ(sat_solver_->CurrentDecisionLevel(), 0);
  clause_manager_->AttachAllClauses();
  if (!sat_solver_->Propagate()) {
    // This adds the UNSAT proof to the LRAT handler, if any.
    sat_solver_->ProcessCurrentConflict();
    return false;
  }
  return true;
}

// It makes sense to do the pre-stamping right after the equivalence detection
// since it needs a DAG and can detect extra failed literals.
bool Inprocessing::DetectEquivalencesAndStamp(bool use_transitive_reduction,
                                              bool log_info) {
  if (!LevelZeroPropagate()) return false;
  implication_graph_->RemoveFixedVariables();
  if (!implication_graph_->IsDag()) {
    // TODO(user): consider doing the transitive reduction after each SCC.
    // It might be slow but we could try to make it more incremental to
    // compensate and it should allow further reduction.
    if (!implication_graph_->DetectEquivalences(log_info)) return false;
    if (!LevelZeroPropagate()) return false;
    if (use_transitive_reduction) {
      if (!implication_graph_->ComputeTransitiveReduction(log_info)) {
        return false;
      }
      if (!LevelZeroPropagate()) return false;
    }
  }

  if (!stamping_simplifier_->ComputeStampsForNextRound(log_info)) return false;
  return LevelZeroPropagate();
}

bool Inprocessing::RemoveFixedAndEquivalentVariables(bool log_info) {
  // Preconditions.
  //
  // TODO(user): The level zero is required because we remove fixed variables
  // but if we split this into two functions, we could rewrite clauses at any
  // level.
  CHECK_EQ(sat_solver_->CurrentDecisionLevel(), 0);
  if (!LevelZeroPropagate()) return false;

  // Start the round.
  WallTimer wall_timer;
  wall_timer.Start();

  int64_t num_removed_literals = 0;
  int64_t num_inspected_literals = 0;

  // We use a huge "limit" in case we have some bad interactions and we need to
  // loop often to reach the fixed point.
  DeterministicTimer<{.scale = 4.4e-09, .offset = 5.1e-08}> timer(time_limit_);
  while (num_inspected_literals < 1e10) {
    // Test if some work is needed.
    //
    // TODO(user): If only new fixed variables are there, we can use a faster
    // function. We should also merge the code with the deletion code in
    // sat_solver.cc, but that requires some refactoring of the dependencies
    // between files.
    const int64_t new_num_redundant_literals =
        implication_graph_->num_redundant_literals();
    const int64_t new_num_fixed_variables = trail_->Index();
    if (last_num_redundant_literals_ == new_num_redundant_literals &&
        last_num_fixed_variables_ == new_num_fixed_variables) {
      timer.Advance(num_inspected_literals);
      return true;
    }
    last_num_fixed_variables_ = new_num_fixed_variables;
    last_num_redundant_literals_ = new_num_redundant_literals;

    // We need this temporary vector for the LRAT proof settings, otherwise
    // we could just have done an in-place transformation.
    std::vector<Literal> new_clause;

    // Used to mark clause literals.
    const int num_literals(sat_solver_->NumVariables() * 2);
    util_intops::StrongVector<LiteralIndex, bool> marked(num_literals, false);
    num_inspected_literals += num_literals;

    clause_manager_->DeleteRemovedClauses();
    clause_manager_->DetachAllClauses();
    for (SatClause* const clause :
         clause_manager_->AllMutableClausesInCreationOrder()) {
      bool removed = false;
      bool need_rewrite = false;

      // We first do a loop to see if there is anything to do.
      for (const Literal l : clause->AsSpan()) {
        if (assignment_.LiteralIsTrue(l)) {
          clause_manager_->LazyDelete(clause,
                                      DeletionSourceForStat::FIXED_AT_TRUE);
          num_removed_literals += clause->size();
          removed = true;
          break;
        }
        if (assignment_.LiteralIsFalse(l) ||
            implication_graph_->IsRedundant(l)) {
          need_rewrite = true;
          break;
        }
      }

      num_inspected_literals += clause->size();
      if (removed || !need_rewrite) continue;
      num_inspected_literals += clause->size();

      // Rewrite the clause.
      new_clause.clear();
      tmp_proof_.clear();
      for (const Literal l : clause->AsSpan()) {
        const Literal r = implication_graph_->RepresentativeOf(l);
        if (lrat_proof_handler_ != nullptr) {
          if (!marked[r] && assignment_.LiteralIsFalse(r)) {
            tmp_proof_.push_back(ClausePtr(r.Negated()));
          }
          if (r != l) {
            if (assignment_.LiteralIsFalse(l)) {
              tmp_proof_.push_back(ClausePtr(l.Negated()));
            } else {
              tmp_proof_.push_back(ClausePtr(l.Negated(), r));
            }
          }
        }
        if (marked[r] || assignment_.LiteralIsFalse(r)) {
          continue;
        }
        if (marked[r.NegatedIndex()] || assignment_.LiteralIsTrue(r)) {
          clause_manager_->LazyDelete(
              clause, DeletionSourceForStat::CONTAINS_L_AND_NOT_L);
          num_removed_literals += clause->size();
          removed = true;
          break;
        }
        marked[r] = true;
        new_clause.push_back(r);
      }

      // Restore marked.
      for (const Literal l : new_clause) marked[l] = false;
      if (removed) continue;

      if (lrat_proof_handler_ != nullptr) {
        tmp_proof_.push_back(ClausePtr(clause));
      }
      num_removed_literals += clause->size() - new_clause.size();
      if (!clause_manager_->InprocessingRewriteClause(clause, new_clause,
                                                      tmp_proof_)) {
        return false;
      }
    }

    // If clauses became binary, make sure to clean up the relevant implication
    // lists. This should be fast in all cases since it is incremental.
    //
    // Tricky: This might fix more variables in some corner cases, so we need to
    // loop to reach the "fixed point" and maintain the invariant that no clause
    // contain fixed variables.
    if (!implication_graph_->RemoveDuplicatesAndFixedVariables()) return false;
  }
  timer.Advance(num_inspected_literals);

  // Invariant. There should be no clauses with fixed or redundant variables
  // left.
  if (DEBUG_MODE) {
    const auto& assignment = trail_->Assignment();
    for (const SatClause* const clause :
         clause_manager_->AllClausesInCreationOrder()) {
      for (const Literal lit : clause->AsSpan()) {
        CHECK(!assignment.LiteralIsAssigned(lit));
        CHECK(!implication_graph_->IsRedundant(lit));
      }
    }
  }

  LOG_IF(INFO, log_info) << "Cleanup. num_removed_literals: "
                         << num_removed_literals
                         << " wtime: " << wall_timer.Get();

  return true;
}

// TODO(user): Use better work limits, see SAT09.CRAFTED.ramseycube.Q3inK12
//
// TODO(user): Be more incremental, each time a clause is added/reduced track
// which literals are impacted? Also try to do orthogonal reductions from one
// round to the next.
bool Inprocessing::SubsumeAndStrenghtenRound(bool log_info) {
  WallTimer wall_timer;
  wall_timer.Start();
  DeterministicTimer2<{.scale1 = 4.4e-09, .scale2 = 5.1e-09, .offset = 3.3e-08}>
      timer(time_limit_);

  int64_t num_subsumed_clauses = 0;
  int64_t num_removed_literals = 0;
  int64_t num_inspected_signatures = 0;
  int64_t num_inspected_literals = 0;

  // We need this temporary vector for the LRAT proof settings, otherwise
  // we could just have done an in-place transformation.
  std::vector<Literal> new_clause;

  // This function needs the watcher to be detached as we might remove some
  // of the watched literals.
  //
  // TODO(user): We could do that only if we do some reduction, but this is
  // quite fast though.
  clause_manager_->DeleteRemovedClauses();
  clause_manager_->DetachAllClauses();

  // Process clauses by increasing sizes.
  // TODO(user): probably faster without the size indirection.
  std::vector<SatClause*> clauses_copy(
      clause_manager_->AllMutableClausesInCreationOrder().begin(),
      clause_manager_->AllMutableClausesInCreationOrder().end());
  {
    const size_t n = clauses_copy.size();
    DeterministicTimer<{.scale = 9.7e-09, .offset = 1.8e-07}> sort_timer(
        time_limit_, n * absl::bit_width(n));
    absl::c_stable_sort(clauses_copy,
                        [](const SatClause* a, const SatClause* b) {
                          return a->size() < b->size();
                        });
  }
  absl::Span<SatClause*> clauses = absl::MakeSpan(clauses_copy);

  // Used to mark clause literals.
  const LiteralIndex num_literals(sat_solver_->NumVariables() * 2);
  SparseBitset<LiteralIndex> marked(num_literals);

  // Clause index in clauses.
  // TODO(user): Storing signatures here might be faster?
  util_intops::StrongVector<LiteralIndex, absl::InlinedVector<int, 6>>
      one_watcher(num_literals.value());

  // Clause signatures in the same order as clauses.
  std::vector<uint64_t> signatures(clauses.size());

  absl::flat_hash_set<int> delayed_to_subsume;
  std::vector<SatClause*> unary_or_binary;

  // Literals which can be removed, and the reason why.
  std::vector<std::pair<Literal, int>> candidates_for_removal;

  // A full round can take many seconds on large clause databases, so we need
  // to periodically check the time limit to stop promptly.
  TimeLimitCheckEveryNCalls time_limit_check(100, time_limit_);
  for (int clause_index = 0; clause_index < clauses.size(); ++clause_index) {
    SatClause* const clause = clauses[clause_index];
    DCHECK(!SomeLiteralAreAssigned(trail_->Assignment(), clause->AsSpan()));

    // TODO(user): Better abort limit. We could also limit the watcher sizes and
    // never look at really long clauses. Note that for an easier
    // incrementality, it is better to reach some kind of completion so we know
    // what new stuff need to be done.
    if (num_inspected_literals + num_inspected_signatures > 1e9 ||
        time_limit_check.LimitReached()) {
      break;
    }

    // Check for subsumption, note that this currently ignores all clauses in
    // the binary implication graphs. Stamping is doing some of that (and some
    // also happen during probing), but we could consider only direct
    // implications here and be a bit more exhaustive than what stamping does
    // with them (at least for nodes with many incoming and outgoing
    // implications).
    //
    // TODO(user): Do some reduction using binary clauses. Note that only
    // clauses that never propagated since last round need to be checked for
    // binary subsumption.

    // Compute hash and mark literals.
    uint64_t signature = 0;
    marked.ResetAllToFalse();
    for (const Literal l : clause->AsSpan()) {
      marked.Set(l.Index());
      signature |= (uint64_t{1} << (l.Variable().value() % 64));
    }

    // Look for clauses that subsume this one. Note that because we inspect
    // all one watcher lists for the literals of this clause, if a clause is
    // included inside this one, it must appear in one of these lists.
    bool removed = false;
    candidates_for_removal.clear();
    const uint64_t mask = ~signature;
    for (const Literal l : clause->AsSpan()) {
      num_inspected_signatures += one_watcher[l].size();
      for (const int i : one_watcher[l]) {
        if ((mask & signatures[i]) != 0) continue;

        bool subsumed = true;
        bool strengthen = true;
        LiteralIndex to_remove = kNoLiteralIndex;
        num_inspected_literals += clauses[i]->size();
        for (const Literal o : clauses[i]->AsSpan()) {
          if (!marked[o]) {
            subsumed = false;
            if (to_remove == kNoLiteralIndex && marked[o.NegatedIndex()]) {
              to_remove = o.NegatedIndex();
            } else {
              strengthen = false;
              break;
            }
          }
        }
        if (subsumed) {
          ++num_subsumed_clauses;
          num_removed_literals += clause->size();
          clause_manager_->LazyDelete(
              clause, DeletionSourceForStat::SUBSUMPTION_INPROCESSING);
          removed = true;
          break;
        }
        if (strengthen) {
          CHECK_NE(kNoLiteralIndex, to_remove);
          candidates_for_removal.emplace_back(Literal(to_remove), i);
        }
      }
      if (removed) break;
    }
    if (removed) continue;

    // For strengthening we also need to check the negative watcher lists.
    for (const Literal l : clause->AsSpan()) {
      num_inspected_signatures += one_watcher[l.NegatedIndex()].size();
      for (const int i : one_watcher[l.NegatedIndex()]) {
        if ((mask & signatures[i]) != 0) continue;

        bool strengthen = true;
        num_inspected_literals += clauses[i]->size();
        for (const Literal o : clauses[i]->AsSpan()) {
          if (o == l.Negated()) continue;
          if (!marked[o]) {
            strengthen = false;
            break;
          }
        }
        if (strengthen) {
          candidates_for_removal.emplace_back(l, i);
        }
      }
    }

    // Any literal here can be removed, but afterwards the others might not.
    // So we re-check each potential removal one by one.
    for (const auto [target_lit, resolvant_index] : candidates_for_removal) {
      // Check if this is still a valid resolvent.
      const SatClause* resolvant = clauses[resolvant_index];
      if (resolvant->size() > clause->size()) continue;
      if (!marked[target_lit]) continue;
      bool skip = false;
      for (const Literal l : resolvant->AsSpan()) {
        if (l == target_lit.Negated()) continue;
        if (!marked[l]) skip = true;
      }
      if (skip) continue;

      // We properly checked that target_lit appears in clause and negatively in
      // resolvent (precondition). And also that all other literals of resolvent
      // appear in clause. We can remove target_lit.
      new_clause.clear();
      for (const Literal l : clause->AsSpan()) {
        if (l == target_lit) continue;
        new_clause.push_back(l);
      }
      marked.Clear(target_lit);
      CHECK_EQ(new_clause.size() + 1, clause->size());

      // The resolvent is now subsumed by the strengthened clause.
      if (resolvant->size() == clause->size()) {
        // The resolvent was already kept forever and is subsumed by this clause
        // so it makes sense to just keep it instead.
        clause_manager_->KeepClauseForever(clause);
        delayed_to_subsume.insert(resolvant_index);
      }

      num_removed_literals += clause->size() - new_clause.size();
      if (lrat_proof_handler_ != nullptr) {
        // The id shouldn't change, this is just a rewrite.
        lrat_proof_handler_->RewriteClause(
            ClausePtr(clause), new_clause,
            {ClausePtr(resolvant), ClausePtr(clause)});
      }
      clause_manager_->InprocessingTemporaryRewrite(clause, new_clause);
      if (new_clause.empty()) return false;  // UNSAT

      // Recompute signature.
      signature = 0;
      for (const Literal l : clause->AsSpan()) {
        signature |= (uint64_t{1} << (l.Variable().value() % 64));
      }
    }

    if (clause->size() <= 2) {
      // We will later "promote" them, but for now we keep them around
      // to keep subsuming with them!
      unary_or_binary.push_back(clause);
      CHECK(!clause_manager_->IsRemovable(clause));
    }

    // Register one literal to watch. Any literal works, but we choose the
    // smallest list.
    //
    // TODO(user): No need to add this clause if we know it cannot subsume
    // any new clause since last round. i.e. unchanged clauses that do not
    // contain any literals of newly added clauses do not need to be added
    // here. We can track two bitsets in LiteralWatchers via a register
    // mechanism:
    // - literals of newly watched clauses since last clear.
    // - literals of reduced clauses since last clear.
    //
    // Important: we can only use this clause to subsume/strengthen others if
    // it cannot be deleted later.
    if (!clause_manager_->IsRemovable(clause)) {
      int min_size = kint32max;
      LiteralIndex min_literal = kNoLiteralIndex;
      for (const Literal l : clause->AsSpan()) {
        if (one_watcher[l].size() < min_size) {
          min_size = one_watcher[l].size();
          min_literal = l.Index();
        }
      }

      // TODO(user): We could/should sort the literals in this clause by
      // using literals that appear in a small number of clauses first so that
      // we maximize the chance of early abort in the critical loops above.
      //
      // TODO(user): We could also move the watched literal first so we always
      // skip it.
      signatures[clause_index] = signature;
      one_watcher[min_literal].push_back(clause_index);
    }
  }

  // Remove all elements in "delayed_to_subsume". Note that even if the order is
  // non-deterministic, this should not matter, as we just remove clauses.
  //
  // TODO(user): maybe we could have done that as we discovered them, but
  // then the one_watcher might contain empty clauses, and we have to deal with
  // that.
  for (const int index : delayed_to_subsume) {
    SatClause* clause = clauses[index];
    if (clause->size() <= 2) continue;
    ++num_subsumed_clauses;
    num_removed_literals += clause->size();
    clause_manager_->LazyDelete(
        clause, DeletionSourceForStat::SUBSUMPTION_INPROCESSING);
  }

  // Convert unary and binary clauses once all clauses have been processed.
  for (SatClause* clause : unary_or_binary) {
    if (!clause_manager_->InprocessingCleanUpUnaryOrBinaryClause(clause)) {
      return false;
    }
  }

  // We might have fixed variables, finish the propagation.
  if (!LevelZeroPropagate()) return false;

  timer.Advance(num_inspected_signatures, num_inspected_literals);
  LOG_IF(INFO, log_info) << "Subsume. num_removed_literals: "
                         << FormatCounter(num_removed_literals)
                         << " num_subsumed: "
                         << FormatCounter(num_subsumed_clauses) << " dtime: "
                         << timer.dtime(num_inspected_signatures,
                                        num_inspected_literals)
                         << " wtime: " << wall_timer.Get();
  return true;
}

bool StampingSimplifier::DoOneRound(bool log_info) {
  WallTimer wall_timer;
  wall_timer.Start();
  DeterministicTimer<{.scale = 6.8e-09, .offset = 5.9e-09}> timer(time_limit_);

  work_done_ = 0;
  num_subsumed_clauses_ = 0;
  num_removed_literals_ = 0;
  num_fixed_ = 0;

  if (implication_graph_->IsEmpty()) return true;

  if (!stamps_are_already_computed_) {
    // We need a DAG so that we don't have cycles while we sample the tree.
    // TODO(user): We could probably deal with it if needed so that we don't
    // need to do equivalence detection each time we want to run this.
    implication_graph_->RemoveFixedVariables();
    if (!implication_graph_->DetectEquivalences(log_info)) return true;
    SampleTreeAndFillParent();
    if (!ComputeStamps()) return false;
  }
  stamps_are_already_computed_ = false;
  if (!ProcessClauses()) return false;

  // Note that num_removed_literals_ does not count the literals of the subsumed
  // clauses.
  timer.Advance(work_done_);
  LOG_IF(INFO, log_info) << "Stamping. num_removed_literals: "
                         << num_removed_literals_
                         << " num_subsumed: " << num_subsumed_clauses_
                         << " num_fixed: " << num_fixed_
                         << " dtime: " << timer.dtime(work_done_)
                         << " wtime: " << wall_timer.Get();
  return true;
}

bool StampingSimplifier::ComputeStampsForNextRound(bool log_info) {
  WallTimer wall_timer;
  wall_timer.Start();
  work_done_ = 0;
  num_fixed_ = 0;

  if (implication_graph_->IsEmpty()) return true;

  implication_graph_->RemoveFixedVariables();
  if (!implication_graph_->DetectEquivalences(log_info)) return true;
  SampleTreeAndFillParent();
  if (!ComputeStamps()) return false;
  stamps_are_already_computed_ = true;

  LOG_IF(INFO, log_info) << "Prestamping."
                         << " num_fixed: " << num_fixed_
                         << " wtime: " << wall_timer.Get();
  return true;
}

void StampingSimplifier::SampleTreeAndFillParent() {
  const int size = implication_graph_->literal_size();
  CHECK(implication_graph_->IsDag());  // so we don't have cycles.
  DeterministicTimer<{.scale = 3.1e-08, .offset = 3.7e-07}> timer(time_limit_);
  parents_.resize(size);
  uint64_t total_tries = 0;
  for (LiteralIndex i(0); i < size; ++i) {
    parents_[i] = i;  // default.
    if (implication_graph_->IsRedundant(Literal(i))) continue;
    if (assignment_.LiteralIsAssigned(Literal(i))) continue;

    // TODO(user): Better algo to not select redundant parent.
    //
    // TODO(user): if parents_[x] = y, try not to have parents_[not(y)] = not(x)
    // because this is not as useful for the simplification power.
    //
    // TODO(user): More generally, we could sample a parent while probing so
    // that we consider all hyper binary implications (in the case we don't add
    // them to the implication graph already).
    for (int num_tries = 0; num_tries < 10; ++num_tries) {
      ++total_tries;
      // We look for a random lit that implies i. For that we take a random
      // literal in the direct implications of not(i) and reverse it.
      const LiteralIndex index =
          implication_graph_->RandomImpliedLiteral(Literal(i).Negated());
      if (index == kNoLiteralIndex) break;

      const Literal candidate = Literal(index).Negated();
      if (implication_graph_->IsRedundant(candidate)) continue;
      if (i == candidate.Index()) continue;

      // We found an interesting parent.
      parents_[i] = candidate.Index();
      break;
    }
  }
  timer.Advance(total_tries);
}

bool StampingSimplifier::ComputeStamps() {
  const int size = implication_graph_->literal_size();
  DeterministicTimer<{.scale = 5.5e-08, .offset = 6.5e-08}> timer(time_limit_);

  // Adjacency list representation of the parents_ tree.
  util_intops::StrongVector<LiteralIndex, int> sizes;
  util_intops::StrongVector<LiteralIndex, int> starts;
  std::vector<LiteralIndex> children;

  // Compute sizes.
  sizes.assign(size, 0);
  for (LiteralIndex i(0); i < size; ++i) {
    if (parents_[i] == i) continue;  // leaf.
    sizes[parents_[i]]++;
  }

  // Compute starts in the children_ vector for each node.
  starts.resize(size + 1);  // We use a sentinel.
  starts[LiteralIndex(0)] = 0;
  for (LiteralIndex i(1); i <= size; ++i) {
    starts[i] = starts[i - 1] + sizes[i - 1];
  }

  // Fill children. This messes up starts_.
  children.resize(size);
  for (LiteralIndex i(0); i < size; ++i) {
    if (parents_[i] == i) continue;  // leaf.
    children[starts[parents_[i]]++] = i;
  }

  // Reset starts to correct value.
  for (LiteralIndex i(0); i < size; ++i) {
    starts[i] -= sizes[i];
  }

  if (DEBUG_MODE) {
    CHECK_EQ(starts[LiteralIndex(0)], 0);
    for (LiteralIndex i(1); i <= size; ++i) {
      CHECK_EQ(starts[i], starts[i - 1] + sizes[i - 1]);
    }
  }

  // Perform a DFS from each root to compute the stamps.
  int64_t stamp = 0;
  first_stamps_.resize(size);
  last_stamps_.resize(size);
  marked_.assign(size, false);
  for (LiteralIndex i(0); i < size; ++i) {
    if (parents_[i] != i) continue;  // Not a root.
    DCHECK(!marked_[i]);
    const LiteralIndex tree_root = i;
    dfs_stack_.push_back(i);
    while (!dfs_stack_.empty()) {
      const LiteralIndex top = dfs_stack_.back();
      if (marked_[top]) {
        dfs_stack_.pop_back();
        last_stamps_[top] = stamp++;
        continue;
      }
      first_stamps_[top] = stamp++;
      marked_[top] = true;

      // Failed literal detection. If the negation of top is in the same
      // tree, we can fix the LCA of top and its negation to false.
      if (marked_[Literal(top).NegatedIndex()] &&
          first_stamps_[Literal(top).NegatedIndex()] >=
              first_stamps_[tree_root]) {
        // Find the LCA.
        const int first_stamp = first_stamps_[Literal(top).NegatedIndex()];
        LiteralIndex lca = top;
        while (first_stamps_[lca] > first_stamp) {
          lca = parents_[lca];
        }
        ++num_fixed_;
        if (lrat_proof_handler_ != nullptr) {
          tmp_proof_.clear();
          AppendImplicationChain(Literal(lca), Literal(top), tmp_proof_);
          AppendImplicationChain(Literal(lca), Literal(top).Negated(),
                                 tmp_proof_);
        }
        if (!clause_manager_->InprocessingFixLiteral(Literal(lca).Negated(),
                                                     tmp_proof_)) {
          return false;
        }
      }

      const int end = starts[top + 1];  // Ok with sentinel.
      for (int j = starts[top]; j < end; ++j) {
        DCHECK_NE(top, children[j]);    // We removed leaf self-loop.
        DCHECK(!marked_[children[j]]);  // This is a tree.
        dfs_stack_.push_back(children[j]);
      }
    }
  }
  DCHECK_EQ(stamp, 2 * size);
  timer.Advance(size);
  return true;
}

namespace {
class LratStampingHelper {
 public:
  void NewClause(absl::Span<const Literal> clause) {
    clause_ = clause;
    has_literals_to_remove_ = false;
  }

  void AddToRemove(int index, int reason, bool negated) {
    if (!has_literals_to_remove_) {
      has_literals_to_remove_ = true;
      status_.assign(clause_.size(), {0, 0, false, false});
    }
    status_[index].reason = reason;
    status_[index].negated = negated;
    status_[index].to_remove = true;
  }

  void AppendImplicationChains(
      absl::FunctionRef<void(Literal, Literal, bool)> append_chain) {
    if (!has_literals_to_remove_) return;
    // The proof for removing a literal 'a' can depend on another removed
    // literal 'b'. In this case, the proof that 'b' can be removed must appear
    // before the one for 'a'. To ensure this we process them in topological
    // order.
    for (const Status& status : status_) {
      if (status.to_remove && status_[status.reason].to_remove) {
        status_[status.reason].num_children++;
      }
    }
    reverse_removal_order_.clear();
    for (int i = 0; i < status_.size(); ++i) {
      if (status_[i].to_remove && status_[i].num_children == 0) {
        reverse_removal_order_.push_back(i);
      }
    }
    int num_visited = 0;
    while (num_visited < reverse_removal_order_.size()) {
      int parent = status_[reverse_removal_order_[num_visited++]].reason;
      if (--status_[parent].num_children == 0) {
        reverse_removal_order_.push_back(parent);
      }
    }
    for (int i = reverse_removal_order_.size() - 1; i >= 0; --i) {
      const int index = reverse_removal_order_[i];
      const Status& status = status_[index];
      DCHECK(status.to_remove);
      if (status.negated) {
        append_chain(clause_[status.reason].Negated(), clause_[index].Negated(),
                     /*reversed=*/false);
      } else {
        append_chain(clause_[index], clause_[status.reason], /*reversed=*/true);
      }
    }
  }

 private:
  // The status of each literal in the current clause. The fields other than
  // `to_remove` are only used when `to_remove` is true.
  struct Status {
    // The index in the clause of the other literal explaining why this literal
    // can be removed.
    int reason;
    // The number of literals which must be removed after this one.
    int num_children;
    // If false, the proof for removing the literal is "literal => ... =>
    // clause[reason]" (reversed). If true, it is "not(clause[reason]) =>
    // not(literal)" (not reversed). These are not equivalent in practice
    // because the StampingSimplifier's parents_ tree (used to find the
    // intermediate literals in the chain) may contain an implication but not
    // its contrapositive.
    bool negated;
    // Whether the literal can be removed.
    bool to_remove;
  };

  absl::Span<const Literal> clause_;
  bool has_literals_to_remove_;
  // Same size as `clause_`, initialized lazily.
  std::vector<Status> status_;
  // The index of the literals to remove in `clause_`, in reverse removal order.
  std::vector<int> reverse_removal_order_;
};
}  // namespace

bool StampingSimplifier::ProcessClauses() {
  struct Entry {
    int i;            // Index in the clause.
    bool is_negated;  // Corresponds to clause[i] or clause[i].Negated();
    int start;        // Note that all start stamps are different.
    int end;
    bool operator<(const Entry& o) const { return start < o.start; }
  };
  std::vector<int> to_remove;
  std::vector<Literal> new_clause;
  std::vector<Entry> entries;
  LratStampingHelper lrat_helper;

  clause_manager_->DeleteRemovedClauses();
  clause_manager_->DetachAllClauses();
  tmp_proof_.clear();
  int64_t next_time_limit_check_work = 0;
  for (SatClause* const clause :
       clause_manager_->AllMutableClausesInCreationOrder()) {
    if (work_done_ >= next_time_limit_check_work) {
      if (time_limit_->LimitReached()) break;
      next_time_limit_check_work = work_done_ + 100'000;
    }
    const auto span = clause->AsSpan();
    if (span.empty()) continue;

    // Note that we might fix literals as we perform the loop here, so we do
    // need to deal with them.
    //
    // For a and b in the clause, if not(a) => b is present, then the clause is
    // subsumed. If a => b, then a can be removed, and if not(a) => not(b) then
    // b can be removed. Nothing can be done if a => not(b).
    entries.clear();
    for (int i = 0; i < span.size(); ++i) {
      if (assignment_.LiteralIsTrue(span[i])) {
        clause_manager_->LazyDelete(clause,
                                    DeletionSourceForStat::FIXED_AT_TRUE);
        break;
      }
      if (assignment_.LiteralIsFalse(span[i])) continue;
      entries.push_back(
          {i, false, first_stamps_[span[i]], last_stamps_[span[i]]});
      entries.push_back({i, true, first_stamps_[span[i].NegatedIndex()],
                         last_stamps_[span[i].NegatedIndex()]});
    }
    if (clause->IsRemoved()) continue;

    // The sort should be dominant.
    if (!entries.empty()) {
      const size_t n = entries.size();
      work_done_ += n * absl::bit_width(n);
      std::sort(entries.begin(), entries.end());
    }

    Entry top_entry;
    top_entry.end = -1;  // Sentinel.
    to_remove.clear();
    if (lrat_proof_handler_ != nullptr) {
      lrat_helper.NewClause(span);
    }
    for (const Entry& e : entries) {
      if (e.end < top_entry.end) {
        // We found an implication: top_entry => this entry.
        const Literal lhs = top_entry.is_negated ? span[top_entry.i].Negated()
                                                 : span[top_entry.i];
        const Literal rhs = e.is_negated ? span[e.i].Negated() : span[e.i];
        DCHECK(ImplicationIsInTree(lhs, rhs));

        if (top_entry.is_negated != e.is_negated) {
          // Failed literal?
          if (top_entry.i == e.i) {
            ++num_fixed_;
            if (top_entry.is_negated) {
              // not(span[i]) => span[i] so span[i] true.
              // And the clause is satisfied (so we count it as subsumed).
              if (lrat_proof_handler_ != nullptr) {
                tmp_proof_.clear();
                AppendImplicationChain(lhs, rhs, tmp_proof_);
              }
              if (!clause_manager_->InprocessingFixLiteral(span[top_entry.i],
                                                           tmp_proof_)) {
                return false;
              }
            } else {
              // span[i] => not(span[i]) so span[i] false.
              if (lrat_proof_handler_ != nullptr) {
                tmp_proof_.clear();
                AppendImplicationChain(lhs, rhs, tmp_proof_);
              }
              if (!clause_manager_->InprocessingFixLiteral(
                      span[top_entry.i].Negated(), tmp_proof_)) {
                return false;
              }
              to_remove.push_back(top_entry.i);
              continue;
            }
          }

          // not(a) => b : subsumption.
          // a => not(b), we cannot deduce anything, but it might make sense
          // to see if not(b) implies anything instead of just keeping
          // top_entry. See TODO below.
          if (top_entry.is_negated) {
            num_subsumed_clauses_++;

            // TODO(user): For structural purposes, we should make sure the
            // binary clause that subsumes this is added to the binary graph...
            clause_manager_->LazyDelete(
                clause, DeletionSourceForStat::SUBSUMPTION_INPROCESSING);
            break;
          }
        } else {
          CHECK_NE(top_entry.i, e.i);
          if (top_entry.is_negated) {
            // not(a) => not(b), we can remove b.
            to_remove.push_back(e.i);
            if (lrat_proof_handler_ != nullptr) {
              lrat_helper.AddToRemove(e.i, top_entry.i, /*negated=*/true);
            }
          } else {
            // a => b, we can remove a.
            //
            // TODO(user): Note that it is okay to still use top_entry, but we
            // might miss the removal of b if b => c. Also the paper does things
            // differently. Make sure we don't miss any simplification
            // opportunities by not changing top_entry. Same in the other
            // branches.
            to_remove.push_back(top_entry.i);
            if (lrat_proof_handler_ != nullptr) {
              lrat_helper.AddToRemove(top_entry.i, e.i, /*negated=*/false);
            }
          }
        }
      } else {
        top_entry = e;
      }
    }

    if (clause->IsRemoved()) continue;

    // Strengthen the clause.
    if (!to_remove.empty() || entries.size() < span.size()) {
      new_clause.clear();
      gtl::STLSortAndRemoveDuplicates(&to_remove);
      tmp_proof_.clear();
      int to_remove_index = 0;
      for (int i = 0; i < span.size(); ++i) {
        if (to_remove_index < to_remove.size() &&
            i == to_remove[to_remove_index]) {
          ++to_remove_index;
          continue;
        }
        if (assignment_.LiteralIsTrue(span[i])) {
          clause_manager_->LazyDelete(clause,
                                      DeletionSourceForStat::FIXED_AT_TRUE);
          continue;
        }
        if (assignment_.LiteralIsFalse(span[i])) {
          if (lrat_proof_handler_ != nullptr) {
            tmp_proof_.push_back(ClausePtr(span[i].Negated()));
          }
          continue;
        }
        new_clause.push_back(span[i]);
      }
      if (lrat_proof_handler_ != nullptr) {
        lrat_helper.AppendImplicationChains(
            [&](Literal a, Literal b, bool reversed) {
              AppendImplicationChain(a, b, tmp_proof_, reversed);
            });
        tmp_proof_.push_back(ClausePtr(clause));
      }
      num_removed_literals_ += span.size() - new_clause.size();
      if (!clause_manager_->InprocessingRewriteClause(clause, new_clause,
                                                      tmp_proof_)) {
        return false;
      }
    }
  }
  return true;
}

void StampingSimplifier::AppendImplicationChain(Literal a, Literal b,
                                                std::vector<ClausePtr>& chain,
                                                bool reversed) {
  const int initial_size = chain.size();
  Literal l = b;
  while (l != a) {
    chain.push_back(ClausePtr(Literal(parents_[l]).Negated(), Literal(l)));
    l = Literal(parents_[l]);
  }
  if (!reversed) {
    std::reverse(tmp_proof_.begin() + initial_size, tmp_proof_.end());
  }
}

void BlockedClauseSimplifier::DoOneRound(bool log_info) {
  WallTimer wall_timer;
  wall_timer.Start();

  // Avoid doing too much work here on large problems.
  constexpr double kDeterministicTimeBudget = 20.0;
  const double start_dtime = time_limit_->GetElapsedDeterministicTime();
  dtime_limit_ = start_dtime + kDeterministicTimeBudget;

  num_blocked_clauses_ = 0;
  num_inspected_literals_ = 0;
  num_inspected_clauses_ = 0;

  InitializeForNewRound();

  while (!time_limit_->LimitReached() && !queue_.empty()) {
    const Literal l = queue_.front();
    in_queue_[l] = false;
    queue_.pop_front();

    // Note that we still want to empty the queue.
    if (!DtimeBudgetExhausted()) ProcessLiteral(l);
  }

  // Release some memory.
  literal_to_clauses_.clear();

  log_info |= VLOG_IS_ON(2);
  LOG_IF(INFO, log_info) << "Blocked clause. num_blocked_clauses: "
                         << num_blocked_clauses_ << " dtime: "
                         << time_limit_->GetElapsedDeterministicTime() -
                                start_dtime
                         << " wtime: " << wall_timer.Get();
}

void BlockedClauseSimplifier::InitializeForNewRound() {
  clauses_.clear();
  clause_manager_->DeleteRemovedClauses();
  clause_manager_->DetachAllClauses();
  for (const SatClause* const c :
       clause_manager_->AllClausesInCreationOrder()) {
    // We ignore redundant clauses. This shouldn't cause any validity issue.
    if (clause_manager_->IsRemovable(c)) continue;

    clauses_.push_back(c);
  }
  const int num_literals = clause_manager_->literal_size();

  // TODO(user): process in order of increasing number of clauses that contain
  // not(l)?
  in_queue_.assign(num_literals, true);
  for (LiteralIndex l(0); l < num_literals; ++l) {
    queue_.push_back(Literal(l));
  }

  marked_.resize(num_literals);
  DCHECK(
      std::all_of(marked_.begin(), marked_.end(), [](bool b) { return !b; }));

  // TODO(user): because we don't create new clauses here we can use a flat
  // vector for literal_to_clauses_.
  DeterministicTimer<{.scale = 1.3e-08}> timer(time_limit_);
  int64_t num_inspected_literals = 0;
  literal_to_clauses_.clear();
  literal_to_clauses_.resize(num_literals);
  for (ClauseIndex i(0); i < clauses_.size(); ++i) {
    for (const Literal l : clauses_[i]->AsSpan()) {
      literal_to_clauses_[l].push_back(i);
    }
    num_inspected_literals += clauses_[i]->size();
  }
  timer.Advance(num_inspected_literals);
}

void BlockedClauseSimplifier::ProcessLiteral(Literal current_literal) {
  if (assignment_.LiteralIsAssigned(current_literal)) return;
  if (implication_graph_->IsRemoved(current_literal)) return;

  DeterministicTimer2<{.scale1 = 1.3e-08, .scale2 = 1.3e-08}> timer(
      time_limit_);
  const auto advance_dtime = [&]() {
    timer.Advance(num_inspected_literals_, num_inspected_clauses_);
    num_inspected_literals_ = 0;
    num_inspected_clauses_ = 0;
  };

  // We want to check first that this clause will resolve to trivial clauses
  // with all binaries containing not(current_literal). So mark all literals l
  // so that current_literal => l.
  //
  // TODO(user): We do not need to redo that each time we reprocess
  // current_literal.
  //
  // TODO(user): Ignore redundant literals. That might require pushing
  // equivalence to the postsolve stack though. Better to simply remove
  // these equivalences if we are allowed to and update the postsolve then.
  //
  // TODO(user): Make this work in the presence of at-most-ones.
  int num_binary = 0;
  const std::vector<Literal>& implications =
      implication_graph_->DirectImplications(current_literal);
  for (const Literal l : implications) {
    if (l == current_literal) continue;
    ++num_binary;
    marked_[l] = true;
  }

  // TODO(user): We could also mark a small clause containing
  // current_literal.Negated(), and make sure we only include in
  // clauses_to_process clauses that resolve trivially with that clause.
  std::vector<ClauseIndex> clauses_to_process;
  for (const ClauseIndex i : literal_to_clauses_[current_literal]) {
    ++num_inspected_clauses_;
    if (clauses_[i]->IsRemoved()) continue;

    // Blocked with respect to binary clauses only? All marked binaries should
    // have their negation in clause.
    //
    // TODO(user): Abort if size left is too small.
    if (num_binary > 0) {
      if (clauses_[i]->size() <= num_binary) continue;
      int num_with_negation_marked = 0;
      for (const Literal l : clauses_[i]->AsSpan()) {
        if (l == current_literal) continue;
        if (marked_[l.NegatedIndex()]) {
          ++num_with_negation_marked;
        }
      }
      num_inspected_literals_ += clauses_[i]->size();
      if (num_with_negation_marked < num_binary) continue;
    }
    clauses_to_process.push_back(i);
  }

  // Clear marked.
  for (const Literal l : implications) {
    marked_[l] = false;
  }

  // TODO(user): There is a possible optimization: If we mark all literals of
  // all the clauses to process, we can check that each clause containing
  // current_literal.Negated() contains at least one of these literals negated
  // other than current_literal. Otherwise none of the clauses are blocked.
  //
  // TODO(user): If a clause cannot be blocked because of another clause, then
  // when we call ProcessLiteral(current_literal.Negated()) we can skip some
  // inspection.
  for (const ClauseIndex i : clauses_to_process) {
    // Each ClauseIsBlocked() call can scan all the clauses containing
    // not(current_literal), so we abort as soon as the budget is exhausted.
    advance_dtime();
    if (DtimeBudgetExhausted()) break;
    const auto c = clauses_[i]->AsSpan();
    if (ClauseIsBlocked(current_literal, c)) {
      // Reprocess all clauses that have a negated literal in this one as
      // some might be blocked now.
      //
      // TODO(user): Maybe we can remember for which (literal, clause) pair this
      // was used as a certificate for "not-blocked" and just reprocess those,
      // but it might be memory intensive.
      for (const Literal l : c) {
        if (!in_queue_[l.NegatedIndex()]) {
          in_queue_[l.NegatedIndex()] = true;
          queue_.push_back(l.Negated());
        }
      }

      // Add the clause to the postsolving set.
      postsolve_->AddClauseWithSpecialLiteral(current_literal, c);

      // We can remove a blocked clause.
      ++num_blocked_clauses_;
      clause_manager_->LazyDelete(clauses_[i], DeletionSourceForStat::BLOCKED);
    }
  }
  advance_dtime();
}

// Note that this assumes that the binary clauses have already been checked.
bool BlockedClauseSimplifier::ClauseIsBlocked(
    Literal current_literal, absl::Span<const Literal> clause) {
  bool is_blocked = true;
  for (const Literal l : clause) marked_[l] = true;

  // TODO(user): For faster reprocessing of the same literal, we should move
  // all clauses that are used in a non-blocked certificate first in the list.
  for (const ClauseIndex i :
       literal_to_clauses_[current_literal.NegatedIndex()]) {
    // Count removed clauses too, they still cost a memory access.
    ++num_inspected_clauses_;
    if (clauses_[i]->IsRemoved()) continue;
    bool some_marked = false;
    for (const Literal l : clauses_[i]->AsSpan()) {
      // TODO(user): we can be faster here by only updating it at the end?
      ++num_inspected_literals_;

      if (l == current_literal.Negated()) continue;
      if (marked_[l.NegatedIndex()]) {
        some_marked = true;
        break;
      }
    }
    if (!some_marked) {
      is_blocked = false;
      break;
    }
  }

  for (const Literal l : clause) marked_[l] = false;
  return is_blocked;
}

bool BoundedVariableElimination::DoOneRound(bool log_info) {
  WallTimer wall_timer;
  wall_timer.Start();
  DeterministicTimer<{.scale = 4.9e-09, .offset = 1.9e-08}> timer(time_limit_);

  num_inspected_literals_ = 0;
  num_eliminated_variables_ = 0;
  num_literals_diff_ = 0;
  num_clauses_diff_ = 0;
  num_simplifications_ = 0;
  num_blocked_clauses_ = 0;

  const int num_literals = clause_manager_->literal_size();
  const int num_variables = num_literals / 2;
  const int saved_trail_index = trail_->Index();

  literal_to_clauses_.clear();
  literal_to_clauses_.resize(num_literals);
  literal_to_removable_clauses_.clear();
  literal_to_removable_clauses_.resize(num_literals);
  literal_to_num_clauses_.assign(num_literals, 0);

  clauses_.clear();
  removable_clauses_.clear();
  clause_manager_->DeleteRemovedClauses();
  clause_manager_->DetachAllClauses();
  for (SatClause* const c :
       clause_manager_->AllMutableClausesInCreationOrder()) {
    // We ignore redundant clauses. This shouldn't cause any validity issue.
    // TODO(user): but we shouldn't keep clauses containing removed literals.
    // It is still valid to do so, but it should be less efficient.
    if (clause_manager_->IsRemovable(c)) {
      for (const Literal l : c->AsSpan()) {
        literal_to_removable_clauses_[l].push_back(
            ClauseIndex(removable_clauses_.size()));
      }
      removable_clauses_.push_back(c);
      continue;
    }

    clauses_.push_back(c);
  }
  for (ClauseIndex i(0); i < clauses_.size(); ++i) {
    for (const Literal l : clauses_[i]->AsSpan()) {
      literal_to_clauses_[l].push_back(i);
      literal_to_num_clauses_[l]++;
    }
    num_inspected_literals_ += clauses_[i]->size();
  }

  propagation_index_ = trail_->Index();

  need_to_be_updated_.clear();
  in_need_to_be_updated_.resize(num_variables);
  DCHECK(absl::c_find(in_need_to_be_updated_, true) ==
         in_need_to_be_updated_.end());
  queue_.Reserve(num_variables);
  for (BooleanVariable v(0); v < num_variables; ++v) {
    if (assignment_.VariableIsAssigned(v)) continue;
    UpdatePriorityQueue(v);
  }

  marked_.resize(num_literals);
  DCHECK(
      std::all_of(marked_.begin(), marked_.end(), [](bool b) { return !b; }));

  // TODO(user): adapt the dtime limit depending on how much we want to spend on
  // inprocessing.
  while (!time_limit_->LimitReached() && !queue_.IsEmpty() &&
         timer.dtime(num_inspected_literals_) < 30.0) {
    const BooleanVariable top = queue_.Top().var;
    queue_.Pop();

    // Make sure we fix variables first if needed. Note that because new binary
    // clauses might appear when we fix variables, we need a loop here.
    //
    // TODO(user): we might also find new equivalent variables l => var => l
    // here, but for now we ignore those.
    bool is_unsat = false;
    if (!PropagateFixedVariables()) return false;
    while (implication_graph_->FindFailedLiteralAroundVar(top, &is_unsat)) {
      if (!PropagateFixedVariables()) return false;
    }
    if (is_unsat) return false;

    if (!CrossProduct(top)) return false;

    for (const BooleanVariable v : need_to_be_updated_) {
      in_need_to_be_updated_[v] = false;

      // Currently we never re-add top if we just processed it.
      if (v != top) UpdatePriorityQueue(v);
    }
    need_to_be_updated_.clear();
  }

  if (!PropagateFixedVariables()) return false;
  implication_graph_->CleanupAllRemovedAndFixedVariables();

  // Remove all redundant clauses containing a removed literal. This avoids
  // re-introducing a removed literal via conflict learning.
  for (const SatClause* const c :
       clause_manager_->AllClausesInCreationOrder()) {
    bool remove = false;
    for (const Literal l : c->AsSpan()) {
      if (implication_graph_->IsRemoved(l)) {
        remove = true;
        break;
      }
    }
    if (remove)
      clause_manager_->LazyDelete(c, DeletionSourceForStat::ELIMINATED);
  }

  // Release some memory.
  literal_to_clauses_.clear();
  literal_to_num_clauses_.clear();

  timer.Advance(num_inspected_literals_);
  log_info |= VLOG_IS_ON(2);
  LOG_IF(INFO, log_info) << "BVE."
                         << " num_fixed: "
                         << trail_->Index() - saved_trail_index
                         << " num_simplified_literals: " << num_simplifications_
                         << " num_blocked_clauses_: " << num_blocked_clauses_
                         << " num_eliminations: " << num_eliminated_variables_
                         << " num_literals_diff: " << num_literals_diff_
                         << " num_clause_diff: " << num_clauses_diff_
                         << " dtime: " << timer.dtime(num_inspected_literals_)
                         << " wtime: " << wall_timer.Get();
  return true;
}

bool BoundedVariableElimination::RemoveLiteralFromClause(Literal lit,
                                                         SatClause* sat_clause,
                                                         ClausePtr proof) {
  num_literals_diff_ -= sat_clause->size();
  resolvant_.clear();
  tmp_proof_.clear();
  for (const Literal l : sat_clause->AsSpan()) {
    if (l == lit || assignment_.LiteralIsFalse(l)) {
      literal_to_num_clauses_[l]--;
      if (lrat_proof_handler_ != nullptr && l != lit) {
        tmp_proof_.push_back(ClausePtr(l.Negated()));
      }
      continue;
    }
    if (assignment_.LiteralIsTrue(l)) {
      num_clauses_diff_--;
      clause_manager_->LazyDelete(sat_clause,
                                  DeletionSourceForStat::FIXED_AT_TRUE);
      return true;
    }
    resolvant_.push_back(l);
  }
  if (lrat_proof_handler_ != nullptr) {
    tmp_proof_.push_back(proof);
    tmp_proof_.push_back(ClausePtr(sat_clause));
  }
  if (!clause_manager_->InprocessingRewriteClause(sat_clause, resolvant_,
                                                  tmp_proof_)) {
    return false;
  }
  if (sat_clause->IsRemoved()) {
    --num_clauses_diff_;
    for (const Literal l : resolvant_) literal_to_num_clauses_[l]--;
  } else {
    num_literals_diff_ += sat_clause->size();
  }
  return true;
}

bool BoundedVariableElimination::PropagateFixedVariables() {
  if (propagation_index_ >= trail_->Index()) return true;
  for (; propagation_index_ < trail_->Index(); ++propagation_index_) {
    // Make sure we always propagate the binary clauses first.
    if (!implication_graph_->Propagate(trail_)) return false;

    const Literal l = (*trail_)[propagation_index_];
    for (const ClauseIndex index : literal_to_clauses_[l]) {
      if (clauses_[index]->IsRemoved()) continue;
      num_clauses_diff_--;
      num_literals_diff_ -= clauses_[index]->size();
      clause_manager_->LazyDelete(clauses_[index],
                                  DeletionSourceForStat::ELIMINATED);
    }
    literal_to_clauses_[l].clear();
    for (const ClauseIndex index : literal_to_clauses_[l.NegatedIndex()]) {
      if (clauses_[index]->IsRemoved()) continue;
      if (!RemoveLiteralFromClause(l.Negated(), clauses_[index],
                                   ClausePtr(l))) {
        return false;
      }
    }
    literal_to_clauses_[l.NegatedIndex()].clear();
  }
  return true;
}

// Note that we use the estimated size here to make it fast. It is okay if the
// order of elimination is not perfect... We can improve on this later.
int BoundedVariableElimination::NumClausesContaining(Literal l) {
  return literal_to_num_clauses_[l] +
         implication_graph_->DirectImplicationsEstimatedSize(l.Negated());
}

// TODO(user): Only enqueue variables that can be removed.
void BoundedVariableElimination::UpdatePriorityQueue(BooleanVariable var) {
  if (assignment_.VariableIsAssigned(var)) return;
  if (implication_graph_->IsRemoved(Literal(var, true))) return;
  if (implication_graph_->IsRedundant(Literal(var, true))) return;
  const int priority = -NumClausesContaining(Literal(var, true)) -
                       NumClausesContaining(Literal(var, false));
  if (queue_.Contains(var.value())) {
    queue_.ChangePriority({var, priority});
  } else {
    queue_.Add({var, priority});
  }
}

void BoundedVariableElimination::DeleteClause(SatClause* sat_clause) {
  const auto clause = sat_clause->AsSpan();

  num_clauses_diff_--;
  num_literals_diff_ -= clause.size();

  // Update literal <-> clause graph.
  for (const Literal l : clause) {
    literal_to_num_clauses_[l]--;
    if (!in_need_to_be_updated_[l.Variable()]) {
      in_need_to_be_updated_[l.Variable()] = true;
      need_to_be_updated_.push_back(l.Variable());
    }
  }

  // Lazy deletion of the clause.
  clause_manager_->LazyDelete(sat_clause, DeletionSourceForStat::ELIMINATED);
}

void BoundedVariableElimination::DeleteAllClausesContaining(Literal literal) {
  for (const ClauseIndex i : literal_to_clauses_[literal]) {
    const auto clause = clauses_[i]->AsSpan();
    if (clause.empty()) continue;
    postsolve_->AddClauseWithSpecialLiteral(literal, clause);
    DeleteClause(clauses_[i]);
  }
  literal_to_clauses_[literal].clear();
}

void BoundedVariableElimination::DeleteAllRemovableClausesContaining(
    Literal literal) {
  for (const ClauseIndex i : literal_to_removable_clauses_[literal]) {
    clause_manager_->LazyDelete(removable_clauses_[i],
                                DeletionSourceForStat::ELIMINATED);
  }
  literal_to_removable_clauses_[literal].clear();
}

void BoundedVariableElimination::AddClause(absl::Span<const Literal> clause,
                                           absl::Span<const ClausePtr> proof) {
  SatClause* pt = clause_manager_->InprocessingAddClause(clause, proof);
  if (pt == nullptr) return;

  num_clauses_diff_++;
  num_literals_diff_ += clause.size();

  const ClauseIndex index(clauses_.size());
  clauses_.push_back(pt);
  for (const Literal l : clause) {
    literal_to_num_clauses_[l]++;
    literal_to_clauses_[l].push_back(index);
    if (!in_need_to_be_updated_[l.Variable()]) {
      in_need_to_be_updated_[l.Variable()] = true;
      need_to_be_updated_.push_back(l.Variable());
    }
  }
}

template <bool score_only, bool with_binary_only>
bool BoundedVariableElimination::ResolveAllClauseContaining(Literal lit) {
  const int clause_weight = parameters_.presolve_bve_clause_weight();

  const std::vector<Literal>& implications =
      implication_graph_->DirectImplications(lit);
  auto& clauses_containing_lit = literal_to_clauses_[lit];
  for (int i = 0; i < clauses_containing_lit.size(); ++i) {
    const ClauseIndex clause_index = clauses_containing_lit[i];
    const auto clause = clauses_[clause_index]->AsSpan();
    if (clause.empty()) continue;

    if (!score_only) resolvant_.clear();
    for (const Literal l : clause) {
      if (!score_only && l != lit) resolvant_.push_back(l);
      marked_[l] = true;
    }
    DCHECK(marked_[lit]);
    num_inspected_literals_ += clause.size() + implications.size();

    // If this is true, then "clause" is subsumed by one of its resolvents and
    // we can just remove lit from it. Then it doesn't need to be accounted for
    // at all.
    bool clause_can_be_simplified = false;
    ClausePtr simplification_proof = kNullClausePtr;
    const int64_t saved_score = new_score_;

    // Resolution with binary clauses.
    for (const Literal l : implications) {
      CHECK_NE(l, lit);
      if (marked_[l.NegatedIndex()]) continue;  // trivial.
      if (marked_[l]) {
        clause_can_be_simplified = true;
        simplification_proof = ClausePtr(lit.Negated(), l);
        break;
      } else {
        if (score_only) {
          new_score_ += clause_weight + clause.size();
        } else {
          resolvant_.push_back(l);
          AddClause(resolvant_, {ClausePtr(clauses_[clause_index]),
                                 ClausePtr(lit.Negated(), l)});
          resolvant_.pop_back();
        }
      }
    }

    // Resolution with non-binary clauses.
    SatClause* double_self_subsumption_clause = nullptr;
    if (!with_binary_only && !clause_can_be_simplified) {
      auto& clause_containing_not_lit = literal_to_clauses_[lit.NegatedIndex()];
      for (int j = 0; j < clause_containing_not_lit.size(); ++j) {
        if (score_only && new_score_ > score_threshold_) break;
        const ClauseIndex other_index = clause_containing_not_lit[j];
        const auto other = clauses_[other_index]->AsSpan();
        if (other.empty()) continue;
        bool trivial = false;
        int extra_size = 0;
        for (const Literal l : other) {
          // TODO(user): we can optimize this by updating it outside the loop.
          ++num_inspected_literals_;
          if (l == lit.Negated()) continue;
          if (marked_[l.NegatedIndex()]) {
            trivial = true;
            break;
          }
          if (!marked_[l]) {
            ++extra_size;
            if (!score_only) resolvant_.push_back(l);
          }
        }
        if (trivial) {
          if (!score_only) resolvant_.resize(resolvant_.size() - extra_size);
          continue;
        }

        // If this is the case, the other clause is subsumed by the resolvent.
        // We can just remove not_lit from it and ignore it.
        if (score_only && clause.size() + extra_size <= other.size()) {
          // TODO(user): We should have an exact equality here, except if
          // presolve is off before the clauses are added to the sat solver and
          // we have duplicate literals. The code should still work but it
          // wasn't written with that in mind nor tested like this, so we should
          // just enforce the invariant.
          if (false) DCHECK_EQ(clause.size() + extra_size, other.size());
          ++num_simplifications_;

          // Note that we update the threshold since this clause was counted in
          // it.
          score_threshold_ -= clause_weight + other.size();

          if (extra_size == 0) {
            // We have a double self-subsumption. We can just remove this
            // clause since it will be subsumed by the clause created in the
            // "clause_can_be_simplified" case below. We delete it after this
            // new clause is created, since we need it for the proof.
            DCHECK_EQ(double_self_subsumption_clause, nullptr);
            double_self_subsumption_clause = clauses_[other_index];
          } else {
            if (!RemoveLiteralFromClause(lit.Negated(), clauses_[other_index],
                                         ClausePtr(clauses_[clause_index]))) {
              return false;
            }
            std::swap(clause_containing_not_lit[j],
                      clause_containing_not_lit.back());
            clause_containing_not_lit.pop_back();
            --j;  // Reprocess the new position.
            continue;
          }
        }

        if (extra_size == 0) {
          clause_can_be_simplified = true;
          simplification_proof = ClausePtr(clauses_[other_index]);
          break;
        } else {
          if (score_only) {
            // Hack. We do not want to create long clauses during BVE.
            if (clause.size() - 1 + extra_size > 100) {
              new_score_ = score_threshold_ + 1;
              break;
            }

            new_score_ += clause_weight + clause.size() - 1 + extra_size;
          } else {
            AddClause(resolvant_, {ClausePtr(clauses_[clause_index]),
                                   ClausePtr(clauses_[other_index])});
            resolvant_.resize(resolvant_.size() - extra_size);
          }
        }
      }
    }

    // Note that we need to clear marked before aborting.
    for (const Literal l : clause) marked_[l] = false;

    // In this case, we simplify and remove the clause from here.
    if (clause_can_be_simplified) {
      ++num_simplifications_;

      // Note that we update the threshold as if this was simplified before.
      new_score_ = saved_score;
      score_threshold_ -= clause_weight + clause.size();

      if (!RemoveLiteralFromClause(lit, clauses_[clause_index],
                                   simplification_proof)) {
        return false;
      }
      if (double_self_subsumption_clause != nullptr) {
        DeleteClause(double_self_subsumption_clause);
        double_self_subsumption_clause = nullptr;
      }
      std::swap(clauses_containing_lit[i], clauses_containing_lit.back());
      clauses_containing_lit.pop_back();
      --i;  // Reprocess the new position.
    }

    if (score_only && new_score_ > score_threshold_) return true;

    // When this happens, then the clause is blocked (i.e. all its resolvents
    // are trivial). So even if we do not actually perform the variable
    // elimination, we can still remove this clause. Note that we treat the
    // score as if the clause was removed before.
    //
    // Tricky: The detection only works if we didn't abort the computation
    // above, so we do that after the score_threshold_ check.
    //
    // TODO(user): Also detect blocked clauses for not(lit)? It is not as cheap
    // though and requires more code.
    if (score_only && !with_binary_only && !clause_can_be_simplified &&
        new_score_ == saved_score) {
      ++num_blocked_clauses_;
      score_threshold_ -= clause_weight + clause.size();
      postsolve_->AddClauseWithSpecialLiteral(lit, clause);
      DeleteClause(clauses_[clause_index]);
    }
  }
  return true;
}

bool BoundedVariableElimination::CrossProduct(BooleanVariable var) {
  if (assignment_.VariableIsAssigned(var)) return true;

  const Literal lit(var, true);
  const Literal not_lit(var, false);
  DCHECK(!implication_graph_->IsRedundant(lit));
  {
    const int s1 = NumClausesContaining(lit);
    const int s2 = NumClausesContaining(not_lit);
    if (s1 == 0 && s2 == 0) return true;
    if (s1 > 0 && s2 == 0) {
      num_eliminated_variables_++;
      // An empty RUP and RAP proof is sufficient to prove that `lit` can be set
      // to true since there are no clauses containing `not_lit`. In fact the
      // LRAT proof can still contain such clauses because `s2` does not count
      // the implications containing fixed literals, nor removable SatClause(s).
      // Hence we must delete them here before fixing `lit`.
      implication_graph_->RemoveFixedImplications(lit);
      DeleteAllRemovableClausesContaining(not_lit);
      if (!clause_manager_->InprocessingFixLiteral(lit)) return false;
      DeleteAllClausesContaining(lit);
      return true;
    }
    if (s1 == 0 && s2 > 0) {
      num_eliminated_variables_++;
      // Same comment as above.
      implication_graph_->RemoveFixedImplications(not_lit);
      DeleteAllRemovableClausesContaining(lit);
      if (!clause_manager_->InprocessingFixLiteral(not_lit)) return false;
      DeleteAllClausesContaining(not_lit);
      return true;
    }

    // Heuristic. Abort if the work required to decide if var should be removed
    // seems too big.
    if (s1 > 1 && s2 > 1 && s1 * s2 > parameters_.presolve_bve_threshold()) {
      return true;
    }
  }

  // TODO(user): swap lit and not_lit for speed? it is unclear if we prefer
  // to minimize the number of clauses containing lit or not_lit though. Also,
  // we might want to alternate since we also detect blocked clauses containing
  // lit, but don't do it for not_lit.

  // Compute the current score.
  // TODO(user): cleanup the list lazily at the same time?
  int64_t score = 0;
  const int clause_weight = parameters_.presolve_bve_clause_weight();
  score +=
      implication_graph_->DirectImplications(lit).size() * (clause_weight + 2);
  score += implication_graph_->DirectImplications(not_lit).size() *
           (clause_weight + 2);
  for (const ClauseIndex i : literal_to_clauses_[lit]) {
    const auto c = clauses_[i]->AsSpan();
    if (!c.empty()) score += clause_weight + c.size();
  }
  for (const ClauseIndex i : literal_to_clauses_[not_lit]) {
    const auto c = clauses_[i]->AsSpan();
    if (!c.empty()) score += clause_weight + c.size();
  }

  // Compute the new score after BVE.
  // Abort as soon as it crosses the threshold.
  //
  // TODO(user): Experiment with leaving the implications graph as is. This will
  // not remove the variable completely, but it seems interesting since after
  // equivalent variable removal and failed literal probing, the cross product
  // of the implications always adds a quadratic number of implications, except
  // if the in (or out) degree is zero or one.
  score_threshold_ = score;
  new_score_ = implication_graph_->NumImplicationOnVariableRemoval(var) *
               (clause_weight + 2);
  if (new_score_ > score_threshold_) return true;
  if (!ResolveAllClauseContaining</*score_only=*/true,
                                  /*with_binary_only=*/true>(not_lit)) {
    return false;
  }
  if (new_score_ > score_threshold_) return true;
  if (!ResolveAllClauseContaining</*score_only=*/true,
                                  /*with_binary_only=*/false>(lit)) {
    return false;
  }
  if (new_score_ > score_threshold_) return true;

  // Perform BVE.
  //
  // TODO(user): If filter_sat_postsolve_clauses is true, only one of the two
  // sets needs to be kept for postsolve.
  if (new_score_ > 0) {
    if (!ResolveAllClauseContaining</*score_only=*/false,
                                    /*with_binary_only=*/false>(lit)) {
      return false;
    }
    if (!ResolveAllClauseContaining</*score_only=*/false,
                                    /*with_binary_only=*/true>(not_lit)) {
      return false;
    }
  }

  ++num_eliminated_variables_;
  implication_graph_->RemoveBooleanVariable(var, &postsolve_->clauses);
  DeleteAllClausesContaining(lit);
  DeleteAllClausesContaining(not_lit);
  return true;
}

}  // namespace sat
}  // namespace operations_research
