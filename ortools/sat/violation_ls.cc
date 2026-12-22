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

#include "ortools/sat/violation_ls.h"

#include <stdlib.h>
#include <sys/types.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/cleanup/cleanup.h"
#include "absl/flags/flag.h"
#include "absl/functional/any_invocable.h"
#include "absl/functional/bind_front.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/algorithms/binary_search.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/types.h"
#include "ortools/sat/combine_solutions.h"
#include "ortools/sat/constraint_violation.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_model.h"
#include "ortools/sat/presolve/cp_model_copy.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research::sat {

namespace {
// How much do we discount moves we might fix later.
constexpr double kCompoundDiscount = 1. / 1024;

// Before a first solution is found, probabilities that a restart starts from
// a near-feasible assignment or a rounded LP relaxation rather than a fresh
// point.
constexpr double kNearFeasibleStartProbability = 0.5;
constexpr double kNearFeasibleStartWithLpProbability = 0.45;
constexpr double kLpStartWithNearFeasibleProbability = 0.2;
constexpr double kLpStartProbability = 0.5;
}  // namespace

void JumpTable::SetComputeFunction(
    absl::AnyInvocable<std::pair<int64_t, double>(int) const> compute_jump) {
  compute_jump_ = std::move(compute_jump);
}

void JumpTable::RecomputeAll(int num_variables) {
  deltas_.resize(num_variables);
  scores_.resize(num_variables);
  needs_recomputation_.assign(num_variables, true);
}

void JumpTable::SetJump(int var, int64_t delta, double score) {
  deltas_[var] = delta;
  scores_[var] = score;
  needs_recomputation_[var] = false;
}

void JumpTable::Recompute(int var) { needs_recomputation_[var] = true; }

bool JumpTable::JumpIsUpToDate(int var) const {
  const auto& [delta, score] = compute_jump_(var);
  if (delta != deltas_[var]) {
    LOG(ERROR) << "Incorrect delta for var " << var << ": " << deltas_[var]
               << " (should be " << delta << ")";
  }
  bool score_ok = true;
  if (abs(score - scores_[var]) / std::max(abs(score), 1.0) > 1e-2) {
    score_ok = false;
    LOG(ERROR) << "Incorrect score for var " << var << ": " << scores_[var]
               << " (should be " << score << ") "
               << " delta = " << delta;
  }
  return delta == deltas_[var] && score_ok;
}

std::pair<int64_t, double> JumpTable::GetJump(int var) {
  if (needs_recomputation_[var]) {
    needs_recomputation_[var] = false;
    std::tie(deltas_[var], scores_[var]) = compute_jump_(var);
  }
  return std::make_pair(deltas_[var], scores_[var]);
}

SharedLsStates::~SharedLsStates() {
  // Do a final collection.
  for (int i = 0; i < states_.size(); ++i) {
    CollectStatistics(*states_[i].get());
  }

  // Display aggregated states.
  for (const auto& [stat_name, counters] : name_to_stats_) {
    stat_tables_->AddLsStat(
        stat_name, counters.num_batches,
        name_to_num_restarts_[stat_name] + counters.num_perturbations,
        counters.num_linear_moves, counters.num_general_moves,
        counters.num_compound_moves, counters.num_backtracks,
        counters.num_weight_updates, counters.num_scores_computed);
  }
}

int64_t SharedLsStates::FingerprintState() const {
  absl::MutexLock mutex_lock(mutex_);
  size_t hash = absl::HashOf(states_.size(), luby_counter_, round_robin_index_);
  for (int i = 0; i < states_.size(); ++i) {
    CHECK(!taken_[i]);
    const LsState& state = *states_[i];
    hash = absl::HashOf(
        hash, num_selected_[i], state.input_solution, state.solution,
        state.weights, state.compound_weights, state.compound_weight_changed,
        state.num_restarts, state.num_solutions_imported,
        state.num_batches_before_change, state.last_solution_rank,
        state.bounds_timestamp, state.equivalences_timestamp, state.bump_value,
        state.compound_move_max_discrepancy,
        state.saved_inner_objective_lb.value(),
        state.saved_inner_objective_ub.value(), state.options.use_restart,
        state.options.perturbation_probability, state.options.use_decay,
        state.options.use_compound_moves,
        state.options.start_with_random_weights, state.options.use_objective);
  }
  return static_cast<int64_t>(hash);
}

ViolationLsSolver::~ViolationLsSolver() {
  FinishTask();
  stat_tables_->AddTimingStat(*this);
}

void ViolationLsSolver::Synchronize() {
  if (!params_.interleave_search()) return;
  // The batch barrier has completed. States must not become available to
  // other tasks in the same batch as a function of their completion order.
  FinishTask();
}

void ViolationLsSolver::ImportState() {
  CHECK(state_ != nullptr);
  const int num_variables = dense_model_.var_domains().size();
  if (state_->move == nullptr ||
      state_->move->NumVariables() != num_variables) {
    state_->move = std::make_unique<CompoundMoveBuilder>(num_variables);
  }
}

void ViolationLsSolver::FinishTask() {
  // TODO(user): Find better names. DeterministicTime() is maintained by this
  // class while deterministic_time() is the one saved in the SubSolver base
  // class.
  const double delta = DeterministicTime() - deterministic_time();

  // Because deterministic_time() is computed with a sum of difference, it might
  // be slightly different than DeterministicTime() and we don't want to go
  // backward, even by 1e-18.
  if (delta > 0.0) {
    AddTaskDeterministicDuration(delta);
    shared_time_limit_->AdvanceDeterministicTime(delta);
  }

  if (state_ != nullptr) {
    states_->Release(state_);
    state_ = nullptr;
  }
  task_generated_ = false;  // Atomic.
}

bool ViolationLsSolver::ShouldImportNewSolution() {
  if (!improve_solutions_ || !shared_response_->HasFeasibleSolution()) {
    return false;
  }
  CHECK(state_ != nullptr);
  const int64_t best = shared_response_->GetBestSolutionObjective().value();
  if (state_->num_solutions_imported > 0 &&
      best >= state_->last_solution_rank) {
    return false;
  }
  states_->ResetLubyCounter();
  state_->last_solution_rank = best;
  return true;
}

bool ViolationLsSolver::ShouldStop() {
  static constexpr double kStopCheckFrequency = 0.01;
  static constexpr int kMaxShouldStopCallsPerCheck = 50;
  if (time_limit_crossed_) return true;
  if (shared_time_limit_ == nullptr) return false;
  // Not all loops advance deterministic time, so we check *either* 50 calls or
  // 10ms of deterministic time have passed before we re-check.
  ++should_stop_calls_since_last_check_;
  const double dtime = DeterministicTime();
  if (should_stop_calls_since_last_check_ >= kMaxShouldStopCallsPerCheck ||
      dtime - last_time_limit_check_dtime_ > kStopCheckFrequency) {
    should_stop_calls_since_last_check_ = 0;
    last_time_limit_check_dtime_ = dtime;
    time_limit_crossed_ = shared_time_limit_->LimitReached();
  }
  return time_limit_crossed_;
}

void ViolationLsSolver::RefreshLocalTimeLimit() {
  // UpdateLocalLimit() resets the elapsed deterministic time of time_limit_,
  // which must thus be saved first.
  dtime_.AdvanceDeterministicTime(time_limit_.GetElapsedDeterministicTime());
  time_limit_.ResetLimitFromParameters(SatParameters());
  shared_time_limit_->UpdateLocalLimit(&time_limit_);
}

