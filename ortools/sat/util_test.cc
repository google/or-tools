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

#include "ortools/sat/util.h"

#include <math.h>

#include <algorithm>
#include <bit>
#include <compare>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <memory>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/int128.h"
#include "absl/random/random.h"
#include "absl/strings/str_join.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/mathutil.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/bitset.h"
#include "ortools/util/sorted_interval_list.h"

using ::testing::UnorderedElementsAre;

namespace operations_research {
namespace sat {
namespace {

using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Pair;

TEST(CompactVectorVectorTest, EmptyCornerCases) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const int index = storage.Add(std::vector<int>());
  EXPECT_EQ(storage.size(), 1);
  EXPECT_EQ(storage[index].size(), 0);
}

TEST(CompactVectorVectorTest, IteratorComparisons) {
  CompactVectorVector<int, int> storage;
  storage.Add({1, 2});
  storage.Add({3, 4});
  const CompactVectorVector<int, int>& const_storage = storage;

  auto it0 = storage.begin();
  auto it1 = storage.begin() + 1;
  auto cit0 = const_storage.begin();
  auto cit1 = const_storage.begin() + 1;

  EXPECT_TRUE(it0 == it0);
  EXPECT_TRUE(it0 != it1);
  EXPECT_TRUE(it0 < it1);
  EXPECT_TRUE(it0 <= it0);
  EXPECT_TRUE(it1 > it0);
  EXPECT_TRUE(it1 >= it1);
  EXPECT_EQ(it0 <=> it1, std::strong_ordering::less);

  EXPECT_TRUE(cit0 == cit0);
  EXPECT_TRUE(cit0 != cit1);
  EXPECT_TRUE(cit0 < cit1);
  EXPECT_EQ(cit1 <=> cit0, std::strong_ordering::greater);

  // Mixed iterator / const_iterator comparisons in both orders.
  EXPECT_TRUE(it0 == cit0);
  EXPECT_TRUE(cit0 == it0);
  EXPECT_TRUE(it0 != cit1);
  EXPECT_TRUE(cit1 != it0);
  EXPECT_TRUE(it0 < cit1);
  EXPECT_TRUE(cit0 < it1);
  EXPECT_TRUE(it0 <= cit0);
  EXPECT_TRUE(cit0 <= it0);
  EXPECT_TRUE(it1 > cit0);
  EXPECT_TRUE(cit1 > it0);
  EXPECT_TRUE(it1 >= cit1);
  EXPECT_TRUE(cit1 >= it1);
  EXPECT_EQ(it0 <=> cit1, std::strong_ordering::less);
  EXPECT_EQ(cit1 <=> it0, std::strong_ordering::greater);
  EXPECT_EQ(it0 <=> cit0, std::strong_ordering::equal);
  EXPECT_EQ(cit0 <=> it0, std::strong_ordering::equal);
}

TEST(CompactVectorVectorTest, ResetFromFlatMapping) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const std::vector<int> input = {2, 2, 1, 1, 1, 0, 0, 2, 2};
  storage.ResetFromFlatMapping(input, IdentityMap<int>());

  EXPECT_EQ(storage.size(), 3);
  EXPECT_THAT(storage[0], ElementsAre(5, 6));
  EXPECT_THAT(storage[1], ElementsAre(2, 3, 4));
  EXPECT_THAT(storage[2], ElementsAre(0, 1, 7, 8));
}

TEST(CompactVectorVectorTest, ResetFromFlatMappingWithMinimumNumNodes) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const std::vector<int> input = {2, 2, 1, 1, 1, 0, 0, 2, 2};
  storage.ResetFromFlatMapping(input, IdentityMap<int>(), 5);

  EXPECT_EQ(storage.size(), 5);
  EXPECT_THAT(storage[0], ElementsAre(5, 6));
  EXPECT_THAT(storage[1], ElementsAre(2, 3, 4));
  EXPECT_THAT(storage[2], ElementsAre(0, 1, 7, 8));
  EXPECT_THAT(storage[3], IsEmpty());
  EXPECT_THAT(storage[4], IsEmpty());
}

TEST(CompactVectorVectorTest, MoveOnlyType) {
  CompactVectorVector<int, std::unique_ptr<int>> storage;
  std::vector<std::unique_ptr<int>> first;
  first.push_back(std::make_unique<int>(1));
  first.push_back(std::make_unique<int>(2));

  int index0 = storage.Add(std::move_iterator(first.begin()),
                           std::move_iterator(first.end()));
  EXPECT_EQ(index0, 0);
  EXPECT_EQ(storage.size(), 1);
  ASSERT_EQ(storage[0].size(), 2);
  EXPECT_EQ(*storage[0][0], 1);
  EXPECT_EQ(*storage[0][1], 2);

  storage.AppendToLastVector(std::make_unique<int>(3));
  ASSERT_EQ(storage[0].size(), 3);
  EXPECT_EQ(*storage[0][2], 3);

  std::vector<std::unique_ptr<int>> second;
  second.push_back(std::make_unique<int>(4));
  storage.AppendAllToLastVector(std::move_iterator(second.begin()),
                                std::move_iterator(second.end()));
  ASSERT_EQ(storage[0].size(), 4);
  EXPECT_EQ(*storage[0][3], 4);

  storage.Add({});
  EXPECT_EQ(storage.size(), 2);
  EXPECT_EQ(storage[1].size(), 0);
}

TEST(CompactVectorVectorTest, MoveOnlyTypeWithBuilder) {
  CompactVectorVectorBuilder<int, std::unique_ptr<int>> builder;
  builder.Add(1, std::make_unique<int>(10));
  builder.Add(2, std::make_unique<int>(20));
  builder.Add(1, std::make_unique<int>(11));

  CompactVectorVector<int, std::unique_ptr<int>> storage;
  storage.ResetFromBuilder(std::move(builder));
  ASSERT_EQ(storage.size(), 3);
  ASSERT_EQ(storage[1].size(), 2);
  EXPECT_EQ(*storage[1][0], 10);
  EXPECT_EQ(*storage[1][1], 11);
  ASSERT_EQ(storage[2].size(), 1);
  EXPECT_EQ(*storage[2][0], 20);

  std::vector<std::unique_ptr<int>> replacement;
  replacement.push_back(std::make_unique<int>(100));
  storage.ReplaceValuesBySmallerSet(1, std::move_iterator(replacement.begin()),
                                    std::move_iterator(replacement.end()));
  ASSERT_EQ(storage[1].size(), 1);
  EXPECT_EQ(*storage[1][0], 100);
}

struct MoveTracker {
  MoveTracker(int value) : value(value) {}
  MoveTracker(const MoveTracker& other) = default;
  MoveTracker& operator=(const MoveTracker& other) = default;
  MoveTracker(MoveTracker&& other) : value(std::exchange(other.value, -1)) {}
  MoveTracker& operator=(MoveTracker&& other) {
    value = std::exchange(other.value, -1);
    return *this;
  }

