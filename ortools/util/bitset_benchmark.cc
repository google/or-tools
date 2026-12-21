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

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/random.h"
#include "benchmark/benchmark.h"
#include "ortools/util/bitset.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace {

////////////////////////////////////////////////////////////////////////////////
// Least / Most Significant Bit Position
////////////////////////////////////////////////////////////////////////////////

namespace bitset_index {

// An enum to select between LSBIndex and MSBIndex.
enum class Function { kLSB, kMSB };

// A type to describe a complete implementation.
template <Function function, typename T, internal::BitScanAlgorithm algo>
struct TestCase {
  using UIntT = T;
  static constexpr Function kFunction = function;
  static constexpr internal::BitScanAlgorithm kAlgo = algo;
  static int Compute(UIntT value) {
    if constexpr (function == Function::kLSB) {
      return internal::LeastSignificantBitPosition<algo>(value);
    } else {
      return internal::MostSignificantBitPosition<algo>(value);
    }
  }
};

// Shorthand for all available types.
using LSB_32_Basic =
    TestCase<Function::kLSB, uint32_t, internal::BitScanAlgorithm::kBasic>;
using LSB_32_DeBruijn =
    TestCase<Function::kLSB, uint32_t, internal::BitScanAlgorithm::kDeBruijn>;
using LSB_32_Std =
    TestCase<Function::kLSB, uint32_t, internal::BitScanAlgorithm::kStd>;
using LSB_64_Basic =
    TestCase<Function::kLSB, uint64_t, internal::BitScanAlgorithm::kBasic>;
using LSB_64_DeBruijn =
    TestCase<Function::kLSB, uint64_t, internal::BitScanAlgorithm::kDeBruijn>;
using LSB_64_Std =
    TestCase<Function::kLSB, uint64_t, internal::BitScanAlgorithm::kStd>;
using MSB_32_Basic =
    TestCase<Function::kMSB, uint32_t, internal::BitScanAlgorithm::kBasic>;
using MSB_32_Std =
    TestCase<Function::kMSB, uint32_t, internal::BitScanAlgorithm::kStd>;
using MSB_64_Basic =
    TestCase<Function::kMSB, uint64_t, internal::BitScanAlgorithm::kBasic>;
using MSB_64_Std =
    TestCase<Function::kMSB, uint64_t, internal::BitScanAlgorithm::kStd>;

enum class LoopVectorize { kYes, kNo };

template <LoopVectorize loop_vectorize, typename TestCase>
void BM_BitIndex(benchmark::State& state) {
  using UIntT = typename TestCase::UIntT;
  std::array<UIntT, 2048> data;
  // Seeding an absl::BitGen for process stability.
  const std::seed_seq seed_seq{1, 2, 3};
  absl::BitGen gen(seed_seq);
  std::generate(data.begin(), data.end(),
                [&]() { return absl::Uniform<UIntT>(gen); });
  for (auto _ : state) {
    if constexpr (loop_vectorize == LoopVectorize::kYes) {
      for (UIntT value : data) {
        int result = TestCase::Compute(value);
        benchmark::DoNotOptimize(result);
      }
    } else {
      int dependency = 0;  // prevent loop vectorization.
      for (UIntT value : data) {
        dependency = TestCase::Compute(value + dependency);
      }
      benchmark::DoNotOptimize(dependency);
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(state.iterations()) *
                          data.size());
}

BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_32_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_32_DeBruijn>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_32_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_64_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_64_DeBruijn>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, LSB_64_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, MSB_32_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, MSB_32_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, MSB_64_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kNo, MSB_64_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_32_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_32_DeBruijn>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_32_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_64_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_64_DeBruijn>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, LSB_64_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, MSB_32_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, MSB_32_Std>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, MSB_64_Basic>);
BENCHMARK(BM_BitIndex<LoopVectorize::kYes, MSB_64_Std>);

}  // namespace bitset_index

DEFINE_STRONG_INT64_TYPE(TestIndex);

void BM_BitQueue64DenseSet(benchmark::State& state) {
  int size = state.range(0);
  BitQueue64 queue(size);
  for (auto _ : state) {
    for (int s = 0; s < size; ++s) queue.Set(s);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * size /
                          8);
}

void BM_BitQueue64DenseSetAndDeque(benchmark::State& state) {
  int size = state.range(0);
  BitQueue64 queue(size);
  for (auto _ : state) {
    for (int s = 0; s < size; ++s) queue.Set(s);
    while (queue.Top() != -1) queue.ClearTop();
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * size /
                          8);
}

