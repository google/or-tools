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

#include "ortools/sat/shaving_solver.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/arena.h"
#include "ortools/base/macros/buildenv.h"
#include "ortools/sat/cp_model_lns.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/inferred_constraints.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/subsolver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

ObjectiveShavingSolver::ObjectiveShavingSolver(
    const SatParameters& local_parameters, NeighborhoodGeneratorHelper* helper,
    SharedClasses* shared)
    : SubSolver(local_parameters.name(), FULL_PROBLEM),
      local_params_(local_parameters),
      split_in_chunks_(local_parameters.interleave_search()),
      helper_(helper),
      shared_(shared) {
  // Shaving solves objective-free feasibility subproblems and only needs a
  // single witness per target upper bound.
  local_params_.set_enumerate_all_solutions(false);
  ResetModel();
}

ObjectiveShavingSolver::~ObjectiveShavingSolver() {
  shared_->stat_tables->AddTimingStat(*this);
}

bool ObjectiveShavingSolver::TaskIsAvailable() {
  if (shared_->SearchIsDone()) return false;

  // We only support one task at a time.
  absl::MutexLock mutex_lock(mutex_);
  return !task_in_flight_;
}

std::function<void()> ObjectiveShavingSolver::GenerateTask(int64_t task_id) {
  bool need_load = false;
  {
    absl::MutexLock mutex_lock(mutex_);
    stop_current_chunk_.store(false);
    task_in_flight_ = true;
    need_load = !model_loaded_;
    if (need_load) {
      objective_lb_ = shared_->response->GetInnerObjectiveLowerBound();
      objective_ub_ = shared_->response->GetInnerObjectiveUpperBound();
    }
  }
  return [this, task_id, need_load]() {
    if (need_load) {
      const bool loaded = ResetAndLoadModel(task_id);
      if (split_in_chunks_ || !loaded) {
        const double chunk_dtime = local_model_->GetOrCreate<TimeLimit>()
                                       ->GetElapsedDeterministicTime();
        const bool unsat_at_load =
            loaded && local_model_->GetOrCreate<SatSolver>()->ModelIsUnsat();
        absl::MutexLock mutex_lock(mutex_);
        if (unsat_at_load) {
          shared_->response->UpdateInnerObjectiveBounds(
              Info(), current_objective_target_ub_ + 1, objective_ub_);
        }
        model_loaded_ = split_in_chunks_ && loaded && !unsat_at_load;
        task_in_flight_ = false;
        dtime_since_last_sync_ += chunk_dtime;
        return;
      }
    }

    auto* time_limit = local_model_->GetOrCreate<TimeLimit>();
    if (split_in_chunks_) {
      // Match FullProblemSolver's per-chunk deterministic time budget.
      constexpr double kChunkDeterministicTime = 3.0;
      auto* params = local_model_->GetOrCreate<SatParameters>();
      params->set_max_deterministic_time(kChunkDeterministicTime);
      time_limit->ResetLimitFromParameters(*params);
      shared_->time_limit->UpdateLocalLimit(time_limit);
    }
    const double saved_dtime = time_limit->GetElapsedDeterministicTime();
    SolveLoadedCpModel(*local_proto_, local_model_.get());
    const double chunk_dtime =
        time_limit->GetElapsedDeterministicTime() - saved_dtime;

    const CpSolverResponse local_response =
        local_model_->GetOrCreate<SharedResponseManager>()->GetResponse();
    bool finished_submodel = !split_in_chunks_;
    // local_proto_ has no objective, so any feasible solution is OPTIMAL.
    DCHECK_NE(local_response.status(), CpSolverStatus::FEASIBLE);
    if (local_response.status() == CpSolverStatus::OPTIMAL) {
      finished_submodel = true;
      std::vector<int64_t> solution_values(local_response.solution().begin(),
                                           local_response.solution().end());
      if (local_params_.cp_model_presolve()) {
        const int num_original_vars = shared_->model_proto.variables_size();
        PostsolveResponseWrapper(local_params_, num_original_vars,
                                 mapping_proto_, postsolve_mapping_,
                                 &solution_values);
      }
      shared_->response->NewSolution(solution_values, Info());
    } else if (local_response.status() == CpSolverStatus::INFEASIBLE) {
      finished_submodel = true;
      absl::MutexLock mutex_lock(mutex_);
      shared_->response->UpdateInnerObjectiveBounds(
          Info(), current_objective_target_ub_ + 1, objective_ub_);
    }

    absl::MutexLock mutex_lock(mutex_);
    if (finished_submodel) {
      model_loaded_ = false;
    }
    task_in_flight_ = false;
    // The shared time limit is only advanced in Synchronize() so that, in
    // interleaved search, the floating-point sum does not depend on the
    // completion order of the tasks of a batch.
    dtime_since_last_sync_ += split_in_chunks_
                                  ? chunk_dtime
                                  : time_limit->GetElapsedDeterministicTime();
  };
}

