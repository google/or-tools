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

#include "ortools/sat/constraint_encodings/encoding_utils.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "google/protobuf/repeated_field.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

std::vector<bool> MarkSearchStrategyVariables(const PresolveContext& context) {
  std::vector<bool> in_strategy(context.NumVariables(), false);
  const auto mark = [&](int ref) {
    const int var = PositiveRef(ref);
    in_strategy[var] = true;
    in_strategy[context.GetAffineRelation(var).representative] = true;
  };
  for (const DecisionStrategyProto& s :
       context.WorkingModel().search_strategy()) {
    for (const int r : s.variables()) mark(r);
    for (const LinearExpressionProto& e : s.exprs()) {
      for (const int r : e.vars()) mark(r);
    }
  }
  return in_strategy;
}

std::optional<RecoveredInterval> ExtractUnitCoeffIntervalItem(
    const PresolveContext& context, int interval_idx) {
  DCHECK_GE(interval_idx, 0);
  DCHECK_LT(interval_idx, context.NumConstraints());
  const ConstraintProto& interval_ct = context.Constraint(interval_idx);
  if (interval_ct.constraint_case() != ConstraintProto::kInterval ||
      interval_ct.enforcement_literal().size() > 1) {
    return std::nullopt;
  }
  const LinearExpressionProto& start = interval_ct.interval().start();
  if (start.vars().size() != 1 || start.coeffs(0) != 1) return std::nullopt;
  const int start_var = start.vars(0);
  DCHECK(RefIsPositive(start_var));
  const int presence_lit = interval_ct.enforcement_literal().empty()
                               ? kNoLiteral
                               : interval_ct.enforcement_literal(0);
  return RecoveredInterval{
      .node_id = -1,
      .node = TaskNode{.var = start_var, .presence_lit = presence_lit},
      .offset = start.offset(),
      .size = context.SizeMin(interval_idx),
  };
}

void NoOverlapCoverageIndex::RecordKey(int var, int presence_lit,
                                       int group_id) {
  std::vector<int>& groups = key_to_groups_[{var, presence_lit}];
  if (groups.empty() || groups.back() != group_id) {
    groups.push_back(group_id);
  }
}

void NoOverlapCoverageIndex::RecordAllDiffKey(int var, int group_id,
                                              int64_t offset) {
  std::vector<std::pair<int, int64_t>>& groups = all_diff_var_to_groups_[var];
  if (groups.empty() || groups.back().first != group_id) {
    groups.push_back({group_id, offset});
  }
}

void NoOverlapCoverageIndex::Build(const PresolveContext& context) {
  for (const int c : context.ConstraintsOfType(ConstraintProto::kAllDiff)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    const int group_id = next_all_diff_group_id_++;
    for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
      if (expr.vars().size() != 1 || expr.coeffs(0) != 1) continue;
      RecordAllDiffKey(expr.vars(0), group_id, expr.offset());
    }
  }

  const auto add_interval_group =
      [&](const google::protobuf::RepeatedField<int32_t>& intervals) {
        const int group_id = next_group_id_++;
        for (const int interval_idx : intervals) {
          const std::optional<RecoveredInterval> item =
              ExtractUnitCoeffIntervalItem(context, interval_idx);
          if (item.has_value()) {
            RecordKey(item->node.var, item->node.presence_lit, group_id);
          }
        }
      };

  for (const int c : context.ConstraintsOfType(ConstraintProto::kNoOverlap)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    add_interval_group(ct.no_overlap().intervals());
  }
  for (const int c : context.ConstraintsOfType(ConstraintProto::kCumulative)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    const CumulativeConstraintProto& cum = ct.cumulative();
    if (!cum.capacity().vars().empty() || cum.capacity().offset() != 1) {
      continue;
    }
    bool all_demands_unit_or_more = true;
    for (const LinearExpressionProto& demand : cum.demands()) {
      if (!demand.vars().empty() || demand.offset() < 1) {
        all_demands_unit_or_more = false;
        break;
      }
    }
    if (!all_demands_unit_or_more) continue;
    add_interval_group(cum.intervals());
  }
}

void NoOverlapCoverageIndex::AddGroup(absl::Span<const TaskNode> nodes) {
  const int group_id = next_group_id_++;
  for (const TaskNode& node : nodes) {
    RecordKey(node.var, node.presence_lit, group_id);
  }
}