  int value;
};

TEST(CompactVectorVectorTest, RemoveBySwap) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const std::vector<int> input = {2, 2, 1, 1, 1, 0, 0, 2, 2};
  storage.ResetFromFlatMapping(input, IdentityMap<int>());

  EXPECT_EQ(storage.size(), 3);
  EXPECT_THAT(storage[0], ElementsAre(5, 6));
  EXPECT_THAT(storage[1], ElementsAre(2, 3, 4));
  EXPECT_THAT(storage[2], ElementsAre(0, 1, 7, 8));

  storage.RemoveBySwap(1, 1);
  EXPECT_THAT(storage[1], ElementsAre(2, 4));

  storage.RemoveBySwap(2, 1);
  EXPECT_THAT(storage[2], ElementsAre(0, 8, 7));
}

TEST(CompactVectorVectorTest, RemoveLast) {
  CompactVectorVector<int, int> storage;
  storage.Add({1, 2});
  storage.Add({3, 4, 5});
  storage.Add({});
  EXPECT_EQ(storage.size(), 3);
  EXPECT_EQ(storage.num_entries(), 5);

  // Removing an empty trailing vector leaves previous entries intact.
  storage.RemoveLast();
  EXPECT_EQ(storage.size(), 2);
  EXPECT_EQ(storage.num_entries(), 5);

  // Removing a shrunk trailing vector also drops its leftover buffer entries.
  storage.Shrink(1, 1);
  storage.RemoveLast();
  EXPECT_EQ(storage.size(), 1);
  EXPECT_EQ(storage.num_entries(), 2);
  EXPECT_THAT(storage[0], ElementsAre(1, 2));

  // Adding again reuses the freed tail and assigns the next sequential index.
  EXPECT_EQ(storage.Add({6, 7, 8}), 1);
  EXPECT_EQ(storage.num_entries(), 5);
  EXPECT_THAT(storage[1], ElementsAre(6, 7, 8));

  storage.RemoveLast();
  storage.RemoveLast();
  EXPECT_TRUE(storage.empty());
  EXPECT_EQ(storage.num_entries(), 0);
}

TEST(CompactVectorVectorTest, ShrinkValues) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const std::vector<int> input = {2, 2, 1, 1, 1, 0, 0, 2, 2};
  storage.ResetFromFlatMapping(input, IdentityMap<int>());

  EXPECT_EQ(storage.size(), 3);
  EXPECT_THAT(storage[0], ElementsAre(5, 6));
  EXPECT_THAT(storage[1], ElementsAre(2, 3, 4));
  EXPECT_THAT(storage[2], ElementsAre(0, 1, 7, 8));

  storage.ReplaceValuesBySmallerSet(2, {3, 4, 5});
  EXPECT_THAT(storage[2], ElementsAre(3, 4, 5));
}

TEST(CompactVectorVectorTest, SortAndRemoveDuplicateValues) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  storage.ResetFromFlatMapping(
      std::vector<int>({1, 1, 2, 2, 2, 1, 1, 1}),
      std::vector<int>({14, 13, 22, 21, 22, 14, 10, 14}));
  storage.SortAndRemoveDuplicateValues(0);
  storage.SortAndRemoveDuplicateValues(1);
  storage.SortAndRemoveDuplicateValues(2);

  EXPECT_EQ(storage.size(), 3);
  EXPECT_THAT(storage[0], IsEmpty());
  EXPECT_THAT(storage[1], ElementsAre(10, 13, 14));
  EXPECT_THAT(storage[2], ElementsAre(21, 22));
}

TEST(CompactVectorVectorTest, ResetFromTranspose) {
  CompactVectorVector<int, int> storage;
  EXPECT_EQ(storage.size(), 0);

  const std::vector<int> keys = {2, 2, 1, 1, 1, 0, 0, 2, 2};
  const std::vector<int> values = {3, 4, 0, 0, 1, 5, 1, 2, 2};
  storage.ResetFromFlatMapping(keys, values);

  ASSERT_EQ(storage.size(), 3);
  EXPECT_THAT(storage[0], ElementsAre(5, 1));
  EXPECT_THAT(storage[1], ElementsAre(0, 0, 1));
  EXPECT_THAT(storage[2], ElementsAre(3, 4, 2, 2));

  CompactVectorVector<int, int> transpose;
  transpose.ResetFromTranspose(storage);

  ASSERT_EQ(transpose.size(), 6);
  EXPECT_THAT(transpose[0], ElementsAre(1, 1));
  EXPECT_THAT(transpose[1], ElementsAre(0, 1));
  EXPECT_THAT(transpose[2], ElementsAre(2, 2));
  EXPECT_THAT(transpose[3], ElementsAre(2));
  EXPECT_THAT(transpose[4], ElementsAre(2));
  EXPECT_THAT(transpose[5], ElementsAre(0));

  // Note that re-transposing sorts !
  CompactVectorVector<int, int> second_transpose;
  second_transpose.ResetFromTranspose(transpose);

  ASSERT_EQ(second_transpose.size(), 3);
  EXPECT_THAT(second_transpose[0], ElementsAre(1, 5));
  EXPECT_THAT(second_transpose[1], ElementsAre(0, 0, 1));
  EXPECT_THAT(second_transpose[2], ElementsAre(2, 2, 3, 4));
}

TEST(MergeableOccurrenceList, BasicTest) {
  CompactVectorVector<int, int> storage;
  const std::vector<int> keys = {2, 3, 1, 1, 1, 0, 0, 2, 2};
  const std::vector<int> vals = {3, 4, 0, 0, 1, 5, 1, 2, 2};
  storage.ResetFromFlatMapping(keys, vals);

  MergeableOccurrenceList<int, int> occ;
  struct GetVarMapper {
    int operator()(int i) const { return i; }
  };
  occ.ResetFromTransposeMap<GetVarMapper>(storage);

  // The first access should be ordered.
  EXPECT_THAT(occ.size(), 6);
  EXPECT_THAT(occ[0], ElementsAre(1));
  EXPECT_THAT(occ[1], ElementsAre(0, 1));
  EXPECT_THAT(occ[2], ElementsAre(2));
  EXPECT_THAT(occ[3], ElementsAre(2));
  EXPECT_THAT(occ[4], ElementsAre(3));
  EXPECT_THAT(occ[5], ElementsAre(0));

  // But not after we merge.
  occ.MergeInto(1, 2);
  EXPECT_THAT(occ[2], UnorderedElementsAre(0, 1, 2));

  occ.MergeInto(3, 4);
  EXPECT_THAT(occ[4], UnorderedElementsAre(2, 3));

  occ.MergeInto(2, 4);
  EXPECT_THAT(occ[4], UnorderedElementsAre(0, 1, 2, 3));
}

