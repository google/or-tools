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

#include "ortools/sat/synchronization.h"

#include <sys/types.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/flag.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/int128.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/macros/os_support.h"
#include "ortools/base/timer.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/symmetry_util.h"
#include "ortools/sat/util.h"
#include "ortools/util/bitset.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_FILE)
static_assert(operations_research::kTargetOsSupportsFile);
#include "ortools/base/helpers.h"
#include "ortools/base/options.h"
#else
static_assert(!operations_research::kTargetOsSupportsFile);
#endif  // ORTOOLS_TARGET_OS_SUPPORTS_FILE

ABSL_FLAG(bool, cp_model_dump_solutions, false,
          "DEBUG ONLY. If true, all the intermediate solutions will be dumped "
          "under '\"FLAGS_cp_model_dump_prefix\" + \"solution_xxx.pb.txt\"'.");
ABSL_FLAG(bool, cp_model_dump_tightened_models, false,
          "DEBUG ONLY. If true, dump tightened models incorporating all bounds "
          "changes under '\"FLAGS_cp_model_dump_prefix\" + "
          "\"tight_model_xxx.pb.txt\"'.");

namespace operations_research {
namespace sat {

std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
SharedSolutionPool::Add(SharedSolutionRepository<int64_t>::Solution solution) {
  // Only add to the alternative path if it has the correct source id.
  if (alternative_path_.num_solutions_to_keep() > 0 &&
      solution.source_id == alternative_path_.source_id()) {
    alternative_path_.Add(solution);
    if (solution.rank < best_solutions_.GetBestRank()) {
      VLOG(2) << "ALTERNATIVE WIN!";
    }
  }

  // For now we only return a solution if it was stored in best_solutions_.
  return best_solutions_.Add(std::move(solution));
}

void SharedSolutionPool::Synchronize(absl::BitGenRef random) {
  // Update the "seeds" for the alternative path.
  if (alternative_path_.num_solutions_to_keep() > 0) {
    absl::MutexLock mutex_lock(mutex_);

    auto process_solution =
        [this](const SharedSolutionRepository<int64_t>::Solution& solution)
            ABSL_EXCLUSIVE_LOCKS_REQUIRED(mutex_) {
              if (solution.variable_values.empty()) return;
              if (solution.rank < min_rank_ || solution.rank > max_rank_) {
                // Recompute buckets.
                min_rank_ = std::min(min_rank_, solution.rank);
                max_rank_ = std::max(max_rank_, solution.rank);

                // We want to store around 100 MB max.
                int num_solutions = std::max<int>(
                    10, 100'000'000 / solution.variable_values.size());
                const int64_t range = max_rank_ - min_rank_ + 1;
                if (num_solutions > range) {
                  num_solutions = range;
                }

                // But if the number of variables is low, we do not want
                // to use a lot of space/time just iterating over num_solutions.
                //
                // TODO(user): Rework the algo to be in
                // O(num_different_solutions) rather than initializing the
                // maximum amount right away.
                num_solutions = std::min(num_solutions, 1'000);

                // Resize and recompute rank_.
                //
                // seeds_[i] should contain solutions in [ranks_[i],
                // rank_[i+1]). rank_[0] is always min_rank_. As long as we have
                // room, we should have exactly one bucket per rank.
                ranks_.resize(num_solutions);
                seeds_.resize(num_solutions);

                int64_t offset = (max_rank_ - min_rank_ + 1) / num_solutions;
                CHECK_GT(offset, 0);
                for (int i = 0; i < num_solutions; ++i) {
                  ranks_[i] = min_rank_ +
                              static_cast<int64_t>(absl::int128(i) *
                                                   absl::int128(range) /
                                                   absl::int128(num_solutions));
                }

                // Move existing solutions to their new bucket.
                int to_index = seeds_.size() - 1;
                for (int i = seeds_.size(); --i >= 0;) {
                  if (seeds_[i] == nullptr) continue;
                  while (to_index >= 0 && ranks_[to_index] > seeds_[i]->rank) {
                    --to_index;
                  }
                  seeds_[to_index] = std::move(seeds_[i]);
                }
              }

              // rank[limit] is the first > solution.rank.
              const int limit = std::upper_bound(ranks_.begin(), ranks_.end(),
                                                 solution.rank) -
                                ranks_.begin();
              CHECK_GT(limit, 0);
              seeds_[limit - 1] =
                  std::make_shared<SharedSolutionRepository<int64_t>::Solution>(
                      solution);
            };

    // All solutions go through best_solutions_.Add(), so we only need
    // to process these here.
    best_solutions_.Synchronize(process_solution);
  } else {
    best_solutions_.Synchronize();
  }
  alternative_path_.Synchronize();

  // If we try to improve the alternate path without success, reset it
  // from a random path_seeds_.
  //
  // TODO(user): find a way to generate random solutions and update the seeds
  // with them. Shall we do that in a continuous way or only when needed?
  if (alternative_path_.num_solutions_to_keep() > 0) {
    // Restart the alternative path?
    const int threshold = std::max(
        100, static_cast<int>(std::sqrt(best_solutions_.num_queried())));
    if (alternative_path_.NumRecentlyNonImproving() > threshold) {
      VLOG(2) << "Done. num_non_improving: "
              << alternative_path_.NumRecentlyNonImproving()
              << " achieved: " << alternative_path_.GetBestRank() << " / "
              << best_solutions_.GetBestRank();
      alternative_path_.ClearSolutionsAndIncreaseSourceId();
    }

    // If we restarted, or we are at the beginning, pick a seed for the path.
    if (alternative_path_.NumSolutions() == 0) {
      absl::MutexLock mutex_lock(mutex_);

      // Pick random bucket with bias. If the bucket is empty, we will scan
      // "worse" buckets until we find a solution. We never pick bucket 0.
      if (seeds_.size() > 1) {
        // Note that LogUniform() is always inclusive.
        // TODO(user): Shall we bias even more?
        int index = 1 + absl::LogUniform<int>(random, 0, seeds_.size() - 2);
        for (; index < seeds_.size(); ++index) {
          if (seeds_[index] != nullptr) {
            alternative_path_.Add(*seeds_[index]);
            alternative_path_.Synchronize();
            VLOG(2) << "RESTART bucket=" << index << "/" << seeds_.size()
                    << " rank=" << alternative_path_.GetSolution(0)->rank
                    << " from_optimal="
                    << alternative_path_.GetSolution(0)->rank - min_rank_;
            break;
          }
        }

        // The last bucket should never be empty.
        CHECK(seeds_.back() != nullptr);
        CHECK_LT(index, seeds_.size());
      }
    }
  }
}

void SharedLPSolutionRepository::NewLPSolution(
    std::vector<double> lp_solution) {
  if (lp_solution.empty()) return;

  // Add this solution to the pool.
  auto solution =
      std::make_shared<SharedSolutionRepository<double>::Solution>();
  solution->variable_values = std::move(lp_solution);

  // We always prefer to keep the solution from the last synchronized batch.
  {
    absl::MutexLock mutex_lock(mutex_);
    solution->rank = -num_synchronization_;
    ++num_added_;
    new_solutions_.push_back(solution);
  }
}

void SharedNearFeasibleSolutionRepository::AddSolution(
    std::vector<int64_t> solution, int64_t num_violations,
    absl::string_view info) {
  SharedSolutionRepository<int64_t>::Solution sol;
  sol.rank = num_violations;
  sol.variable_values = std::move(solution);
  sol.info = std::string(info);
  Add(sol);
}

std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
SharedNearFeasibleSolutionRepository::GetStartingPoint(absl::BitGenRef random) {
  absl::MutexLock mutex_lock(mutex_);
  ++num_queried_;
  tmp_indices_.clear();
  int min_selected = kMaxStartsPerSolution;
  for (int i = 0; i < solutions_.size(); ++i) {
    const int sel = solutions_[i]->num_selected_at_last_sync;
    if (sel >= kMaxStartsPerSolution) continue;
    if (sel < min_selected) {
      min_selected = sel;
      tmp_indices_.clear();
    }
    if (sel == min_selected) {
      tmp_indices_.push_back(i);
    }
  }
  if (tmp_indices_.empty()) return nullptr;
  const int index =
      tmp_indices_[absl::Uniform<int>(random, 0, tmp_indices_.size())];
  solutions_[index]->num_selected++;
  if (always_synchronize_) {
    solutions_[index]->num_selected_at_last_sync =
        solutions_[index]->num_selected;
  }
  return solutions_[index];
}

void SharedIncompleteSolutionManager::AddSolution(
    const std::vector<double>& lp_solution) {
  absl::MutexLock mutex_lock(mutex_);
  ++num_added_;
  solutions_.push_back(lp_solution);
  if (solutions_.size() > 100) solutions_.pop_front();
}

bool SharedIncompleteSolutionManager::HasSolution() const {
  absl::MutexLock mutex_lock(mutex_);
  return !solutions_.empty();
}

std::vector<double> SharedIncompleteSolutionManager::PopLast() {
  absl::MutexLock mutex_lock(mutex_);
  if (solutions_.empty()) return {};

  ++num_queried_;
  std::vector<double> solution = std::move(solutions_.back());
  solutions_.pop_back();
  return solution;
}

SharedResponseManager::SharedResponseManager(Model* model)
    : parameters_(*model->GetOrCreate<SatParameters>()),
      wall_timer_(*model->GetOrCreate<WallTimer>()),
      shared_time_limit_(model->GetOrCreate<ModelSharedTimeLimit>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()),
      solution_pool_(parameters_),
      logger_(model->GetOrCreate<SolverLogger>()) {
  bounds_logging_id_ = logger_->GetNewThrottledId();
}

void SharedResponseManager::FillSolveStatsInResponse(
    Model* model, CpSolverResponse* response) {
  if (model == nullptr) return;
  absl::MutexLock mutex_lock(mutex_);
  for (const auto& set_stats : statistics_postprocessors_) {
    set_stats(model, response);
  }
}

void SharedResponseManager::LogMessage(absl::string_view prefix,
                                       absl::string_view message) {
  absl::MutexLock mutex_lock(mutex_);
  SOLVER_LOG(logger_, absl::StrFormat("#%-5s %6.2fs %s", prefix,
                                      wall_timer_.Get(), message));
}

void SharedResponseManager::LogMessageWithThrottling(
    absl::string_view prefix, absl::string_view message) {
  absl::MutexLock mutex_lock(mutex_);

  int id;
  auto it = throttling_ids_.find(prefix);
  if (it == throttling_ids_.end()) {
    id = throttling_ids_[prefix] = logger_->GetNewThrottledId();
  } else {
    id = it->second;
  }
  logger_->ThrottledLog(id, absl::StrFormat("#%-5s %6.2fs %s", prefix,
                                            wall_timer_.Get(), message));
}

bool SharedResponseManager::LoggingIsEnabled() const {
  absl::MutexLock mutex_lock(mutex_);

  return logger_->LoggingIsEnabled();
}

void SharedResponseManager::InitializeObjective(const CpModelProto& cp_model) {
  if (cp_model.has_objective()) {
    objective_or_null_ = &cp_model.objective();
    const Domain domain = ReadDomainFromProto(cp_model.objective());
    if (!domain.IsEmpty()) {
      UpdateInnerObjectiveBounds("initial_domain", IntegerValue(domain.Min()),
                                 IntegerValue(domain.Max()));
    }
  } else {
    objective_or_null_ = nullptr;
  }
}

void SharedResponseManager::SetSynchronizationMode(bool always_synchronize) {
  absl::MutexLock mutex_lock(mutex_);
  always_synchronize_ = always_synchronize;
  solution_pool_.SetSynchronizationMode(always_synchronize);
}

void SharedResponseManager::SetUpdateGapIntegralOnEachChange(bool set) {
  absl::MutexLock mutex_lock(mutex_);
  update_integral_on_each_change_ = set;
}

void SharedResponseManager::UpdateGapIntegral() {
  absl::MutexLock mutex_lock(mutex_);
  UpdateGapIntegralInternal();
}

void SharedResponseManager::UpdateGapIntegralInternal() {
  if (objective_or_null_ == nullptr) return;

  const double current_time = shared_time_limit_->GetElapsedDeterministicTime();
  const double time_delta = current_time - last_gap_integral_time_stamp_;

  // We use the log of the absolute objective gap.
  //
  // Using the log should count no solution as just log(2*64) = 18, and
  // otherwise just compare order of magnitude which seems nice. Also, it is
  // easier to compare the primal integral with the total time.
  const CpObjectiveProto& obj = *objective_or_null_;
  const double factor =
      obj.scaling_factor() != 0.0 ? std::abs(obj.scaling_factor()) : 1.0;
  const double bounds_delta = std::log(1 + factor * last_absolute_gap_);
  gap_integral_ += time_delta * bounds_delta;

  // Update with new value.
  last_gap_integral_time_stamp_ = current_time;
  last_absolute_gap_ =
      std::max(0.0, static_cast<double>(inner_objective_upper_bound_) -
                        static_cast<double>(inner_objective_lower_bound_));
}

void SharedResponseManager::SetGapLimitsFromParameters(
    const SatParameters& parameters) {
  absl::MutexLock mutex_lock(mutex_);
  if (objective_or_null_ == nullptr) return;
  absolute_gap_limit_ = parameters.absolute_gap_limit();
  relative_gap_limit_ = parameters.relative_gap_limit();
}

void SharedResponseManager::TestGapLimitsIfNeeded() {
  // This is called on each internal limit change, so it is a good place to
  // update the integral. Note that this is not called at the end of the search
  // though.
  if (update_integral_on_each_change_) UpdateGapIntegralInternal();

  // Abort if there is no limit set, if the gap is not defined or if we already
  // proved optimality or infeasibility.
  if (absolute_gap_limit_ == 0 && relative_gap_limit_ == 0) return;
  if (best_solution_objective_value_ >= kMaxIntegerValue) return;
  if (inner_objective_lower_bound_ <= kMinIntegerValue) return;
  if (inner_objective_lower_bound_ > inner_objective_upper_bound_) return;

  const CpObjectiveProto& obj = *objective_or_null_;
  DCHECK_GE(best_solution_objective_value_, inner_objective_lower_bound_);
  // Compute the gap from the exact integer difference first so large
  // objectives (> 2^53) or large offsets do not cancel to 0.0 in double.
  const uint64_t inner_gap =
      static_cast<uint64_t>(best_solution_objective_value_) -
      static_cast<uint64_t>(inner_objective_lower_bound_);
  const double scaling =
      obj.scaling_factor() == 0.0 ? 1.0 : std::abs(obj.scaling_factor());
  const double gap = static_cast<double>(inner_gap) * scaling;
  const double user_best =
      ScaleObjectiveValue(obj, best_solution_objective_value_);
  if (gap <= absolute_gap_limit_) {
    SOLVER_LOG(logger_, "Absolute gap limit of ", absolute_gap_limit_,
               " reached.");
    UpdateBestStatus(CpSolverStatus::OPTIMAL);

    // NOTE(user): Some code path in single-thread assumes that the problem
    // can only be solved when they have proven infeasibility and do not check
    // the ProblemIsSolved() method. So we force a stop here.
    if (always_synchronize_) shared_time_limit_->Stop();
  }
  if (gap / std::max(1.0, std::abs(user_best)) < relative_gap_limit_) {
    SOLVER_LOG(logger_, "Relative gap limit of ", relative_gap_limit_,
               " reached.");
    UpdateBestStatus(CpSolverStatus::OPTIMAL);

    // Same as above.
    if (always_synchronize_) shared_time_limit_->Stop();
  }
}

void SharedResponseManager::UpdateInnerObjectiveBounds(
    const std::string& update_info, IntegerValue lb, IntegerValue ub) {
  absl::MutexLock mutex_lock(mutex_);
  CHECK(objective_or_null_ != nullptr);

  // The problem is already solved!
  //
  // TODO(user): A thread might not be notified right away that the new bounds
  // that it is pushing make the problem infeasible. Fix that. For now we just
  // abort early here to avoid logging the "#Done" message multiple times.
  if (inner_objective_lower_bound_ > inner_objective_upper_bound_) {
    return;
  }

  const bool ub_change = ub < inner_objective_upper_bound_;
  const bool lb_change = lb > inner_objective_lower_bound_;
  if (!lb_change && !ub_change) return;

  if (lb_change) {
    // When the improving problem is infeasible, it is possible to report
    // arbitrarily high inner_objective_lower_bound_. We make sure it never
    // crosses the current best solution, so that we always report a globally
    // valid lower bound.
    DCHECK_LE(inner_objective_upper_bound_, best_solution_objective_value_);
    inner_objective_lower_bound_ =
        std::min(best_solution_objective_value_, lb.value());
  }
  if (ub_change) {
    inner_objective_upper_bound_ = ub.value();
  }
  if (inner_objective_lower_bound_ > inner_objective_upper_bound_) {
    // When it was the inner_objective_upper_bound that was lowered our
    // lower_bound could actually be lower than the optimal objective. Make sure
    // to update it.
    if (best_status_ == CpSolverStatus::FEASIBLE ||
        best_status_ == CpSolverStatus::OPTIMAL) {
      inner_objective_lower_bound_ = best_solution_objective_value_;
    }
  }

  if (always_synchronize_) {
    synchronized_inner_objective_lower_bound_ =
        IntegerValue(inner_objective_lower_bound_);
    synchronized_inner_objective_upper_bound_ =
        IntegerValue(inner_objective_upper_bound_);
  }

  if (!status_change_callbacks_.empty()) {
    SolverStatusChangeInfo info = GetSolverStatusChangeInfo();
    info.change_info = update_info;
    if (inner_objective_lower_bound_ > inner_objective_upper_bound_) {
      info.solved = true;
    } else {
      info.new_lower_bound = lb_change;
      info.new_upper_bound = ub_change;
    }
    for (const auto& callback : status_change_callbacks_) {
      callback(info);
    }
  }

  if (inner_objective_lower_bound_ > inner_objective_upper_bound_) {
    if (best_status_ == CpSolverStatus::FEASIBLE ||
        best_status_ == CpSolverStatus::OPTIMAL) {
      UpdateBestStatus(CpSolverStatus::OPTIMAL);
    } else {
      UpdateBestStatus(CpSolverStatus::INFEASIBLE);
    }
    if (update_integral_on_each_change_) UpdateGapIntegralInternal();
    return;
  }
  if (!best_bound_callbacks_.empty()) {
    if (lb_change) {
      const CpObjectiveProto& obj = *objective_or_null_;
      const double new_lb =
          best_bound_postprocessor_ != nullptr
              ? best_bound_postprocessor_(PostsolveInnerObjectiveValue(
                    obj, inner_objective_lower_bound_))
              : ScaleObjectiveValue(obj, inner_objective_lower_bound_);
      for (const auto& callback_entry : best_bound_callbacks_) {
        callback_entry.second(new_lb);
      }
    }
  }
  TestGapLimitsIfNeeded();
}

// Invariant: the status always starts at UNKNOWN and can only evolve as
// follows:
// UNKNOWN -> FEASIBLE -> OPTIMAL
// UNKNOWN -> INFEASIBLE
void SharedResponseManager::NotifyThatImprovingProblemIsInfeasible(
    absl::string_view worker_info) {
  absl::MutexLock mutex_lock(mutex_);
  if (best_status_ == CpSolverStatus::FEASIBLE ||
      best_status_ == CpSolverStatus::OPTIMAL) {
    // We also use this status to indicate that we enumerated all solutions to
    // a feasible problem.
    UpdateBestStatus(CpSolverStatus::OPTIMAL);

    // We just proved that the best solution cannot be improved upon, so we
    // have a new lower bound.
    inner_objective_lower_bound_ = best_solution_objective_value_;
    if (always_synchronize_) {
      synchronized_inner_objective_lower_bound_ =
          IntegerValue(inner_objective_lower_bound_);
    }
    if (update_integral_on_each_change_) UpdateGapIntegralInternal();
  } else {
    CHECK_EQ(num_solutions_, 0);
    UpdateBestStatus(CpSolverStatus::INFEASIBLE);
  }
  if (!status_change_callbacks_.empty()) {
    SolverStatusChangeInfo info = GetSolverStatusChangeInfo();
    info.change_info = worker_info;
    info.solved = true;
    for (const auto& callback : status_change_callbacks_) {
      callback(info);
    }
  }
  if (always_synchronize_) {
    shared_time_limit_->Stop();
  }
}

void SharedResponseManager::NotifyPresolveStart(
    const CpModelProto& model_proto) {
  NotifyPresolveStatusChange(/*start=*/true, model_proto);
}

void SharedResponseManager::NotifyPresolveEnd(const CpModelProto& model_proto) {
  NotifyPresolveStatusChange(/*start=*/false, model_proto);
}

void SharedResponseManager::NotifyPresolveStatusChange(
    bool start, const CpModelProto& model_proto) {
  absl::MutexLock mutex_lock(mutex_);
  if (status_change_callbacks_.empty()) return;

  SolverStatusChangeInfo info = GetSolverStatusChangeInfo();
  if (start) {
    info.presolve_started = true;
  } else {
    info.presolve_ended = true;
  }
  info.num_variables = model_proto.variables().size();
  info.num_constraints = model_proto.constraints().size();
  int64_t num_terms = 0;
  for (const ConstraintProto& ct : model_proto.constraints()) {
    num_terms += static_cast<int>(UsedVariables(ct).size());
  }
  info.num_terms = num_terms;
  for (const auto& callback : status_change_callbacks_) {
    callback(info);
  }
}

void SharedResponseManager::AddUnsatCore(const std::vector<int>& core) {
  absl::MutexLock mutex_lock(mutex_);
  unsat_cores_ = core;
}

IntegerValue SharedResponseManager::GetInnerObjectiveLowerBound() {
  absl::MutexLock mutex_lock(mutex_);
  return synchronized_inner_objective_lower_bound_;
}

IntegerValue SharedResponseManager::GetInnerObjectiveUpperBound() {
  absl::MutexLock mutex_lock(mutex_);
  return synchronized_inner_objective_upper_bound_;
}

void SharedResponseManager::Synchronize() {
  solution_pool_.Synchronize(random_);

  absl::MutexLock mutex_lock(mutex_);
  synchronized_inner_objective_lower_bound_ =
      IntegerValue(inner_objective_lower_bound_);
  synchronized_inner_objective_upper_bound_ =
      IntegerValue(inner_objective_upper_bound_);
  synchronized_best_status_ = best_status_;
  if (solution_pool_.BestSolutions().NumSolutions() > 0) {
    first_solution_solvers_should_stop_ = true;
  }
  logger_->FlushPendingThrottledLogs();
}

IntegerValue SharedResponseManager::BestSolutionInnerObjectiveValue() {
  absl::MutexLock mutex_lock(mutex_);
  return IntegerValue(best_solution_objective_value_);
}

double SharedResponseManager::GapIntegral() const {
  absl::MutexLock mutex_lock(mutex_);
  return gap_integral_;
}

void SharedResponseManager::AddPresolvedSolutionPostprocessor(
    std::function<void(std::vector<int64_t>*)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  presolved_solution_postprocessors_.push_back(std::move(postprocessor));
}

void SharedResponseManager::AddSolutionPostprocessor(
    std::function<void(std::vector<int64_t>*)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  solution_postprocessors_.push_back(std::move(postprocessor));
}

void SharedResponseManager::AddResponsePostprocessor(
    std::function<void(CpSolverResponse*)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  postprocessors_.push_back(std::move(postprocessor));
}

void SharedResponseManager::AddFinalResponsePostprocessor(
    std::function<void(CpSolverResponse*)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  final_postprocessors_.push_back(std::move(postprocessor));
}

void SharedResponseManager::AddStatisticsPostprocessor(
    std::function<void(Model*, CpSolverResponse*)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  statistics_postprocessors_.push_back(std::move(postprocessor));
}

int SharedResponseManager::AddSolutionCallback(
    std::function<void(const CpSolverResponse&)> callback) {
  absl::MutexLock mutex_lock(mutex_);
  const int id = next_callback_id_++;
  callbacks_.emplace_back(id, std::move(callback));
  return id;
}

void SharedResponseManager::UnregisterCallback(int callback_id) {
  absl::MutexLock mutex_lock(mutex_);
  for (int i = 0; i < callbacks_.size(); ++i) {
    if (callbacks_[i].first == callback_id) {
      callbacks_.erase(callbacks_.begin() + i);
      return;
    }
  }
  LOG(DFATAL) << "Callback id " << callback_id << " not registered.";
}

int SharedResponseManager::AddLogCallback(
    std::function<std::string(const CpSolverResponse&)> callback) {
  absl::MutexLock mutex_lock(mutex_);
  const int id = next_search_log_callback_id_++;
  search_log_callbacks_.emplace_back(id, std::move(callback));
  return id;
}

void SharedResponseManager::AddStatusChangeCallback(
    std::function<void(const SolverStatusChangeInfo&)> callback) {
  absl::MutexLock mutex_lock(mutex_);
  status_change_callbacks_.push_back(std::move(callback));
}

void SharedResponseManager::UnregisterLogCallback(int callback_id) {
  absl::MutexLock mutex_lock(mutex_);
  for (int i = 0; i < search_log_callbacks_.size(); ++i) {
    if (search_log_callbacks_[i].first == callback_id) {
      search_log_callbacks_.erase(search_log_callbacks_.begin() + i);
      return;
    }
  }
  LOG(DFATAL) << "Callback id " << callback_id << " not registered.";
}

int SharedResponseManager::AddBestBoundCallback(
    std::function<void(double)> callback) {
  absl::MutexLock mutex_lock(mutex_);
  const int id = next_best_bound_callback_id_++;
  best_bound_callbacks_.emplace_back(id, std::move(callback));
  return id;
}

void SharedResponseManager::UnregisterBestBoundCallback(int callback_id) {
  absl::MutexLock mutex_lock(mutex_);
  for (int i = 0; i < best_bound_callbacks_.size(); ++i) {
    if (best_bound_callbacks_[i].first == callback_id) {
      best_bound_callbacks_.erase(best_bound_callbacks_.begin() + i);
      return;
    }
  }
  LOG(DFATAL) << "Callback id " << callback_id << " not registered.";
}

void SharedResponseManager::NotifyBestBound(double bound) {
  absl::MutexLock mutex_lock(mutex_);
  for (const auto& callback_entry : best_bound_callbacks_) {
    callback_entry.second(bound);
  }
}

void SharedResponseManager::SetBestBoundPostprocessor(
    std::function<double(int64_t)> postprocessor) {
  absl::MutexLock mutex_lock(mutex_);
  best_bound_postprocessor_ = std::move(postprocessor);
}

CpSolverResponse SharedResponseManager::GetResponseInternal(
    absl::Span<const int64_t> variable_values,
    absl::string_view solution_info) {
  CpSolverResponse result;
  result.set_status(best_status_);
  if (!unsat_cores_.empty()) {
    DCHECK_EQ(best_status_, CpSolverStatus::INFEASIBLE);
    result.mutable_sufficient_assumptions_for_infeasibility()->Assign(
        unsat_cores_.begin(), unsat_cores_.end());
  }
  FillObjectiveValuesInResponse(&result);
  result.set_solution_info(solution_info);

  // Tricky: We copy the solution now for the case where MergeFrom() below
  // overrides it!
  //
  // TODO(user): Fix. This is messy, we should really just override stats, not
  // important things like solution or status with the MergeFrom() below.
  if (best_status_ == CpSolverStatus::FEASIBLE ||
      best_status_ == CpSolverStatus::OPTIMAL) {
    result.mutable_solution()->Assign(variable_values.begin(),
                                      variable_values.end());
  }

  // Note that we allow subsolver_responses_ to override the fields set above.
  // That is the status, solution_info and objective values...
  if (!subsolver_responses_.empty()) {
    result.MergeFrom(subsolver_responses_.front());
  }

  if (result.status() == CpSolverStatus::FEASIBLE ||
      result.status() == CpSolverStatus::OPTIMAL) {
    // We need to copy the solution before we postsolve it.
    std::vector<int64_t> solution(result.solution().begin(),
                                  result.solution().end());
    for (int i = solution_postprocessors_.size(); --i >= 0;) {
      solution_postprocessors_[i](&solution);
    }
    result.mutable_solution()->Assign(solution.begin(), solution.end());
  }

  if ((result.status() == CpSolverStatus::OPTIMAL ||
       result.status() == CpSolverStatus::FEASIBLE ||
       result.status() == CpSolverStatus::UNKNOWN) &&
      best_bound_postprocessor_ != nullptr) {
    result.set_best_objective_bound(
        best_bound_postprocessor_(result.inner_objective_lower_bound()));
  }

  // Apply response postprocessor to set things like timing information.
  for (int i = postprocessors_.size(); --i >= 0;) {
    postprocessors_[i](&result);
  }
  return result;
}

CpSolverResponse SharedResponseManager::GetResponse() {
  absl::MutexLock mutex_lock(mutex_);
  CpSolverResponse result;
  if (solution_pool_.BestSolutions().NumSolutions() == 0) {
    result = GetResponseInternal({}, "");
  } else {
    std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
        solution = solution_pool_.BestSolutions().GetSolution(0);
    result = GetResponseInternal(solution->variable_values, solution->info);
  }
  // If this is true, we postsolve and copy all of our solutions.
  if (parameters_.fill_additional_solutions_in_response()) {
    std::vector<int64_t> temp;
    const int size = solution_pool_.BestSolutions().NumSolutions();
    for (int i = 0; i < size; ++i) {
      const auto solution = solution_pool_.BestSolutions().GetSolution(i);
      temp = solution->variable_values;
      for (int i = solution_postprocessors_.size(); --i >= 0;) {
        solution_postprocessors_[i](&temp);
      }
      result.add_additional_solutions()->mutable_values()->Assign(temp.begin(),
                                                                  temp.end());
    }
  }

  // Final postprocessors will print out the final log. They must be called
  // last.
  for (int i = final_postprocessors_.size(); --i >= 0;) {
    final_postprocessors_[i](&result);
  }

  return result;
}

void SharedResponseManager::AppendResponseToBeMerged(
    const CpSolverResponse& response) {
  absl::MutexLock mutex_lock(mutex_);
  return subsolver_responses_.push_back(response);
}

void SharedResponseManager::FillObjectiveValuesInResponse(
    CpSolverResponse* response) const {
  if (objective_or_null_ == nullptr) return;
  const CpObjectiveProto& obj = *objective_or_null_;

  if (best_status_ == CpSolverStatus::INFEASIBLE) {
    response->clear_objective_value();
    response->clear_best_objective_bound();
    response->clear_inner_objective_lower_bound();
    response->clear_inner_objective_value();
    return;
  }

  // Set the objective value.
  // If we don't have any solution, we use our inner bound.
  if (best_status_ == CpSolverStatus::UNKNOWN) {
    response->set_objective_value(
        ScaleObjectiveValue(obj, inner_objective_upper_bound_));
  } else {
    response->set_objective_value(
        ScaleObjectiveValue(obj, best_solution_objective_value_));
    response->set_inner_objective_value(
        PostsolveInnerObjectiveValue(obj, best_solution_objective_value_));
  }

  // Update the best bound in the response.
  response->set_inner_objective_lower_bound(
      PostsolveInnerObjectiveValue(obj, inner_objective_lower_bound_));
  response->set_best_objective_bound(
      ScaleObjectiveValue(obj, inner_objective_lower_bound_));

  // Update the primal integral.
  response->set_gap_integral(gap_integral_);
}

std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
SharedResponseManager::NewSolution(absl::Span<const int64_t> solution_values,
                                   absl::string_view solution_info,
                                   Model* model, int source_id,
                                   bool with_callbacks) {
  absl::MutexLock mutex_lock(mutex_);
  SharedSolutionRepository<int64_t>::Solution solution;
  solution.variable_values.assign(solution_values.begin(),
                                  solution_values.end());
  solution.info = solution_info;
  solution.source_id = source_id;
  for (int i = presolved_solution_postprocessors_.size(); --i >= 0;) {
    presolved_solution_postprocessors_[i](&solution.variable_values);
  }

  std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution> ret;

  // For SAT problems, we add the solution to the solution pool for retrieval
  // later.
  if (objective_or_null_ == nullptr) {
    ret = solution_pool_.Add(solution);
  } else {
    const int64_t objective_value =
        ComputeInnerObjective(*objective_or_null_, solution.variable_values);

    // Add this solution to the pool, even if it is not improving.
    solution.rank = objective_value;
    ret = solution_pool_.Add(solution);

    // Ignore any non-strictly improving solution.
    if (objective_value > inner_objective_upper_bound_) return ret;

    // Our inner_objective_lower_bound_ should be a globally valid bound, until
    // the problem becomes infeasible (i.e. the lb > ub) in which case the bound
    // is no longer globally valid. Here, because we have a strictly improving
    // solution, we shouldn't be in the infeasible setting yet.
    DCHECK_GE(objective_value, inner_objective_lower_bound_);

    DCHECK_LT(objective_value, best_solution_objective_value_);
    best_solution_objective_value_ = objective_value;

    // Update the new bound.
    inner_objective_upper_bound_ = objective_value - 1;
  }

  // In single-thread mode, no one is synchronizing the solution manager, so we
  // should do it from here.
  if (always_synchronize_) {
    solution_pool_.Synchronize(random_);
    first_solution_solvers_should_stop_ = true;
  }

  // Note that the objective will be filled by
  // FillObjectiveValuesInResponse().
  if (objective_or_null_ == nullptr && !parameters_.enumerate_all_solutions()) {
    UpdateBestStatus(CpSolverStatus::OPTIMAL);
  } else {
    UpdateBestStatus(CpSolverStatus::FEASIBLE);
  }

  // Mark model as OPTIMAL if the inner bound crossed.
  if (objective_or_null_ != nullptr &&
      inner_objective_lower_bound_ > inner_objective_upper_bound_) {
    UpdateBestStatus(CpSolverStatus::OPTIMAL);
    inner_objective_lower_bound_ = best_solution_objective_value_;
    if (always_synchronize_) {
      synchronized_inner_objective_lower_bound_ =
          IntegerValue(inner_objective_lower_bound_);
    }
  }

  TestGapLimitsIfNeeded();

  if (!with_callbacks) {
    return ret;
  }

  // Logging.
  ++num_solutions_;

  // Compute the post-solved response once.
  CpSolverResponse tmp_postsolved_response;
  if ((!search_log_callbacks_.empty() && logger_->LoggingIsEnabled()) ||
      !status_change_callbacks_.empty() || !callbacks_.empty()) {
    tmp_postsolved_response =
        GetResponseInternal(solution.variable_values, solution_info);

    // Same as FillSolveStatsInResponse() but since we already hold the mutex...
    if (model != nullptr && !statistics_postprocessors_.empty()) {
      for (const auto& set_stats : statistics_postprocessors_) {
        set_stats(model, &tmp_postsolved_response);
      }
    }
  }

  std::string solution_message(solution_info);
  if (tmp_postsolved_response.num_booleans() > 0) {
    absl::StrAppend(&solution_message, " (fixed_bools=",
                    tmp_postsolved_response.num_fixed_booleans(), "/",
                    tmp_postsolved_response.num_booleans(), ")");
  }

  if (logger_->LoggingIsEnabled() && !search_log_callbacks_.empty()) {
    for (const auto& pair : search_log_callbacks_) {
      absl::StrAppend(&solution_message, " ",
                      pair.second(tmp_postsolved_response));
    }
  }

  if (!status_change_callbacks_.empty()) {
    SolverStatusChangeInfo info = GetSolverStatusChangeInfo();
    info.change_info = solution_message;
    info.new_best_solution = true;
    for (const auto& callback : status_change_callbacks_) {
      callback(info);
    }
  }

  // Call callbacks.
  // Note that we cannot call functions that try to get the mutex_ here.
  tmp_postsolved_response.set_solution_info(solution_message);
  for (const auto& pair : callbacks_) {
    pair.second(tmp_postsolved_response);
  }

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_FILE)
  static_assert(kTargetOsSupportsFile);
  // We protect solution dumping with log_updates as LNS subsolvers share
  // another solution manager, and we do not want to dump those.
  if (logger_->LoggingIsEnabled() &&
      absl::GetFlag(FLAGS_cp_model_dump_solutions)) {
    const std::string file =
        absl::StrCat(dump_prefix_, "solution_", num_solutions_, ".pb.txt");
    LOG(INFO) << "Dumping solution to '" << file << "'.";

    // Note that here we only want to dump the non-post-solved solution.
    // This is only used for debugging.
    CpSolverResponse response;
    response.mutable_solution()->Assign(solution.variable_values.begin(),
                                        solution.variable_values.end());
    CHECK_OK(file::SetTextProto(file, response, file::Defaults()));
  }
#else
  static_assert(!kTargetOsSupportsFile);
#endif  // ORTOOLS_TARGET_OS_SUPPORTS_FILE

  return ret;
}

bool SharedResponseManager::ProblemIsSolved() const {
  absl::MutexLock mutex_lock(mutex_);
  return synchronized_best_status_ == CpSolverStatus::OPTIMAL ||
         synchronized_best_status_ == CpSolverStatus::INFEASIBLE;
}

void SharedResponseManager::UpdateBestStatus(const CpSolverStatus& status) {
  best_status_ = status;
  if (always_synchronize_) {
    synchronized_best_status_ = status;
  }
}

SolverStatusChangeInfo SharedResponseManager::GetSolverStatusChangeInfo() {
  SolverStatusChangeInfo result;
  if (objective_or_null_ == nullptr) return result;
  const CpObjectiveProto& obj = *objective_or_null_;
  const double best = ScaleObjectiveValue(obj, best_solution_objective_value_);
  double lb = ScaleObjectiveValue(obj, inner_objective_lower_bound_);
  double ub = ScaleObjectiveValue(obj, inner_objective_upper_bound_);
  if (obj.scaling_factor() < 0) {
    std::swap(lb, ub);
  }
  result.best_objective_value = best;
  result.cur_objective_value_lb = lb;
  result.cur_objective_value_ub = ub;
  return result;
}

SharedBoundsManager::SharedBoundsManager(const CpModelProto& model_proto)
    : num_variables_(model_proto.variables_size()),
      model_proto_(model_proto),
      lower_bounds_(num_variables_, kint64min),
      upper_bounds_(num_variables_, kint64max),
      synchronized_lower_bounds_(num_variables_, kint64min),
      synchronized_upper_bounds_(num_variables_, kint64max) {
  changed_variables_since_last_synchronize_.ClearAndResize(num_variables_);
  for (int i = 0; i < num_variables_; ++i) {
    lower_bounds_[i] = model_proto.variables(i).domain(0);
    const int domain_size = model_proto.variables(i).domain_size();
    upper_bounds_[i] = model_proto.variables(i).domain(domain_size - 1);
    synchronized_lower_bounds_[i] = lower_bounds_[i];
    synchronized_upper_bounds_[i] = upper_bounds_[i];
  }

  // Fill symmetry data.
  if (model_proto.has_symmetry() &&
      !model_proto.symmetry().permutations().empty()) {
    GetOrbitsAndRepresentatives(model_proto_, orbits_, var_to_orbit_index_,
                                var_to_representative_);
    has_symmetry_ = true;
  }
}
void SharedBoundsManager::ReportPotentialNewBounds(
    const std::string& worker_name, absl::Span<const int> variables,
    absl::Span<const int64_t> new_lower_bounds,
    absl::Span<const int64_t> new_upper_bounds) {
  CHECK_EQ(variables.size(), new_lower_bounds.size());
  CHECK_EQ(variables.size(), new_upper_bounds.size());
  int num_improvements = 0;
  int num_symmetric_improvements = 0;

  absl::MutexLock mutex_lock(mutex_);
  for (int i = 0; i < variables.size(); ++i) {
    int var = variables[i];
    if (var >= num_variables_) continue;

    // In the presence of symmetry, we only update the representative.
    if (has_symmetry_) {
      var = var_to_representative_[var];
    }
    const int64_t old_lb = lower_bounds_[var];
    const int64_t old_ub = upper_bounds_[var];
    const int64_t new_lb = new_lower_bounds[i];
    const int64_t new_ub = new_upper_bounds[i];
    const bool changed_lb = new_lb > old_lb;
    const bool changed_ub = new_ub < old_ub;
    if (!changed_lb && !changed_ub) continue;

    VLOG(3) << worker_name << " var=" << var << " [" << old_lb << "," << old_ub
            << "] -> [" << new_lb << "," << new_ub << "]";

    if (changed_lb) {
      if (DEBUG_MODE && !debug_solution_.empty()) {
        CHECK_LE(new_lb, debug_solution_[var]) << worker_name << " var=" << var;
      }
      lower_bounds_[var] = new_lb;
    }
    if (changed_ub) {
      if (DEBUG_MODE && !debug_solution_.empty()) {
        CHECK_GE(new_ub, debug_solution_[var]) << worker_name << " var=" << var;
      }
      upper_bounds_[var] = new_ub;
    }
    changed_variables_since_last_synchronize_.Set(var);
    num_improvements++;

    if (has_symmetry_ && variables[i] != var) {
      // We count -1 so that num_improvements + num_symmetric_improvements
      // corresponds to the number of actual bound improvements.
      num_symmetric_improvements +=
          orbits_[var_to_orbit_index_[var]].size() - 1;
    }
  }
  if (num_improvements > 0) {
    total_num_improvements_ += num_improvements;
    timestamp_++;
    VLOG(3) << total_num_improvements_ << "/" << num_variables_;
    bounds_stats_[worker_name].num_exported += num_improvements;
    bounds_stats_[worker_name].num_symmetric += num_symmetric_improvements;
    if (absl::GetFlag(FLAGS_cp_model_dump_tightened_models)) {
      CpModelProto tight_model = model_proto_;
      for (int i = 0; i < num_variables_; ++i) {
        IntegerVariableProto* var_proto = tight_model.mutable_variables(i);

        int rep = i;
        if (has_symmetry_) rep = var_to_representative_[i];
        const Domain domain = ReadDomainFromProto(*var_proto)
                                  .IntersectionWith(Domain(lower_bounds_[rep],
                                                           upper_bounds_[rep]));
        FillDomainInProto(domain, var_proto);
      }
      const std::string filename = absl::StrCat(
          dump_prefix_, "tightened_model_", export_counter_, ".pb.txt");
      LOG(INFO) << "Dumping tightened model proto to '" << filename << "'.";
      export_counter_++;
      CHECK(WriteModelProtoToFile(tight_model, filename));
    }
  }
}

// TODO(user): Because we look at the non-synchronized and up-to-date bounds,
// this breaks determinism if two solutions for the same subpart come at the
// same time.
void SharedBoundsManager::FixVariablesFromPartialSolution(
    absl::Span<const int64_t> solution,
    absl::Span<const int> variables_to_fix) {
  absl::MutexLock mutex_lock(mutex_);

  // Abort if incompatible. Note that we only check the position that we are
  // about to fix. This should be enough. Otherwise we might never accept any
  // solution because the base LNS solution was not the same in some of the
  // variables that we fixed here.
  for (const int var : variables_to_fix) {
    const int64_t value = solution[var];
    if (value < lower_bounds_[var] || value > upper_bounds_[var]) {
      VLOG(1) << "Incompatibility in FixVariablesFromPartialSolution() "
              << "var: " << var << " value: " << value << " bounds: ["
              << lower_bounds_[var] << "," << upper_bounds_[var] << "]";
      return;
    }
  }

  // Fix the variables.
  int num_changes = 0;
  for (const int var : variables_to_fix) {
    const int64_t old_lb = lower_bounds_[var];
    const int64_t old_ub = upper_bounds_[var];
    const bool changed_lb = solution[var] > old_lb;
    const bool changed_ub = solution[var] < old_ub;
    if (!changed_lb && !changed_ub) continue;

    lower_bounds_[var] = solution[var];
    upper_bounds_[var] = solution[var];
    changed_variables_since_last_synchronize_.Set(var);
    ++num_changes;

    // This is problematic as we might find a different partial solution.
    // To allow for further investigation, we currently fix it to the debug
    // solution instead.
    if (DEBUG_MODE && !debug_solution_.empty()) {
      if (solution[var] != debug_solution_[var]) {
        LOG(INFO) << "Fixing to a different solution for var=" << var
                  << " debug=" << debug_solution_[var]
                  << " partial=" << solution[var];
        lower_bounds_[var] = debug_solution_[var];
        upper_bounds_[var] = debug_solution_[var];
      }
    }
  }
  if (num_changes > 0) {
    timestamp_++;
  }
}

void SharedBoundsManager::Synchronize() {
  absl::MutexLock mutex_lock(mutex_);
  for (const int var :
       changed_variables_since_last_synchronize_.PositionsSetAtLeastOnce()) {
    DCHECK(!has_symmetry_ || var_to_representative_[var] == var);
    synchronized_lower_bounds_[var] = lower_bounds_[var];
    synchronized_upper_bounds_[var] = upper_bounds_[var];
    for (int j = 0; j < id_to_changed_variables_.size(); ++j) {
      id_to_changed_variables_[j].Set(var);
    }
  }
  changed_variables_since_last_synchronize_.ResetAllToFalse();
  synchronized_timestamp_ = timestamp_;
}

int SharedBoundsManager::RegisterNewId(absl::string_view name) {
  absl::MutexLock mutex_lock(mutex_);
  const int id = id_to_changed_variables_.size();
  id_to_name_.emplace_back(name);
  id_to_changed_variables_.resize(id + 1);
  id_to_changed_variables_[id].ClearAndResize(num_variables_);
  for (int var = 0; var < num_variables_; ++var) {
    const int64_t lb = model_proto_.variables(var).domain(0);
    const int domain_size = model_proto_.variables(var).domain_size();
    const int64_t ub = model_proto_.variables(var).domain(domain_size - 1);
    if (lb != synchronized_lower_bounds_[var] ||
        ub != synchronized_upper_bounds_[var]) {
      DCHECK(!has_symmetry_ || var_to_representative_[var] == var);
      id_to_changed_variables_[id].Set(var);
    }
  }
  return id;
}

void SharedBoundsManager::GetChangedBounds(
    int id, std::vector<int>* variables, std::vector<int64_t>* new_lower_bounds,
    std::vector<int64_t>* new_upper_bounds, int64_t* timestamp) {
  variables->clear();
  new_lower_bounds->clear();
  new_upper_bounds->clear();

  {
    absl::MutexLock mutex_lock(mutex_);
    for (const int var :
         id_to_changed_variables_[id].PositionsSetAtLeastOnce()) {
      DCHECK(!has_symmetry_ || var_to_representative_[var] == var);
      variables->push_back(var);
    }
    id_to_changed_variables_[id].ResetAllToFalse();

    // We need to report the bounds in a deterministic order as it is difficult
    // to guarantee that nothing depends on the order in which the new bounds
    // are processed.
    absl::c_sort(*variables);
    for (const int var : *variables) {
      new_lower_bounds->push_back(synchronized_lower_bounds_[var]);
      new_upper_bounds->push_back(synchronized_upper_bounds_[var]);
    }

    // Update the stats.
    if (!variables->empty()) {
      bounds_stats_[id_to_name_[id]].num_imported += variables->size();
    }
    if (timestamp != nullptr) {
      *timestamp = synchronized_timestamp_;
    }
  }

  // Now that the mutex is released, we can add all symmetric version if any.
  // Note that alternatively we could do that in the client side, but the
  // complexity will be the same, we will just save some memory that is usually
  // just reused.
  //
  // TODO(user): Be careful if we ever start to call
  // FixVariablesFromPartialSolution() on variables that touch symmetries.
  if (has_symmetry_) {
    const int old_size = variables->size();
    for (int i = 0; i < old_size; ++i) {
      const int var = (*variables)[i];
      const int orbit_index = var_to_orbit_index_[var];
      if (orbit_index == -1) continue;

      const int64_t lb = (*new_lower_bounds)[i];
      const int64_t ub = (*new_upper_bounds)[i];
      const auto orbit = orbits_[orbit_index];
      CHECK_EQ(var, orbit[0]);
      for (const int other : orbit.subspan(1)) {
        variables->push_back(other);
        new_lower_bounds->push_back(lb);
        new_upper_bounds->push_back(ub);
      }
    }
  }
}

void SharedBoundsManager::UpdateDomains(std::vector<Domain>* domains) {
  absl::MutexLock mutex_lock(mutex_);
  CHECK_EQ(domains->size(), synchronized_lower_bounds_.size());
  for (int var = 0; var < domains->size(); ++var) {
    (*domains)[var] = (*domains)[var].IntersectionWith(Domain(
        synchronized_lower_bounds_[var], synchronized_upper_bounds_[var]));
  }
}

void SharedBoundsManager::GetAllBounds(std::vector<int64_t>* lower_bounds,
                                       std::vector<int64_t>* upper_bounds) {
  absl::MutexLock mutex_lock(mutex_);
  *lower_bounds = synchronized_lower_bounds_;
  *upper_bounds = synchronized_upper_bounds_;
}

void SharedBoundsManager::LogStatistics(SolverLogger* logger) {
  absl::MutexLock mutex_lock(mutex_);
  if (!bounds_stats_.empty()) {
    std::vector<std::vector<std::string>> table;
    table.push_back({"Improving bounds shared", "Exported", "Imported", "Sym"});
    for (const auto& entry : bounds_stats_) {
      table.push_back({FormatName(entry.first),
                       FormatCounter(entry.second.num_exported),
                       FormatCounter(entry.second.num_imported),
                       FormatCounter(entry.second.num_symmetric)});
    }
    SOLVER_LOG(logger, FormatTable(table));
  }
}

int SharedBoundsManager::NumBoundsExported(absl::string_view worker_name) {
  absl::MutexLock mutex_lock(mutex_);
  const auto it = bounds_stats_.find(worker_name);
  if (it == bounds_stats_.end()) return 0;
  return it->second.num_exported;
}

UniqueClauseStream::UniqueClauseStream() {
  for (auto& buffer : clauses_by_size_) {
    buffer.reserve(kMaxLiteralsPerBatch);
  }
  fingerprints_.reserve(kMaxFingerprints);
}

bool UniqueClauseStream::Add(absl::Span<const int> clause, int lbd) {
  if (!BlockClause(clause) || lbd > lbd_threshold_) return false;
  std::vector<int>* buffer = MutableBufferForSize(clause.size());
  CHECK_NE(buffer, nullptr);
  if (buffer->size() + clause.size() <= kMaxLiteralsPerBatch) {
    buffer->insert(buffer->end(), clause.begin(), clause.end());
  } else {
    // Replace an old buffered clause of the same size.
    const int64_t replaced_clause_id =
        HashClause(clause, 1) % NumClausesOfSize(clause.size());
    absl::Span<int> replaced_clause = absl::MakeSpan(*buffer).subspan(
        replaced_clause_id * clause.size(), clause.size());
    dropped_literals_since_last_batch_ += clause.size();
    absl::c_copy(clause, replaced_clause.begin());
  }
  return true;
}

bool UniqueClauseStream::BlockClause(absl::Span<const int> clause) {
  if (clause.size() > kMaxClauseSize) return false;
  if (clause.size() <= 2) return false;
  const auto hash = HashClause(clause);
  return fingerprints_.emplace(hash).second &&
         !old_fingerprints_.contains(hash);
}

CompactVectorVector<int> UniqueClauseStream::NextBatch() {
  CompactVectorVector<int> batch;
  batch.reserve(kMaxLiteralsPerBatch / kMinClauseSize, kMaxLiteralsPerBatch);
  int to_fill = kMaxLiteralsPerBatch;
  for (int size = kMinClauseSize; size <= kMaxClauseSize; ++size) {
    CHECK_EQ(NumLiteralsOfSize(size) % size, 0);
    std::vector<int>* buffer = MutableBufferForSize(size);
    while (to_fill >= size && !buffer->empty()) {
      batch.Add(NextClause(size));
      to_fill -= size;
      PopClause(size);
    }
    if (to_fill < size) {
      dropped_literals_since_last_batch_ += buffer->size();
      buffer->clear();
    }
  }

  if (fingerprints_.size() >= kMaxFingerprints / 2) {
    VLOG(2) << "Clearing fingerprints: " << fingerprints_.size() / 1024 << "Ki";
    std::swap(fingerprints_, old_fingerprints_);
    fingerprints_.clear();
    fingerprints_.reserve(kMaxFingerprints);
  }

  if (to_fill > kMaxLiteralsPerBatch / 2 && lbd_threshold_ < kMaxLbd) {
    lbd_threshold_ += 1;
    VLOG(2) << "Inc lbd: " << lbd_threshold_;
  } else if (dropped_literals_since_last_batch_ > 0 &&
             lbd_threshold_ > kMinLbd) {
    lbd_threshold_ -= 1;
    VLOG(2) << "Dec lbd: " << lbd_threshold_;
  }
  dropped_literals_since_last_batch_ = 0;
  return batch;
}

std::vector<absl::Span<const int>> UniqueClauseStream::PeekBatch() const {
  int to_fill = kMaxLiteralsPerBatch;
  std::vector<absl::Span<const int>> result;
  for (int size = kMinClauseSize; size <= kMaxClauseSize; ++size) {
    absl::Span<const int> buffer = BufferForSize(size);
    for (int i = NumClausesOfSize(size) - 1; i >= 0 && to_fill >= size; --i) {
      result.push_back(buffer.subspan(i * size, size));
      to_fill -= size;
    }
  }
  return result;
}

int UniqueClauseStream::NumBufferedLiterals() const {
  int result = 0;
  for (const auto& buffer : clauses_by_size_) {
    result += buffer.size();
  }
  return result;
}

// A wrapper around a clause that implements an unordered hash function.
struct ClauseHasher {
  absl::Span<const int> clause;

