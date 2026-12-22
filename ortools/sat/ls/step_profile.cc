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

#include "ortools/sat/ls/step_profile.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/log/check.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {

void StepProfile::Reset(int64_t capacity, int64_t horizon_hint,
                        int64_t min_time) {
  capacity_ = capacity;
  min_time_ = min_time;
  sparse_events_.clear();
  const int64_t span = horizon_hint - min_time;
  if (span >= 0 && span <= kDenseMaxHorizon) {
    is_dense_ = true;
    dense_usage_.assign(static_cast<size_t>(span + 1), 0);
  } else {
    is_dense_ = false;
    dense_usage_.clear();
  }
}

void StepProfile::SwitchToSparse() {
  if (!is_dense_) return;
  sparse_events_.clear();
  int64_t prev = 0;
  for (size_t i = 0; i < dense_usage_.size(); ++i) {
    if (dense_usage_[i] != prev) {
      sparse_events_.push_back(
          {min_time_ + static_cast<int64_t>(i), dense_usage_[i] - prev});
      prev = dense_usage_[i];
    }
  }
  if (prev != 0) {
    sparse_events_.push_back(
        {min_time_ + static_cast<int64_t>(dense_usage_.size()), -prev});
  }
  dense_usage_.clear();
  is_dense_ = false;
}

void StepProfile::AddSparseDelta(int64_t t, int64_t delta) {
  if (delta == 0) return;
  auto it = absl::c_lower_bound(sparse_events_, t,
                                [](const std::pair<int64_t, int64_t>& ev,
                                   int64_t time) { return ev.first < time; });
  if (it != sparse_events_.end() && it->first == t) {
    it->second += delta;
    if (it->second == 0) sparse_events_.erase(it);
  } else {
    sparse_events_.insert(it, {t, delta});
  }
}

void StepProfile::AddTask(int64_t start, int64_t duration, int64_t demand) {
  if (duration <= 0 || demand == 0) return;
  const int64_t end = start + duration;
  if (is_dense_) {
    if (start < min_time_ || end - min_time_ > kDenseMaxHorizon) {
      SwitchToSparse();
    } else {
      const size_t need = static_cast<size_t>(end - min_time_);
      if (need > dense_usage_.size()) {
        dense_usage_.resize(need, 0);
      }
      const size_t lo = static_cast<size_t>(start - min_time_);
      for (size_t t = lo; t < need; ++t) {
        dense_usage_[t] += demand;
      }
      return;
    }
  }
  AddSparseDelta(start, demand);
  AddSparseDelta(end, -demand);
}

void StepProfile::RemoveTask(int64_t start, int64_t duration, int64_t demand) {
  AddTask(start, duration, -demand);
}

bool StepProfile::CanFit(int64_t start, int64_t duration,
                         int64_t demand) const {
  if (duration <= 0 || demand <= 0) return true;
  if (demand > capacity_) return false;
  return MaxUsageInRange(start, duration) + demand <= capacity_;
}

int64_t StepProfile::MaxUsageInRange(int64_t start, int64_t duration) const {
  if (duration <= 0) return 0;
  const int64_t end = start + duration;
  if (is_dense_) {
    if (end <= min_time_) return 0;
    const size_t lo =
        start <= min_time_ ? 0 : static_cast<size_t>(start - min_time_);
    const size_t hi =
        std::min(dense_usage_.size(), static_cast<size_t>(end - min_time_));
    int64_t peak = 0;
    for (size_t t = lo; t < hi; ++t) {
      if (dense_usage_[t] > peak) peak = dense_usage_[t];
    }
    return peak;
  }

  int64_t cur = 0;
  int64_t peak = 0;
  size_t i = 0;
  const size_t n = sparse_events_.size();
  while (i < n && sparse_events_[i].first <= start) {
    cur += sparse_events_[i].second;
    ++i;
  }
  peak = cur;
  while (i < n && sparse_events_[i].first < end) {
    cur += sparse_events_[i].second;
    if (cur > peak) peak = cur;
    ++i;
  }
  return peak;
}

