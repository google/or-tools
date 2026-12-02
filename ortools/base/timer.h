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

#ifndef ORTOOLS_BASE_TIMER_H_
#define ORTOOLS_BASE_TIMER_H_

#include <cstdint>

#include "absl/log/check.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"

class WallTimer {
 public:
  WallTimer() { Reset(); }
  void Reset() {
    running_ = false;
    sum_ = 0;
  }
  void Start() {
    DCHECK(!running_);
    running_ = true;
    start_ = absl::GetCurrentTimeNanos();
  }
  void Restart() {
    Reset();
    Start();
  }
  void Stop() {
    if (running_) {
      sum_ += absl::GetCurrentTimeNanos() - start_;
      running_ = false;
    }
  }
  double Get() const { return GetNanos() * 1e-9; }
  int64_t GetInMs() const { return GetNanos() / 1000000; }
  int64_t GetInUsec() const { return GetNanos() / 1000; }
  absl::Duration GetDuration() const { return absl::Nanoseconds(GetNanos()); }
  bool IsRunning() const { return running_; }

 protected:
  int64_t GetNanos() const {
    return running_ ? absl::GetCurrentTimeNanos() - start_ + sum_ : sum_;
  }

 private:
  bool running_;
  int64_t start_;
  int64_t sum_;
};

// Measures user-mode CPU time spent by the current process across all threads.
class UserTimer {
 public:
  UserTimer() { Reset(); }
  // Stops the timer and resets the accumulated time to zero.
  void Reset() {
    running_ = false;
    sum_ = absl::ZeroDuration();
  }
  // Starts the timer. Must not be called if the timer is already running.
  void Start() {
    DCHECK(!running_);
    running_ = true;
    start_ = GetProcessUserTime();
  }
  // Resets the accumulated time to zero and starts the timer.
  void Restart() {
    Reset();
    Start();
  }
  // Stops the timer and accumulates the elapsed user CPU time since Start().
  void Stop() {
    if (running_) {
      sum_ += GetProcessUserTime() - start_;
      running_ = false;
    }
  }
  // Returns the accumulated user CPU time as an absl::Duration, including the
  // current running interval if IsRunning() is true.
  absl::Duration GetDuration() const {
    return running_ ? GetProcessUserTime() - start_ + sum_ : sum_;
  }
  bool IsRunning() const { return running_; }

 private:
  static absl::Duration GetProcessUserTime();

  bool running_;
  absl::Duration start_;
  absl::Duration sum_;
};

// A WallTimer clone meant to support SetClock(), for unit testing. But for now
// we just use WallTimer directly.
typedef WallTimer ClockTimer;

class ScopedWallTime {
 public:
  // We do not own the pointer. The pointer must be valid for the duration
  // of the existence of the ScopedWallTime instance. Not thread safe for
  // aggregate_time.
  explicit ScopedWallTime(double* aggregate_time);
  ~ScopedWallTime();

 private:
  double* aggregate_time_;

  // When the instance was created.
  WallTimer timer_;
};
#endif  // ORTOOLS_BASE_TIMER_H_
