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

#ifndef ORTOOLS_SAT_CONSTRAINT_ENCODINGS_ENCODING_UTILS_H_
#define ORTOOLS_SAT_CONSTRAINT_ENCODINGS_ENCODING_UTILS_H_

#include <cstdint>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Sentinel literal representing unconditional mandatory presence (⊤).
inline constexpr int kNoLiteral = std::numeric_limits<int>::min();

// Upper magnitude bound used to avoid int64 overflow when constructing inferred
// scheduling interval start/size/end expressions.
inline constexpr int64_t kSafeIntervalBound = kint64max / 4;

// Marks variables (and their affine representatives) explicitly referenced by
// `context.WorkingModel().search_strategy()` so encoding cleanup preserves
// variables needed by fixed search strategies.
std::vector<bool> MarkSearchStrategyVariables(const PresolveContext& context);

// Task node `p = (var, presence_lit)` where `var` is a canonical start
// variable and `presence_lit == kNoLiteral` denotes mandatory presence (⊤).
struct TaskNode {
  int var;
  int presence_lit;

  bool operator<(const TaskNode& o) const {
    return std::tie(var, presence_lit) < std::tie(o.var, o.presence_lit);
  }
  bool operator==(const TaskNode& o) const = default;

  template <typename H>
  friend H AbslHashValue(H h, const TaskNode& n) {
    return H::combine(std::move(h), n.var, n.presence_lit);
  }
};

// Recovered scheduling interval `[var + offset, var + offset + size)` anchored
// at `node` in a clique. Items passed to the `Emit*()` functions have
// `size >= 1`; items extracted from existing intervals carry `SizeMin()`,
// which may be 0.
struct RecoveredInterval {
  int node_id;    // Caller-defined position in its clique (-1 if unused).
  TaskNode node;  // Start variable `var` and presence literal.
  int64_t offset;
  int64_t size;
};

// Clique of recovered scheduling intervals emitted as `kNoOverlap` /
// `kAllDiff` or already present in the model.
struct CoveredNoOverlapClique {
  std::vector<RecoveredInterval> items;
};

// Candidate linear equality `alpha * p_var + sum(c * b) == rhs` with at least
// two Boolean terms and one non-Boolean variable `p_var`.
struct LinearValueEqCandidate {
  int p_var = -1;
  int64_t alpha = 0;
  int64_t rhs = 0;
  std::vector<std::pair<int, int64_t>> bool_terms;
};

// Returns the item `[v + c, v + c + SizeMin)` of the interval constraint
// `interval_idx` (which must be a valid constraint index) if it is a
// `kInterval` with at most one enforcement literal (the presence literal, or
// `kNoLiteral`) and `start = 1 * v + c`; returns `std::nullopt` otherwise.
// `node_id` is set to -1.
std::optional<RecoveredInterval> ExtractUnitCoeffIntervalItem(
    const PresolveContext& context, int interval_idx);

// Indexes existing un-enforced `kNoOverlap`, unit-capacity `kCumulative` (all
// demands >= 1) and `kAllDiff` constraints, plus the groups emitted by the
// encoding passes, to avoid emitting duplicate cliques.
//
// Two kinds of groups are kept:
//   - interval groups (`no_overlap` / unit `cumulative`), keyed by
//     `TaskNode = (start var, presence literal)` ONLY: offsets and sizes are
//     dropped, so a covering group may be weaker than the queried clique;
//   - `all_diff` groups, keyed by `(var, offset)`.
class NoOverlapCoverageIndex {
 public:
  // Indexes the existing constraints of `context`. Call once, before any
  // `AddGroup()` / `AddAllDiffGroup()`.
  void Build(const PresolveContext& context);

  // Records a newly emitted interval group (offsets and sizes ignored).
  void AddGroup(absl::Span<const TaskNode> nodes);

  // Records a newly emitted `all_diff` over `var + offset` of every item.
  void AddAllDiffGroup(absl::Span<const RecoveredInterval> items);

  // Returns true iff some interval group contains every node of `nodes`
  // (`nodes.size() >= 2`), where an optional node `(v, l)` also matches the
  // mandatory key `(v, kNoLiteral)`. Offsets and sizes are IGNORED, so a true
  // result only means that a no-overlap on the same start variables exists,
  // possibly with shorter intervals or other offsets. It may be used to skip
  // a (likely duplicate) emission, but NEVER to justify removing a constraint
  // that requires the exact intervals.
  bool IsCliqueCovered(absl::Span<const TaskNode> nodes) const;

  // Returns true iff some `all_diff` group contains `var_i + o_i` for every
  // item with `o_i - items[i].offset` equal to a common constant. Then the
  // group is equivalent to `all_diff({var_i + items[i].offset})`, so a true
  // result is exact and may justify removals. Requires every item to be
  // mandatory with `size == 1` and `items.size() >= 2` to return true.
  bool IsUnitMandatoryCliqueCoveredByAllDiff(
      absl::Span<const RecoveredInterval> items) const;

