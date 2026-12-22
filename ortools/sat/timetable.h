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

#ifndef ORTOOLS_SAT_TIMETABLE_H_
#define ORTOOLS_SAT_TIMETABLE_H_

#include <cstdint>
#include <string>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/enforcement.h"
#include "ortools/sat/enforcement_helper.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Adds a reservoir constraint to the model. Note that to account for level not
// containing zero at time zero, we might need to create an artificial fixed
// event.
//
// This instantiates one or more ReservoirTimeTabling classes to perform the
// propagation.
void AddReservoirConstraint(absl::Span<const Literal> enforcement_literals,
                            absl::Span<const AffineExpression> times,
                            absl::Span<const AffineExpression> deltas,
                            absl::Span<const Literal> presences,
                            int64_t min_level, int64_t max_level, Model* model);

// The piecewise constant function must be below the given capacity. The initial
// function value is zero. Note that a negative capacity will thus be trivially
// infeasible.
//
// Note that we take for the definition of the function at time t to be the sum
// of all deltas with time <= t. But because we check for the capacity over the
// full horizon, we could have taken < t with no behavior change.
class ReservoirTimeTabling : public PropagatorInterface,
                             public LazyReasonInterface {
 public:
  ~ReservoirTimeTabling() override;
  ReservoirTimeTabling(absl::Span<const Literal> enforcement_literals,
                       absl::Span<const AffineExpression> times,
                       absl::Span<const AffineExpression> deltas,
                       absl::Span<const Literal> presences,
                       IntegerValue capacity, Model* model);

  bool Propagate() final;

  std::string LazyReasonName() const final { return "ReservoirTimeTabling"; }
  void Explain(int id, IntegerLiteral to_explain, IntegerReason* reason) final;

 private:
  // The rectangles will be ordered by start, and the end of each rectangle
  // will be equal to the start of the next one. The height corresponds to the
  // one from start (inclusive) until the next one (exclusive).
  struct ProfileRectangle {
    ProfileRectangle() = default;
    ProfileRectangle(IntegerValue start, IntegerValue height)
        : start(start), height(height) {}

    bool operator<(const ProfileRectangle& other) const {
      return start < other.start;
    }

    /* const */ IntegerValue start = IntegerValue(0);
    /* const */ IntegerValue height = IntegerValue(0);
  };

  enum class LazyPushKind : uint8_t {
    kIncreaseTimeMin,
    kDecreaseTimeMax,
    kDecreaseDeltaMax,
  };

  struct LazyPushInfo {
    IntegerValue time_point;
    // Safe lower bound on (actual_height - required_height) at push time.
    IntegerValue slack;
    int event;
    int decision_level = 0;
    int bool_trail_index = 0;
    int cache_lit_start = -1;
    int cache_lit_size = 0;
    int cache_int_start = 0;
    int cache_int_size = 0;
    LazyPushKind kind;
  };

  // Builds the profile and checks for conflicts.
  bool BuildProfile();

  // Explains why the profile lower bound at time `t` (ignoring
  // `event_to_ignore`) reaches at least the height required at push time,
  // using only bounds and literals true before `source_index` and spending up
  // to `slack` to drop or relax unnecessary reason terms.
  void FillReasonForProfileAtGivenTime(
      IntegerValue t, int event_to_ignore, IntegerValue slack,
      GlobalTrailIndex source_index, std::vector<Literal>* literal_reason,
      std::vector<IntegerLiteral>* integer_reason);

  // Enqueues `i_lit` with a lazy reason backed by `lazy_push_infos_`.
  bool EnqueueLazy(IntegerLiteral i_lit, LazyPushInfo info);

  // Tries to tighten the min/max time or presence of the given event depending
  // on the sign of the delta associated with this event.
  bool TryToIncreaseMin(int event);
  bool TryToDecreaseMax(int event);

  // Tries to tighten the upper bound of a present event's variable demand using
  // the suffix maximum profile at or after ub(time).
  bool TryToDecreaseDeltaMax(int event);

  // Input.
  std::vector<Literal> enforcement_literals_;
  std::vector<AffineExpression> times_;
  std::vector<AffineExpression> deltas_;
  std::vector<Literal> presences_;
  IntegerValue capacity_;

  // Model class.
  const Trail& trail_;
  const VariablesAssignment& assignment_;
  IntegerTrail& integer_trail_;
  RevIntRepository* rev_int_repository_;
  SharedStatistics* shared_stats_;
  EnforcementHelper& enforcement_helper_;
  EnforcementId enforcement_id_;

  // Reversible storage for lazy push descriptors and append-only per-restart
  // cache of computed explanations (cleared whenever num_lazy_pushes_ == 0).
  int num_lazy_pushes_ = 0;
  std::vector<LazyPushInfo> lazy_push_infos_;
  std::vector<Literal> cached_reason_lits_;
  std::vector<IntegerLiteral> cached_reason_ints_;

  // Temporary data.
  struct EventTimePoint {
    IntegerValue time;
    IntegerValue delta;
    int event;
    bool operator<(const EventTimePoint& other) const {
      return time < other.time;
    }
  };
  std::vector<Literal> literal_reason_;
  std::vector<IntegerLiteral> integer_reason_;
  std::vector<EventTimePoint> sorted_events_;
  std::vector<int> event_to_profile_index_;
  FixedCapacityVector<ProfileRectangle> profile_;
  // suffix_max_index_[k] is the index r >= k (with r < profile_.size() - 1)
  // maximizing profile_[r].height (breaking ties toward larger r).
  FixedCapacityVector<int> suffix_max_index_;
  IntegerValue max_profile_height_ = IntegerValue(0);

  // Counters.
  int64_t num_calls_ = 0;
  int64_t num_explanations_ = 0;
  int64_t num_cached_explanations_ = 0;
  int64_t num_conflicts_ = 0;
  int64_t num_time_increases_ = 0;
  int64_t num_time_decreases_ = 0;
  int64_t num_delta_decreases_ = 0;
  int64_t num_presence_pushes_ = 0;
};

