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

#include "ortools/graph/hash_or_tree_container.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "gtest/gtest.h"

namespace util::graph {
namespace {

TEST(HashOrTreeContainerTest, DefaultSelectsHash) {
  static_assert(
      std::is_same_v<HashOrTreeContainer<int>::Set, absl::flat_hash_set<int>>);
  static_assert(std::is_same_v<HashOrTreeContainer<int>::Map<double>,
                               absl::flat_hash_map<int, double>>);
  static_assert(std::is_same_v<HashOrTreeContainer<int>::MapInt,
                               absl::flat_hash_map<int, int>>);
  static_assert(std::is_same_v<HashOrTreeContainer<std::string>::Set,
                               absl::flat_hash_set<std::string>>);
  static_assert(
      std::is_same_v<HashOrTreeContainer<std::string>::Map<std::string>,
                     absl::flat_hash_map<std::string, std::string>>);
  static_assert(std::is_same_v<HashOrTreeContainer<std::string>::MapInt,
                               absl::flat_hash_map<std::string, int>>);
  static_assert(std::is_same_v<HashOrTreeContainer<std::unique_ptr<int>>::Set,
                               absl::flat_hash_set<std::unique_ptr<int>>>);
}

struct NonHashable {
  int x;
  bool operator<(const NonHashable& other) const { return x < other.x; }
};

TEST(HashOrTreeContainerTest, DefaultSelectsBtreeForNonHashable) {
  static_assert(std::is_same_v<HashOrTreeContainer<NonHashable>::Set,
                               absl::btree_set<NonHashable>>);
  static_assert(std::is_same_v<HashOrTreeContainer<NonHashable>::Map<double>,
                               absl::btree_map<NonHashable, double>>);
  static_assert(std::is_same_v<HashOrTreeContainer<NonHashable>::MapInt,
                               absl::btree_map<NonHashable, int>>);
}

TEST(HashOrTreeContainerTest, ExplicitlySelectsHash) {
  static_assert(
      std::is_same_v<HashOrTreeContainer<char, absl::Hash<char>, void>::MapInt,
                     absl::flat_hash_map<char, int>>);
}

TEST(HashOrTreeContainerTest, ExplicitlySelectsBtree) {
  static_assert(std::is_same_v<
                HashOrTreeContainer<std::vector<float>,
                                    std::less<std::vector<float>>, void>::Set,
                absl::btree_set<std::vector<float>>>);
  static_assert(std::is_same_v<
                HashOrTreeContainer<std::vector<int>,
                                    std::less<std::vector<int>>, void>::MapInt,
                absl::btree_map<std::vector<int>, int>>);
}

TEST(HashOrTreeContainerTest, LooksLikeHasherEdgeCases) {
  struct Key {
    size_t cached_hash;
  };
  struct RefHasher {
    const size_t& operator()(const Key& k) const { return k.cached_hash; }
  };
  struct ConvertibleToSizeT {
    size_t value;
    operator size_t() const { return value; }
  };
  struct ConvertibleHasher {
    ConvertibleToSizeT operator()(const Key& k) const {
      return {k.cached_hash};
    }
  };
  struct FloatingPointHasher {
    double operator()(const Key& k) const {
      return static_cast<double>(k.cached_hash);
    }
  };
  struct NonDefaultConstructibleHasher {
    explicit NonDefaultConstructibleHasher(int seed) : seed(seed) {}
    size_t operator()(const Key& k) const { return k.cached_hash ^ seed; }
    int seed;
  };
  struct UnaryPredicateAndComparator {
    bool operator()(const Key& k) const { return k.cached_hash != 0; }
    bool operator()(const Key& a, const Key& b) const {
      return a.cached_hash < b.cached_hash;
    }
  };
  struct NonConstHasher {
    size_t operator()(const Key& k) { return k.cached_hash; }
  };

  static_assert(std::is_same_v<HashOrTreeContainer<Key, RefHasher>::Set,
                               absl::flat_hash_set<Key, RefHasher>>);
  static_assert(std::is_same_v<HashOrTreeContainer<Key, ConvertibleHasher>::Set,
                               absl::flat_hash_set<Key, ConvertibleHasher>>);
  static_assert(std::is_same_v<
                HashOrTreeContainer<Key, NonDefaultConstructibleHasher>::Set,
                absl::flat_hash_set<Key, NonDefaultConstructibleHasher>>);
  static_assert(
      std::is_same_v<HashOrTreeContainer<Key, UnaryPredicateAndComparator>::Set,
                     absl::btree_set<Key, UnaryPredicateAndComparator>>);
  static_assert(!internal::LooksLikeHasher<FloatingPointHasher, Key>);
  static_assert(!internal::LooksLikeHasher<UnaryPredicateAndComparator, Key>);
  static_assert(!internal::LooksLikeHasher<NonConstHasher, Key>);
  static_assert(!internal::LooksLikeComparator<NonConstHasher, Key>);
}

TEST(HashOrTreeContainerTest, CustomHashEqAndComparator) {
  struct Key {
    int x;
  };
  struct CustomHash {
    size_t operator()(const Key& k) const { return absl::HashOf(k.x); }
  };
  struct CustomEq {
    bool operator()(const Key& a, const Key& b) const { return a.x == b.x; }
  };
  struct CustomCompare {
    bool operator()(const Key& a, const Key& b) const { return a.x < b.x; }
  };

  static_assert(
      std::is_same_v<HashOrTreeContainer<Key, CustomHash, CustomEq>::Set,
                     absl::flat_hash_set<Key, CustomHash, CustomEq>>);
  static_assert(std::is_same_v<
                HashOrTreeContainer<Key, CustomHash, CustomEq>::Map<double>,
                absl::flat_hash_map<Key, double, CustomHash, CustomEq>>);
  static_assert(
      std::is_same_v<HashOrTreeContainer<Key, CustomHash, CustomEq>::MapInt,
                     absl::flat_hash_map<Key, int, CustomHash, CustomEq>>);

  // Eq is ignored when a tree comparator is provided.
  static_assert(
      std::is_same_v<HashOrTreeContainer<Key, CustomCompare, CustomEq>::Set,
                     absl::btree_set<Key, CustomCompare>>);
  static_assert(std::is_same_v<
                HashOrTreeContainer<Key, CustomCompare, CustomEq>::Map<double>,
                absl::btree_map<Key, double, CustomCompare>>);
}

}  // namespace
}  // namespace util::graph