bool ViolationLsSolver::Initialize() {
  if (evaluator_ != nullptr) {
    dtime_.AdvanceDeterministicTime(evaluator_->DeterministicTime());
    evaluator_.reset();
  }

  if (time_limit_.LimitReached()) return false;

  const CpModelProto& model_proto = dense_model_.proto();
  LinearModel linear_model(model_proto);
  std::vector<bool> ignored(model_proto.constraints_size(), false);
  if (params_.feasibility_jump_linearization_level() != 0) {
    ignored = linear_model.ignored_constraints();
  }

  if (params_.feasibility_jump_linearization_level() == 0) {
    evaluator_ = std::make_unique<LsEvaluator>(
        model_proto, params_, ignored, absl::Span<const ConstraintProto>{},
        &time_limit_, automaton_cache_);
  } else {
    evaluator_ = std::make_unique<LsEvaluator>(
        model_proto, params_, ignored, linear_model.additional_constraints(),
        &time_limit_, automaton_cache_);
  }

  if (time_limit_.LimitReached()) {
    dtime_.AdvanceDeterministicTime(evaluator_->DeterministicTime());
    evaluator_.reset();
    return false;
  }

  const int num_vars = model_proto.variables().size();
  objective_is_positive_.assign(num_vars, false);
  objective_is_negative_.assign(num_vars, false);
  has_better_objective_value_.assign(num_vars, false);
  if (model_proto.has_objective()) {
    const int num_terms = model_proto.objective().vars().size();
    for (int i = 0; i < num_terms; ++i) {
      const int var = model_proto.objective().vars(i);
      const int coeff = model_proto.objective().coeffs(i);
      objective_is_positive_[var] = coeff > 0;
      objective_is_negative_[var] = coeff < 0;
    }
  }
  vars_to_scan_.ClearAndReserve(num_vars);
  var_occurs_in_non_linear_constraint_.assign(num_vars, false);
  for (int c = 0; c < evaluator_->NumNonLinearConstraints(); ++c) {
    for (int v : evaluator_->GeneralConstraintToVars(c)) {
      var_occurs_in_non_linear_constraint_[v] = true;
    }
  }
  return true;
}

namespace {

int64_t ComputeRange(int64_t range, double range_ratio) {
  return static_cast<int64_t>(
      std::ceil(static_cast<double>(range) * range_ratio));
}

// TODO(user): Optimize and move to the Domain class.
// TODO(user): Improve entropy on non continuous domains.
int64_t RandomValueNearMin(const Domain& domain, double range_ratio,
                           absl::BitGenRef random) {
  if (domain.Size() == 1) return domain.FixedValue();
  if (domain.Size() == 2) {
    return absl::Bernoulli(random, 1 - range_ratio) ? domain.Min()
                                                    : domain.Max();
  }
  const int64_t range = ComputeRange(domain.Max() - domain.Min(), range_ratio);
  return domain.ValueAtOrBefore(domain.Min() +
                                absl::LogUniform<int64_t>(random, 0, range));
}

int64_t RandomValueNearMax(const Domain& domain, double range_ratio,
                           absl::BitGenRef random) {
  if (domain.Size() == 1) return domain.FixedValue();
  if (domain.Size() == 2) {
    return absl::Bernoulli(random, 1 - range_ratio) ? domain.Max()
                                                    : domain.Min();
  }
  const int64_t range = ComputeRange(domain.Max() - domain.Min(), range_ratio);
  return domain.ValueAtOrAfter(domain.Max() -
                               absl::LogUniform<int64_t>(random, 0, range));
}

int64_t RandomValueNearValue(const Domain& domain, int64_t value,
                             double range_ratio, absl::BitGenRef random) {
  DCHECK(!domain.IsFixed());

  if (domain.Min() >= value) {
    return RandomValueNearMin(domain, range_ratio, random);
  }

  if (domain.Max() <= value) {
    return RandomValueNearMax(domain, range_ratio, random);
  }

  // Split up or down, and choose value in split domain.
  const Domain greater_domain =
      domain.IntersectionWith({value + 1, domain.Max()});
  const double choose_greater_probability =
      static_cast<double>(greater_domain.Size()) /
      static_cast<double>(domain.Size() - 1);
  if (absl::Bernoulli(random, choose_greater_probability)) {
    return RandomValueNearMin(greater_domain, range_ratio, random);
  } else {
    return RandomValueNearMax(
        domain.IntersectionWith({domain.Min(), value - 1}), range_ratio,
        random);
  }
}

}  // namespace

void ViolationLsSolver::ResetCurrentSolution(bool use_hint, bool use_objective,
                                             double perturbation_probability) {
  const VariableDomains& var_domains = dense_model_.var_domains();
  const int num_variables = var_domains.size();
  const double default_value_probability = 1.0 - perturbation_probability;
  const double range_ratio =
      params_.feasibility_jump_var_perburbation_range_ratio();
  std::vector<int64_t>& solution = state_->solution;
  state_->base_solution = nullptr;

  // Resize the solution if needed.
  solution.resize(num_variables);

  // Starts with values closest to zero.
  {
    DeterministicTimer<{.scale = 2.0e-08, .offset = 9.4e-08}> timer(
        &dtime_, num_variables);
    for (int var = 0; var < num_variables; ++var) {
      if (var_domains[var].IsFixed()) {
        solution[var] = var_domains[var].FixedValue();
        continue;
      }

      if (absl::Bernoulli(random_, default_value_probability)) {
        solution[var] = var_domains[var].SmallestValue();
      } else {
        solution[var] =
            RandomValueNearValue(var_domains[var], 0, range_ratio, random_);
      }
    }
  }

  // Use objective half of the time (if the model has one).
  const CpModelProto& model_proto = dense_model_.proto();
  if (use_objective && model_proto.has_objective()) {
    const int num_terms = model_proto.objective().vars().size();
    for (int i = 0; i < num_terms; ++i) {
      const int var = model_proto.objective().vars(i);
      if (var_domains[var].IsFixed()) continue;

      if (model_proto.objective().coeffs(i) > 0) {
        if (absl::Bernoulli(random_, default_value_probability)) {
          solution[var] = var_domains[var].Min();
        } else {
          solution[var] =
              RandomValueNearMin(var_domains[var], range_ratio, random_);
        }
      } else {
        if (absl::Bernoulli(random_, default_value_probability)) {
          solution[var] = var_domains[var].Max();
        } else {
          solution[var] =
              RandomValueNearMax(var_domains[var], range_ratio, random_);
        }
      }
    }
  }

  if (use_hint && model_proto.has_solution_hint()) {
    const auto& hint = model_proto.solution_hint();
    for (int i = 0; i < hint.vars().size(); ++i) {
      solution[hint.vars(i)] = hint.values(i);
    }
  }
  state_->input_solution = dense_model_.ReverseMapSolution(solution);
}

void ViolationLsSolver::PerturbateCurrentSolution(
    double perturbation_probability) {
  if (perturbation_probability == 0.0) return;
  const VariableDomains& var_domains = dense_model_.var_domains();
  const int num_variables = var_domains.size();
  const double perturbation_ratio =
      params_.feasibility_jump_var_perburbation_range_ratio();
  std::vector<int64_t>& solution = state_->solution;
  for (int var = 0; var < num_variables; ++var) {
    if (var_domains[var].IsFixed()) continue;
    if (absl::Bernoulli(random_, perturbation_probability)) {
      solution[var] = RandomValueNearValue(var_domains[var], solution[var],
                                           perturbation_ratio, random_);
    }
  }
}

