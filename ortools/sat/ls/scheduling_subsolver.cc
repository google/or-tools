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

#include "ortools/sat/ls/scheduling_subsolver.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/sat/ls/scheduling_search.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/stat_tables.h"
#include "ortools/sat/subsolver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

ConstraintUpSchedulingSubSolver::ConstraintUpSchedulingSubSolver(
    absl::string_view name, const CpModelProto& model_proto,
    const SatParameters& params, bool split_in_chunks,
    ModelSharedTimeLimit* shared_time_limit,
    SharedResponseManager* shared_response, SharedStatTables* stat_tables,
    int worker_id, SharedBoundsManager* shared_bounds)
    : SubSolver(name, SubSolver::FULL_PROBLEM),
      model_proto_(model_proto),
      params_(params),
      split_in_chunks_(split_in_chunks),
      shared_time_limit_(shared_time_limit),
      shared_response_(shared_response),
      stat_tables_(stat_tables),
      shared_bounds_(shared_bounds),
      rng_(static_cast<uint64_t>(params.random_seed() + worker_id * 1009) *
               0x9E3779B97F4A7C15ULL +
           static_cast<uint64_t>(worker_id) * 0xBF58476D1CE4E5B9ULL + 17ULL) {
  index_.Build(model_proto_);
  // Joint models (e.g. vehicle routing with cumulative resources) can match
  // both primitives: dispatch to the one that leaves fewer residual
  // constraints for the generic evaluator.
  const bool use_routing =
      routing_index_.Build(model_proto_) &&
      (!index_.has_scheduling() || routing_index_.num_residual_constraints() <
                                       index_.num_residual_constraints());
  if (index_.has_scheduling() && !use_routing) {
    domain_mode_ = DomainMode::kScheduling;
    SchedulingSearchOptions opts;
    opts.sync_interval = 64;
    // Per-call chunk iteration budget in deterministic interleaved mode
    // (0 = run until `time_limit` / `stop_flag_` in dedicated full-time mode).
    opts.max_iterations = split_in_chunks_ ? 512 : 0;
    opts.deterministic_mode = split_in_chunks_;
    // Diversify search hyperparameters across multi-worker pure LS portfolios
    // (1, 4, 8 workers) so sibling threads explore complementary basins.
    if (worker_id > 0) {
      static constexpr int kN8Radii[] = {6, 4, 10, 8, 3, 12, 6, 16};
      static constexpr int kPopSizes[] = {24, 16, 32, 20, 40, 12, 28, 36};
      static constexpr int kWtTopK[] = {32, 16, 48, 24, 64, 20, 40, 32};
      opts.n8_leap_radius = kN8Radii[worker_id % 8];
      opts.memetic_population_size = kPopSizes[worker_id % 8];
      opts.wt_verify_top_k = kWtTopK[worker_id % 8];
      opts.max_elite_pool = 12 + (worker_id % 4) * 4;
    }
    engine_ = std::make_unique<SchedulingLocalSearchEngine>(index_, opts);
  } else if (use_routing) {
    domain_mode_ = DomainMode::kRouting;
    RoutingSearchConfig rcfg;
    rcfg.max_iterations = split_in_chunks_ ? 32 : 0;
    if (worker_id > 0) {
      static constexpr int kGranular[] = {30, 20, 40, 25, 35, 16, 40, 28};
      static constexpr int kMinPop[] = {16, 12, 24, 20, 14, 28, 18, 22};
      rcfg.granular_k = kGranular[worker_id % 8];
      rcfg.hgs_min_pop = kMinPop[worker_id % 8];
      rcfg.hgs_max_pop = rcfg.hgs_min_pop * 2;
      rcfg.hgs_nb_close = 2 + (worker_id % 3);
    }
    routing_engine_ =
        std::make_unique<RoutingLocalSearchEngine>(routing_index_, rcfg);
  }
  if (shared_bounds_ != nullptr && domain_mode_ != DomainMode::kNone) {
    shared_bounds_id_ = shared_bounds_->RegisterNewId(name);
  }
}