TEST(FormatTable, BasicAlign) {
  std::vector<std::vector<std::string>> table{
      {"x", "x", "x", "x", "x"},
      {FormatName("xx"), "xx", "xx", "xx", "xx"},
      {FormatName("xxx"), "xxx", "xxx", "xxx", "xxx"}};

  EXPECT_EQ(
      "x           x    x    x    x\n"
      "   'xx':   xx   xx   xx   xx\n"
      "  'xxx':  xxx  xxx  xxx  xxx\n",
      FormatTable(table));
}

TEST(ModularInverseTest, AllSmallValues) {
  for (int64_t m = 1; m < 1000; ++m) {
    for (int64_t x = 1; x < m; ++x) {
      const int64_t inverse = ModularInverse(x, m);
      ASSERT_GE(inverse, 0);
      ASSERT_LT(inverse, m);
      if (inverse == 0) {
        ASSERT_NE(std::gcd(x, m), 1);
      } else {
        ASSERT_EQ(x * inverse % m, 1);
      }
    }
  }
}

TEST(ModularInverseTest, BasicOverflowTest) {
  absl::BitGen random;
  const int64_t max = kint64max;
  for (int i = 0; i < 100000; ++i) {
    const int64_t m = max - absl::LogUniform<int64_t>(random, 0, max);
    const int64_t x = absl::Uniform(random, 0, m);
    const int64_t inverse = ModularInverse(x, m);
    ASSERT_GE(inverse, 0);
    ASSERT_LT(inverse, m);
    if (inverse == 0) {
      ASSERT_NE(std::gcd(x, m), 1);
    } else {
      absl::int128 test_x = x;
      absl::int128 test_inverse = inverse;
      absl::int128 test_m = m;
      ASSERT_EQ(test_x * test_inverse % test_m, 1);
    }
  }
}

TEST(ProductWithModularInverseTest, FewSmallValues) {
  const int limit = 50;
  for (int64_t mod = 1; mod < limit; ++mod) {
    for (int64_t coeff = -limit; coeff < limit; ++coeff) {
      if (coeff == 0 || std::gcd(mod, std::abs(coeff)) != 1) continue;
      for (int64_t rhs = -mod; rhs < mod; ++rhs) {
        const int64_t result = ProductWithModularInverse(coeff, mod, rhs);
        for (int64_t test = -limit; test < limit; ++test) {
          const int64_t x = test * mod + result;
          ASSERT_EQ(PositiveMod(x * coeff, mod), PositiveMod(rhs, mod));
        }
      }
    }
  }
}

TEST(DiophantineEquationOfSizeTwoHasSolutionInDomainTest, RandomSmallValues) {
  constexpr int kLimit = 1000;
  constexpr int kNumTries = 10000;
  absl::BitGen random;
  for (int i = 0; i < kNumTries; ++i) {
    const int64_t a = absl::Uniform(random, -kLimit, kLimit);
    const int64_t b = absl::Uniform(random, -kLimit, kLimit);
    const int64_t x = absl::Uniform(random, -kLimit, kLimit);
    const int64_t y = absl::Uniform(random, -kLimit, kLimit);

    const int64_t cte = a * x + b * y;

    EXPECT_TRUE(DiophantineEquationOfSizeTwoHasSolutionInDomain(
        Domain(x - 10, x + 10), a, Domain(y - 10, y + 10), b, cte));

    bool has_solution = false;
    const int64_t new_x = absl::Uniform(random, -kLimit, kLimit);
    const int64_t new_y = absl::Uniform(random, -kLimit, kLimit);
    for (int64_t d = -5; d < 5; ++d) {
      has_solution |= (a * (new_x + d) + b * new_y == cte);
    }
    ASSERT_EQ(DiophantineEquationOfSizeTwoHasSolutionInDomain(
                  Domain(new_x - 5, new_x + 4), a, Domain(new_y), b, cte),
              has_solution)
        << "a: " << a << " b: " << b << " c: " << cte << " x: " << new_x
        << " y: " << new_y;
  }
}

TEST(SolveDiophantineEquationOfSizeTwoTest, FewSmallValues) {
  const int limit = 50;
  for (int64_t a = -limit; a < limit; ++a) {
    if (a == 0) continue;
    for (int64_t b = -limit; b < limit; ++b) {
      if (b == 0) continue;
      for (int64_t c = -limit; c < limit; ++c) {
        int64_t ca = a;
        int64_t cb = b;
        int64_t cc = c;
        int64_t x0, y0;
        const bool r = SolveDiophantineEquationOfSizeTwo(ca, cb, cc, x0, y0);
        if (!r) {
          // This is the only case.
          const int gcd = std::gcd(std::abs(a), std::abs(b));
          CHECK_GT(gcd, 1);
          ASSERT_NE(c % gcd, 0);
          continue;
        }
        ASSERT_EQ(ca * x0 + cb * y0, cc);
      }
    }
  }
}

TEST(SolveDiophantineEquationOfSizeTwoTest, BasicOverflowTest) {
  absl::BitGen random;
  const int64_t max = kint64max;
  for (int i = 0; i < 100000; ++i) {
    int64_t a = max - absl::LogUniform<int64_t>(random, 0, max);
    int64_t b = max - absl::LogUniform<int64_t>(random, 0, max);
    int64_t cte = absl::Uniform(random, 0, max);
    if (absl::Bernoulli(random, 0.5)) a = -a;
    if (absl::Bernoulli(random, 0.5)) b = -b;
    if (absl::Bernoulli(random, 0.5)) cte = -cte;

    int64_t x0, y0;
    if (!SolveDiophantineEquationOfSizeTwo(a, b, cte, x0, y0)) {
      // This is the only case.
      const int64_t gcd = std::gcd(std::abs(a), std::abs(b));
      CHECK_GT(gcd, 1);
      ASSERT_NE(cte % gcd, 0);
      continue;
    }
    ASSERT_EQ(
        absl::int128{a} * absl::int128{x0} + absl::int128{b} * absl::int128{y0},
        absl::int128{cte});
  }
}

TEST(ClosestMultipleTest, BasicCases) {
  EXPECT_EQ(ClosestMultiple(9, 10), 10);
  EXPECT_EQ(ClosestMultiple(-9, 10), -10);
  EXPECT_EQ(ClosestMultiple(5, 10), 0);
  EXPECT_EQ(ClosestMultiple(-5, 10), 0);
  EXPECT_EQ(ClosestMultiple(6, 10), 10);
  EXPECT_EQ(ClosestMultiple(-6, 10), -10);
  EXPECT_EQ(ClosestMultiple(789, 10), 790);
}