std::string ViolationLsSolver::OneLineStats() const {
  // Moves and evaluations in the general iterations.
  const std::string general_str =
      state_->counters.num_general_evals == 0 &&
              state_->counters.num_general_moves == 0
          ? ""
          : absl::StrCat(
                " gen{mvs:", FormatCounter(state_->counters.num_general_moves),
                " evals:", FormatCounter(state_->counters.num_general_evals),
                "}");
  const std::string compound_str =
      state_->counters.num_compound_moves == 0 &&
              state_->counters.num_backtracks == 0
          ? ""
          : absl::StrCat(" comp{mvs:",
                         FormatCounter(state_->counters.num_compound_moves),
                         " btracks:",
                         FormatCounter(state_->counters.num_backtracks), "}");

  // Improving jumps and infeasible constraints.
  const int num_infeasible_cts = evaluator_->NumInfeasibleConstraints();
  const std::string non_solution_str =
      num_infeasible_cts == 0
          ? ""
          : absl::StrCat(" #good_moves:", FormatCounter(vars_to_scan_.size()),
                         " #inf_cts:",
                         FormatCounter(evaluator_->NumInfeasibleConstraints()));

  return absl::StrCat(
      "batch:", state_->counters.num_batches,
      " lin{mvs:", FormatCounter(state_->counters.num_linear_moves),
      " evals:", FormatCounter(state_->counters.num_linear_evals), "}",
      general_str, compound_str, non_solution_str,
      " #w_updates:", FormatCounter(state_->counters.num_weight_updates),
      " #perturb:", FormatCounter(state_->counters.num_perturbations));
}