bool ConstraintUpSchedulingSubSolver::TakeStagedBounds(
    std::vector<int>* vars, std::vector<int64_t>* lbs,
    std::vector<int64_t>* ubs) {
  absl::MutexLock lock(mutex_);
  if (staged_bound_vars_.empty()) return false;
  num_bounds_received_ += static_cast<int64_t>(staged_bound_vars_.size());
  vars->swap(staged_bound_vars_);
  lbs->swap(staged_bound_lbs_);
  ubs->swap(staged_bound_ubs_);
  staged_bound_vars_.clear();
  staged_bound_lbs_.clear();
  staged_bound_ubs_.clear();
  return true;
}

ConstraintUpSchedulingSubSolver::~ConstraintUpSchedulingSubSolver() {
  if (params_.log_search_progress() && shared_bounds_id_ >= 0) {
    const int64_t banned = engine_ != nullptr ? engine_->num_banned_modes()
                           : routing_engine_ != nullptr
                               ? routing_engine_->num_banned_arcs()
                               : 0;
    absl::MutexLock lock(mutex_);
    LOG(INFO) << name() << ": shared-bounds received=" << num_bounds_received_
              << " pruned " << (engine_ != nullptr ? "modes" : "arcs") << "="
              << banned;
  }
  // A high rejection rate (written solutions failing `SolutionIsFeasible`)
  // points at a detection bug: some constraint is owned but not captured.
  if (params_.log_search_progress() && engine_ != nullptr) {
    const SchedulingSearchStats& stats = engine_->stats();
    absl::MutexLock lock(mutex_);
    LOG(INFO) << name() << ": engine=" << stats.engine_name
              << " verified=" << stats.verified_solutions
              << " rejected=" << stats.rejected_unverified;
  }
  if (params_.log_search_progress() && routing_engine_ != nullptr) {
    const RoutingSearchStats& stats = routing_engine_->stats();
    absl::MutexLock lock(mutex_);
    LOG(INFO) << name() << ": engine=" << stats.engine_name
              << " verified=" << stats.verified_solutions
              << " rejected=" << stats.rejected_unverified;
  }
  if (stat_tables_ != nullptr) {
    stat_tables_->AddTimingStat(*this);
  }
}

void ConstraintUpSchedulingSubSolver::Synchronize() {
  if (shared_response_->ProblemIsSolved() ||
      shared_time_limit_->LimitReached()) {
    stop_flag_.store(true, std::memory_order_relaxed);
  }
  absl::MutexLock lock(mutex_);
  if (dtime_since_last_sync_ > 0.0) {
    AddTaskDeterministicDuration(dtime_since_last_sync_);
    if (split_in_chunks_) {
      // In full-time mode (`!split_in_chunks_`), `flush_dtime()` already
      // advances `shared_time_limit_` incrementally; advancing again here
      // would double-count deterministic time.
      shared_time_limit_->AdvanceDeterministicTime(dtime_since_last_sync_);
    }
    dtime_since_last_sync_ = 0.0;
  }
  // Stage the latest external best solution strictly inside `Synchronize()`
  // only when strictly better than `last_staged_external_obj_` so we never
  // repeatedly re-stage the same external solution across chunks.
  if (shared_response_->HasFeasibleSolution()) {
    const auto sol_ptr =
        shared_response_->SolutionPool().BestSolutions().GetSolution(0);
    if (sol_ptr != nullptr && sol_ptr->rank < last_staged_external_obj_) {
      staged_external_sol_ = sol_ptr->variable_values;
      staged_external_obj_ = sol_ptr->rank;
      last_staged_external_obj_ = sol_ptr->rank;
      has_staged_external_ = true;
      waiting_for_external_solution_ = false;
    }
  }
  // Stage newly shared level-zero bounds (deterministic boundary).
  if (shared_bounds_id_ >= 0) {
    std::vector<int> vars;
    std::vector<int64_t> lbs;
    std::vector<int64_t> ubs;
    shared_bounds_->GetChangedBounds(shared_bounds_id_, &vars, &lbs, &ubs);
    staged_bound_vars_.insert(staged_bound_vars_.end(), vars.begin(),
                              vars.end());
    staged_bound_lbs_.insert(staged_bound_lbs_.end(), lbs.begin(), lbs.end());
    staged_bound_ubs_.insert(staged_bound_ubs_.end(), ubs.begin(), ubs.end());
  }
}

