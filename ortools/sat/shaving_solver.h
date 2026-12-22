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

#ifndef ORTOOLS_SAT_SHAVING_SOLVER_H_
#define ORTOOLS_SAT_SHAVING_SOLVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "google/protobuf/arena.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_lns.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/subsolver.h"

namespace operations_research {
namespace sat {

class ObjectiveShavingSolver : public SubSolver {
 public:
  ObjectiveShavingSolver(const SatParameters& local_parameters,
                         NeighborhoodGeneratorHelper* helper,
                         SharedClasses* shared);

  ~ObjectiveShavingSolver() override;

  bool TaskIsAvailable() override;

  std::function<void()> GenerateTask(int64_t task_id) override;
  void Synchronize() override;

 private:
  std::string Info();

  void ResetModel();
  // Copies the model with current bounds, turns the objective into a constraint
  // objective in [objective_lb_, current_objective_target_ub_], runs presolve
  // if enabled, and loads the resulting model into local_model_. Returns false
  // if the submodel was resolved as infeasible, had an empty target domain, or
  // hit the time limit before loading.
  bool ResetAndLoadModel(int64_t task_id);

  // This is fixed at construction.
  SatParameters local_params_;
  // In interleave_search mode, execution is split into bounded deterministic
  // chunks matching FullProblemSolver: the first chunk loads the submodel and
  // subsequent chunks resume SolveLoadedCpModel() until resolved or invalidated
  // by Synchronize().
  const bool split_in_chunks_;
  NeighborhoodGeneratorHelper* helper_;
  SharedClasses* shared_;

  // Allows controlling the local time limit in addition to a potential user-
  // defined external Boolean.
  std::atomic<bool> stop_current_chunk_;

  // Local singleton repository and presolved local model.
  std::unique_ptr<Model> local_model_;
  std::unique_ptr<google::protobuf::Arena> arena_;
  CpModelProto* local_proto_;

  // For postsolving a feasible solution or improving objective lb.
  std::vector<int> postsolve_mapping_;
  CpModelProto mapping_proto_;

  absl::Mutex mutex_;
  IntegerValue objective_lb_ ABSL_GUARDED_BY(mutex_);
  IntegerValue objective_ub_ ABSL_GUARDED_BY(mutex_);
  IntegerValue current_objective_target_ub_ ABSL_GUARDED_BY(mutex_);
  bool task_in_flight_ ABSL_GUARDED_BY(mutex_) = false;
  // True only in split_in_chunks_ mode while local_model_ is loaded and can be
  // resumed on the next chunk without rebuilding or represolving.
  bool model_loaded_ ABSL_GUARDED_BY(mutex_) = false;

  // The deterministic time of the tasks completed since the last call to
  // Synchronize().
  double dtime_since_last_sync_ ABSL_GUARDED_BY(mutex_) = 0.0;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_SHAVING_SOLVER_H_
