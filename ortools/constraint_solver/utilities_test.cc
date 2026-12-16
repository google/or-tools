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

#include "ortools/constraint_solver/utilities.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <utility>

#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/util/bitset.h"

namespace operations_research {
namespace {

TEST(UtilitiesTest, BitCountRange64) {
  absl::BitGen randomizer;
  constexpr int kTests = 1000;
  constexpr int kNumBuckets = 10;
  constexpr int kNumBits = kNumBuckets * 64;
  std::array<uint64_t, kNumBuckets> bits;
  for (int i = 0; i < kTests; ++i) {
    bits.fill(0);
    const int num_to_set = absl::LogUniform(randomizer, 0, kNumBits);
    for (int j = 0; j < num_to_set; ++j) {
      SetBit64(bits.data(), absl::Uniform(randomizer, 0, kNumBits));
    }
    int s = absl::Uniform(randomizer, 0, kNumBits);
    int e = (i % 2 == 0)
                ? absl::Uniform(randomizer, 0, kNumBits)
                : std::min(kNumBits - 1, s + absl::Uniform(randomizer, 0, 64));
    if (s > e) {
      std::swap(s, e);
    }
    int count = 0;
    for (int bit = s; bit <= e; ++bit) {
      count += IsBitSet64(bits.data(), bit);
    }
    EXPECT_EQ(count, BitCountRange64(bits.data(), s, e));
  }
}

TEST(UtilitiesTest, FindFirstBit64) {
  absl::BitGen randomizer;
  constexpr int kTests = 1000;
  constexpr int kNumBuckets = 10;
  constexpr int kNumBits = kNumBuckets * 64;
  std::array<uint64_t, kNumBuckets> bits;
  for (int i = 0; i < kTests; ++i) {
    bits.fill(0);
    const int num_to_set = absl::LogUniform(randomizer, 0, kNumBits);
    for (int j = 0; j < num_to_set; ++j) {
      SetBit64(bits.data(), absl::Uniform(randomizer, 0, kNumBits));
    }
    int start = absl::Uniform(randomizer, 0, kNumBits);
    int end = (i % 2 == 0) ? absl::Uniform(randomizer, 0, kNumBits)
                           : std::min(kNumBits - 1,
                                      start + absl::Uniform(randomizer, 0, 64));
    if (start > end) {
      std::swap(start, end);
    }
    int bitup = -1;
    int bitdown = -1;
    for (int bit = start; bit <= end; ++bit) {
      if (IsBitSet64(bits.data(), bit)) {
        bitdown = bit;
        if (bitup == -1) {
          bitup = bit;
        }
      }
    }
    EXPECT_EQ(bitup, LeastSignificantBitPosition64(bits.data(), start, end));
    if (IsBitSet64(bits.data(), end)) {
      EXPECT_EQ(bitup,
                UnsafeLeastSignificantBitPosition64(bits.data(), start, end));
    }
    if (IsBitSet64(bits.data(), start)) {
      EXPECT_EQ(bitdown,
                UnsafeMostSignificantBitPosition64(bits.data(), start, end));
    }
    if (bitup == -1) {
      SetBit64(bits.data(), end);
      EXPECT_EQ(end,
                UnsafeLeastSignificantBitPosition64(bits.data(), start, end));
      ClearBit64(bits.data(), end);

      SetBit64(bits.data(), start);
      EXPECT_EQ(start,
                UnsafeMostSignificantBitPosition64(bits.data(), start, end));
      ClearBit64(bits.data(), start);
    }
  }
}

}  // namespace
}  // namespace operations_research