  template <typename H>
  friend H AbslHashValue(H h, const ClauseHasher& c) {
    return H::combine_unordered(std::move(h), c.clause.begin(), c.clause.end());
  }
};

size_t UniqueClauseStream::HashClause(absl::Span<const int> clause,
                                      size_t hash_seed) {
  return absl::HashOf(ClauseHasher{clause}, hash_seed);
}

absl::Span<const int> UniqueClauseStream::NextClause(int size) const {
  absl::Span<const int> buffer = BufferForSize(size);
  return buffer.subspan(buffer.size() - size, size);
}

void UniqueClauseStream::PopClause(int size) {
  std::vector<int>* buffer = MutableBufferForSize(size);
  buffer->erase(buffer->end() - size, buffer->end());
}

int UniqueClauseStream::NumClausesOfSize(int size) const {
  return NumLiteralsOfSize(size) / size;
}

int UniqueClauseStream::NumLiteralsOfSize(int size) const {
  return BufferForSize(size).size();
}

SharedClausesManager::SharedClausesManager(bool always_synchronize)
    : always_synchronize_(always_synchronize) {}

int SharedClausesManager::RegisterNewId(absl::string_view worker_name,
                                        bool may_terminate_early) {
  absl::MutexLock mutex_lock(mutex_);
  num_full_workers_ += may_terminate_early ? 0 : 1;
  const int id = id_to_last_processed_binary_clause_.size();
  id_to_last_processed_binary_clause_.resize(id + 1, 0);
  id_to_last_returned_batch_.resize(id + 1, -1);
  id_to_last_finished_batch_.resize(id + 1, -1);
  id_to_num_imported_.resize(id + 1, 0);
  id_to_num_exported_.resize(id + 1, 0);
  id_to_worker_name_.resize(id + 1);
  id_to_worker_name_[id] = worker_name;
  return id;
}

int SharedLinear2Bounds::RegisterNewId(std::string_view worker_name) {
  absl::MutexLock mutex_lock(mutex_);
  const int id = id_to_worker_name_.size();

  id_to_stats_.resize(id + 1);
  id_to_worker_name_.resize(id + 1);
  id_to_worker_name_[id] = worker_name;
  return id;
}

bool SharedClausesManager::ShouldReadBatch(int reader_id, int writer_id) {
  return reader_id != writer_id;
}

void SharedClausesManager::AddBinaryClause(int id, int lit1, int lit2) {
  const auto p = std::minmax(lit1, lit2);

  absl::MutexLock mutex_lock(mutex_);
  const auto [unused_it, inserted] = added_binary_clauses_set_.insert(p);
  if (inserted) {
    added_binary_clauses_.push_back(p);
    if (always_synchronize_) ++last_visible_binary_clause_;
    id_to_num_exported_[id]++;

    // Small optim. If the worker is already up-to-date with clauses to import,
    // we can mark this new clause as already seen.
    if (always_synchronize_ && id_to_last_processed_binary_clause_[id] ==
                                   added_binary_clauses_.size() - 1) {
      id_to_last_processed_binary_clause_[id]++;
    }

    const int lit1_negated = NegatedRef(lit1);
    const int lit2_negated = NegatedRef(lit2);
    const auto q = std::minmax(lit1_negated, lit2_negated);
    if (added_binary_clauses_set_.contains(q)) {
      // We have not(l1) => l2 and not(l2) => l1.
      const Literal l1 =
          Literal(BooleanVariable(PositiveRef(lit1)), RefIsPositive(lit1));
      const Literal l2 =
          Literal(BooleanVariable(PositiveRef(lit2)), RefIsPositive(lit2));
      AddEdge(l1.NegatedIndex(), l2.Index());
      AddEdge(l1.Index(), l2.NegatedIndex());
      ++num_equivalences_;
    }
  }
}

void SharedClausesManager::AddEdge(LiteralIndex a, LiteralIndex b) {
  const size_t size = parents_.size();
  const size_t new_size = std::max(a, b).value() + 1;
  if (new_size > size) {
    parents_.resize(new_size);
    std::iota(parents_.begin() + size, parents_.end(), size);
  }
  const LiteralIndex rep_a = GetRepresentative(a);
  const LiteralIndex rep_b = GetRepresentative(b);

  if (Literal(rep_a) == Literal(rep_b).Negated()) {
    // This happens when we just proved a model UNSAT. Do nothing to preserve
    // the invariant representative[negated(a)] == negated(representative[a]).
    return;
  }

  // Always use the min as the new parent, in order to guarantee that the
  // representative of not(a) is the negation of the representative of a. On the
  // other hand, this does not give the shallowest new tree. This gives a less
  // good algorithmic complexity compared to the classic union-find algorithm.
  if (rep_a < rep_b) {
    parents_[rep_b] = rep_a;
  } else if (rep_b < rep_a) {
    parents_[rep_a] = rep_b;
  }
}

LiteralIndex SharedClausesManager::GetRepresentative(LiteralIndex a) {
  if (a >= parents_.size()) return a;
  // Find the representative.
  LiteralIndex representative = a;
  while (parents_[representative] != representative) {
    representative = parents_[representative];
  }
  // Shorten the links.
  while (a != representative) {
    const LiteralIndex prev_parent = parents_[a];
    parents_[a] = representative;
    a = prev_parent;
  }
  return representative;
}

std::vector<int> SharedClausesManager::GetRepresentativesImpl() {
  std::vector<int> representatives;
  const int num_vars = parents_.size() / 2;
  representatives.reserve(num_vars);
  for (int i = 0; i < num_vars; ++i) {
    const Literal lit = Literal(BooleanVariable(i), /*is_positive=*/true);
    const Literal rep = Literal(GetRepresentative(lit.Index()));
    DCHECK_EQ(GetRepresentative(lit.NegatedIndex()), rep.NegatedIndex());
    const int rep_var = rep.Variable().value();
    representatives.push_back(rep.IsPositive() ? rep_var : NegatedRef(rep_var));
  }
  return representatives;
}

std::vector<int> SharedClausesManager::GetRepresentatives(int64_t* timestamp) {
  absl::MutexLock mutex_lock(mutex_);
  if (!always_synchronize_) {
    if (timestamp != nullptr) {
      *timestamp = synchronized_num_equivalences_;
    }
    return synchronized_representatives_;
  }
  if (timestamp != nullptr) {
    *timestamp = num_equivalences_;
  }
  return GetRepresentativesImpl();
}

int64_t SharedClausesManager::NumEquivalences() const {
  absl::ReaderMutexLock mutex_lock(mutex_);
  return always_synchronize_ ? num_equivalences_
                             : synchronized_num_equivalences_;
}

void SharedClausesManager::AddBatch(int id, CompactVectorVector<int> batch) {
  absl::MutexLock mutex_lock(mutex_);
  id_to_num_exported_[id] += batch.size();
  pending_batches_.push_back(std::move(batch));
}

const CompactVectorVector<int>& SharedClausesManager::GetUnseenClauses(int id) {
  std::vector<absl::Span<const int>> result;
  {
    absl::MutexLock mutex_lock(mutex_);
    id_to_last_finished_batch_[id] = id_to_last_returned_batch_[id];
    if (id_to_last_returned_batch_[id] + 1 < batches_.size()) {
      id_to_last_returned_batch_[id] += 1;
      return batches_[id_to_last_returned_batch_[id]];
    }
  }
  static CompactVectorVector<int>* const empty_batch =
      new CompactVectorVector<int>();
  return *empty_batch;
}

void SharedClausesManager::GetUnseenBinaryClauses(
    int id, std::vector<std::pair<int, int>>* new_clauses) {
  new_clauses->clear();
  absl::MutexLock mutex_lock(mutex_);
  const int last_binary_clause_seen = id_to_last_processed_binary_clause_[id];
  if (last_binary_clause_seen >= last_visible_binary_clause_) return;

  new_clauses->assign(
      added_binary_clauses_.begin() + last_binary_clause_seen,
      added_binary_clauses_.begin() + last_visible_binary_clause_);
  id_to_last_processed_binary_clause_[id] = last_visible_binary_clause_;
}

void SharedClausesManager::NotifyNumImported(int id, int64_t num_imported) {
  absl::MutexLock mutex_lock(mutex_);
  id_to_num_imported_[id] += num_imported;
}

void SharedClausesManager::LogStatistics(SolverLogger* logger) {
  absl::MutexLock mutex_lock(mutex_);
  std::vector<std::tuple<std::string, int64_t, int64_t, int64_t, int64_t>>
      name_to_table_line;
  for (int id = 0; id < id_to_num_exported_.size(); ++id) {
    name_to_table_line.push_back(
        {id_to_worker_name_[id], id_to_num_exported_[id],
         id_to_num_imported_[id], id_to_last_processed_binary_clause_[id],
         last_visible_binary_clause_});
  }
  if (!name_to_table_line.empty()) {
    absl::c_sort(name_to_table_line);
    std::vector<std::vector<std::string>> table;
    table.push_back({"Clauses shared", "#Exported", "#Imported", "#BinaryRead",
                     "#BinaryTotal", "#EquivTotal"});
    for (const auto& [name, exported, imported, binary_read, binary_total] :
         name_to_table_line) {
      table.push_back({FormatName(name), FormatCounter(exported),
                       FormatCounter(imported), FormatCounter(binary_read),
                       FormatCounter(binary_total),
                       FormatCounter(num_equivalences_)});
    }
    SOLVER_LOG(logger, FormatTable(table));
  }
}

// TODO(user): Add some library to simplify this "transposition". Ideally we
// could merge small tables with few columns. I am thinking list (row_name,
// col_name, count) + function that creates a table?
void SharedLinear2Bounds::LogStatistics(SolverLogger* logger) {
  absl::MutexLock mutex_lock(mutex_);
  absl::btree_map<std::string, Stats> name_to_table_line;
  for (int id = 0; id < id_to_stats_.size(); ++id) {
    const Stats stats = id_to_stats_[id];
    if (!stats.empty()) {
      name_to_table_line[id_to_worker_name_[id]] = stats;
    }
  }
  for (int import_id = 0; import_id < import_id_to_index_.size(); ++import_id) {
    name_to_table_line[import_id_to_name_[import_id]].num_imported =
        import_id_to_num_imported_[import_id];
  }
  if (!name_to_table_line.empty()) {
    std::vector<std::vector<std::string>> table;
    table.push_back({"Linear2 shared", "New", "Updated", "Imported"});
    for (const auto& [name, stats] : name_to_table_line) {
      table.push_back({FormatName(name), FormatCounter(stats.num_new),
                       FormatCounter(stats.num_update),
                       FormatCounter(stats.num_imported)});
    }
    SOLVER_LOG(logger, FormatTable(table));
  }
}

void SharedClausesManager::Synchronize() {
  std::vector<CompactVectorVector<int>> batches_to_merge;
  {
    absl::MutexLock mutex_lock(mutex_);
    if (!always_synchronize_) {
      std::sort(added_binary_clauses_.begin() + last_visible_binary_clause_,
                added_binary_clauses_.end());
      if (synchronized_num_equivalences_ < num_equivalences_) {
        synchronized_representatives_ = GetRepresentativesImpl();
        synchronized_num_equivalences_ = num_equivalences_;
      }
    }
    last_visible_binary_clause_ = added_binary_clauses_.size();
    const int num_workers = id_to_last_processed_binary_clause_.size();
    if (num_workers <= 1) return;

    if (pending_batches_.size() >= num_full_workers_) {
      batches_to_merge = std::move(pending_batches_);
    }

    // Delete batches that have been consumed by all workers.
    // Keep a few batches around for startup (min finished batch doesn't count
    // workers that haven't registered yet).
    if (batches_.size() > kMinBatches) {
      const int min_finished_batch =
          std::min<int>(batches_.size() - kMinBatches,
                        *absl::c_min_element(id_to_last_finished_batch_) + 1);
      for (int i = 0; i < min_finished_batch; ++i) {
        VLOG(2) << "Erasing batch";
        batches_.pop_front();
      }
      for (int id = 0; id < id_to_last_finished_batch_.size(); ++id) {
        id_to_last_returned_batch_[id] -= min_finished_batch;
        id_to_last_finished_batch_[id] -= min_finished_batch;
      }
    }
    // TODO(user): We could clean up binary clauses that have been consumed.
  }
  if (batches_to_merge.empty()) return;
  UniqueClauseStream next_batch;
  for (const auto& batch : batches_to_merge) {
    for (const absl::Span<const int> clause : batch) {
      next_batch.Add(clause);
    }
  }
  if (next_batch.NumBufferedLiterals() > 0) {
    absl::MutexLock mutex_lock(mutex_);
    VLOG(2) << "Merging batch";
    batches_.push_back(next_batch.NextBatch());
    ++num_synchronized_batches_;
  }
}

void SharedLinear2Bounds::Add(int id, Key expr, IntegerValue lb,
                              IntegerValue ub) {
  DCHECK(expr.IsCanonicalized()) << expr;

  absl::MutexLock mutex_lock(mutex_);
  auto [it, inserted] = shared_bounds_.insert({expr, {lb, ub}});
  if (inserted) {
    // It is new.
    id_to_stats_[id].num_new++;
    newly_updated_keys_.push_back(expr);
  } else {
    // Update the individual bounds if the new ones are better.
    auto& bounds = it->second;
    const bool update_lb = lb > bounds.first;
    if (update_lb) bounds.first = lb;
    const bool update_ub = ub < bounds.second;
    if (update_ub) bounds.second = ub;
    if (update_lb || update_ub) {
      id_to_stats_[id].num_update++;
      newly_updated_keys_.push_back(expr);
    }
  }
}

int SharedLinear2Bounds::RegisterNewImportId(std::string_view name) {
  absl::MutexLock mutex_lock(mutex_);
  const int import_id = import_id_to_index_.size();
  import_id_to_name_.push_back(std::string(name));
  // newly_updated_keys_ might already be compressed, so the first import reads
  // all the bounds instead.
  import_id_to_index_.push_back(kReadAllBounds);
  import_id_to_num_imported_.push_back(0);
  return import_id;
}

void SharedLinear2Bounds::UnregisterImportId(int import_id) {
  absl::MutexLock mutex_lock(mutex_);
  import_id_to_index_[import_id] = kUnregistered;
}

std::vector<
    std::pair<SharedLinear2Bounds::Key, std::pair<IntegerValue, IntegerValue>>>
SharedLinear2Bounds::NewlyUpdatedBounds(int import_id) {
  std::vector<std::pair<Key, std::pair<IntegerValue, IntegerValue>>> result;

  absl::MutexLock mutex_lock(mutex_);
  DCHECK_NE(import_id_to_index_[import_id], kUnregistered);
  MaybeCompressNewlyUpdateKeys();
  const int size = newly_updated_keys_.size();
  if (import_id_to_index_[import_id] == kReadAllBounds) {
    // This is rare, so we sort the bounds to make the import order
    // reproducible (the hash map order is not).
    result.assign(shared_bounds_.begin(), shared_bounds_.end());
    absl::c_sort(
        result, [](const auto& a, const auto& b) { return a.first < b.first; });
  } else {
    for (int i = import_id_to_index_[import_id]; i < size; ++i) {
      const auto& key = newly_updated_keys_[i];
      result.push_back({key, shared_bounds_[key]});
    }
  }
  import_id_to_index_[import_id] = size;
  return result;
}

void SharedLinear2Bounds::MaybeCompressNewlyUpdateKeys() {
  // Remove the prefix of newly_updated_keys_ already read by all the active
  // importers. The new importers do not need any of it (see
  // RegisterNewImportId()), and neither do the unregistered ones. Since this
  // shifts the remaining keys, we only do it when at least half of them can be
  // removed, so that the cost is amortized.
  const int size = newly_updated_keys_.size();
  int min_index = size;
  for (const int index : import_id_to_index_) {
    if (index >= 0) min_index = std::min(index, min_index);
  }
  if (min_index == 0 || 2 * min_index < size) return;

  newly_updated_keys_.erase(newly_updated_keys_.begin(),
                            newly_updated_keys_.begin() + min_index);
  for (int& index_ref : import_id_to_index_) {
    if (index_ref >= 0) index_ref -= min_index;
  }
}

void SharedStatistics::AddStats(
    absl::Span<const std::pair<std::string, int64_t>> stats) {
  absl::MutexLock mutex_lock(mutex_);
  for (const auto& [key, count] : stats) {
    stats_[key] += count;
  }
}

void SharedStatistics::Log(SolverLogger* logger) {
  absl::MutexLock mutex_lock(mutex_);
  if (stats_.empty()) return;

  SOLVER_LOG(logger, "Stats across workers (summed):");
  std::vector<std::pair<std::string, int64_t>> to_sort_;
  for (const auto& [key, count] : stats_) {
    to_sort_.push_back({key, count});
  }
  std::sort(to_sort_.begin(), to_sort_.end());
  for (const auto& [key, count] : to_sort_) {
    SOLVER_LOG(logger, "  ", key, ": ", FormatCounter(count));
  }
  SOLVER_LOG(logger, "");
}

SharedLratProofStatus::SharedLratProofStatus()
    : num_subsolvers_(0),
      num_lrat_checkers_(0),
      num_valid_proofs_(0),
      num_invalid_proofs_(0),
      num_unknown_proofs_(0),
      num_assumed_clauses_(0) {}

int64_t SharedLratProofStatus::MaxOneBasedCnfIndex() const {
  absl::MutexLock mutex_lock(mutex_);
  return max_one_based_cnf_index_;
}

void SharedLratProofStatus::SetMaxOneBasedCnfIndex(
    int64_t max_one_based_cnf_index) {
  absl::MutexLock mutex_lock(mutex_);
  max_one_based_cnf_index_ = max_one_based_cnf_index;
}

int SharedLratProofStatus::NewSubSolverId() {
  absl::MutexLock mutex_lock(mutex_);
  return num_subsolvers_++;
}

void SharedLratProofStatus::NewSubsolverProofStatus(Status status,
                                                    bool lrat_check_enabled,
                                                    int num_assumed_clauses) {
  absl::MutexLock mutex_lock(mutex_);
  if (lrat_check_enabled) {
    num_lrat_checkers_++;
    if (status == Status::VALID) {
      num_valid_proofs_++;
    } else if (status == Status::INVALID) {
      num_invalid_proofs_++;
    } else if (status == Status::UNKNOWN) {
      num_unknown_proofs_++;
    }
  }
  num_assumed_clauses_ += num_assumed_clauses;
}

void SharedLratProofStatus::NewProofFile(absl::string_view filename) {
  absl::MutexLock mutex_lock(mutex_);
  proof_filenames_.push_back(std::string(filename));
}

std::vector<std::string> SharedLratProofStatus::GetProofFilenames() const {
  absl::MutexLock mutex_lock(mutex_);
  return proof_filenames_;
}

void SharedLratProofStatus::Log(SolverLogger* logger) {
  absl::MutexLock mutex_lock(mutex_);
  if (num_lrat_checkers_ > 0) {
    if (num_valid_proofs_ == num_lrat_checkers_) {
      if (num_assumed_clauses_ > 0) {
        SOLVER_LOG(logger, "LRAT_status: VALID_WITH_ASSUMED_CLAUSES");
      } else {
        SOLVER_LOG(logger, "LRAT_status: VALID");
      }
    } else if (num_invalid_proofs_ > 0) {
      SOLVER_LOG(logger, "LRAT_status: INVALID");
    } else {
      SOLVER_LOG(logger, "LRAT_status: UNKNOWN");
    }
  } else {
    // Always log an LRAT status to make it easier to extract it from a
    // multirun result with awk.
    SOLVER_LOG(logger, "LRAT_status: NA");
  }
}

}  // namespace sat
}  // namespace operations_research