void NoOverlapCoverageIndex::AddAllDiffGroup(
    absl::Span<const RecoveredInterval> items) {
  const int group_id = next_all_diff_group_id_++;
  for (const RecoveredInterval& item : items) {
    RecordAllDiffKey(item.node.var, group_id, item.offset);
  }
}

bool NoOverlapCoverageIndex::NodeInGroup(const TaskNode& node,
                                         int group_id) const {
  if (const auto it = key_to_groups_.find({node.var, node.presence_lit});
      it != key_to_groups_.end() &&
      std::binary_search(it->second.begin(), it->second.end(), group_id)) {
    return true;
  }
  if (node.presence_lit != kNoLiteral) {
    if (const auto it = key_to_groups_.find({node.var, kNoLiteral});
        it != key_to_groups_.end() &&
        std::binary_search(it->second.begin(), it->second.end(), group_id)) {
      return true;
    }
  }
  return false;
}

bool NoOverlapCoverageIndex::IsCliqueCovered(
    absl::Span<const TaskNode> nodes) const {
  if (nodes.size() < 2) return false;
  const auto check_candidates = [&](const std::vector<int>& candidates) {
    for (const int group_id : candidates) {
      bool all_covered = true;
      for (int i = 1; i < nodes.size(); ++i) {
        if (!NodeInGroup(nodes[i], group_id)) {
          all_covered = false;
          break;
        }
      }
      if (all_covered) return true;
    }
    return false;
  };
  if (const auto it =
          key_to_groups_.find({nodes[0].var, nodes[0].presence_lit});
      it != key_to_groups_.end() && check_candidates(it->second)) {
    return true;
  }
  if (nodes[0].presence_lit != kNoLiteral) {
    if (const auto it = key_to_groups_.find({nodes[0].var, kNoLiteral});
        it != key_to_groups_.end() && check_candidates(it->second)) {
      return true;
    }
  }
  return false;
}

bool NoOverlapCoverageIndex::IsUnitMandatoryCliqueCoveredByAllDiff(
    absl::Span<const RecoveredInterval> items) const {
  if (items.size() < 2) return false;
  std::vector<const std::vector<std::pair<int, int64_t>>*> var_groups(
      items.size());
  for (int i = 0; i < items.size(); ++i) {
    DCHECK_EQ(items[i].node.presence_lit, kNoLiteral);
    DCHECK_EQ(items[i].size, 1);
    const auto it = all_diff_var_to_groups_.find(items[i].node.var);
    if (it == all_diff_var_to_groups_.end()) return false;
    var_groups[i] = &it->second;
  }
  for (const auto& [group_id, offset0] : *var_groups[0]) {
    const int64_t delta = CapSub(offset0, items[0].offset);
    if (delta == kint64min || delta == kint64max) continue;
    bool all_match = true;
    for (int i = 1; i < items.size(); ++i) {
      const std::vector<std::pair<int, int64_t>>& vec = *var_groups[i];
      const auto it = std::lower_bound(
          vec.begin(), vec.end(), group_id,
          [](const std::pair<int, int64_t>& entry, int target_id) {
            return entry.first < target_id;
          });
      if (it == vec.end() || it->first != group_id ||
          CapSub(it->second, items[i].offset) != delta) {
        all_match = false;
        break;
      }
    }
    if (all_match) return true;
  }
  return false;
}

void TryCollectLinearBooleanCardinality(
    const PresolveContext& context, const LinearConstraintProto& lin,
    std::vector<std::vector<int>>* linear_exos,
    std::vector<std::vector<int>>* linear_amos) {
  if (lin.domain_size() != 2 || lin.vars_size() < 2) return;
  const int n = lin.vars_size();
  int num_neg = 0;
  std::vector<int> lits;
  lits.reserve(n);
  for (int i = 0; i < n; ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (!context.CanBeUsedAsLiteral(var) || std::abs(coeff) != 1) return;
    lits.push_back(coeff == 1 ? var : NegatedRef(var));
    if (coeff == -1) ++num_neg;
  }
  const int64_t lb = lin.domain(0);
  const int64_t ub = lin.domain(1);
  const int num_pos = n - num_neg;
  if (lb == 1 - num_neg && ub == 1 - num_neg) {
    gtl::STLSortAndRemoveDuplicates(&lits);
    linear_exos->push_back(std::move(lits));
  } else if (ub == 1 - num_neg && lb <= -num_neg) {
    gtl::STLSortAndRemoveDuplicates(&lits);
    linear_amos->push_back(std::move(lits));
  } else if (lb == num_pos - 1 && ub >= num_pos) {
    for (int& lit : lits) lit = NegatedRef(lit);
    gtl::STLSortAndRemoveDuplicates(&lits);
    linear_amos->push_back(std::move(lits));
  }
}