std::function<void()> ViolationLsSolver::GenerateTask(int64_t /*task_id*/) {
  task_generated_ = true;  // Atomic.
  CHECK_EQ(state_, nullptr);

  const bool has_incumbent = shared_response_->HasFeasibleSolution();
  bool new_best_solution_was_found = false;
  bool change_options = false;
  if (has_incumbent ? improve_solutions_ : find_first_solution_) {
    // Reserve both the search state and its restart budget before dispatching
    // the task so interleaved batches assign states deterministically. A task
    // that rebuilds its dense model will remap and resize this state.
    state_ = states_->GetNextState(dense_model_.bounds_timestamp(),
                                   dense_model_.equivalences_timestamp());
    new_best_solution_was_found = ShouldImportNewSolution();
    change_options =
        new_best_solution_was_found || state_->num_batches_before_change <= 0;
    if (change_options && state_->options.use_restart) {
      states_->ConfigureNextLubyRestart(state_);
    }
  }

  return [this, has_incumbent, new_best_solution_was_found, change_options]() {
    bool state_imported = false;
    const auto cleanup = absl::MakeCleanup([this, &state_imported] {
      // Keep conversion parallel and only use the mapping after ImportState().
      // An early exit before import must leave the reserved state untouched.
      if (state_imported && !state_->solution.empty()) {
        state_->input_solution =
            dense_model_.ReverseMapSolution(state_->solution);
      }
      // In interleaved search, keep the state reserved and do not advance the
      // shared time limit until Synchronize() runs after the batch barrier.
      // Releasing the state as tasks finish would let completion order
      // determine which state later tasks pick up, and advancing the shared
      // time limit would make its floating-point sum depend on that order,
      // breaking determinism.
      if (!params_.interleave_search()) {
        FinishTask();
      }
    });

    if (state_ == nullptr) {
      return;
    }
    RefreshLocalTimeLimit();

    // We delay initialization to the first task as it might be a bit slow
    // to scan the whole model, so we want to do this part in parallel.
    double min_reduction_ratio = std::numeric_limits<double>::infinity();
    if (model_stats_.has_value() && search_dtime_since_rebuild_ > 0.0) {
      min_reduction_ratio = EstimateCopyDeterministicTime(*model_stats_) /
                            search_dtime_since_rebuild_;
    }
    bool updated = false;
    if (dense_model_.MaybeUpdate(updated, min_reduction_ratio).unsat()) {
      model_is_supported_ = false;
      return;
    }
    // Note that the deterministic time of the rebuild is counted in
    // time_limit_.
    if (updated) search_dtime_since_rebuild_ = 0.0;
    if (updated || !model_stats_.has_value()) {
      DeterministicTimer<{.scale = 3.2e-08}> timer(
          &time_limit_, dense_model_.proto().constraints_size());
      model_stats_ = ComputeModelStats(dense_model_.proto());
    }
    if (updated || evaluator_ == nullptr) {
      if (!Initialize()) return;
    }

    // Ensure the reserved state matches the current dense model.
    ImportState();
    state_imported = true;

    bool reset_weights = false;
    if (state_->bounds_timestamp != dense_model_.bounds_timestamp() ||
        state_->equivalences_timestamp !=
            dense_model_.equivalences_timestamp() ||
        (!state_->solution.empty() &&
         state_->solution.size() != dense_model_.var_domains().size()) ||
        (!state_->weights.empty() &&
         state_->weights.size() != evaluator_->NumEvaluatorConstraints())) {
      state_->bounds_timestamp = dense_model_.bounds_timestamp();
      state_->equivalences_timestamp = dense_model_.equivalences_timestamp();
      if (!state_->solution.empty()) {
        state_->solution = dense_model_.MapSolution(state_->input_solution);
      }
      reset_weights = true;
    }
    if (!state_->solution.empty()) {
      CHECK_EQ(state_->solution.size(), dense_model_.var_domains().size());
    }

    if (change_options) {
      reset_weights = true;
      if (state_->options.use_restart ||
          (has_incumbent && state_->num_solutions_imported == 0)) {
        states_->CollectStatistics(*state_);
        state_->options.Randomize(params_, random_);
        state_->counters = LsCounters();  // Reset.
      } else {
        state_->options.Randomize(params_, random_);
      }
      if (has_incumbent) {
        // This is not used once we have a solution, and setting it to false
        // allows fixing the logs.
        state_->options.use_objective = false;
      }

      const bool first_time = (state_->num_restarts == 0);
      if (state_->options.use_restart || first_time ||
          new_best_solution_was_found) {
        if (has_incumbent) {
          // Choose a base solution for this neighborhood.
          state_->base_solution =
              shared_response_->SolutionPool().GetSolutionToImprove(random_);
          state_->input_solution = state_->base_solution->variable_values;
          state_->solution = dense_model_.MapSolution(state_->input_solution);
          state_->start_info.clear();
          ++state_->num_solutions_imported;
        } else {
          if (!first_time) {
            // Register this solution before we reset the search.
            const int num_violations = evaluator_->ViolatedConstraints().size();
            shared_hints_->AddSolution(
                dense_model_.ReverseMapSolution(state_->solution),
                num_violations);
          }

          // Some of the time, start from a near-feasible assignment or (for
          // optimization models with continuous variables) a rounded LP
          // relaxation posted by another worker instead of a fresh point.
          const bool has_near =
              near_feasible_ != nullptr && near_feasible_->NumSolutions() > 0;
          const bool has_lp = input_model_proto_.has_objective() &&
                              !input_model_proto_.objective().vars().empty() &&
                              lp_solutions_ != nullptr &&
                              lp_solutions_->HasContinuousVariables() &&
                              lp_solutions_->NumSolutions() > 0;
          std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
              candidate;
          std::shared_ptr<const SharedSolutionRepository<double>::Solution>
              lp_candidate;
          if (has_near && !has_lp) {
            if (absl::Bernoulli(random_, kNearFeasibleStartProbability)) {
              candidate = near_feasible_->GetStartingPoint(random_);
              if (candidate != nullptr &&
                  candidate->variable_values.size() !=
                      input_model_proto_.variables_size()) {
                candidate = nullptr;
              }
            }
          } else if (has_lp) {
            const double draw = absl::Uniform(random_, 0.0, 1.0);
            if (has_near && draw < kNearFeasibleStartWithLpProbability) {
              candidate = near_feasible_->GetStartingPoint(random_);
              if (candidate != nullptr &&
                  candidate->variable_values.size() !=
                      input_model_proto_.variables_size()) {
                candidate = nullptr;
              }
            } else if (draw < (has_near
                                   ? kNearFeasibleStartWithLpProbability +
                                         kLpStartWithNearFeasibleProbability
                                   : kLpStartProbability)) {
              lp_candidate = lp_solutions_->GetRandomBiasedSolution(random_);
              if (lp_candidate != nullptr &&
                  lp_candidate->variable_values.size() !=
                      input_model_proto_.variables_size()) {
                lp_candidate = nullptr;
              }
            }
          }
          if (candidate != nullptr) {
            state_->base_solution = nullptr;
            state_->input_solution = candidate->variable_values;
            state_->solution = dense_model_.MapSolution(state_->input_solution);
            state_->start_info = candidate->info;
            if (state_->options.use_restart) {
              state_->num_batches_before_change =
                  std::max<int64_t>(state_->num_batches_before_change, 4);
            }
          } else if (lp_candidate != nullptr) {
            const bool randomized = absl::Bernoulli(random_, 0.5);
            const int num_proto_vars = input_model_proto_.variables_size();
            ResetCurrentSolution(/*use_hint=*/first_time,
                                 state_->options.use_objective,
                                 state_->options.perturbation_probability);
            for (int p = 0; p < num_proto_vars; ++p) {
              const double v = lp_candidate->variable_values[p];
              if (!std::isfinite(v)) continue;
              if (randomized) {
                const double f = std::floor(v);
                const double frac = std::clamp(v - f, 0.0, 1.0);
                const double rounded =
                    absl::Bernoulli(random_, frac) ? f + 1.0 : f;
                state_->input_solution[p] = SafeDoubleToInt64(rounded);
              } else {
                state_->input_solution[p] = SafeDoubleToInt64(std::round(v));
              }
            }
            state_->solution = dense_model_.MapSolution(state_->input_solution);
            state_->start_info = randomized ? "lp_rand" : "lp_round";
            if (state_->options.use_restart) {
              state_->num_batches_before_change =
                  std::max<int64_t>(state_->num_batches_before_change, 4);
            }
          } else {
            state_->start_info.clear();
            ResetCurrentSolution(/*use_hint=*/first_time,
                                 state_->options.use_objective,
                                 state_->options.perturbation_probability);
          }
        }
      } else {
        PerturbateCurrentSolution(
            params_.feasibility_jump_var_randomization_probability());
      }

      if (state_->options.use_restart) {
        ++state_->num_restarts;
      } else {
        // TODO(user): Tune the improvement constant, maybe use luby.
        ++state_->counters.num_perturbations;
        state_->num_batches_before_change =
            params_.violation_ls_perturbation_period();
      }
    }

    // Between chunks, we synchronize bounds.
    //
    // TODO(user): This does not play well with optimizing solutions whose
    // objective lags behind... Basically, we can run LS on old solutions but
    // will only consider it feasible if it improves the best known solution.
    bool recompute_compound_weights = false;
    if (dense_model_.proto().has_objective()) {
      const IntegerValue lb = shared_response_->GetInnerObjectiveLowerBound();
      const IntegerValue ub = shared_response_->GetInnerObjectiveUpperBound();
      if (lb != state_->saved_inner_objective_lb ||
          ub != state_->saved_inner_objective_ub) {
        recompute_compound_weights = true;
      }
      state_->saved_inner_objective_lb = lb;
      state_->saved_inner_objective_ub = ub;

      if (ub < lb) return;  // Search is finished.
      bool reduced = false;
      const int64_t mapped_lb = dense_model_.MapInnerObjectiveValue(lb.value());
      const int64_t mapped_ub = dense_model_.MapInnerObjectiveValue(ub.value());
      if (!evaluator_->ReduceObjectiveBounds(mapped_lb, mapped_ub, reduced)) {
        return;  // Search is finished.
      }
      if (reduced) {
        recompute_compound_weights = true;
      }
    }

    // Checks the current solution is compatible with the updated domains and
    // with the potentially new variable mapping.
    {
      // Make sure the solution is within the potentially updated domain.
      const VariableDomains& var_domains = dense_model_.var_domains();
      const int num_vars = state_->solution.size();
      {
        DeterministicTimer<{.scale = 1.6e-08, .offset = 4.7e-07}> timer(
            &dtime_, num_vars);
        for (int var = 0; var < num_vars; ++var) {
          int64_t new_value = state_->solution[var];
          new_value = var_domains[var].ClosestValue(new_value);
          if (new_value != state_->solution[var]) {
            state_->solution[var] = new_value;
            recompute_compound_weights = true;
          }
          OnValueChange(var, new_value);
        }
      }
      // Check if compound move search might backtrack out of the new domains.
      if (!reset_weights &&
          !state_->move->StackValuesInDomains(var_domains.AsSpan())) {
        recompute_compound_weights = true;
      }
    }

    // Search for feasible solution.
    // We always recompute that since we might have loaded from a different
    // state.
    evaluator_->ComputeAllViolations(state_->solution);

    if (reset_weights) {
      state_->bump_value = 1.0;
      state_->weights.assign(evaluator_->NumEvaluatorConstraints(), 1.0);
      if (state_->options.start_with_random_weights) {
        DeterministicTimer<{.scale = 1.3e-08}> timer(&dtime_,
                                                     state_->weights.size());
        for (double& w : state_->weights) {
          w = absl::Uniform(random_, 1.0, 2.0);
        }
      }
      recompute_compound_weights = true;
    }
    if (recompute_compound_weights) {
      state_->move->Clear();
      if (state_->options.use_compound_moves) {
        DeterministicTimer<{.scale = 7.6e-09}> timer(&dtime_,
                                                     state_->weights.size());
        state_->compound_weights.assign(state_->weights.begin(),
                                        state_->weights.end());
        for (int c = 0; c < state_->weights.size(); ++c) {
          if (evaluator_->IsViolated(c)) continue;
          state_->compound_weights[c] *= kCompoundDiscount;
        }
        state_->compound_weight_changed.clear();
        state_->in_compound_weight_changed.assign(state_->weights.size(),
                                                  false);
        state_->compound_move_max_discrepancy = 0;
      }
    }

    if (!state_->options.use_compound_moves) {
      DCHECK_EQ(state_->move->Size(), 0);
    }

    ++state_->counters.num_batches;
    const double search_start_dtime = DeterministicTime();
    const bool feasible_found =
        DoSomeLinearIterations() && DoSomeGeneralIterations();
    search_dtime_since_rebuild_ +=
        std::max(0.0, DeterministicTime() - search_start_dtime);
    if (feasible_found) {
      const std::vector<int64_t> input_solution =
          dense_model_.ReverseMapSolution(state_->solution);
      // Checks for infeasibility induced by the non supported constraints.
      //
      // TODO(user): Checking the objective is faster and we could avoid
      // checking feasibility if we are not going to keep the solution anyway.
      if (SolutionIsFeasible(input_model_proto_, input_solution)) {
        auto pointers = PushAndMaybeCombineSolution(
            shared_response_, input_model_proto_, input_solution,
            absl::StrCat(
                name(), "_", state_->options.name(), " (", OneLineStats(), ")",
                state_->start_info.empty()
                    ? ""
                    : absl::StrCat(" [from ", state_->start_info, "]")),
            state_->base_solution);
        // If we pushed a new solution, we use it as a new "base" so that we
        // will have a smaller delta on the next solution we find.
        state_->base_solution = pointers.pushed_solution;
      } else {
        shared_response_->LogMessage(name(), "infeasible solution. Aborting.");
        model_is_supported_ = false;
        if (DEBUG_MODE) {
          CpSolverResponse response;
          response.set_solution_info(
              absl::StrCat(name(), "_", state_->options.name()));
          evaluator_->ComputeAllNonLinearViolations(state_->solution);
          for (int c = 0; c < evaluator_->NumEvaluatorConstraints(); ++c) {
            if (!evaluator_->IsViolated(c)) continue;
            LOG(INFO) << "Constraint " << c << " is violated with weight "
                      << state_->weights[c] << " and compound weight "
                      << state_->compound_weights[c] << ".";
            LOG(INFO) << "Constraint " << c << " is "
                      << evaluator_->ConstraintDebugString(c);
          }
          response.mutable_solution()->Assign(state_->solution.begin(),
                                              state_->solution.end());
          const std::string file =
              absl::StrCat(absl::GetFlag(FLAGS_cp_model_dump_prefix),
                           "wrong_response.pb.txt");
          LOG(INFO) << "Dumping infeasible response proto to '" << file << "'.";
          CHECK(WriteModelProtoToFile(response, file));

          // Crash.
          LOG(FATAL) << "Infeasible LS solution!"
                     << " source: '" << response.solution_info() << "'"
                     << " dumped CpSolverResponse to '" << file << "'.";
        }
      }
    }
  };
}

