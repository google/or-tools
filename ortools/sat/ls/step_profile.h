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

#ifndef ORTOOLS_SAT_LS_STEP_PROFILE_H_
#define ORTOOLS_SAT_LS_STEP_PROFILE_H_

#include <cstdint>
#include <utility>
#include <vector>

namespace operations_research {
namespace sat {
namespace ls {

// Hybrid dense / sparse step-function resource usage profile for cumulative
// scheduling constraints.
//
// Automatically uses a flat dense array when `horizon_hint <= kDenseMaxHorizon`
// (O(1) peak lookup and tight cache-friendly scanning) and falls back to a
// sorted sparse delta event vector for large horizons (supporting horizons up
// to 10^15 with O(number of active tasks) memory).
class StepProfile {
 public:
  // Dense cutoff chosen so one profile fits comfortably in L2 cache (~1 MiB).
  static constexpr int64_t kDenseMaxHorizon = 131072;

  StepProfile() = default;

  // Resets the profile to zero usage with the given `capacity` and
  // `horizon_hint`. `min_time` shifts the dense origin for non-zero horizons.
  void Reset(int64_t capacity, int64_t horizon_hint, int64_t min_time = 0);

  // Updates the resource capacity without clearing current usage.
  void SetCapacity(int64_t capacity) { capacity_ = capacity; }
  int64_t capacity() const { return capacity_; }
  bool is_dense() const { return is_dense_; }

  // Adds or removes a rectangular demand pulse `[start, start + duration)` of
  // height `demand`. No-ops if `duration <= 0 || demand <= 0`.
  void AddTask(int64_t start, int64_t duration, int64_t demand);
  void RemoveTask(int64_t start, int64_t duration, int64_t demand);

  // Returns true iff adding `demand` on `[start, start + duration)` keeps
  // usage <= `capacity_` everywhere in that interval.
  bool CanFit(int64_t start, int64_t duration, int64_t demand) const;

  // Returns the smallest `s` in `[earliest, latest]` such that
  // `CanFit(s, duration, demand)` is true, or `kint64max` if none exists.
  int64_t FindEarliestFeasibleStart(int64_t earliest, int64_t latest,
                                    int64_t duration, int64_t demand) const;

  // Returns the largest `s` in `[earliest, latest]` such that
  // `CanFit(s, duration, demand)` is true, or `kint64min` if none exists.
  // Used by Double Justification (FBI) and optimal idle-time right-shifting.
  int64_t FindLatestFeasibleStart(int64_t earliest, int64_t latest,
                                  int64_t duration, int64_t demand) const;

  // Returns the peak usage across the entire timeline.
  int64_t PeakUsage() const;

  // Returns the maximum usage strictly inside `[start, start + duration)`.
  int64_t MaxUsageInRange(int64_t start, int64_t duration) const;

 private:
  void SwitchToSparse();
  void AddSparseDelta(int64_t t, int64_t delta);

  int64_t capacity_ = 0;
  int64_t min_time_ = 0;
  bool is_dense_ = true;
  std::vector<int64_t> dense_usage_;
  // Sorted by timestamp `t`, containing only non-zero net deltas.
  std::vector<std::pair<int64_t, int64_t>> sparse_events_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_STEP_PROFILE_H_