void TryCollectLinearValueEq(const PresolveContext& context,
                             const LinearConstraintProto& lin,
                             std::vector<LinearValueEqCandidate>* out) {
  if (lin.domain_size() != 2 || lin.domain(0) != lin.domain(1)) return;
  if (lin.vars_size() < 3) return;
  int p_var = -1;
  int64_t alpha = 0;
  std::vector<std::pair<int, int64_t>> bool_terms;
  bool_terms.reserve(lin.vars_size() - 1);
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (context.IsFixed(var) || coeff == 0) return;
    if (context.CanBeUsedAsLiteral(var)) {
      bool_terms.push_back({var, coeff});
    } else if (p_var == -1) {
      p_var = var;
      alpha = coeff;
    } else {
      return;
    }
  }
  if (p_var == -1 || bool_terms.size() < 2) return;
  out->push_back(LinearValueEqCandidate{
      .p_var = p_var,
      .alpha = alpha,
      .rhs = lin.domain(0),
      .bool_terms = std::move(bool_terms),
  });
}

std::vector<std::vector<int>> FindCliquesInComponent(
    absl::Span<const int> comp,
    absl::Span<const std::vector<std::pair<int, int>>> adj,
    const std::vector<bool>& alive, double merge_no_overlap_work_limit,
    TimeLimit* time_limit) {
  const int comp_size = comp.size();
  if (comp_size < 3) return {};

  // Sorted alive neighbors of every node of `comp` (global node indices).
  std::vector<int> sorted_comp(comp.begin(), comp.end());
  absl::c_sort(sorted_comp);
  absl::flat_hash_map<int, std::vector<int>> neighbors;
  neighbors.reserve(comp_size);
  int64_t num_edges_times_two = 0;
  for (const int u : sorted_comp) {
    std::vector<int>& n_u = neighbors[u];
    for (const auto& [v, _] : adj[u]) {
      if (alive[v]) n_u.push_back(v);
    }
    gtl::STLSortAndRemoveDuplicates(&n_u);
    num_edges_times_two += n_u.size();
  }
  if (num_edges_times_two ==
      static_cast<int64_t>(comp_size) * (comp_size - 1)) {
    return {std::move(sorted_comp)};
  }
  const auto has_edge = [&neighbors](int u, int v) {
    const std::vector<int>& n_u = neighbors.at(u);
    return std::binary_search(n_u.begin(), n_u.end(), v);
  };

  // Vertex-seeded greedy maximal cliques: each edge `(u, v)`, `u < v`, scanned
  // in lexicographic order, seeds `C = {u, v}` iff `u` or `v` was not yet the
  // endpoint of a previous seed (each seed marks at least one new vertex, so
  // there are at most `|comp|` seeds and the output size stays
  // O(|comp|^2)); duplicate cliques are dropped. `C` is then extended with
  // every common neighbor `w` of `u` and `v` (ascending) adjacent to all
  // current members, which makes it maximal: any `w` adjacent to all of the
  // final `C` was adjacent to all members when scanned. Edges whose two
  // endpoints were both seeds before may stay uncovered. Deterministic, and
  // mirrored exactly by `findCliquesInComponent` in `EncodingUtils.lean`:
  // do not change this algorithm without updating the Lean model.
  //
  // Work: each seed charges `|N(u)|` units (one scan of `N(u)`); the scan
  // also performs up to `|C|` binary searches per `w`.
  const int64_t work_limit = SafeDoubleToInt64(merge_no_overlap_work_limit);
  int64_t work = 0;
  absl::flat_hash_set<int> used;
  absl::flat_hash_set<std::vector<int>> emitted;
  std::vector<std::vector<int>> cliques;
  std::vector<int> clique;
  for (const int u : sorted_comp) {
    const std::vector<int>& n_u = neighbors.at(u);
    for (const int v : n_u) {
      if (v <= u || (used.contains(u) && used.contains(v))) continue;
      work += n_u.size();
      if (work > work_limit || time_limit->LimitReached()) return {};
      clique = {u, v};
      for (const int w : n_u) {
        if (w == v || !has_edge(v, w)) continue;
        bool adjacent_to_all = true;
        for (int k = 2; k < clique.size(); ++k) {
          if (!has_edge(clique[k], w)) {
            adjacent_to_all = false;
            break;
          }
        }
        if (adjacent_to_all) clique.push_back(w);
      }
      used.insert(u);
      used.insert(v);
      if (clique.size() < 3) continue;
      absl::c_sort(clique);
      if (emitted.insert(clique).second) cliques.push_back(clique);
    }
  }
  return cliques;
}