TEST(LinearInequalityCanBeReducedWithClosestMultipleTest, BasicCase) {
  std::vector<int64_t> coeffs = {99, 101};
  std::vector<int64_t> lbs = {-10, -10};
  std::vector<int64_t> ubs = {10, 10};

  // Trivially true case.
  int64_t new_rhs;
  EXPECT_TRUE(LinearInequalityCanBeReducedWithClosestMultiple(
      100, coeffs, lbs, ubs, 10000000, &new_rhs));
  EXPECT_EQ(new_rhs, 20);

  // X + Y <= 3 case
  EXPECT_TRUE(LinearInequalityCanBeReducedWithClosestMultiple(
      100, coeffs, lbs, ubs, 350, &new_rhs));
  EXPECT_EQ(new_rhs, 3);

  // X + Y <= 3, limit case.
  //
  // It doesn't work with 316 since 10 * 101 - 7 * 99 = 317.
  EXPECT_TRUE(LinearInequalityCanBeReducedWithClosestMultiple(
      100, coeffs, lbs, ubs, 317, &new_rhs));
  EXPECT_EQ(new_rhs, 3);

  // False case: we cannot reduce the equation to a multiple of 100.
  EXPECT_FALSE(LinearInequalityCanBeReducedWithClosestMultiple(
      100, coeffs, lbs, ubs, 316, &new_rhs));
}

TEST(LinearInequalityCanBeReducedWithClosestMultipleTest, Random) {
  absl::BitGen random;
  int num_reductions = 0;
  const int num_tests = 100;
  const int num_terms = 5;
  const int64_t base = 10000;
  for (int test = 0; test < num_tests; ++test) {
    // We generate a random expression around 10 k + [-10, 10]
    std::vector<int64_t> coeffs;
    std::vector<int64_t> lbs(num_terms, -1);
    std::vector<int64_t> ubs(num_terms, +1);
    int64_t max_activity = 0;
    for (int i = 0; i < num_terms; ++i) {
      coeffs.push_back(base + absl::Uniform(random, -10, 10));
      max_activity +=
          std::max(coeffs.back() * ubs.back(), coeffs.back() * lbs.back());
    }
    const int64_t target = max_activity - 2 * base;
    const int64_t rhs = absl::Uniform(random, target - 50, target + 50);

    int64_t new_rhs;
    const bool ok = LinearInequalityCanBeReducedWithClosestMultiple(
        base, coeffs, lbs, ubs, rhs, &new_rhs);
    if (!ok) continue;

    VLOG(2) << absl::StrJoin(coeffs, ", ") << " <= " << rhs << " new "
            << new_rhs;

    // Test that the set of solutions is the same.
    for (int number = 0; number < pow(3, num_terms); ++number) {
      int temp = number;
      int64_t activity = 0;
      int64_t new_activity = 0;
      for (int i = 0; i < num_terms; ++i) {
        const int x = (temp % 3) - 1;
        temp /= 3;
        activity += coeffs[i] * x;
        new_activity += x;
      }
      if (activity <= rhs) {
        ASSERT_LE(new_activity, new_rhs);
      } else {
        ASSERT_GT(new_activity, new_rhs);
      }
    }

    ++num_reductions;
  }

  // Over 10k runs, this worked. So we simplify sometimes but not always.
  VLOG(2) << num_reductions;
  EXPECT_GE(num_reductions, 10);
  EXPECT_LT(num_reductions, num_tests);
}

TEST(MoveOneUnprocessedLiteralLastTest, CorrectBehavior) {
  absl::btree_set<LiteralIndex> moved_last;
  std::vector<Literal> literals;
  for (int i = 0; i < 100; ++i) {
    literals.push_back(Literal(BooleanVariable(i), true));
  }

  int i = 0;
  while (MoveOneUnprocessedLiteralLast(moved_last, literals.size(),
                                       &literals) != -1) {
    ++i;
    EXPECT_FALSE(moved_last.contains(literals.back().Index()));
    moved_last.insert(literals.back().Index());
  }
  EXPECT_EQ(i, literals.size());

  // No change in the actual literals.
  std::sort(literals.begin(), literals.end());
  for (int i = 0; i < 100; ++i) {
    EXPECT_EQ(literals[i], Literal(BooleanVariable(i), true));
  }
}

int SumOfPrefixesForSize(int n) {
  absl::btree_set<LiteralIndex> moved_last;
  std::vector<Literal> literals;
  for (int i = 0; i < n; ++i) {
    literals.push_back(Literal(BooleanVariable(i), true));
  }
  int s = 0;
  int result = 0;
  std::vector<Literal> before, after;
  while (true) {
    before = literals;
    s = MoveOneUnprocessedLiteralLast(moved_last, literals.size(), &literals);
    if (s == -1) return result;

    moved_last.insert(literals.back().Index());
    result += n - s;

    // Check that s is an actual prefix size.
    after = literals;
    before.resize(s);
    after.resize(s);
    EXPECT_EQ(before, after);
  }
  return result;
}

TEST(MoveOneUnprocessedLiteralLastTest, CorrectComplexity) {
  EXPECT_EQ(SumOfPrefixesForSize(0), 0);
  EXPECT_EQ(SumOfPrefixesForSize(1), 0);
  EXPECT_EQ(SumOfPrefixesForSize(2), 2);
  EXPECT_EQ(SumOfPrefixesForSize(3), 5);
  EXPECT_EQ(SumOfPrefixesForSize(4), 4 * log2(4));

  // Note that this one can be done in 12 with S(5) = S(2) + 5 + S(3), so our
  // algorithm is suboptimal for non power of 2 sizes starting from here.
  EXPECT_EQ(SumOfPrefixesForSize(5), 13);
  EXPECT_EQ(SumOfPrefixesForSize(6), 16);
  EXPECT_EQ(SumOfPrefixesForSize(7), 20);
  EXPECT_EQ(SumOfPrefixesForSize(8), 8 * log2(8));
  EXPECT_EQ(SumOfPrefixesForSize(9), 33);
  EXPECT_EQ(SumOfPrefixesForSize(10), 36);
  EXPECT_EQ(SumOfPrefixesForSize(100), 688);
  EXPECT_EQ(SumOfPrefixesForSize(1000), 9984);
  EXPECT_EQ(SumOfPrefixesForSize(1024), 1024 * log2(1024));
}

constexpr double kTolerance = 1e-6;

TEST(IncrementalAverage, PositiveData) {
  IncrementalAverage positive_data;
  for (int i = 1; i < 101; ++i) {
    positive_data.AddData(i);
    EXPECT_EQ(i, positive_data.NumRecords());
    EXPECT_NEAR((i + 1) / 2.0, positive_data.CurrentAverage(), kTolerance);
  }
}

TEST(IncrementalAverage, NegativeData) {
  IncrementalAverage negative_data;
  for (int i = 1; i < 101; ++i) {
    negative_data.AddData(-i);
    EXPECT_EQ(i, negative_data.NumRecords());
    EXPECT_NEAR(-(i + 1) / 2.0, negative_data.CurrentAverage(), kTolerance);
  }
}