double ViolationLsSolver::ComputeScore(absl::Span<const double> weights,
                                       int var, int64_t delta,
                                       bool linear_only) {
  ++state_->counters.num_scores_computed;
  double score = evaluator_->WeightedViolationDelta(
      linear_only, weights, var, delta, absl::MakeSpan(state_->solution));
  constexpr double kEpsilon = 1.0 / kint64max;
  score += kEpsilon * delta * evaluator_->ObjectiveCoefficient(var);
  return score;
}

std::pair<int64_t, double> ViolationLsSolver::ComputeLinearJump(int var) {
  const VariableDomains& var_domains = dense_model_.var_domains();
  DCHECK(!var_domains[var].IsFixed());
  const int64_t current_value = state_->solution[var];

  ++state_->counters.num_linear_evals;
  const LinearIncrementalEvaluator& linear_evaluator =
      evaluator_->LinearEvaluator();

  if (var_domains.HasTwoValues(var)) {
    const int64_t min_value = var_domains[var].Min();
    const int64_t max_value = var_domains[var].Max();
    const int64_t delta = current_value == min_value ? max_value - min_value
                                                     : min_value - max_value;
    return std::make_pair(
        delta, ComputeScore(ScanWeights(), var, delta, /*linear_only=*/true));
  }

  // In practice, after a few iterations, the chance of finding an improving
  // move is slim, and we can test that fairly easily with at most two
  // queries!
  //
  // Tricky/Annoying: if the value is not in the domain, we return it.
  const int64_t p1 = var_domains[var].ValueAtOrBefore(current_value - 1);
  const int64_t p2 = var_domains[var].ValueAtOrAfter(current_value + 1);

  std::pair<int64_t, double> best_jump;
  const double v1 = var_domains[var].Contains(p1)
                        ? ComputeScore(ScanWeights(), var, p1 - current_value,
                                       /*linear_only=*/true)
                        : std::numeric_limits<double>::infinity();
  if (v1 < 0.0) {
    // Point p1 is improving. Look for best before it.
    // Note that we can exclude all points after current_value since they are
    // worse and we assume convexity.
    const Domain dom =
        var_domains[var].IntersectionWith(Domain(kint64min, p1 - 1));
    if (dom.IsEmpty()) {
      best_jump = {p1, v1};
    } else {
      tmp_breakpoints_ =
          linear_evaluator.SlopeBreakpoints(var, current_value, dom);
      best_jump = ConvexMinimum<int64_t, double>(
          /*is_to_the_right=*/true, {p1, v1}, tmp_breakpoints_,
          [this, var, current_value](int64_t jump_value) {
            return ComputeScore(ScanWeights(), var, jump_value - current_value,
                                /*linear_only=*/true);
          });
    }
  } else {
    const double v2 = var_domains[var].Contains(p2)
                          ? ComputeScore(ScanWeights(), var, p2 - current_value,
                                         /*linear_only=*/true)
                          : std::numeric_limits<double>::infinity();
    if (v2 < 0.0) {
      // Point p2 is improving. Look for best after it.
      // Similarly, we exclude the other points by convexity.
      const Domain dom =
          var_domains[var].IntersectionWith(Domain(p2 + 1, kint64max));
      if (dom.IsEmpty()) {
        best_jump = {p2, v2};
      } else {
        tmp_breakpoints_ =
            linear_evaluator.SlopeBreakpoints(var, current_value, dom);
        best_jump = ConvexMinimum<int64_t, double>(
            /*is_to_the_right=*/false, {p2, v2}, tmp_breakpoints_,
            [this, var, current_value](int64_t jump_value) {
              return ComputeScore(ScanWeights(), var,
                                  jump_value - current_value,
                                  /*linear_only=*/true);
            });
      }
    } else {
      // We have no improving point, result is either p1 or p2. This is the
      // most common scenario, and requires no breakpoint computation!
      // Choose the direction which increases violation the least,
      // disambiguating by best objective.
      if (v1 < v2) {
        best_jump = {p1, v1};
      } else {
        best_jump = {p2, v2};
      }
    }
  }
  DCHECK_NE(best_jump.first, current_value);
  return std::make_pair(best_jump.first - current_value, best_jump.second);
}

std::pair<int64_t, double> ViolationLsSolver::ComputeGeneralJump(int var) {
  if (!var_occurs_in_non_linear_constraint_[var]) {
    return ComputeLinearJump(var);
  }
  const VariableDomains& var_domains = dense_model_.var_domains();
  Domain domain = var_domains[var];
  if (domain.IsFixed()) return std::make_pair(0, 0.0);

  ++state_->counters.num_general_evals;
  const int64_t current_value = state_->solution[var];
  domain = domain.IntersectionWith(
      Domain(current_value, current_value).Complement());
  std::pair<int64_t, double> result;
  {
    DeterministicTimer<{.scale = 8.1e-08, .offset = 4.1e-07}> timer(
        &dtime_, domain.NumIntervals());
    for (int i = 0; i < domain.NumIntervals(); ++i) {
      const int64_t min_delta = domain[i].start - current_value;
      const int64_t max_delta = domain[i].end - current_value;
      const auto& [delta, score] = RangeConvexMinimum<int64_t, double>(
          min_delta, max_delta + 1, [&](int64_t delta) -> double {
            return ComputeScore(ScanWeights(), var, delta,
                                /*linear_only=*/false);
          });
      if (i == 0 || score < result.second) {
        result = std::make_pair(delta, score);
      }
    }
  }
  DCHECK(domain.Contains(current_value + result.first))
      << current_value << "+" << result.first << "  not in domain "
      << domain.ToString();
  return result;
}

