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

// Automatically selects the container type (hash or btree) for sets or maps
// of objects, depending on whether the user provides a hash functor or a
// comparator. See usage examples in connected_components.h.

#ifndef ORTOOLS_GRAPH_HASH_OR_TREE_CONTAINER_H_
#define ORTOOLS_GRAPH_HASH_OR_TREE_CONTAINER_H_

#include <concepts>
#include <cstddef>
#include <functional>
#include <type_traits>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/hash_container_defaults.h"

namespace util::graph {

namespace internal {

// Detects if T has a default Abseil hash-container hasher (via absl::Hash,
// T::absl_container_hash, or Abseil's built-in string/pointer defaults).
template <typename T>
concept HasDefaultAbslHasher =
    std::default_initializable<absl::DefaultHashContainerHash<T>>;

// Integral types (ignoring cv-qualifiers and references) other than bool.
template <typename R>
concept HashValue = std::convertible_to<R, std::size_t> &&
                    !std::floating_point<std::remove_cvref_t<R>> &&
                    !std::same_as<std::remove_cvref_t<R>, bool>;

// Detects if H looks like a hash functor for ValueT (const-callable with const
// ValueT&, returning a non-bool integral type).
template <typename H, typename ValueT>
concept LooksLikeHasher = requires(const H& h, const ValueT& v) {
  { h(v) } -> HashValue;
};

// Detects if C looks like a binary comparator for ValueT (const-callable with
// two const ValueT& arguments, returning a bool-convertible type).
template <typename C, typename ValueT>
concept LooksLikeComparator =
    requires(const C& c, const ValueT& a, const ValueT& b) {
      { c(a, b) } -> std::convertible_to<bool>;
    };

}  // namespace internal

// Selects absl::DefaultHashContainerHash<T> if available, otherwise
// std::less<T>.
template <typename T>
using PreferHashOrCompare =
    std::conditional_t<internal::HasDefaultAbslHasher<T>,
                       absl::DefaultHashContainerHash<T>, std::less<T>>;

// Selects unordered (flat_hash_*) containers when CompareOrHashT looks like a
// hash functor, and ordered (btree_*) containers otherwise. `Eq` is used only
// for hash containers and ignored for tree containers.
template <typename T, typename CompareOrHashT = PreferHashOrCompare<T>,
          typename Eq = void>
struct HashOrTreeContainer {
  static_assert(internal::LooksLikeComparator<CompareOrHashT, T>,
                "CompareOrHashT must be either a const-callable hash functor "
                "or a const-callable binary comparator for T.");

  using Set = absl::btree_set<T, CompareOrHashT>;

  template <typename ValueT>
  using Map = absl::btree_map<T, ValueT, CompareOrHashT>;

  using MapInt = Map<int>;
};

template <typename T, typename CompareOrHashT, typename Eq>
  requires internal::LooksLikeHasher<CompareOrHashT, T>
struct HashOrTreeContainer<T, CompareOrHashT, Eq> {
 private:
  using KeyEq = std::conditional_t<std::same_as<Eq, void>,
                                   absl::DefaultHashContainerEq<T>, Eq>;

 public:
  using Set = absl::flat_hash_set<T, CompareOrHashT, KeyEq>;

  template <typename ValueT>
  using Map = absl::flat_hash_map<T, ValueT, CompareOrHashT, KeyEq>;

  using MapInt = Map<int>;
};

}  // namespace util::graph

#endif  // ORTOOLS_GRAPH_HASH_OR_TREE_CONTAINER_H_