TEST(IncrementalAverage, MixedData) {
  IncrementalAverage data;
  EXPECT_EQ(0, data.NumRecords());
  EXPECT_EQ(0.0, data.CurrentAverage());

  data.AddData(-1);
  EXPECT_EQ(1, data.NumRecords());
  EXPECT_EQ(-1.0, data.CurrentAverage());

  data.AddData(0);
  EXPECT_EQ(2, data.NumRecords());
  EXPECT_NEAR(-1.0 / 2.0, data.CurrentAverage(), kTolerance);

  data.AddData(1);
  EXPECT_EQ(3, data.NumRecords());
  EXPECT_NEAR(0.0, data.CurrentAverage(), kTolerance);
}

TEST(IncrementalAverage, InitialFeed) {
  IncrementalAverage data(5.0);
  EXPECT_EQ(0, data.NumRecords());
  EXPECT_EQ(5.0, data.CurrentAverage());
}

TEST(IncrementalAverage, Reset) {
  IncrementalAverage data;
  data.AddData(5.0);
  EXPECT_EQ(1, data.NumRecords());
  EXPECT_EQ(5.0, data.CurrentAverage());

  data.Reset(3.0);
  EXPECT_EQ(0, data.NumRecords());
  EXPECT_EQ(3.0, data.CurrentAverage());
}

TEST(ExponentialMovingAverage, Average) {
  ExponentialMovingAverage data(/*decaying_factor=*/0.1);
  EXPECT_EQ(0, data.NumRecords());
  EXPECT_EQ(0.0, data.CurrentAverage());

  data.AddData(10.0);
  EXPECT_EQ(1, data.NumRecords());
  EXPECT_EQ(10.0, data.CurrentAverage());

  data.AddData(20.0);
  EXPECT_EQ(2, data.NumRecords());
  EXPECT_NEAR(19.0, data.CurrentAverage(), kTolerance);

  data.AddData(30);
  EXPECT_EQ(3, data.NumRecords());
  EXPECT_NEAR(28.9, data.CurrentAverage(), kTolerance);
}

TEST(Percentile, BasicTest) {
  // Example at https://en.wikipedia.org/wiki/Percentile
  Percentile data(/*record_limit=*/5);
  EXPECT_EQ(0, data.NumRecords());

  data.AddRecord(15.0);
  data.AddRecord(20.0);
  data.AddRecord(35.0);
  data.AddRecord(40.0);
  data.AddRecord(50.0);
  EXPECT_EQ(5, data.NumRecords());

  EXPECT_NEAR(15.0, data.GetPercentile(5), kTolerance);
  EXPECT_NEAR(20.0, data.GetPercentile(30), kTolerance);
  EXPECT_NEAR(27.5, data.GetPercentile(40), kTolerance);
  EXPECT_NEAR(50, data.GetPercentile(95), kTolerance);
}

TEST(Percentile, RecordLimit) {
  Percentile data(/*record_limit=*/2);
  EXPECT_EQ(0, data.NumRecords());

  data.AddRecord(15.0);
  EXPECT_EQ(1, data.NumRecords());
  data.AddRecord(20.0);
  EXPECT_EQ(2, data.NumRecords());
  EXPECT_NEAR(15.0, data.GetPercentile(10), kTolerance);
  EXPECT_NEAR(20.0, data.GetPercentile(90), kTolerance);
  data.AddRecord(35.0);
  data.AddRecord(40.0);
  EXPECT_EQ(2, data.NumRecords());
  EXPECT_NEAR(35.0, data.GetPercentile(10), kTolerance);
  EXPECT_NEAR(40.0, data.GetPercentile(90), kTolerance);
}

TEST(Percentile, BasicTest2) {
  Percentile data(/*record_limit=*/10);
  EXPECT_EQ(0, data.NumRecords());

  data.AddRecord(6.0753);
  data.AddRecord(8.6678);
  data.AddRecord(0.4823);
  data.AddRecord(6.7243);
  data.AddRecord(5.6375);
  data.AddRecord(2.3846);
  data.AddRecord(4.1328);
  data.AddRecord(5.6852);
  data.AddRecord(12.1568);
  data.AddRecord(10.5389);
  EXPECT_EQ(10, data.NumRecords());

  EXPECT_NEAR(5.6709, data.GetPercentile(42), 1e-5);
}

TEST(Percentile, RandomNumbers) {
  const int record_limit = 1000;
  Percentile data(record_limit);
  EXPECT_EQ(0, data.NumRecords());

  std::vector<double> records;
  absl::BitGen random;
  for (int i = 0; i < record_limit; ++i) {
    double record = absl::Uniform<double>(random, -10000, 10000);
    records.push_back(record);
    data.AddRecord(record);
  }
  EXPECT_EQ(record_limit, data.NumRecords());
  std::sort(records.begin(), records.end());
  for (int i = 0; i < record_limit; ++i) {
    EXPECT_NEAR(records[i],
                data.GetPercentile((i + 0.5) * 100.0 / record_limit),
                kTolerance);
  }
}

TEST(MaxBoundedSubsetSumTest, LowMaxValue) {
  const int bound = 49;
  MaxBoundedSubsetSum bounded_subset_sum(bound);
  for (int gcd = 2; gcd < 10; ++gcd) {
    bounded_subset_sum.Reset(bound);
    for (int i = 0; i < 1000; ++i) {
      bounded_subset_sum.Add((i % 50) * gcd);
    }
    EXPECT_EQ(bounded_subset_sum.CurrentMax(), bound / gcd * gcd);
  }
}

TEST(MaxBoundedSubsetSumTest, LowNumberOfElements) {
  MaxBoundedSubsetSum bounded_subset_sum(178'979);
  bounded_subset_sum.Add(150'000);
  bounded_subset_sum.Add(28'000);
  bounded_subset_sum.Add(1000);
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 178'000);

  // Too many elements causes an "abort" and we just return the bound.
  for (int i = 0; i < 10; ++i) {
    bounded_subset_sum.Add(i);
  }
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 178'979);
}

TEST(MaxBoundedSubsetSumTest, FailBackToGcd) {
  MaxBoundedSubsetSum bounded_subset_sum(/*bound=*/10122);
  bounded_subset_sum.AddMultiples(100, 10);
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 1000);

  bounded_subset_sum.AddMultiples(200, 1000);
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 10100);

  // We could have better bounding maybe in this case.
  bounded_subset_sum.Add(1);
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 10122);
}

TEST(MaxBoundedSubsetSumTest, SimpleMultiChoice) {
  MaxBoundedSubsetSum bounded_subset_sum(34);
  bounded_subset_sum.AddChoices({3, 10, 19});
  bounded_subset_sum.AddChoices({0, 2, 4, 40});
  bounded_subset_sum.AddChoices({3, 7, 8, 16});
  EXPECT_EQ(bounded_subset_sum.CurrentMax(), 31);
}