void ViolationLsSolver::UpdateViolatedConstraintWeights() {
  ++state_->counters.num_weight_updates;

  // Because we update the weight incrementally, it is better to not have a
  // super high magnitude, otherwise doing +max_weight and then -max_weight
  // will just ignore any constraint with a small weight and our
  // DCHECK(JumpIsUpToDate(var)) will fail more often.
  const double kMaxWeight = 1e10;
  const double kBumpFactor = 1.0 / params_.feasibility_jump_decay();
  const VariableDomains& var_domains = dense_model_.var_domains();
  const int num_variables = var_domains.size();
  if (state_->options.use_decay) {
    state_->bump_value *= kBumpFactor;
  }

  // Note that ViolatedConstraints() might contain only linear constraints
  // depending on how it was initialized and updated.
  bool rescale = false;
  {
    DeterministicTimer<{.scale = 2.6e-08}> timer(
        &dtime_, evaluator_->ViolatedConstraints().size());
    for (const int c : evaluator_->ViolatedConstraints()) {
      DCHECK(evaluator_->IsViolated(c));
      if (state_->options.use_compound_moves) {
        DCHECK_EQ(state_->compound_weights[c], state_->weights[c]);
      }
      state_->weights[c] += state_->bump_value;
      if (state_->options.use_compound_moves) {
        state_->compound_weights[c] = state_->weights[c];
      }
      if (state_->weights[c] > kMaxWeight) {
        rescale = true;
      }
    }
  }

  if (rescale) {
    const double factor = 1.0 / kMaxWeight;
    state_->bump_value *= factor;
    for (int c = 0; c < state_->weights.size(); ++c) {
      state_->weights[c] *= factor;
      if (state_->options.use_compound_moves) {
        state_->compound_weights[c] *= factor;
      }
    }
    jumps_.RecomputeAll(num_variables);
    return;
  }

  // Update weight incrementally.
  //
  // To maximize floating point precision, we compute the change to jump value
  // first and then apply it in one go. Also, in most situations the change is
  // purely integer and should fit exactly in a double, so we don't depend on
  // the order in which constraints are listed.
  LinearIncrementalEvaluator* linear_evaluator =
      evaluator_->MutableLinearEvaluator();
  linear_evaluator->ClearAffectedVariables();
  for_weight_update_.resize(num_variables);
  {
    DeterministicTimer<{.scale = 3.1e-08}> timer(
        &dtime_, evaluator_->ViolatedConstraints().size());
    for (const int c : evaluator_->ViolatedConstraints()) {
      if (c < evaluator_->NumLinearConstraints()) {
        linear_evaluator->UpdateScoreOnWeightUpdate(
            c, jumps_.Deltas(), absl::MakeSpan(for_weight_update_));
      } else {
        for (const int v : evaluator_->ConstraintToVars(c)) {
          jumps_.Recompute(v);
          AddVarToScan(v);
        }
      }
    }
  }

  // Recompute the affected jumps.
  // Note that the constraint violations are unaffected.
  absl::Span<double> scores = jumps_.MutableScores();
  DeterministicTimer<{.scale = 1.6e-08}> timer(
      &dtime_, linear_evaluator->VariablesAffectedByLastUpdate().size());
  for (const int var : linear_evaluator->VariablesAffectedByLastUpdate()) {
    // Apply the delta.
    //
    // TODO(user): We could compute the minimal bump that would lead to a
    // good move. That might change depending on the jump value though, so
    // we can only do that easily for Booleans.
    if (!var_domains.HasTwoValues(var)) {
      jumps_.Recompute(var);
    } else {
      // We may know the correct score for binary vars.
      scores[var] += state_->bump_value * for_weight_update_[var];
    }
    AddVarToScan(var);
  }
}

bool ViolationLsSolver::DoSomeLinearIterations() {
  if (VLOG_IS_ON(1)) {
    shared_response_->LogMessageWithThrottling(name(), OneLineStats());
  }

  // TODO(user): It should be possible to support compound moves with
  // the specialized linear code, but let's keep it simpler for now.
  if (state_->options.use_compound_moves) return true;

  evaluator_->RecomputeViolatedList(/*linear_only=*/true);
  jumps_.SetComputeFunction(
      absl::bind_front(&ViolationLsSolver::ComputeLinearJump, this));
  RecomputeVarsToScan();

  // Do a batch of a given dtime.
  // Outer loop: when no more greedy moves, update the weight.
  const VariableDomains& var_domains = dense_model_.var_domains();
  const double dtime_threshold =
      DeterministicTime() + params_.feasibility_jump_batch_dtime();
  DeterministicTimer<{.scale = 1.4e-07, .offset = 2.0e-06}> timer(&dtime_);
  while (DeterministicTime() < dtime_threshold) {
    // Inner loop: greedy descent.
    while (DeterministicTime() < dtime_threshold) {
      timer.Advance(1);
      // Take the best jump score amongst some random candidates.
      // It is okay if we pick twice the same, we don't really care.
      int best_var;
      int64_t best_value;
      double best_score;
      if (!ScanRelevantVariables(/*num_to_scan=*/5, &best_var, &best_value,
                                 &best_score)) {
        break;
      }

      // Perform the move.
      ++state_->counters.num_linear_moves;
      const int64_t prev_value = state_->solution[best_var];
      state_->solution[best_var] = best_value;
      evaluator_->UpdateLinearScores(best_var, prev_value, best_value,
                                     state_->weights, jumps_.Deltas(),
                                     jumps_.MutableScores());
      evaluator_->UpdateViolatedList();
      OnValueChange(best_var, best_value);

      MarkJumpsThatNeedToBeRecomputed(best_var);
      if (var_domains.HasTwoValues(best_var)) {
        // We already know the score of undoing the move we just did, and that
        // this is optimal.
        jumps_.SetJump(best_var, prev_value - best_value, -best_score);
      }
    }
    if (ShouldStop()) return false;

    // We will update the weight unless the queue is non-empty.
    if (vars_to_scan_.empty()) {
      // Note that we only count linear constraints as violated here.
      if (evaluator_->ViolatedConstraints().empty()) return true;
      UpdateViolatedConstraintWeights();
    }
  }
  return false;
}

// Update the jump scores.
//
// We incrementally maintain the score (except for best_var).
// However for non-Booleans, we still need to recompute the jump value.
// We will do that in a lazy fashion.
//
// TODO(user): In the paper, they just recompute the scores and only
// change the jump values when the constraint weight changes. Experiment?
// Note however that the current code is quite fast.
//
// TODO(user): For non-Booleans, we could easily detect if a non-improving
// score cannot become improving. We don't need to add such variables to
// the queue.
void ViolationLsSolver::MarkJumpsThatNeedToBeRecomputed(int changed_var) {
  // To keep DCHECKs happy. Note that we might overwrite this afterwards with
  // the known score/jump of undoing the move.
  jumps_.Recompute(changed_var);

  DeterministicTimer<{.scale = 9.6e-09, .offset = 1.0e-09}> timer(&dtime_);
  uint64_t num_ops = 0;

  // Generic part.
  // No optimization there, we just update all touched variables.
  // We need to do this before the Linear part, so that the status is correct in
  // AddVarToScan() for variables with two values.
  num_ops += evaluator_->VarToGeneralConstraints(changed_var).size();
  for (const int c : evaluator_->VarToGeneralConstraints(changed_var)) {
    num_ops += evaluator_->GeneralConstraintToVars(c).size();
    for (const int var : evaluator_->GeneralConstraintToVars(c)) {
      jumps_.Recompute(var);
      AddVarToScan(var);
    }
  }

  // Linear part.
  num_ops += evaluator_->VariablesAffectedByLastLinearUpdate().size();
  for (const int var : evaluator_->VariablesAffectedByLastLinearUpdate()) {
    if (!dense_model_.var_domains().HasTwoValues(var)) {
      jumps_.Recompute(var);
    }
    AddVarToScan(var);
  }
  timer.Advance(num_ops);
}