void BM_BitQueue64SparseSetAndDeque(benchmark::State& state) {
  int size = state.range(0);
  BitQueue64 queue(size * 10);

  const int kRandomSeed = 1;
  std::mt19937 randomizer(kRandomSeed);
  std::vector<int> positions;
  for (int s = 0; s < size; ++s) {
    positions.push_back(absl::Uniform<int32_t>(randomizer, 0, size * 10));
  }

  for (auto _ : state) {
    for (const int s : positions) queue.Set(s);
    while (queue.Top() != -1) queue.ClearTop();
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * size /
                          8);
}

void BM_VectorBoolAssign(benchmark::State& state) {
  int size = state.range(0);
  std::vector<bool> v(size);
  for (auto _ : state) {
    v.assign(size, false);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) *
                          v.size() / 8);
}

void BM_Bitset64Assign(benchmark::State& state) {
  int size = state.range(0);
  TestIndex kSize(size);
  Bitset64<TestIndex> bitset(kSize);
  for (auto _ : state) {
    bitset.ClearAndResize(kSize);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * size /
                          8);
}

// Test the speed of modifying a vector<bool>.
void BM_VectorBoolChange(benchmark::State& state) {
  const int kBenchmarkSetSize = 1000 * 1000;
  std::vector<bool> v(kBenchmarkSetSize, false);
  for (auto _ : state) {
    for (int index = 0; index < kBenchmarkSetSize; ++index) {
      v[index] = true;
    }
    for (int index = 0; index < kBenchmarkSetSize; ++index) {
      v[index] = false;
    }
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * 2 *
                          kBenchmarkSetSize / 8);
}

// Test the speed of modifying a Bitset64.
void BM_Bitset64Change(benchmark::State& state) {
  const int kBenchmarkSetSize = 1000 * 1000;
  TestIndex kSize(kBenchmarkSetSize);
  Bitset64<TestIndex> bitset(kSize);
  for (auto _ : state) {
    for (TestIndex index(0); index < kBenchmarkSetSize; ++index) {
      bitset.Set(index);
    }
    for (TestIndex index(0); index < kBenchmarkSetSize; ++index) {
      bitset.Clear(index);
    }
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * 2 *
                          kBenchmarkSetSize / 8);
}

// Test the speed of modifying a SparseBitset.
void BM_SparseBitsetChange(benchmark::State& state) {
  const int kBenchmarkSetSize = 1000 * 1000;
  SparseBitset<> bitset(kBenchmarkSetSize);
  for (auto _ : state) {
    for (int index = 0; index < kBenchmarkSetSize; ++index) {
      bitset.Set(index);
    }
    for (int index = 0; index < kBenchmarkSetSize; ++index) {
      bitset.Clear(index);
    }
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) * 2 *
                          kBenchmarkSetSize / 8);
}

static std::vector<bool> GetBenchmarkIterationData(float density_in_percent) {
  const int kBenchmarkSetSize = 1000 * 1000;
  const int kBenchmarkRandomSeed = 1;
  std::vector<bool> data(kBenchmarkSetSize, false);
  std::mt19937 randomizer(kBenchmarkRandomSeed);
  const float kDensity = static_cast<float>(density_in_percent) / 100.0;
  for (int index = 0; index < kBenchmarkSetSize; ++index) {
    if (absl::Uniform<float>(absl::IntervalOpen, randomizer, 0, 1) < kDensity) {
      data[index] = true;
    }
  }
  return data;
}

// Test the speed of iterating over a vector<bool> with a given density of
// true.
void BM_VectorBoolIteration(benchmark::State& state) {
  int density_in_percent = state.range(0);
  std::vector<bool> v = GetBenchmarkIterationData(density_in_percent);

  int64_t sum_indices(0.0);
  for (auto _ : state) {
    for (int index = 0; index < v.size(); ++index) {
      if (v[index]) {
        sum_indices += index;
      }
    }
  }
  CHECK_GE(sum_indices, 0.0);
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) *
                          v.size() / 8);
}