TEST(FirstFewValuesTest, Basic) {
  FirstFewValues<8> values;
  EXPECT_EQ(values.LastValue(), kint64max);
  values.Add(3);
  EXPECT_THAT(values.reachable(), ElementsAre(0, 3, 6, 9, 12, 15, 18, 21));
  values.Add(5);
  EXPECT_THAT(values.reachable(), ElementsAre(0, 3, 5, 6, 8, 9, 10, 11));

  EXPECT_TRUE(values.MightBeReachable(0));
  EXPECT_TRUE(values.MightBeReachable(100));
  EXPECT_FALSE(values.MightBeReachable(2));
  EXPECT_FALSE(values.MightBeReachable(7));
}

TEST(FirstFewValuesTest, Overflow) {
  FirstFewValues<6> values;

  const int64_t max = kint64max;
  const int64_t v = max / 3;
  values.Add(v);
  EXPECT_THAT(values.reachable(), ElementsAre(0, v, 2 * v, 3 * v, max, max));
}

TEST(BasicKnapsackSolverTest, BasicFeasibleExample) {
  std::vector<Domain> domains = {Domain(-3, 14), Domain(1, 15)};
  std::vector<int64_t> coeffs = {7, 13};
  std::vector<int64_t> costs = {5, 8};
  Domain rhs(100, 200);

  BasicKnapsackSolver solver;
  const auto& result = solver.Solve(domains, coeffs, costs, rhs);
  EXPECT_TRUE(result.solved);
  EXPECT_FALSE(result.infeasible);
  EXPECT_THAT(result.solution, ElementsAre(-2, 9));
}

TEST(BasicKnapsackSolverTest, BasicInfeasibleExample) {
  std::vector<Domain> domains = {Domain(-3, 8), Domain(1, 8)};
  std::vector<int64_t> coeffs = {7, 13};
  std::vector<int64_t> costs = {5, 8};
  Domain rhs(103);

  BasicKnapsackSolver solver;
  const auto& result = solver.Solve(domains, coeffs, costs, rhs);
  EXPECT_TRUE(result.solved);
  EXPECT_TRUE(result.infeasible);
}

TEST(BasicKnapsackSolverTest, RandomComparisonWithSolver) {
  const int num_vars = 6;
  absl::BitGen random;

  BasicKnapsackSolver solver;
  for (int num_tests = 0; num_tests < 100; ++num_tests) {
    std::vector<Domain> domains;
    std::vector<int64_t> coeffs;
    std::vector<int64_t> costs;
    for (int i = 0; i < num_vars; ++i) {
      int a = absl::Uniform<int>(random, -10, 10);
      int b = absl::Uniform<int>(random, -10, 10);
      if (a > b) std::swap(a, b);

      domains.push_back(Domain(a, b));
      costs.push_back(absl::Uniform<int>(random, -10, 10));
      coeffs.push_back(absl::Uniform<int>(random, -10, 9));
      if (coeffs.back() >= 0) coeffs.back()++;
    }
    const int c = absl::Uniform<int>(random, num_vars * 5, num_vars * 10);
    Domain rhs = Domain(c, c + absl::Uniform(random, 0, 5));

    // Create corresponding proto.
    CpModelProto proto;
    auto* linear = proto.add_constraints()->mutable_linear();
    auto* objective = proto.mutable_objective();
    for (int i = 0; i < num_vars; ++i) {
      auto* var = proto.add_variables();
      FillDomainInProto(domains[i], var);
      linear->add_vars(i);
      linear->add_coeffs(coeffs[i]);
      objective->add_vars(i);
      objective->add_coeffs(costs[i]);
    }
    FillDomainInProto(rhs, linear);

    const auto& result = solver.Solve(domains, coeffs, costs, rhs);
    CHECK(result.solved);  // We should always be able to solve here.

    SatParameters params;
    params.set_cp_model_presolve(false);
    const CpSolverResponse response = SolveWithParameters(proto, params);

    if (result.infeasible) {
      EXPECT_EQ(response.status(), INFEASIBLE);
    } else {
      EXPECT_EQ(response.status(), OPTIMAL);
      int64_t objective = 0;
      for (int i = 0; i < num_vars; ++i) {
        EXPECT_TRUE(domains[i].Contains(result.solution[i]))
            << domains[i] << " " << result.solution[i] << " " << coeffs[i];
        objective += costs[i] * result.solution[i];
      }
      EXPECT_NEAR(objective, response.objective_value(), 1e-8);
    }
  }
}

using CeilFloorTest = testing::TestWithParam<std::tuple<int, int>>;

TEST_P(CeilFloorTest, FloorOfRatioInt) {
  const int a = std::get<0>(GetParam());
  const int b = std::get<1>(GetParam());
  if (b == 0) return;
  int q = MathUtil::FloorOfRatio<int>(a, b);
  // a / b - 1 < q <= a / b
  EXPECT_LT(static_cast<double>(a) / static_cast<double>(b) - 1.0,
            static_cast<double>(q));
  EXPECT_LE(static_cast<double>(q),
            static_cast<double>(a) / static_cast<double>(b));
}

TEST_P(CeilFloorTest, FloorOfRatioInt128) {
  const absl::int128 a = std::get<0>(GetParam());
  const absl::int128 b = std::get<1>(GetParam());
  if (b == 0) return;
  absl::int128 q = MathUtil::FloorOfRatio(a, b);
  // a / b - 1 < q <= a / b
  EXPECT_LT(static_cast<double>(a) / static_cast<double>(b) - 1.0,
            static_cast<double>(q));
  EXPECT_LE(static_cast<double>(q),
            static_cast<double>(a) / static_cast<double>(b));
}

TEST_P(CeilFloorTest, CeilOfRatioInt) {
  const int a = std::get<0>(GetParam());
  const int b = std::get<1>(GetParam());
  if (b == 0) return;
  int q = MathUtil::CeilOfRatio(a, b);
  // a / b <= q < a / b + 1
  EXPECT_LE(static_cast<double>(a) / static_cast<double>(b),
            static_cast<double>(q));
  EXPECT_LE(static_cast<double>(q),
            static_cast<double>(a) / static_cast<double>(b) + 1.0);
}

TEST_P(CeilFloorTest, CeilOfRatioInt128) {
  const absl::int128 a = std::get<0>(GetParam());
  const absl::int128 b = std::get<1>(GetParam());
  if (b == 0) return;
  absl::int128 q = MathUtil::CeilOfRatio(a, b);
  // a / b <= q < a / b + 1
  EXPECT_LE(static_cast<double>(a) / static_cast<double>(b),
            static_cast<double>(q));
  EXPECT_LE(static_cast<double>(q),
            static_cast<double>(a) / static_cast<double>(b) + 1.0);
}

INSTANTIATE_TEST_SUITE_P(CeilFloorTests, CeilFloorTest,
                         testing::Combine(testing::Range(-10, 10),
                                          testing::Range(-10, 10)));