// A strongly quadratic version of Time Tabling filtering. This propagator
// is similar to the CumulativeTimeTable propagator of the constraint solver.
//
// TODO(user): Use SchedulingDemandHelper. In particular, if we know the task
// is from a set of fixed alternatives, we might be able to push it more.
class TimeTablingPerTask : public PropagatorInterface {
 public:
  TimeTablingPerTask(AffineExpression capacity,
                     SchedulingConstraintHelper* helper,
                     SchedulingDemandHelper* demands, Model* model);

  // This type is neither copyable nor movable.
  TimeTablingPerTask(const TimeTablingPerTask&) = delete;
  TimeTablingPerTask& operator=(const TimeTablingPerTask&) = delete;

  bool Propagate() final;

  void RegisterWith(GenericLiteralWatcher* watcher);

 private:
  // The rectangles will be ordered by start, and the end of each rectangle
  // will be equal to the start of the next one. The height corresponds to the
  // one from start (inclusive) until the next one (exclusive).
  struct ProfileRectangle {
    /* const */ IntegerValue start;
    /* const */ IntegerValue height;

    ProfileRectangle(IntegerValue start, IntegerValue height)
        : start(start), height(height) {}

    bool operator<(const ProfileRectangle& other) const {
      return start < other.start;
    }
  };

  // Builds the profile and increases the lower bound of the capacity
  // variable accordingly.
  bool BuildProfile();

  // Reverses the profile. This is needed to reuse a given profile to update
  // both the start and end times.
  void ReverseProfile();

  // Tries to increase the minimum start time of each task according to the
  // current profile. This function can be called after ReverseProfile() and
  // ReverseVariables to update the maximum end time of each task.
  bool SweepAllTasks();

  // Tries to increase the minimum start time of task_id. This assumes tasks are
  // processed by increasing start_min so that the starting profile_index only
  // increases.
  bool SweepTask(int task_id, IntegerValue initial_start_min,
                 IntegerValue conflict_height, int* profile_index);

  // Updates the starting time of task_id to right and explains it. The reason
  // is all the mandatory parts contained in [left, right).
  bool UpdateStartingTime(int task_id, IntegerValue left, IntegerValue right);

  // Increases the minimum capacity to new_min and explains it. The reason is
  // all the mandatory parts that overlap time.
  bool IncreaseCapacity(IntegerValue time, IntegerValue new_min);

  // Explains the state of the profile in the time interval [left, right) that
  // allows pushing task_id. The reason is all the mandatory parts that overlap
  // the interval. The current reason is not cleared when this method is called.
  void AddProfileReason(int task_id, IntegerValue left, IntegerValue right,
                        IntegerValue capacity_threshold);

  IntegerValue CapacityMin() const {
    return integer_trail_->LowerBound(capacity_);
  }

  IntegerValue CapacityMax() const {
    return integer_trail_->UpperBound(capacity_);
  }

  // Returns true if the task is present and has a mandatory part.
  // This is only valid after BuildProfile() has been called.
  bool IsInProfile(int t) const { return in_profile_[t]; }

  // Number of tasks.
  const int num_tasks_;

  // Capacity of the resource.
  const AffineExpression capacity_;

  SchedulingConstraintHelper* helper_;
  SchedulingDemandHelper* demands_;
  IntegerTrail* integer_trail_;
  TimeLimit* time_limit_;

  // Optimistic profile of the resource consumption over time.
  std::vector<ProfileRectangle> profile_;
  IntegerValue profile_max_height_;

  // Reversible set (with random access) of tasks to consider for building the
  // profile. The set contains the tasks in the [0, num_profile_tasks_) prefix
  // of profile_tasks_.
  std::vector<int> profile_tasks_;
  int num_profile_tasks_;
  std::vector<bool> in_profile_;

  // Only tasks with a mandatory part will have their demand cached.
  // Others will have zero here.
  std::vector<IntegerValue> cached_demands_min_;

  // Statically computed.
  // This allows simplifying the profile for common usage.
  bool has_demand_equal_to_capacity_ = false;
  IntegerValue initial_max_demand_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_TIMETABLE_H_