// Test the speed of iterating over a Bitset64 with a given density of true.
void BM_Bitset64Iteration(benchmark::State& state) {
  int density_in_percent = state.range(0);
  std::vector<bool> v = GetBenchmarkIterationData(density_in_percent);
  TestIndex kBenchmarkSetSize(v.size());
  Bitset64<TestIndex> bitset(kBenchmarkSetSize);
  for (TestIndex index(0); index < kBenchmarkSetSize; ++index) {
    if (v[index.value()]) {
      bitset.Set(index);
    }
  }

  int64_t sum_indices(0.0);
  for (auto _ : state) {
    for (const TestIndex index : bitset) {
      sum_indices += index.value();
    }
  }
  CHECK_GE(sum_indices, 0.0);
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) *
                          v.size() / 8);
}

// Test the speed of clearing a SparseBitset with the sparse algorithm.
// This is useful to determine a good kSparseThreshold in ClearAndResize().
void BM_SparseBitSetClear(benchmark::State& state) {
  int sparsity = state.range(0);
  std::vector<bool> v = GetBenchmarkIterationData(100.0 / sparsity);
  SparseBitset<> bitset(v.size());
  for (int index = 0; index < v.size(); ++index) {
    if (v[index]) bitset.Set(index);
  }

  for (auto _ : state) {
    // Note that we just emulate the sparse clear.
    // TODO(user): because of the cache behavior this is somewhat not a really
    // good benchmark. But then this is the same for the Assign() benchmarks.
    for (int i : bitset.PositionsSetAtLeastOnce()) bitset.Clear(i);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.max_iterations) *
                          v.size() / 8);
}

// Benchmarks SparseBitset::ResetAllToFalse() across empty, sparse, and dense
// regimes (range(0) = bitset size, range(1) = number of bits set before each
// reset).
void BM_SparseBitset_ResetAllToFalse(benchmark::State& state) {
  const int size = state.range(0);
  const int num_set = state.range(1);
  CHECK_LE(num_set, size);
  if (num_set == 0) {
    SparseBitset<> bitset(size);
    for (auto _ : state) {
      bitset.ResetAllToFalse();
      benchmark::ClobberMemory();
    }
    state.SetItemsProcessed(state.iterations());
    return;
  }
  constexpr int kBatchSize = 256;
  std::vector<int> positions;
  positions.reserve(num_set);
  const int step = std::max(1, size / num_set);
  for (int i = 0; i < num_set; ++i) {
    positions.push_back((i * step) % size);
  }
  auto bitsets = std::make_unique<std::array<SparseBitset<>, kBatchSize>>();
  for (auto& bitset : *bitsets) {
    bitset.ClearAndResize(size);
  }
  while (state.KeepRunningBatch(kBatchSize)) {
    state.PauseTiming();
    for (auto& bitset : *bitsets) {
      for (const int pos : positions) bitset.Set(pos);
    }
    state.ResumeTiming();
    for (auto& bitset : *bitsets) {
      bitset.ResetAllToFalse();
    }
  }
  state.SetItemsProcessed(state.iterations());
}

/* Run with:
blaze run -c opt ortools/util:bitset_benchmark --
--benchmarks=all
*/
BENCHMARK(BM_BitQueue64DenseSet)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK(BM_BitQueue64DenseSetAndDeque)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK(BM_BitQueue64SparseSetAndDeque)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK(BM_SparseBitSetClear)->Arg(100)->Arg(200)->Arg(300)->Arg(400);
BENCHMARK(BM_SparseBitset_ResetAllToFalse)
    ->ArgPair(1000, 0)
    ->ArgPair(1000, 2)
    ->ArgPair(1000, 10)
    ->ArgPair(10000, 0)
    ->ArgPair(10000, 4)
    ->ArgPair(10000, 40)
    ->ArgPair(100000, 0)
    ->ArgPair(100000, 10)
    ->ArgPair(100000, 400);
BENCHMARK(BM_VectorBoolAssign)->Arg(10)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK(BM_Bitset64Assign)->Arg(10)->Arg(100)->Arg(1000)->Arg(10000);
BENCHMARK(BM_VectorBoolChange);
BENCHMARK(BM_Bitset64Change);
BENCHMARK(BM_SparseBitsetChange);
BENCHMARK(BM_VectorBoolIteration)->Arg(0)->Arg(25)->Arg(50)->Arg(75)->Arg(100);
BENCHMARK(BM_Bitset64Iteration)
    ->Arg(0)
    ->Arg(1)
    ->Arg(25)
    ->Arg(50)
    ->Arg(75)
    ->Arg(100);

}  // namespace
}  // namespace operations_research