bool ViolationLsSolver::DoSomeGeneralIterations() {
  if (!state_->options.use_compound_moves &&
      evaluator_->NumNonLinearConstraints() == 0) {
    return true;
  }
  // Non-linear constraints are not evaluated in the linear phase.
  evaluator_->ComputeAllNonLinearViolations(state_->solution);
  evaluator_->RecomputeViolatedList(/*linear_only=*/false);
  if (evaluator_->NumNonLinearConstraints() == 0) {
    jumps_.SetComputeFunction(
        absl::bind_front(&ViolationLsSolver::ComputeLinearJump, this));
  } else {
    jumps_.SetComputeFunction(
        absl::bind_front(&ViolationLsSolver::ComputeGeneralJump, this));
  }
  RecomputeVarsToScan();

  const VariableDomains& var_domains = dense_model_.var_domains();
  const double dtime_threshold =
      DeterministicTime() + params_.feasibility_jump_batch_dtime();
  DeterministicTimer<{.scale = 2.3e-07, .offset = 2.7e-06}> iter_timer(&dtime_);
  while (DeterministicTime() < dtime_threshold) {
    iter_timer.Advance(1);
    if (ShouldStop()) return false;
    int var;
    int64_t new_value;
    double score;
    const bool found_move = ScanRelevantVariables(
        /*num_to_scan=*/3, &var, &new_value, &score);
    const bool backtrack =
        !found_move && state_->move->Backtrack(&var, &new_value, &score);
    if (found_move || backtrack) {
      if (backtrack) ++state_->counters.num_backtracks;
      DCHECK_NE(var, -1) << var << " " << found_move << " " << backtrack;

      // Perform the move.
      ++state_->counters.num_general_moves;
      const int64_t prev_value = state_->solution[var];
      DCHECK_NE(prev_value, new_value);
      state_->solution[var] = new_value;

      // Update the linear part and non-linear part.
      evaluator_->UpdateLinearScores(var, prev_value, new_value, ScanWeights(),
                                     jumps_.Deltas(), jumps_.MutableScores());
      evaluator_->UpdateNonLinearViolations(var, prev_value, state_->solution);
      evaluator_->UpdateViolatedList();
      OnValueChange(var, new_value);

      if (state_->options.use_compound_moves && !backtrack) {
        // `!backtrack` is just an optimisation - we can never break any new
        // constraints on backtrack, so we can never change any
        // compound_weight_.
        DeterministicTimer<{.scale = 3.2e-09, .offset = 1.1e-07}> timer(
            &dtime_);
        uint64_t num_ops = evaluator_->last_update_violation_changes().size();
        for (const auto& c : evaluator_->last_update_violation_changes()) {
          if (evaluator_->IsViolated(c) &&
              state_->compound_weights[c] != state_->weights[c]) {
            state_->compound_weights[c] = state_->weights[c];
            if (!state_->in_compound_weight_changed[c]) {
              state_->in_compound_weight_changed[c] = true;
              state_->compound_weight_changed.push_back(c);
            }
            num_ops += evaluator_->ConstraintToVars(c).size();
            for (const int v : evaluator_->ConstraintToVars(c)) {
              jumps_.Recompute(v);
              // Vars will be added in MarkJumpsThatNeedToBeRecomputed().
            }
          } else if (!evaluator_->IsViolated(c) &&
                     !state_->in_compound_weight_changed[c] &&
                     state_->compound_weights[c] == state_->weights[c]) {
            state_->in_compound_weight_changed[c] = true;
            state_->compound_weight_changed.push_back(c);
          }
        }
        timer.Advance(num_ops);
      }

      // Check that the score for undoing the move is -score with both the
      // default weights (which may be `state_->weights` or
      // `state_->compound_weights`), and with `weights` explicitly.
      // TODO(user): Re-enable DCHECK.
      if (/* DISABLES CODE */ false && !state_->options.use_decay) {
        DCHECK_EQ(-score, ComputeScore(state_->weights, var,
                                       prev_value - new_value, false));
        DCHECK_EQ(-score, ComputeScore(ScanWeights(), var,
                                       prev_value - new_value, false));
      }

      MarkJumpsThatNeedToBeRecomputed(var);
      if (var_domains.HasTwoValues(var)) {
        // We already know the score of the only possible move (undoing what we
        // just did).
        jumps_.SetJump(var, prev_value - new_value, -score);
      }

      if (state_->options.use_compound_moves && !backtrack) {
        // Make sure we can undo the move.
        DCHECK_NE(prev_value, state_->solution[var]);
        state_->move->Push(var, prev_value, score);
        if (state_->move->Score() < 0) {
          state_->counters.num_compound_moves += state_->move->Size();
          state_->move->Clear();
          state_->compound_move_max_discrepancy = 0;
        }
      }
      continue;
    }

    DCHECK_EQ(state_->move->Size(), 0);
    if (evaluator_->ViolatedConstraints().empty()) return true;
    if (state_->options.use_compound_moves) {
      ResetChangedCompoundWeights();
    }
    if (!state_->options.use_compound_moves ||
        ++state_->compound_move_max_discrepancy > 2) {
      state_->compound_move_max_discrepancy = 0;
      UpdateViolatedConstraintWeights();
    }
  }
  return false;
}

void ViolationLsSolver::ResetChangedCompoundWeights() {
  if (!state_->options.use_compound_moves) return;
  DCHECK_EQ(state_->move->Size(), 0);
  DeterministicTimer<{.scale = 1.6e-08, .offset = 2.5e-07}> timer(&dtime_);
  uint64_t num_ops = state_->compound_weight_changed.size();
  for (const int c : state_->compound_weight_changed) {
    state_->in_compound_weight_changed[c] = false;
    const double expected_weight =
        (evaluator_->IsViolated(c) ? 1.0 : kCompoundDiscount) *
        state_->weights[c];
    if (state_->compound_weights[c] == expected_weight) continue;
    state_->compound_weights[c] = expected_weight;
    num_ops += evaluator_->ConstraintToVars(c).size();
    for (const int var : evaluator_->ConstraintToVars(c)) {
      jumps_.Recompute(var);
      AddVarToScan(var);
    }
  }
  state_->compound_weight_changed.clear();
  timer.Advance(num_ops);
}

bool ViolationLsSolver::ShouldExtendCompoundMove(double score, double novelty) {
  if (state_->move->Score() + score - std::max(novelty, 0.0) < 0) {
    return true;
  }
  return score < state_->move->BestChildScore();
}