void ObjectiveShavingSolver::Synchronize() {
  absl::MutexLock mutex_lock(mutex_);
  AddTaskDeterministicDuration(dtime_since_last_sync_);
  shared_->time_limit->AdvanceDeterministicTime(dtime_since_last_sync_);
  dtime_since_last_sync_ = 0.0;

  if (!task_in_flight_ && !model_loaded_) return;

  // We are just waiting for the inner code to check the time limit or
  // to return nicely.
  if (task_in_flight_ && stop_current_chunk_) return;

  bool should_stop = false;

  // TODO(user): Also stop if we have enough newly fixed / improved root-level
  // bounds so that we think it is worth represolving and restarting.
  if (shared_->SearchIsDone()) {
    should_stop = true;
  }

  // The current objective lower bound has been improved, restarting.
  //
  // TODO(user): If we are exploring a range with current_objective_target_ub_
  // still greater, it probably does not make sense to restart.
  if (shared_->response->GetInnerObjectiveLowerBound() > objective_lb_) {
    should_stop = true;
  }

  // A solution has been found that is better than the current target
  // objective upper bound. Restarting to use a smaller delta.
  if (shared_->response->GetInnerObjectiveUpperBound() <=
          current_objective_target_ub_ &&
      current_objective_target_ub_ != objective_lb_) {
    should_stop = true;
  }

  // If the range has been reduced enough to warrant a delta of 1, while the
  // current search uses a delta > 1. Restarting to switch to the delta of 1.
  if (current_objective_target_ub_ != objective_lb_ &&
      shared_->response->GetInnerObjectiveUpperBound() -
              shared_->response->GetInnerObjectiveLowerBound() <=
          local_params_.shaving_search_threshold()) {
    should_stop = true;
  }

  if (!should_stop) return;

  if (task_in_flight_) {
    stop_current_chunk_.store(true);
  } else {
    // In interleave mode, Synchronize() runs between batches with no task in
    // flight. Drop the persisted model so the next chunk starts from the new
    // objective bounds.
    model_loaded_ = false;
    local_model_.reset();
    local_proto_ = nullptr;
    arena_.reset();
  }
}

std::string ObjectiveShavingSolver::Info() {
  return absl::StrCat(name(), " (vars=", local_proto_->variables().size(),
                      " csts=", local_proto_->constraints().size(), ")");
}

void ObjectiveShavingSolver::ResetModel() {
  if (shared_->model_proto.GetArena() != nullptr) {
    arena_ = std::make_unique<google::protobuf::Arena>(
        google::protobuf::ArenaOptions(
            {.start_block_size = static_cast<size_t>(
                 shared_->model_proto.GetArena()->SpaceUsed())}));
  } else {
    arena_ = std::make_unique<google::protobuf::Arena>();
  }
  local_proto_ = google::protobuf::Arena::Create<CpModelProto>(arena_.get());
  *local_proto_ = shared_->model_proto;
}