bool ConstraintUpSchedulingSubSolver::IsDone() {
  if (domain_mode_ == DomainMode::kNone) return true;
  if (shared_response_->ProblemIsSolved()) return true;
  if (shared_time_limit_->LimitReached()) return true;
  absl::MutexLock lock(mutex_);
  return !split_in_chunks_ && finished_full_run_ &&
         !waiting_for_external_solution_ && !task_in_flight_;
}

bool ConstraintUpSchedulingSubSolver::TaskIsAvailable() {
  if (IsDone()) return false;
  absl::MutexLock lock(mutex_);
  if (task_in_flight_) return false;
  if (waiting_for_external_solution_) {
    return has_staged_external_ ||
           (!split_in_chunks_ && shared_response_->HasFeasibleSolution());
  }
  if (!split_in_chunks_ && finished_full_run_) return false;
  return true;
}

std::function<void()> ConstraintUpSchedulingSubSolver::GenerateTask(
    int64_t /*task_id*/) {
  bool run_init = false;
  std::vector<int64_t> staged_sol;
  {
    absl::MutexLock lock(mutex_);
    task_in_flight_ = true;
    run_init = !initialized_;
    initialized_ = true;
    waiting_for_external_solution_ = false;
    if (has_staged_external_) {
      staged_sol = staged_external_sol_;
      has_staged_external_ = false;
    }
  }

  return [this, run_init, staged_sol = std::move(staged_sol)]() {
    TimeLimit local_tl;
    local_tl.ResetLimitFromParameters(params_);
    shared_time_limit_->UpdateLocalLimit(&local_tl);
    local_tl.RegisterExternalBooleanAsLimit(&stop_flag_);

    // For chunked deterministic mode, cap deterministic time per slice without
    // ever exceeding the global deterministic limit.
    if (split_in_chunks_) {
      const double chunk_dtime =
          std::max(0.1, params_.interleave_batch_size() * 0.1);
      const double cur_limit = local_tl.GetDeterministicLimit();
      const double next_limit =
          local_tl.GetElapsedDeterministicTime() + chunk_dtime;
      local_tl.ChangeDeterministicLimit(std::min(cur_limit, next_limit));
    }

    double last_flushed_dtime = local_tl.GetElapsedDeterministicTime();
    auto flush_dtime = [&]() {
      const double now_dtime = local_tl.GetElapsedDeterministicTime();
      const double delta = std::max(0.0, now_dtime - last_flushed_dtime);
      if (delta > 0.0) {
        last_flushed_dtime = now_dtime;
        if (!split_in_chunks_) {
          // Keep `shared_time_limit_` updated during long full-time runs so
          // `max_deterministic_time` remains accurate.
          shared_time_limit_->AdvanceDeterministicTime(delta);
        }
        absl::MutexLock lock(mutex_);
        dtime_since_last_sync_ += delta;
      }
    };

    if (domain_mode_ == DomainMode::kRouting) {
      RoutingSearchCallbacks rcbs;
      rcbs.on_solution = [this](const RoutingIncumbent& inc) {
        if (!SolutionIsFeasible(model_proto_, inc.verified_solution)) return;
        shared_response_->NewSolution(inc.verified_solution,
                                      absl::StrCat(name(), "_", inc.source));
      };
      rcbs.on_dtime_flush = [&](double) { flush_dtime(); };
      rcbs.pull_shared_bounds = [this](std::vector<int>* vars,
                                       std::vector<int64_t>* lbs,
                                       std::vector<int64_t>* ubs) {
        return TakeStagedBounds(vars, lbs, ubs);
      };
      rcbs.pull_external_incumbent = [this](std::vector<int64_t>* out_sol,
                                            int64_t* out_obj) -> bool {
        if (split_in_chunks_) return false;
        if (!shared_response_->HasFeasibleSolution()) return false;
        const auto sol_ptr =
            shared_response_->SolutionPool().BestSolutions().GetSolution(0);
        if (sol_ptr == nullptr) return false;
        const int64_t best_inner =
            model_proto_.has_objective()
                ? ComputeInnerObjective(model_proto_.objective(),
                                        sol_ptr->variable_values)
                : 0;
        if (routing_engine_->has_incumbent() &&
            best_inner >= routing_engine_->best_incumbent().inner_objective) {
          return false;
        }
        *out_sol = sol_ptr->variable_values;
        *out_obj = best_inner;
        return true;
      };

      if (!staged_sol.empty()) {
        routing_engine_->InjectExternalSolution(staged_sol, "shared_seed");
      } else if (!split_in_chunks_ && shared_response_->HasFeasibleSolution()) {
        const auto sol_ptr =
            shared_response_->SolutionPool().BestSolutions().GetSolution(0);
        if (sol_ptr != nullptr) {
          routing_engine_->InjectExternalSolution(sol_ptr->variable_values,
                                                  "shared_seed");
        }
      }

      if (run_init && !routing_engine_->has_incumbent()) {
        routing_engine_->RunInitialHeuristics(rng_, &local_tl, rcbs);
        flush_dtime();
      }
      const bool should_stop =
          stop_flag_.load(std::memory_order_relaxed) ||
          (!split_in_chunks_ && shared_response_->ProblemIsSolved()) ||
          local_tl.LimitReached();
      if (!should_stop) {
        routing_engine_->RunSearch(rng_, &local_tl, rcbs);
      }
      flush_dtime();
      {
        absl::MutexLock lock(mutex_);
        task_in_flight_ = false;
        if (!routing_engine_->has_incumbent()) {
          waiting_for_external_solution_ = true;
        } else if (!split_in_chunks_) {
          finished_full_run_ = true;
        }
      }
      return;
    }

    SchedulingSearchCallbacks cbs;
    cbs.on_solution = [this](const SchedulingIncumbent& inc) {
      // Non-negotiable CP-SAT solution validation guard right before sharing.
      if (!SolutionIsFeasible(model_proto_, inc.verified_solution)) return;
      shared_response_->NewSolution(inc.verified_solution,
                                    absl::StrCat(name(), "_", inc.source));
    };
    cbs.on_progress = [&](const SchedulingSearchStats&) { flush_dtime(); };
    cbs.pull_shared_bounds = [this](std::vector<int>* vars,
                                    std::vector<int64_t>* lbs,
                                    std::vector<int64_t>* ubs) {
      return TakeStagedBounds(vars, lbs, ubs);
    };

    cbs.pull_external_incumbent = [this](std::vector<int64_t>* out_sol,
                                         int64_t* out_obj) -> bool {
      if (split_in_chunks_) {
        // In deterministic chunked mode, external solutions are only consumed
        // at `Synchronize()` boundaries.
        return false;
      }
      if (shared_response_->ProblemIsSolved() ||
          shared_time_limit_->LimitReached()) {
        stop_flag_.store(true, std::memory_order_relaxed);
        return false;
      }
      const auto& best_pool = shared_response_->SolutionPool().BestSolutions();
      if (best_pool.NumSolutions() == 0) return false;
      const auto sol_ptr = best_pool.GetSolution(0);
      if (sol_ptr == nullptr) return false;
      *out_sol = sol_ptr->variable_values;
      *out_obj = sol_ptr->rank;
      return true;
    };

    // Import any solution staged during `Synchronize()` (or available at start
    // in non-deterministic mode).
    if (!staged_sol.empty()) {
      engine_->ImportSolution(staged_sol, "shared_seed");
    } else if (!split_in_chunks_ && shared_response_->HasFeasibleSolution()) {
      const auto sol_ptr =
          shared_response_->SolutionPool().BestSolutions().GetSolution(0);
      if (sol_ptr != nullptr) {
        engine_->ImportSolution(sol_ptr->variable_values, "shared_seed");
      }
    }

    if (run_init && !engine_->has_incumbent()) {
      engine_->InitializeFromHeuristics(rng_, &local_tl, cbs);
      flush_dtime();
    }

    const bool sched_should_stop =
        stop_flag_.load(std::memory_order_relaxed) ||
        (!split_in_chunks_ && shared_response_->ProblemIsSolved()) ||
        local_tl.LimitReached();
    if (engine_->has_incumbent() && !sched_should_stop) {
      engine_->RunSearch(rng_, &local_tl, cbs);
    }

    flush_dtime();
    {
      absl::MutexLock lock(mutex_);
      task_in_flight_ = false;
      if (!engine_->has_incumbent()) {
        // Heuristics found no initial solution yet (e.g., hard semi-pure
        // model): stay alive and wake up once a sibling CP-SAT worker finds a
        // solution!
        waiting_for_external_solution_ = true;
      } else if (!split_in_chunks_) {
        finished_full_run_ = true;
      }
    }
  };
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
