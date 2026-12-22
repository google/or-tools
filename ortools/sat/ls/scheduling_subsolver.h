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

#ifndef ORTOOLS_SAT_LS_SCHEDULING_SUBSOLVER_H_
#define ORTOOLS_SAT_LS_SCHEDULING_SUBSOLVER_H_

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/ls/routing_index.h"
#include "ortools/sat/ls/routing_search.h"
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

// Dedicated full-time CP-SAT `SubSolver` wrapping our constraint-up
// `SchedulingIndex` + `SchedulingLocalSearchEngine`.
//
// Design properties:
//   - Starts at `t = 0`: runs first-solution heuristics immediately and pushes
//     every `SolutionIsFeasible`-verified incumbent into
//     `SharedResponseManager`, then continues into persistent LS improvement.
//   - If `t = 0` heuristics find no solution (e.g., hard semi-pure models),
//     the worker stays alive and wakes up as soon as a sibling CP-SAT worker
//     publishes a feasible solution.
//   - In normal parallel mode (`!params.interleave_search()`), occupies 1
//     dedicated full-time worker thread and flushes incremental deterministic
//     time periodically so `max_deterministic_time` remains accurate.
//   - In deterministic `interleave_search` mode (`split_in_chunks = true`),
//     runs bounded per-chunk iterations, stages external solutions strictly
//     inside `Synchronize()`, and advances `shared_time_limit_` strictly inside
//     `Synchronize()`.
class ConstraintUpSchedulingSubSolver : public SubSolver {
 public:
  ConstraintUpSchedulingSubSolver(
      absl::string_view name, const CpModelProto& model_proto,
      const SatParameters& params, bool split_in_chunks,
      ModelSharedTimeLimit* shared_time_limit,
      SharedResponseManager* shared_response, SharedStatTables* stat_tables,
      int worker_id = 0, SharedBoundsManager* shared_bounds = nullptr);

  ConstraintUpSchedulingSubSolver(const ConstraintUpSchedulingSubSolver&) =
      delete;
  ConstraintUpSchedulingSubSolver& operator=(
      const ConstraintUpSchedulingSubSolver&) = delete;

  ~ConstraintUpSchedulingSubSolver() override;

  // Returns true iff either `SchedulingIndex` or `RoutingIndex` detected
  // supported structure in `model_proto`. Callers should skip registering this
  // subsolver if false.
  bool HasSupportedStructure() const {
    return domain_mode_ != DomainMode::kNone;
  }
  bool HasScheduling() const { return HasSupportedStructure(); }
  bool IsRoutingMode() const { return domain_mode_ == DomainMode::kRouting; }

  void Synchronize() final;
  bool IsDone() final;
  bool TaskIsAvailable() final;
  std::function<void()> GenerateTask(int64_t task_id) final;

 private:
  const CpModelProto& model_proto_;
  const SatParameters params_;
  const bool split_in_chunks_;
  ModelSharedTimeLimit* const shared_time_limit_;
  SharedResponseManager* const shared_response_;
  SharedStatTables* const stat_tables_;
  SharedBoundsManager* const shared_bounds_;
  int shared_bounds_id_ = -1;

  enum class DomainMode { kNone, kScheduling, kRouting };
  DomainMode domain_mode_ = DomainMode::kNone;
  SchedulingIndex index_;
  std::unique_ptr<SchedulingLocalSearchEngine> engine_;
  RoutingIndex routing_index_;
  std::unique_ptr<RoutingLocalSearchEngine> routing_engine_;
  std::mt19937_64 rng_;
  std::atomic<bool> stop_flag_{false};

  absl::Mutex mutex_;
  bool task_in_flight_ ABSL_GUARDED_BY(mutex_) = false;
  bool initialized_ ABSL_GUARDED_BY(mutex_) = false;
  bool waiting_for_external_solution_ ABSL_GUARDED_BY(mutex_) = false;
  bool finished_full_run_ ABSL_GUARDED_BY(mutex_) = false;
  double dtime_since_last_sync_ ABSL_GUARDED_BY(mutex_) = 0.0;

  // External incumbent staged strictly inside `Synchronize()` for deterministic
  // `split_in_chunks_` execution.
  bool has_staged_external_ ABSL_GUARDED_BY(mutex_) = false;
  std::vector<int64_t> staged_external_sol_ ABSL_GUARDED_BY(mutex_);
  int64_t staged_external_obj_ ABSL_GUARDED_BY(mutex_) = kint64max;
  int64_t last_staged_external_obj_ ABSL_GUARDED_BY(mutex_) = kint64max;

  // Level-zero shared bounds staged strictly inside `Synchronize()` (keeps
  // `interleave_search` deterministic) and consumed by the LS engines.
  std::vector<int> staged_bound_vars_ ABSL_GUARDED_BY(mutex_);
  std::vector<int64_t> staged_bound_lbs_ ABSL_GUARDED_BY(mutex_);
  std::vector<int64_t> staged_bound_ubs_ ABSL_GUARDED_BY(mutex_);
  int64_t num_bounds_received_ ABSL_GUARDED_BY(mutex_) = 0;
  // Moves staged bounds into the output vectors. Returns true if non-empty.
  bool TakeStagedBounds(std::vector<int>* vars, std::vector<int64_t>* lbs,
                        std::vector<int64_t>* ubs);
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_SCHEDULING_SUBSOLVER_H_