bool ObjectiveShavingSolver::ResetAndLoadModel(int64_t task_id) {
  local_model_ = std::make_unique<Model>(name());
  *local_model_->GetOrCreate<SatParameters>() = local_params_;
  local_model_->GetOrCreate<SatParameters>()->set_random_seed(
      CombineSeed(local_params_.random_seed(), task_id));

  auto* time_limit = local_model_->GetOrCreate<TimeLimit>();
  shared_->time_limit->UpdateLocalLimit(time_limit);
  // Don't let our shaving model stop the main solve.
  local_model_->GetOrCreate<ModelSharedTimeLimit>()->DisableStop();
  time_limit->RegisterSecondaryExternalBooleanAsLimit(&stop_current_chunk_);

  auto* random = local_model_->GetOrCreate<ModelRandomGenerator>();

  // We copy the model and account for the copy cost in deterministic time.
  {
    DeterministicTimer<{.scale = 5.0e-08, .offset = 1.0e-06}> timer(
        time_limit, shared_->model_proto.variables_size() +
                        shared_->model_proto.constraints_size());
    ResetModel();
    *local_proto_->mutable_variables() =
        helper_->FullNeighborhood().delta.variables();
  }

  // Store the current lb in a local variable.
  IntegerValue objective_lb;
  IntegerValue chosen_objective_ub;
  {
    absl::MutexLock mutex_lock(mutex_);
    objective_lb = objective_lb_;
    if (objective_ub_ - objective_lb <=
        local_params_.objective_shaving_search_threshold()) {
      current_objective_target_ub_ = objective_lb;
    } else {
      const IntegerValue mid = (objective_ub_ - objective_lb) / 2;
      current_objective_target_ub_ =
          objective_lb + absl::LogUniform<int64_t>(*random, 0, mid.value());
    }
    chosen_objective_ub = current_objective_target_ub_;
    VLOG(2) << name() << ": from [" << objective_lb.value() << ".."
            << objective_ub_.value() << "] <= " << chosen_objective_ub.value();
  }

  // We replace the objective by a constraint, objective in [lb, target_ub].
  // We modify local_proto_ to a pure feasibility problem.
  // Not having the objective opens up more presolve reductions.
  Domain obj_domain = Domain(objective_lb.value(), chosen_objective_ub.value());
  if (local_proto_->objective().domain_size() > 1) {
    // Intersect with the first interval of the objective domain.
    obj_domain = obj_domain.IntersectionWith(
        Domain(local_proto_->objective().domain(0),
               local_proto_->objective().domain(1)));
  }
  if (local_proto_->objective().vars().size() == 1 &&
      local_proto_->objective().coeffs(0) == 1) {
    auto* obj_var =
        local_proto_->mutable_variables(local_proto_->objective().vars(0));
    const Domain reduced_var_domain = obj_domain.IntersectionWith(
        Domain(obj_var->domain(0), obj_var->domain(1)));
    if (reduced_var_domain.IsEmpty()) {
      return false;
    }
    FillDomainInProto(reduced_var_domain, obj_var);
  } else {
    auto* obj = local_proto_->add_constraints()->mutable_linear();
    *obj->mutable_vars() = local_proto_->objective().vars();
    *obj->mutable_coeffs() = local_proto_->objective().coeffs();
    if (obj_domain.IsEmpty()) {
      return false;
    }
    FillDomainInProto(obj_domain, obj);
  }

  // Clear the objective.
  local_proto_->clear_objective();
  local_proto_->set_name(absl::StrCat(local_proto_->name(), "_obj_shaving_",
                                      chosen_objective_ub.value()));

  // Dump?
  if (absl::GetFlag(FLAGS_cp_model_dump_submodels)) {
    const std::string name = absl::StrCat(
        absl::GetFlag(FLAGS_cp_model_dump_prefix), "objective_shaving_",
        chosen_objective_ub.value(), ".pb.txt");
    LOG(INFO) << "Dumping objective shaving model to '" << name << "'.";
    CHECK(WriteModelProtoToFile(*local_proto_, name));
  }

  // Check inferred cumulative bounds (including DFF overload checking) against
  // the restricted objective before running presolve on `local_proto_`.
  if (shared_->inferred_constraints != nullptr &&
      !CheckInferredConstraintsForShaving(
          *local_proto_, *shared_->inferred_constraints, time_limit)) {
    absl::MutexLock mutex_lock(mutex_);
    shared_->response->UpdateInnerObjectiveBounds(
        Info(), chosen_objective_ub + 1, kMaxIntegerValue);
    return false;
  }

  // Presolve if asked.
  if (local_params_.cp_model_presolve()) {
    mapping_proto_.Clear();
    postsolve_mapping_.clear();
    auto context = std::make_unique<PresolveContext>(
        local_model_.get(), local_proto_, &mapping_proto_);
    const CpSolverStatus presolve_status =
        PresolveCpModel(context.get(), &postsolve_mapping_);
    if (presolve_status == CpSolverStatus::INFEASIBLE) {
      absl::MutexLock mutex_lock(mutex_);
      shared_->response->UpdateInnerObjectiveBounds(
          Info(), chosen_objective_ub + 1, kMaxIntegerValue);
      return false;
    }
  }

  // Tricky: If we aborted during the presolve above, some constraints might
  // be in a non-canonical form (like having duplicates, etc.) and it seems
  // not all our propagator code deals with that properly. So it is important
  // to abort right away here.
  //
  // We had a bug when the LoadCpModel() below was returning infeasible on
  // such a non-fully-presolved model.
  if (time_limit->LimitReached()) return false;

  LoadCpModel(*local_proto_, local_model_.get());
  // LoadBaseModel() returns early if time_limit->LimitReached() triggers
  // mid-load; never mark a partially loaded model as ready to solve.
  if (time_limit->LimitReached() &&
      !local_model_->GetOrCreate<SatSolver>()->ModelIsUnsat()) {
    return false;
  }
  return true;
}

}  // namespace sat
}  // namespace operations_research