int64_t StepProfile::FindEarliestFeasibleStart(int64_t earliest, int64_t latest,
                                               int64_t duration,
                                               int64_t demand) const {
  if (earliest > latest) return kint64max;
  if (duration <= 0 || demand <= 0) return earliest;
  if (demand > capacity_) return kint64max;
  const int64_t limit = capacity_ - demand;

  if (is_dense_) {
    int64_t s = earliest;
    const int64_t dense_end =
        min_time_ + static_cast<int64_t>(dense_usage_.size());
    while (s <= latest) {
      const int64_t end = s + duration;
      if (end <= min_time_ || s >= dense_end) return s;
      const int64_t lo = std::max(s, min_time_);
      const int64_t hi = std::min(end, dense_end);
      // Scan backward from the end of the window so a single conflict jumps `s`
      // past the rightmost conflicting slot in O(1).
      int64_t bad = -1;
      for (int64_t t = hi - 1; t >= lo; --t) {
        if (dense_usage_[static_cast<size_t>(t - min_time_)] > limit) {
          bad = t;
          break;
        }
      }
      if (bad < 0) return s;
      s = bad + 1;
    }
    return kint64max;
  }

  // Sparse sweep: track the current feasible contiguous window `[cand, ...]`.
  int64_t cur = 0;
  size_t i = 0;
  const size_t n = sparse_events_.size();
  while (i < n && sparse_events_[i].first <= earliest) {
    cur += sparse_events_[i].second;
    ++i;
  }
  int64_t cand = (cur <= limit) ? earliest : kint64max;
  while (i < n) {
    const int64_t t = sparse_events_[i].first;
    if (cand <= latest && cand + duration <= t) return cand;
    if (t > latest + duration) break;
    cur += sparse_events_[i].second;
    ++i;
    if (cur <= limit) {
      if (cand == kint64max) cand = t;
    } else {
      cand = kint64max;
    }
  }
  if (cand <= latest) return cand;
  return kint64max;
}

int64_t StepProfile::FindLatestFeasibleStart(int64_t earliest, int64_t latest,
                                             int64_t duration,
                                             int64_t demand) const {
  if (earliest > latest) return kint64min;
  if (duration <= 0 || demand <= 0) return latest;
  if (demand > capacity_) return kint64min;
  const int64_t limit = capacity_ - demand;

  if (is_dense_) {
    int64_t s = latest;
    const int64_t dense_end =
        min_time_ + static_cast<int64_t>(dense_usage_.size());
    while (s >= earliest) {
      const int64_t end = s + duration;
      if (end <= min_time_ || s >= dense_end) return s;
      const int64_t lo = std::max(s, min_time_);
      const int64_t hi = std::min(end, dense_end);
      // Scan forward from the start of the window so a conflict jumps `s`
      // before the leftmost conflicting slot.
      int64_t bad = -1;
      for (int64_t t = lo; t < hi; ++t) {
        if (dense_usage_[static_cast<size_t>(t - min_time_)] > limit) {
          bad = t;
          break;
        }
      }
      if (bad < 0) return s;
      s = bad - duration;
    }
    return kint64min;
  }

  // Sparse reverse sweep: build prefix usage at each event and walk backward.
  const size_t n = sparse_events_.size();
  if (n == 0) return latest;
  std::vector<int64_t> usage_after(n);
  int64_t cur = 0;
  for (size_t i = 0; i < n; ++i) {
    cur += sparse_events_[i].second;
    usage_after[i] = cur;
  }
  // Rightmost feasible end timestamp (initially unbounded after last event).
  int64_t feas_end = latest + duration;
  for (int i = static_cast<int>(n) - 1; i >= 0; --i) {
    const int64_t t = sparse_events_[i].first;
    if (t >= feas_end) continue;
    // Usage on `[t, next_t)` is `usage_after[i]`.
    if (usage_after[i] <= limit) {
      const int64_t s = std::min(latest, feas_end - duration);
      if (s >= earliest && s >= t) return s;
    } else {
      // Conflict on `[t, ...)`: candidate must end at or before `t`.
      feas_end = std::min(feas_end, t);
      if (feas_end - duration < earliest) return kint64min;
    }
  }
  // Usage before `sparse_events_[0].first` is 0 <= limit.
  const int64_t s = std::min(latest, feas_end - duration);
  return (s >= earliest) ? s : kint64min;
}

int64_t StepProfile::PeakUsage() const {
  if (is_dense_) {
    int64_t peak = 0;
    for (const int64_t u : dense_usage_) {
      if (u > peak) peak = u;
    }
    return peak;
  }
  int64_t cur = 0;
  int64_t peak = 0;
  for (const auto& [t, delta] : sparse_events_) {
    cur += delta;
    if (cur > peak) peak = cur;
  }
  return peak;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