TEST(TopNTest, BasicBehavior) {
  TopN<int, double> top3(3);
  top3.Add(1, 1.0);
  top3.Add(2, 2.0);
  EXPECT_THAT(top3.UnorderedElements(), ElementsAre(1, 2));
  top3.Add(3, 2.0);
  EXPECT_THAT(top3.UnorderedElements(), ElementsAre(1, 2, 3));
  top3.Add(4, 7);
  EXPECT_THAT(top3.UnorderedElements(), ElementsAre(4, 2, 3));
}

TEST(TopNTest, Random) {
  TopN<int, int> topN(4);
  std::vector<int> input;
  for (int i = 0; i < 1000; ++i) input.push_back(i);
  std::shuffle(input.begin(), input.end(), absl::BitGen());
  for (const int value : input) topN.Add(value, value);
  EXPECT_THAT(topN.UnorderedElements(),
              UnorderedElementsAre(999, 998, 997, 996));
}

TEST(AtMostOneDecompositionTest, DetectFullClique) {
  std::vector<std::vector<int>> graph{
      {1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}};
  std::vector<int> buffer;
  absl::BitGen random;
  const auto decompo = AtMostOneDecomposition(graph, random, &buffer);
  EXPECT_THAT(decompo, ElementsAre(UnorderedElementsAre(0, 1, 2, 3)));
}

TEST(AtMostOneDecompositionTest, DetectDisjointCliques) {
  std::vector<std::vector<int>> graph{
      {1, 2, 3}, {0, 2, 3}, {0, 1, 3}, {0, 1, 2}, {5, 6}, {4, 6}, {4, 5}};
  std::vector<int> buffer;
  absl::BitGen random;
  const auto decompo = AtMostOneDecomposition(graph, random, &buffer);
  EXPECT_THAT(decompo, UnorderedElementsAre(UnorderedElementsAre(0, 1, 2, 3),
                                            UnorderedElementsAre(4, 5, 6)));
}

TEST(WeightedPickTest, SizeOne) {
  std::vector<double> weights = {123.4};
  absl::BitGen random;
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(WeightedPick(weights, random), 0);
  }
}

TEST(WeightedPickTest, SimpleTest) {
  std::vector<double> weights = {1.0, 2.0, 3.0};
  absl::BitGen random;
  const int kSample = 1e6;
  std::vector<int> counts(3, 0);
  for (int i = 0; i < kSample; ++i) {
    counts[WeightedPick(weights, random)]++;
  }
  for (int i = 0; i < weights.size(); ++i) {
    EXPECT_LE(
        std::abs(weights[i] / 6.0 - static_cast<double>(counts[i]) * 1e-6),
        1e-2);
  }
}

TEST(SortedSubsetSums, RandomTest) {
  const int maximum = 100;
  const int num_elements = 20;
  absl::BitGen random;
  std::vector<int64_t> elements(num_elements);
  for (int i = 0; i < num_elements; ++i) {
    elements[i] = absl::Uniform(random, 0, maximum);
  }

  std::vector<int64_t> brute_force_result;
  for (int mask = 0; mask < (1 << num_elements); ++mask) {
    int64_t sum = 0;
    for (int i = 0; i < num_elements; ++i) {
      if ((mask >> i) & 1) sum += elements[i];
    }
    if (sum <= maximum) {
      brute_force_result.push_back(sum);
    }
  }
  gtl::STLSortAndRemoveDuplicates(&brute_force_result);

  SortedSubsetSums tested;
  tested.Compute(elements, maximum);
  EXPECT_EQ(tested.SortedSums(), absl::MakeSpan(brute_force_result));
}

TEST(SortedSubsetSums, CornerCase) {
  SortedSubsetSums helper;
  EXPECT_THAT(helper.Compute({0, 5}, 4), ElementsAre(0));
}

TEST(MaxBoundedSubsetSumExactTest, RandomTest) {
  const int bin_size = 100;
  const int num_elements = 20;
  absl::BitGen random;
  std::vector<int64_t> elements(num_elements);
  const int average_size = 2 * bin_size / num_elements;
  for (int i = 0; i < num_elements; ++i) {
    elements[i] = absl::Uniform(random, average_size - 3, average_size + 3);
  }

  // Let's compute the maximum by brute force.
  int64_t brute_force_result = 0;
  for (int mask = 0; mask < (1 << num_elements); ++mask) {
    int64_t sum = 0;
    for (int i = 0; i < num_elements; ++i) {
      if ((mask >> i) & 1) sum += elements[i];
    }
    if (sum > bin_size) continue;
    brute_force_result = std::max(brute_force_result, sum);
  }

  MaxBoundedSubsetSumExact helper;
  EXPECT_EQ(brute_force_result, helper.MaxSubsetSum(elements, bin_size));
}

TEST(MaxBoundedSubsetSumExactTest, UsedToFail) {
  const int64_t capacity = 109;
  const std::vector<int64_t> elements = {
      9, 2, 1, 9, 7, 10, 3, 4, 5, 5, 5, 8, 1, 3, 1, 7, 9, 5, 2, 7, 9, 6, 1,
      5, 2, 2, 2, 3, 1,  2, 3, 5, 9, 8, 4, 1, 5, 3, 5, 4, 6, 7, 9, 1, 1, 3};

  MaxBoundedSubsetSumExact helper;
  EXPECT_EQ(helper.MaxSubsetSum(elements, capacity), capacity);
}

TEST(MaxBoundedSubsetSumExactTest, CornerCase) {
  MaxBoundedSubsetSumExact helper;
  EXPECT_EQ(helper.MaxSubsetSum({0, 5, 6}, 4), 0);
}

TEST(DagTopologicalSortIteratorTest, GenerateValidPermutations) {
  DagTopologicalSortIterator dag_iterator(6);
  dag_iterator.AddArc(5, 2);
  dag_iterator.AddArc(5, 0);
  dag_iterator.AddArc(4, 0);
  dag_iterator.AddArc(4, 1);
  dag_iterator.AddArc(2, 3);
  dag_iterator.AddArc(3, 1);
  int count = 0;
  for ([[maybe_unused]] const auto& permutation : dag_iterator) {
    ++count;
  }
  EXPECT_EQ(count, 13);
}

TEST(DagTopologicalSortIteratorTest, GenerateAllPermutations) {
  DagTopologicalSortIterator dag_iterator(6);
  int count = 0;
  for ([[maybe_unused]] const auto& permutation : dag_iterator) {
    ++count;
  }
  EXPECT_EQ(count, 720);
}

TEST(DagTopologicalSortIteratorTest, OnePrecedence) {
  DagTopologicalSortIterator dag_iterator(6);
  dag_iterator.AddArc(5, 2);
  int count = 0;
  for ([[maybe_unused]] const auto& permutation : dag_iterator) {
    ++count;
  }
  EXPECT_EQ(count, 360);
}

TEST(DagTopologicalSortIteratorTest, ReversePrecedence) {
  DagTopologicalSortIterator dag_iterator(6);
  dag_iterator.AddArc(2, 5);
  int count = 0;
  for ([[maybe_unused]] const auto& permutation : dag_iterator) {
    ++count;
  }
  EXPECT_EQ(count, 360);
}