bool CanSafelyCreateInterval(int64_t min_x, int64_t max_x, int64_t offset,
                             int64_t size) {
  // `offset` and `end_offset` are checked to be in `[-kSafeIntervalBound,
  // kSafeIntervalBound]` (`kSafeIntervalBound = kint64max / 4`), but `min_x`
  // is only bounded from below, `max_x` only from above (callers pass
  // `min_x <= max_x`, but this is not checked) and `size` is unbounded, hence
  // the saturated `CapAdd()`s.
  if (min_x < -kSafeIntervalBound || max_x > kSafeIntervalBound) return false;
  if (std::max<int64_t>(0, max_x) - std::min<int64_t>(0, min_x) >
      kSafeIntervalBound) {
    return false;
  }
  if (size < 1 || offset < -kSafeIntervalBound || offset > kSafeIntervalBound) {
    return false;
  }
  const int64_t end_offset = CapAdd(offset, size);
  if (end_offset < -kSafeIntervalBound || end_offset > kSafeIntervalBound) {
    return false;
  }
  if (CapAdd(max_x, end_offset) > kSafeIntervalBound) return false;
  if (CapAdd(min_x, offset) < -kSafeIntervalBound) return false;
  return true;
}

void EmitAllDiffClique(absl::Span<const RecoveredInterval> comp_items,
                       NoOverlapCoverageIndex* coverage_index,
                       PresolveContext* context,
                       std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  if (coverage_index->IsUnitMandatoryCliqueCoveredByAllDiff(comp_items)) return;
  context->AddConstraint([&](ConstraintProto* new_ct) {
    AllDifferentConstraintProto* all_diff = new_ct->mutable_all_diff();
    for (const RecoveredInterval& item : comp_items) {
      LinearExpressionProto* expr = all_diff->add_exprs();
      expr->add_vars(item.node.var);
      expr->add_coeffs(1);
      if (item.offset != 0) expr->set_offset(item.offset);
    }
  });
  coverage_index->AddAllDiffGroup(comp_items);
  emitted_cliques->push_back(
      {std::vector<RecoveredInterval>(comp_items.begin(), comp_items.end())});
  context->UpdateRuleStats("all_diff: detected from linear constraints");
}

void EmitNoOverlapClique(absl::Span<const RecoveredInterval> comp_items,
                         absl::Span<const TaskNode> comp_nodes,
                         bool has_optional,
                         NoOverlapCoverageIndex* coverage_index,
                         PresolveContext* context,
                         std::vector<CoveredNoOverlapClique>* emitted_cliques) {
  std::vector<int> interval_indices;
  interval_indices.reserve(comp_items.size());
  for (const RecoveredInterval& item : comp_items) {
    const int interval_idx =
        context->AddConstraint([&](ConstraintProto* new_ct) {
          if (item.node.presence_lit != kNoLiteral) {
            new_ct->add_enforcement_literal(item.node.presence_lit);
          }
          IntervalConstraintProto* interval = new_ct->mutable_interval();
          interval->mutable_start()->add_vars(item.node.var);
          interval->mutable_start()->add_coeffs(1);
          if (item.offset != 0) {
            interval->mutable_start()->set_offset(item.offset);
          }
          interval->mutable_size()->set_offset(item.size);
          interval->mutable_end()->add_vars(item.node.var);
          interval->mutable_end()->add_coeffs(1);
          // No overflow: `CanSafelyCreateInterval()` was checked by the caller.
          interval->mutable_end()->set_offset(item.offset + item.size);
        });
    interval_indices.push_back(interval_idx);
  }
  context->AddConstraint([&](ConstraintProto* new_ct) {
    NoOverlapConstraintProto* no_overlap = new_ct->mutable_no_overlap();
    for (const int interval_idx : interval_indices) {
      no_overlap->add_intervals(interval_idx);
    }
  });
  coverage_index->AddGroup(comp_nodes);
  emitted_cliques->push_back(
      {std::vector<RecoveredInterval>(comp_items.begin(), comp_items.end())});
  context->UpdateRuleStats(
      has_optional ? "no_overlap: detected optional from linear constraints"
                   : "no_overlap: detected from linear constraints");
}

}  // namespace sat
}  // namespace operations_research