bool ViolationLsSolver::ScanRelevantVariables(int num_to_scan, int* best_var,
                                              int64_t* best_value,
                                              double* best_score) {
  if (ShouldStop()) return false;
  if (state_->move->Discrepancy() > state_->compound_move_max_discrepancy) {
    return false;
  }
  DeterministicTimer<{.scale = 5.9e-08}> timer(&dtime_);
  uint64_t num_ops = 0;
  auto clearup =
      absl::MakeCleanup([&timer, &num_ops] { timer.Advance(num_ops); });

  double best_scan_score = 0.0;
  int num_good = 0;
  int best_index = -1;
  *best_var = -1;
  *best_score = 0.0;

  auto remove_var_to_scan_at_index = [&](int index) {
    in_vars_to_scan_[vars_to_scan_[index]] = false;
    vars_to_scan_[index] = vars_to_scan_.back();
    vars_to_scan_.pop_back();
    if (best_index == vars_to_scan_.size()) {
      best_index = index;
    }
  };
  while (!vars_to_scan_.empty() && num_good < num_to_scan) {
    num_ops += 6;  // We are slow here.
    const int index = absl::Uniform<int>(random_, 0, vars_to_scan_.size());
    const int var = vars_to_scan_[index];
    DCHECK_GE(var, 0);
    DCHECK(in_vars_to_scan_[var]);

    if (!ShouldScan(var)) {
      remove_var_to_scan_at_index(index);
      continue;
    }
    const auto [delta, scan_score] = jumps_.GetJump(var);
    if (ShouldStop()) return false;
    const int64_t current_value = state_->solution[var];
    DCHECK(dense_model_.var_domains()[var].Contains(current_value + delta))
        << var << " " << current_value << "+" << delta << " not in "
        << dense_model_.var_domains()[var].ToString();
    DCHECK(!dense_model_.var_domains()[var].IsFixed());
    if (scan_score >= 0) {
      remove_var_to_scan_at_index(index);
      continue;
    }
    double score = scan_score;
    if (state_->options.use_compound_moves) {
      // We only use compound moves in general iterations.
      score = ComputeScore(
          state_->weights, var, delta,
          /*linear_only=*/!var_occurs_in_non_linear_constraint_[var]);
      if (!ShouldExtendCompoundMove(score, score - scan_score)) {
        remove_var_to_scan_at_index(index);
        continue;
      }
    }

    ++num_good;
    if (scan_score < best_scan_score) {
      DCHECK_NE(delta, 0) << score;
      *best_var = var;
      *best_value = current_value + delta;
      *best_score = score;
      best_scan_score = scan_score;
      best_index = index;
    }
  }
  if (best_index != -1) {
    DCHECK_GT(num_good, 0);
    DCHECK_GE(*best_var, 0);
    DCHECK_EQ(*best_var, vars_to_scan_[best_index]);
    remove_var_to_scan_at_index(best_index);
    return true;
  }
  return false;
}

void ViolationLsSolver::AddVarToScan(int var) {
  DCHECK_GE(var, 0);
  if (in_vars_to_scan_[var]) return;
  if (!ShouldScan(var)) return;
  vars_to_scan_.push_back(var);
  in_vars_to_scan_[var] = true;
}

bool ViolationLsSolver::ShouldScan(int var) const {
  DCHECK_GE(var, 0);

  if (state_->move->OnStack(var)) return false;

  if (!jumps_.NeedRecomputation(var)) {
    // We already have the score/jump of that variable.
    const double score = jumps_.Score(var);
    return score < 0.0;
  }

  // See RecomputeVarsToScan(), we shouldn't have any fixed variables here.
  const VariableDomains& var_domains = dense_model_.var_domains();
  DCHECK(!var_domains.IsFixed(var));

  // Return true iff var has a better objective value in its domain.
  if (has_better_objective_value_[var]) return true;

  // We will need to recompute the score. Let's skip variables for which we know
  // in advance that there will be no good score.
  //
  // For the objective, we don't care if it is violated or not, we only want
  // to scan variable that might improve it (and thus reduce its violation if it
  // is violated).
  //
  // TODO(user): We should generalize the objective logic to all constraints.
  // There is no point scanning a variable of a violated constraint if it is at
  // the wrong bound and cannot improve the violation!
  return evaluator_->NumViolatedConstraintsForVarIgnoringObjective(var) > 0;
}

void ViolationLsSolver::RecomputeVarsToScan() {
  const VariableDomains& var_domains = dense_model_.var_domains();
  const int num_variables = var_domains.size();
  jumps_.RecomputeAll(num_variables);
  DCHECK(SlowCheckNumViolatedConstraints());

  in_vars_to_scan_.assign(num_variables, false);
  vars_to_scan_.clear();

  // Since the fixed status never changes during one batch, we mark such
  // variables as "in_vars_to_scan_" even if we don't add them here. This allows
  // skipping them without any extra lookup.
  for (const int var : var_domains.FixedVariables()) {
    in_vars_to_scan_[var] = true;
  }

  DeterministicTimer<{.scale = 3.1e-09, .offset = 5.9e-07}> timer(&dtime_);
  uint64_t num_ops = evaluator_->ViolatedConstraints().size();
  for (const int c : evaluator_->ViolatedConstraints()) {
    num_ops += evaluator_->ConstraintToVars(c).size();
    for (const int v : evaluator_->ConstraintToVars(c)) {
      AddVarToScan(v);
    }
  }
  timer.Advance(num_ops);
}

void ViolationLsSolver::OnValueChange(int var, int64_t value) {
  const Domain& domain = dense_model_.var_domains()[var];
  has_better_objective_value_[var] =
      (objective_is_positive_[var] && value > domain.Min()) ||
      (objective_is_negative_[var] && value < domain.Max());
}

bool ViolationLsSolver::SlowCheckNumViolatedConstraints() const {
  std::vector<int> result;
  result.assign(dense_model_.var_domains().size(), 0);
  for (const int c : evaluator_->ViolatedConstraints()) {
    if (evaluator_->IsObjectiveConstraint(c)) continue;
    for (const int v : evaluator_->ConstraintToVars(c)) {
      ++result[v];
    }
  }
  for (int v = 0; v < result.size(); ++v) {
    CHECK_EQ(result[v],
             evaluator_->NumViolatedConstraintsForVarIgnoringObjective(v));
  }
  return true;
}

void CompoundMoveBuilder::Clear() {
  for (const UnitMove& move : stack_) {
    var_on_stack_[move.var] = false;
  }
  stack_.clear();
}

bool CompoundMoveBuilder::OnStack(int var) const {
  return !stack_.empty() && var_on_stack_[var];
}

bool CompoundMoveBuilder::Backtrack(int* var, int64_t* value, double* score) {
  if (stack_.empty()) return false;
  *var = stack_.back().var;
  *value = stack_.back().prev_value;
  *score = stack_.back().score;
  var_on_stack_[*var] = false;
  stack_.pop_back();
  if (!stack_.empty()) {
    ++stack_.back().discrepancy;
  }
  return true;
}

void CompoundMoveBuilder::Push(int var, int64_t prev_value, double score) {
  DCHECK(!var_on_stack_[var]);
  if (!stack_.empty()) {
    stack_.back().best_child_score =
        std::min(stack_.back().best_child_score, score);
  }
  var_on_stack_[var] = true;
  stack_.push_back({
      .var = var,
      .prev_value = prev_value,
      .score = -score,
      .cumulative_score = Score() + score,
      .discrepancy = Discrepancy(),
  });
}

bool CompoundMoveBuilder::StackValuesInDomains(
    absl::Span<const Domain> var_domains) const {
  for (const UnitMove& move : stack_) {
    if (!var_domains[move.var].Contains(move.prev_value)) return false;
  }
  return true;
}

}  // namespace operations_research::sat
