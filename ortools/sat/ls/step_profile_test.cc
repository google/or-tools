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
#include <vector>

#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(StepProfileTest, DenseAndSparseParityUnderRandomOperations) {
  absl::BitGen rng;
  const int64_t capacity = 10;
  const int64_t horizon = 200;

  StepProfile dense;
  StepProfile sparse;
  dense.Reset(capacity, horizon, /*min_time=*/0);
  // Force sparse mode via huge horizon hint.
  sparse.Reset(capacity, StepProfile::kDenseMaxHorizon + 1000, /*min_time=*/0);
  ASSERT_TRUE(dense.is_dense());
  ASSERT_FALSE(sparse.is_dense());

  struct Pulse {
    int64_t s;
    int64_t d;
    int64_t dem;
  };
  std::vector<Pulse> active;

  for (int step = 0; step < 300; ++step) {
    if (!active.empty() && absl::Uniform<int>(rng, 0, 3) == 0) {
      const int idx = absl::Uniform<int>(rng, 0, active.size());
      const Pulse p = active[idx];
      dense.RemoveTask(p.s, p.d, p.dem);
      sparse.RemoveTask(p.s, p.d, p.dem);
      active.erase(active.begin() + idx);
    } else {
      const int64_t s = absl::Uniform<int64_t>(rng, 0, 150);
      const int64_t d = absl::Uniform<int64_t>(rng, 1, 25);
      const int64_t dem = absl::Uniform<int64_t>(rng, 1, 6);
      if (dense.CanFit(s, d, dem)) {
        ASSERT_TRUE(sparse.CanFit(s, d, dem));
        dense.AddTask(s, d, dem);
        sparse.AddTask(s, d, dem);
        active.push_back({s, d, dem});
      } else {
        ASSERT_FALSE(sparse.CanFit(s, d, dem));
      }
    }

    EXPECT_EQ(dense.PeakUsage(), sparse.PeakUsage());

    const int64_t q_est = absl::Uniform<int64_t>(rng, 0, 100);
    const int64_t q_lst = q_est + absl::Uniform<int64_t>(rng, 0, 100);
    const int64_t q_dur = absl::Uniform<int64_t>(rng, 1, 30);
    const int64_t q_dem = absl::Uniform<int64_t>(rng, 1, 11);

    const int64_t d_early =
        dense.FindEarliestFeasibleStart(q_est, q_lst, q_dur, q_dem);
    const int64_t s_early =
        sparse.FindEarliestFeasibleStart(q_est, q_lst, q_dur, q_dem);
    EXPECT_EQ(d_early, s_early);
    if (d_early != kint64max) {
      EXPECT_TRUE(dense.CanFit(d_early, q_dur, q_dem));
      if (d_early > q_est) {
        EXPECT_FALSE(dense.CanFit(d_early - 1, q_dur, q_dem));
      }
    }

    const int64_t d_late =
        dense.FindLatestFeasibleStart(q_est, q_lst, q_dur, q_dem);
    const int64_t s_late =
        sparse.FindLatestFeasibleStart(q_est, q_lst, q_dur, q_dem);
    EXPECT_EQ(d_late, s_late);
    if (d_late != kint64min) {
      EXPECT_TRUE(dense.CanFit(d_late, q_dur, q_dem));
      if (d_late < q_lst) {
        EXPECT_FALSE(dense.CanFit(d_late + 1, q_dur, q_dem));
      }
    }
  }
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