TEST(DagTopologicalSortIteratorTest, RandomTest) {
  absl::BitGen random;
  for (int i = 0; i < 5000; ++i) {
    DagTopologicalSortIterator dag_iterator(6);

    const int num_arcs = absl::Uniform(random, 1, 10);
    absl::flat_hash_set<std::pair<int, int>> arcs;
    while (arcs.size() < num_arcs) {
      const int from = absl::Uniform(random, 0, 6);
      int to = absl::Uniform(random, 0, 5);
      if (from == to) ++to;
      if (arcs.insert({from, to}).second) {
        dag_iterator.AddArc(from, to);
      }
    }

    absl::flat_hash_set<std::vector<int>> iterator_solutions;
    int count_iterator = 0;
    for (const auto& permutation : dag_iterator) {
      ++count_iterator;
      iterator_solutions.insert(permutation);
    }

    std::vector<int> permutation = {0, 1, 2, 3, 4, 5};
    absl::flat_hash_set<std::vector<int>> permutation_solutions;
    int count_permutation = 0;
    do {
      bool ok = true;
      for (int i = 1; i < permutation.size(); ++i) {
        if (!ok) break;
        const int after = permutation[i];
        for (int j = 0; j < i; ++j) {
          const int before = permutation[j];
          if (arcs.contains({after, before})) {
            ok = false;
            break;
          }
        }
      }
      if (ok) {
        ++count_permutation;
        permutation_solutions.insert(permutation);
      }
    } while (std::next_permutation(permutation.begin(), permutation.end()));
    EXPECT_EQ(count_permutation, count_iterator);
    EXPECT_EQ(iterator_solutions, permutation_solutions);
  }
}

TEST(FindMostDiverseSubsetTest, Random) {
  const int k = 4;
  for (const int n : {4, 5, 10}) {  // We test the two special cases.
    absl::BitGen random;
    std::vector<int64_t> distances(n * n);
    std::vector<int64_t> buffer;
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        distances[i * n + j] = distances[j * n + i] =
            absl::Uniform<int>(random, 0, 1000);
      }
    }

    const std::vector<int> result =
        FindMostDiverseSubset(k, n, distances, buffer);
    CHECK(std::is_sorted(result.begin(), result.end()));
    int64_t result_value = 0;
    for (const int i : result) {
      for (const int j : result) {
        if (i < j) result_value += distances[i * n + j];
      }
    }

    int64_t best_seen = 0;
    std::vector<int> subset;
    const int limit = 1 << n;
    for (unsigned int mask = 0; mask < limit; ++mask) {
      if (std::popcount(mask) != k) continue;
      subset.clear();
      for (int i = 0; i < n; ++i) {
        if ((mask >> i) & 1) subset.push_back(i);
      }
      int64_t value = 0;
      for (const int i : subset) {
        for (const int j : subset) {
          if (i < j) value += distances[i * n + j];
        }
      }
      ASSERT_LE(value, result_value);
      best_seen = std::max(best_seen, value);
    }
    EXPECT_EQ(best_seen, result_value);
  }
}

TEST(FindMostDiverseSubsetTest, RandomButAlwaysPickZero) {
  const int k = 5;
  const int n = 10;
  absl::BitGen random;
  std::vector<int64_t> distances(n * n);
  std::vector<int64_t> buffer;
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      distances[i * n + j] = distances[j * n + i] =
          absl::Uniform<int>(random, 0, 1000);
    }
  }

  const std::vector<int> result =
      FindMostDiverseSubset(k, n, distances, buffer, /*always_pick_mask=*/1);
  CHECK(std::is_sorted(result.begin(), result.end()));
  int64_t result_value = 0;
  for (const int i : result) {
    for (const int j : result) {
      if (i < j) result_value += distances[i * n + j];
    }
  }

  int64_t best_seen = 0;
  std::vector<int> subset;
  const int limit = 1 << n;
  for (unsigned int mask = 1; mask < limit; mask += 2) {  // bit 1 always set.
    if (std::popcount(mask) != k) continue;
    subset.clear();
    for (int i = 0; i < n; ++i) {
      if ((mask >> i) & 1) subset.push_back(i);
    }
    int64_t value = 0;
    for (const int i : subset) {
      for (const int j : subset) {
        if (i < j) value += distances[i * n + j];
      }
    }
    ASSERT_LE(value, result_value);
    best_seen = std::max(best_seen, value);
  }
  EXPECT_EQ(best_seen, result_value);
}

TEST(HeuristicallySplitLongLinearTest, BasicExamples) {
  EXPECT_THAT(HeuristicallySplitLongLinear({1, 2, 3}),
              ElementsAre(Pair(0, 1), Pair(1, 1), Pair(2, 1)));
  EXPECT_THAT(HeuristicallySplitLongLinear({1, 1, 2, 3}),
              ElementsAre(Pair(0, 2), Pair(2, 1), Pair(3, 1)));

  // The number of parts is not ideal here.
  EXPECT_THAT(
      HeuristicallySplitLongLinear({1, 1, 1, 1, 1, 2, 3}),
      ElementsAre(Pair(0, 1), Pair(1, 2), Pair(3, 2), Pair(5, 1), Pair(6, 1)));

  EXPECT_THAT(HeuristicallySplitLongLinear({1, 1, 1, 1, 3, 3, 3, 3, 3}),
              ElementsAre(Pair(0, 2), Pair(2, 2), Pair(4, 2), Pair(6, 3)));
}

bool IsStrictlyIncludedWrapper(absl::Span<const int> a,
                               absl::Span<const int> b) {
  std::vector<Literal> a_lits, b_lits;
  for (const int i : a) a_lits.push_back(Literal(i));
  for (const int i : b) b_lits.push_back(Literal(i));

  Bitset64<LiteralIndex> in_a(LiteralIndex(1000));
  for (const Literal l : a_lits) in_a.Set(l);
  return IsStrictlyIncluded(in_a.const_view(), a_lits.size(), b_lits);
}

TEST(IsStrictlyIncludedTest, BasicExamples) {
  EXPECT_FALSE(IsStrictlyIncludedWrapper({}, {}));
  EXPECT_FALSE(IsStrictlyIncludedWrapper({+3, +1}, {+1, +3}));
  EXPECT_FALSE(IsStrictlyIncludedWrapper({+3, +1}, {+2, +3, +5}));

  EXPECT_TRUE(IsStrictlyIncludedWrapper({}, {+1}));
  EXPECT_TRUE(IsStrictlyIncludedWrapper({}, {+1, +2, +3}));
  EXPECT_TRUE(IsStrictlyIncludedWrapper({+3, +1}, {+1, +2, +3}));
  EXPECT_TRUE(IsStrictlyIncludedWrapper({+3, +1, +4}, {+4, +1, +2, +3}));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