 private:
  // Appends `group_id` to the key `(var, presence_lit)` (group ids are
  // increasing, so each list stays sorted and distinct).
  void RecordKey(int var, int presence_lit, int group_id);
  // Appends `(group_id, offset)` to `var`; keeps the first offset if `var`
  // appears twice in the same group.
  void RecordAllDiffKey(int var, int group_id, int64_t offset);
  // Returns true iff `node`, or its mandatory version `(var, kNoLiteral)`,
  // is in the interval group `group_id`.
  bool NodeInGroup(const TaskNode& node, int group_id) const;

  // `(var, presence_lit)` -> sorted interval group ids.
  absl::flat_hash_map<std::pair<int, int>, std::vector<int>> key_to_groups_;
  int next_group_id_ = 0;

  // Maps var -> list of (all_diff_group_id, offset) sorted by group id.
  absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>>
      all_diff_var_to_groups_;
  int next_all_diff_group_id_ = 0;
};

// Parses a linear constraint over `n >= 2` Booleans with `±1` coefficients
// (enforcement literals are not checked: callers filter them). Writing it as
// `Σ l_i ∈ [lo, hi]` over literals, appends the sorted distinct literals to
// `linear_exos` if `lo = hi = 1`, or to `linear_amos` if `hi = 1` and
// `lo <= 0` (`Σ l_i <= 1`), or if `lo = n - 1` and `hi >= n`
// (`Σ ¬l_i <= 1`, appended negated). Appends nothing otherwise.
void TryCollectLinearBooleanCardinality(
    const PresolveContext& context, const LinearConstraintProto& lin,
    std::vector<std::vector<int>>* linear_exos,
    std::vector<std::vector<int>>* linear_amos);

// Appends `lin` to `out` if it is an equality `alpha * p_var + sum(c_i * b_i)
// == rhs` with exactly one non-Boolean variable `p_var`, at least two Boolean
// terms and no fixed variable. Appends nothing otherwise.
void TryCollectLinearValueEq(const PresolveContext& context,
                             const LinearConstraintProto& lin,
                             std::vector<LinearValueEqCandidate>* out);

// Returns maximal cliques of size >= 3 of the graph induced by the `alive`
// nodes `comp` (a connected component, or all alive nodes). `adj[u]` lists
// `(neighbor, unused)` pairs; only alive neighbors are kept.
//   - If `comp` induces a complete graph, returns `{sorted(comp)}`.
//   - Otherwise runs the deterministic vertex-seeded greedy: edges `(u, v)`,
//     `u < v`, are scanned in lexicographic order; an edge seeds a clique iff
//     `u` or `v` was not an endpoint of an earlier seed, and the seed is
//     extended greedily (ascending) with the common neighbors adjacent to all
//     members. This yields at most `|comp|` distinct maximal cliques; some
//     edges may stay uncovered. The algorithm is mirrored by the Lean model
//     `findCliquesInComponent` (`EncodingUtils.lean`) and must stay in sync.
// Each clique is sorted. Returns {} if the accumulated work
// (`Σ_seeds |N(u)|`) exceeds `merge_no_overlap_work_limit` or the time limit
// is reached.
std::vector<std::vector<int>> FindCliquesInComponent(
    absl::Span<const int> comp,
    absl::Span<const std::vector<std::pair<int, int>>> adj,
    const std::vector<bool>& alive, double merge_no_overlap_work_limit,
    TimeLimit* time_limit);

// Returns true iff `size >= 1`, `max(0, max_x) - min(0, min_x)` is at most
// `kSafeIntervalBound` and, for every `x ∈ [min_x, max_x]`, the values `x`,
// `offset`, `offset + size`, `x + offset` and `x + offset + size` all stay
// within `[-kSafeIntervalBound, kSafeIntervalBound]` (so the interval
// `[x + offset, x + offset + size)` can be created without int64 overflow).
bool CanSafelyCreateInterval(int64_t min_x, int64_t max_x, int64_t offset,
                             int64_t size);

// Emits `all_diff({var_i + offset_i})` for the mandatory unit-size
// `comp_items` unless `IsUnitMandatoryCliqueCoveredByAllDiff()` reports an
// equivalent constraint; on emission records it in `coverage_index` and
// `emitted_cliques`. Either way, an equivalent `all_diff` holds afterwards.
void EmitAllDiffClique(absl::Span<const RecoveredInterval> comp_items,
                       NoOverlapCoverageIndex* coverage_index,
                       PresolveContext* context,
                       std::vector<CoveredNoOverlapClique>* emitted_cliques);

// Unconditionally emits one `kInterval` per item (enforced by its presence
// literal if any) plus one `kNoOverlap` over them, and records the group in
// `coverage_index` and `emitted_cliques`. Callers must have checked
// `CanSafelyCreateInterval()` for every item.
void EmitNoOverlapClique(absl::Span<const RecoveredInterval> comp_items,
                         absl::Span<const TaskNode> comp_nodes,
                         bool has_optional,
                         NoOverlapCoverageIndex* coverage_index,
                         PresolveContext* context,
                         std::vector<CoveredNoOverlapClique>* emitted_cliques);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CONSTRAINT_ENCODINGS_ENCODING_UTILS_H_
