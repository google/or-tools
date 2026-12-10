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

#include "ortools/base/timer.h"

#if (defined(__unix__) || defined(__unix) || defined(__APPLE__) || \
     defined(__MACH__)) &&                                         \
    !defined(__EMSCRIPTEN__) && !defined(__Fuchsia__)
#define ORTOOLS_USE_GETRUSAGE 1
#endif

#if defined(_WIN32)
#include <windows.h>

#include <cstdint>
#elif defined(ORTOOLS_USE_GETRUSAGE)
#include <sys/resource.h>
#include <sys/time.h>
#else
#include <ctime>
#endif

#include "absl/log/check.h"
#include "absl/time/time.h"

absl::Duration UserTimer::GetProcessUserTime() {
#if defined(_WIN32)
  // GetProcessTimes() works on all Windows architectures (x86, x64, ARM64)
  // and returns process-wide user CPU time in 100-nanosecond intervals.
  FILETIME creation_time;
  FILETIME exit_time;
  FILETIME kernel_time;
  FILETIME user_time;
  if (!GetProcessTimes(GetCurrentProcess(), &creation_time, &exit_time,
                       &kernel_time, &user_time)) {
    return absl::ZeroDuration();
  }
  const uint64_t ticks =
      (static_cast<uint64_t>(user_time.dwHighDateTime) << 32) |
      static_cast<uint64_t>(user_time.dwLowDateTime);
  return absl::Microseconds(static_cast<int64_t>(ticks / 10)) +
         absl::Nanoseconds(static_cast<int64_t>((ticks % 10) * 100));
#elif defined(ORTOOLS_USE_GETRUSAGE)
  // POSIX getrusage(RUSAGE_SELF) works on Linux, macOS, iOS, Android, and BSDs
  // across both x64 and ARM architectures.
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return absl::ZeroDuration();
  }
  return absl::DurationFromTimeval(usage.ru_utime);
#else
  // Portable C++ fallback (e.g., Emscripten/WASM, Fuchsia).
  const std::clock_t cpu_time = std::clock();
  if (cpu_time == static_cast<std::clock_t>(-1)) {
    return absl::ZeroDuration();
  }
  return absl::Seconds(static_cast<double>(cpu_time) / CLOCKS_PER_SEC);
#endif
}

ScopedWallTime::ScopedWallTime(double* aggregate_time)
    : aggregate_time_(aggregate_time), timer_() {
  DCHECK(aggregate_time != nullptr);
  timer_.Start();
}

ScopedWallTime::~ScopedWallTime() {
  timer_.Stop();
  *aggregate_time_ += timer_.Get();
}
