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

#include "ortools/sat/constraint_encodings/detect_routes.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/graph/connected_components.h"
#include "ortools/sat/constraint_encodings/encoding_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

constexpr int64_t kMinInt64 = std::numeric_limits<int64_t>::min();
constexpr int64_t kMaxInt64 = std::numeric_limits<int64_t>::max();

// =============================================================================
// Shared helpers: degree groups.
// =============================================================================

// Returns true if no two literals in `literals` share the same variable. This
// rules out both duplicate literals and a literal appearing with its negation.
bool LiteralsHaveDistinctVariables(absl::Span<const int> literals) {
  std::vector<int> vars;
  vars.reserve(literals.size());
  for (const int lit : literals) vars.push_back(PositiveRef(lit));
  absl::c_sort(vars);
  return absl::c_adjacent_find(vars) == vars.end();
}

// Reference to one degree group of a `UnitConstraintCollector`.
struct GroupRef {
  bool is_exo;  // Index into `exos` if true, into `amos` otherwise.
  int index;

  bool operator<(const GroupRef& other) const {
    return std::tie(is_exo, index) < std::tie(other.is_exo, other.index);
  }
  bool operator==(const GroupRef& other) const = default;
};

// The degree groups ("exo" = exactly_one, "amo" = at_most_one) of the model.
struct UnitConstraintCollector {
  // Each group is a sorted list of >= 2 literals over distinct variables.
  std::vector<std::vector<int>> exos;
  std::vector<std::vector<int>> amos;
  // Literal -> increasing indices of the groups containing it. Only literals
  // passing the collection filter are indexed.
  absl::flat_hash_map<int, std::vector<int>> literal_to_exos;
  absl::flat_hash_map<int, std::vector<int>> literal_to_amos;

  absl::Span<const int> Group(GroupRef ref) const {
    return ref.is_exo ? exos[ref.index] : amos[ref.index];
  }
};

// Sorts `literals` and appends them to `groups`, indexing in
// `literal_to_groups` the literals passing `filter` (all if nullptr). No-op if
// there are fewer than 2 literals.
void AddUnitGroup(
    std::vector<int> literals, const absl::flat_hash_set<int>* filter,
    std::vector<std::vector<int>>* groups,
    absl::flat_hash_map<int, std::vector<int>>* literal_to_groups) {
  if (literals.size() < 2) return;
  DCHECK(LiteralsHaveDistinctVariables(literals));
  absl::c_sort(literals);
  const int group_index = groups->size();
  for (const int lit : literals) {
    if (filter == nullptr || filter->contains(lit)) {
      (*literal_to_groups)[lit].push_back(group_index);
    }
  }
  groups->push_back(std::move(literals));
}

// Collects the explicit `exactly_one` / `at_most_one` constraints and the
// unenforced unit-coefficient linear ones (see
// `TryCollectLinearBooleanCardinality()`) having at least one literal in
// `*filter` (or all of them if `filter == nullptr`).
UnitConstraintCollector CollectUnitConstraints(
    const PresolveContext& context, const absl::flat_hash_set<int>* filter) {
  UnitConstraintCollector unit;
  const auto matches_filter = [filter](absl::Span<const int> lits) {
    return filter == nullptr || absl::c_any_of(lits, [filter](int lit) {
             return filter->contains(lit);
           });
  };
  for (const int c : context.ConstraintsOfType(ConstraintProto::kExactlyOne)) {
    const auto& lits = context.Constraint(c).exactly_one().literals();
    if (!matches_filter(lits)) continue;
    AddUnitGroup(std::vector<int>(lits.begin(), lits.end()), filter, &unit.exos,
                 &unit.literal_to_exos);
  }
  for (const int c : context.ConstraintsOfType(ConstraintProto::kAtMostOne)) {
    const auto& lits = context.Constraint(c).at_most_one().literals();
    if (!matches_filter(lits)) continue;
    AddUnitGroup(std::vector<int>(lits.begin(), lits.end()), filter, &unit.amos,
                 &unit.literal_to_amos);
  }
  std::vector<std::vector<int>> linear_exos;
  std::vector<std::vector<int>> linear_amos;
  for (const int c : context.ConstraintsOfType(ConstraintProto::kLinear)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    linear_exos.clear();
    linear_amos.clear();
    TryCollectLinearBooleanCardinality(context, ct.linear(), &linear_exos,
                                       &linear_amos);
    for (std::vector<int>& lits : linear_exos) {
      if (!matches_filter(lits)) continue;
      AddUnitGroup(std::move(lits), filter, &unit.exos, &unit.literal_to_exos);
    }
    for (std::vector<int>& lits : linear_amos) {
      if (!matches_filter(lits)) continue;
      AddUnitGroup(std::move(lits), filter, &unit.amos, &unit.literal_to_amos);
    }
  }
  return unit;
}

// Returns the index of the unique group of `groups` (indexed by `lit_to_idxs`)
// containing all of the sorted, non-empty `literals` and no other literal over
// a variable of `internal_vars`, or -1 if there is none or several.
int FindUniquePartitionConstraint(
    absl::Span<const int> literals, absl::Span<const std::vector<int>> groups,
    const absl::flat_hash_map<int, std::vector<int>>& lit_to_idxs,
    const absl::flat_hash_set<int>& internal_vars) {
  DCHECK(!literals.empty());
  const auto it = lit_to_idxs.find(literals[0]);
  if (it == lit_to_idxs.end()) return -1;
  int result = -1;
  for (const int idx : it->second) {
    if (!std::includes(groups[idx].begin(), groups[idx].end(), literals.begin(),
                       literals.end())) {
      continue;
    }
    const bool has_other_internal_arc =
        absl::c_any_of(groups[idx], [&](int lit) {
          return internal_vars.contains(PositiveRef(lit)) &&
                 !std::binary_search(literals.begin(), literals.end(), lit);
        });
    if (has_other_internal_arc) continue;
    if (result != -1) return -1;
    result = idx;
  }
  return result;
}

// Returns true iff the groups satisfy the hypotheses of Lemma 2: same number
// of groups, identical literal multisets, and no literal repeated. All groups
// of `complete_side` must be exos; then all of `partial_side` are exos too.
bool VerifyClosedCountingPartition(
    absl::Span<const std::vector<int>> complete_side,
    absl::Span<const std::vector<int>> partial_side) {
  if (complete_side.size() != partial_side.size()) return false;
  std::vector<int> complete_lits;
  std::vector<int> partial_lits;
  for (const auto& c : complete_side) {
    complete_lits.insert(complete_lits.end(), c.begin(), c.end());
  }
  for (const auto& p : partial_side) {
    partial_lits.insert(partial_lits.end(), p.begin(), p.end());
  }
  if (complete_lits.size() != partial_lits.size()) return false;
  absl::c_sort(complete_lits);
  absl::c_sort(partial_lits);
  if (complete_lits != partial_lits) return false;
  // Every literal appears once in `complete_lits`, hence in `partial_lits`.
  return absl::c_adjacent_find(complete_lits) == complete_lits.end();
}

// =============================================================================
// MTZ routes stage, Step R1: strict precedences from linear constraints.
//
// Entering: the canonical model. Leaving: `MtzPrecedences`, e.g. for Example 1
// the arc (u_1, u_2, x_{1,2}) and the source row ρ.
// =============================================================================

// A strict precedence `lit => tail_var < head_var` between two rank variables.
struct PrecedenceArc {
  int tail_var;
  int head_var;
  int lit;

  bool operator<(const PrecedenceArc& other) const {
    return std::tie(tail_var, head_var, lit) <
           std::tie(other.tail_var, other.head_var, other.lit);
  }
  bool operator==(const PrecedenceArc& other) const = default;
};

// An unenforced MTZ row `lhs <= coeff * (v - u) + sum_b c_b * b <= rhs` (with
// one or two Boolean terms b) from which at least one precedence was
// extracted. In the header notation, u = u_i, v = u_j and coeff = c.
struct MtzLinearSource {
  int ct_index;
  int u;
  int v;
  int64_t coeff;       // > 0, coefficient of v (and -coeff is the one of u).
  int64_t lhs;         // kMinInt64 if unbounded.
  int64_t rhs;         // kMaxInt64 if unbounded.
  int num_bool_terms;  // 1 or 2.
  // (variable, coefficient); only the first `num_bool_terms` are meaningful.
  std::pair<int, int64_t> bool_terms[2];
};

// Output of Step R1.
struct MtzPrecedences {
  std::vector<PrecedenceArc> arcs;  // Sorted, without duplicates.
  std::vector<MtzLinearSource> sources;
  // Arc literal -> indices into `sources` of the rows implying its precedence.
  absl::flat_hash_map<int, std::vector<int>> lit_to_sources;
};

// Given `lit => lb <= c * (v - u) <= ub` with c > 0, appends the implied strict
// precedence (u < v if lb > 0, v < u if ub < 0) to `arcs`. Returns true iff a
// precedence was appended.
bool AddImpliedPrecedence(int u, int v, int lit, int64_t lb, int64_t ub,
                          std::vector<PrecedenceArc>* arcs) {
  if (lb > 0) {
    arcs->push_back({u, v, lit});
    return true;
  }
  if (ub < 0) {
    arcs->push_back({v, u, lit});
    return true;
  }
  return false;
}

// Parses `ct` (with a 2-value domain) as an unenforced MTZ row. Returns
// std::nullopt if it does not have exactly one non-Boolean variable with a
// positive coefficient, one with the opposite coefficient, and one or two
// Boolean terms.
std::optional<MtzLinearSource> ParseMtzRow(const PresolveContext& context,
                                           int ct_index) {
  const ConstraintProto& ct = context.Constraint(ct_index);
  const LinearConstraintProto& lin = ct.linear();
  if (HasEnforcementLiteral(ct) || lin.vars_size() < 3 || lin.vars_size() > 4) {
    return std::nullopt;
  }
  MtzLinearSource src = {.ct_index = ct_index,
                         .u = -1,
                         .v = -1,
                         .coeff = 0,
                         .lhs = lin.domain(0),
                         .rhs = lin.domain(1),
                         .num_bool_terms = 0,
                         .bool_terms = {}};
  int64_t c_u = 0;
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (context.CanBeUsedAsLiteral(var)) {
      if (src.num_bool_terms == 2) return std::nullopt;
      src.bool_terms[src.num_bool_terms++] = {var, coeff};
    } else if (coeff > 0 && src.v == -1) {
      src.v = var;
      src.coeff = coeff;
    } else if (coeff < 0 && src.u == -1) {
      src.u = var;
      c_u = coeff;
    } else {
      return std::nullopt;
    }
  }
  if (src.u == -1 || src.v == -1 || c_u + src.coeff != 0 ||
      src.num_bool_terms == 0) {
    return std::nullopt;
  }
  return src;
}

// For each Boolean term b of `src` and each polarity of b, derives
// `lit => lhs - b_term - other_max <= c * (v - u) <= rhs - b_term - other_min`
// where [other_min, other_max] is the range of the other Boolean term, and
// records the implied precedences. `src` is appended to `out->sources` iff at
// least one precedence was found. Infinite bounds stay infinite, and saturation
// can only loosen the finite ones, so the deductions stay valid.
void AddPrecedencesFromMtzRow(const MtzLinearSource& src, MtzPrecedences* out) {
  int source_index = -1;
  for (int i = 0; i < src.num_bool_terms; ++i) {
    const auto [b, c_b] = src.bool_terms[i];
    int64_t other_min = 0;
    int64_t other_max = 0;
    if (src.num_bool_terms == 2) {
      const int64_t c_other = src.bool_terms[1 - i].second;
      other_min = std::min<int64_t>(0, c_other);
      other_max = std::max<int64_t>(0, c_other);
    }
    for (const bool b_value : {true, false}) {
      const int lit = b_value ? b : NegatedRef(b);
      const int64_t b_term = b_value ? c_b : 0;
      const int64_t lb = src.lhs == kMinInt64
                             ? kMinInt64
                             : CapSub(CapSub(src.lhs, b_term), other_max);
      const int64_t ub = src.rhs == kMaxInt64
                             ? kMaxInt64
                             : CapSub(CapSub(src.rhs, b_term), other_min);
      if (!AddImpliedPrecedence(src.u, src.v, lit, lb, ub, &out->arcs)) {
        continue;
      }
      if (source_index == -1) {
        source_index = out->sources.size();
        out->sources.push_back(src);
      }
      out->lit_to_sources[lit].push_back(source_index);
    }
  }
}

// Step R1: scans the linear constraints with a 2-value domain for
// (a) `enf => lhs <= c * v - c * u <= rhs` with c > 0, and
// (b) unenforced MTZ rows (see `ParseMtzRow()`).
MtzPrecedences CollectMtzPrecedences(const PresolveContext& context) {
  MtzPrecedences result;
  for (const int c : context.ConstraintsOfType(ConstraintProto::kLinear)) {
    const ConstraintProto& ct = context.Constraint(c);
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;

    // Case (a). Canonical linear constraints have non-zero coefficients.
    if (ct.enforcement_literal().size() == 1) {
      if (lin.vars_size() != 2 || lin.coeffs(0) + lin.coeffs(1) != 0) {
        continue;
      }
      const bool first_positive = lin.coeffs(0) > 0;
      const int v = first_positive ? lin.vars(0) : lin.vars(1);
      const int u = first_positive ? lin.vars(1) : lin.vars(0);
      AddImpliedPrecedence(u, v, ct.enforcement_literal(0), lin.domain(0),
                           lin.domain(1), &result.arcs);
      continue;
    }

    // Case (b).
    const std::optional<MtzLinearSource> src = ParseMtzRow(context, c);
    if (src.has_value()) AddPrecedencesFromMtzRow(*src, &result);
  }
  gtl::STLSortAndRemoveDuplicates(&result.arcs);
  return result;
}

// =============================================================================
// MTZ routes stage, Steps R2 and R4: peeling and connected components.
//
// Entering: precedence arcs. Leaving: the connected components of the
// precedence graph after removing the rank variables that cannot lie on a
// cycle (no incoming or no outgoing precedence).
// =============================================================================

struct PeeledComponents {
  // Per component: its rank variables, in index order of first appearance.
  std::vector<std::vector<int>> component_vars;
  // Per component: its arcs, in input order.
  std::vector<std::vector<PrecedenceArc>> component_arcs;
};

// Iteratively removes variables without incoming or outgoing precedence
// (typically the depot copies of giant-tour formulations, whose arcs become
// depot arcs in Step R5) and returns the connected components of the remaining
// precedence graph.
PeeledComponents PeelAndFindComponents(absl::Span<const PrecedenceArc> arcs) {
  PeeledComponents result;
  if (arcs.empty()) return result;

  absl::flat_hash_map<int, int> var_to_index;
  std::vector<int> index_to_var;
  const auto get_index = [&](int var) {
    const auto [it, inserted] = var_to_index.insert({var, index_to_var.size()});
    if (inserted) index_to_var.push_back(var);
    return it->second;
  };
  const int num_arcs = arcs.size();
  std::vector<int> arc_tail(num_arcs);
  std::vector<int> arc_head(num_arcs);
  for (int a = 0; a < num_arcs; ++a) {
    arc_tail[a] = get_index(arcs[a].tail_var);
    arc_head[a] = get_index(arcs[a].head_var);
  }
  const int num_indices = index_to_var.size();
  std::vector<int> in_degree(num_indices, 0);
  std::vector<int> out_degree(num_indices, 0);
  std::vector<std::vector<int>> index_to_arcs(num_indices);
  for (int a = 0; a < num_arcs; ++a) {
    ++out_degree[arc_tail[a]];
    ++in_degree[arc_head[a]];
    index_to_arcs[arc_tail[a]].push_back(a);
    index_to_arcs[arc_head[a]].push_back(a);
  }
  std::vector<bool> index_is_removed(num_indices, false);
  std::vector<bool> arc_is_removed(num_arcs, false);
  std::vector<int> to_remove;
  const auto maybe_remove = [&](int index) {
    if (index_is_removed[index]) return;
    if (in_degree[index] > 0 && out_degree[index] > 0) return;
    index_is_removed[index] = true;
    to_remove.push_back(index);
  };
  for (int index = 0; index < num_indices; ++index) maybe_remove(index);
  while (!to_remove.empty()) {
    const int index = to_remove.back();
    to_remove.pop_back();
    for (const int a : index_to_arcs[index]) {
      if (arc_is_removed[a]) continue;
      arc_is_removed[a] = true;
      --out_degree[arc_tail[a]];
      --in_degree[arc_head[a]];
      maybe_remove(arc_tail[a]);
      maybe_remove(arc_head[a]);
    }
  }
  DenseConnectedComponentsFinder cc_finder;
  cc_finder.SetNumberOfNodes(num_indices);
  bool has_surviving_arc = false;
  for (int a = 0; a < num_arcs; ++a) {
    if (arc_is_removed[a]) continue;
    cc_finder.AddEdge(arc_tail[a], arc_head[a]);
    has_surviving_arc = true;
  }
  if (!has_surviving_arc) return result;

  const std::vector<int> index_to_component = cc_finder.GetComponentIds();
  const int num_components = 1 + *absl::c_max_element(index_to_component);
  result.component_vars.resize(num_components);
  for (int index = 0; index < num_indices; ++index) {
    if (index_is_removed[index]) continue;
    result.component_vars[index_to_component[index]].push_back(
        index_to_var[index]);
  }
  result.component_arcs.resize(num_components);
  for (int a = 0; a < num_arcs; ++a) {
    if (arc_is_removed[a]) continue;
    result.component_arcs[index_to_component[arc_tail[a]]].push_back(arcs[a]);
  }
  return result;
}

// Returns the arcs of the components with at least 2 rank variables (the ones
// that can contain a cycle).
std::vector<PrecedenceArc> ArcsOfNonTrivialComponents(
    const PeeledComponents& peeled) {
  std::vector<PrecedenceArc> arcs;
  for (int comp = 0; comp < peeled.component_vars.size(); ++comp) {
    if (peeled.component_vars[comp].size() < 2) continue;
    arcs.insert(arcs.end(), peeled.component_arcs[comp].begin(),
                peeled.component_arcs[comp].end());
  }
  return arcs;
}

// =============================================================================
// MTZ routes stage, Step R5: one routes constraint per component.
//
// Entering: one peeled component (rank variables and internal arcs) and the
// degree groups. Leaving: either nothing, or a new `routes` constraint, its
// literal variables added to `used_vars`, and the MTZ rows replaced as in
// Lemma 1 (b).
// =============================================================================

// The customers of a component and their internal arc literals.
struct ComponentGraph {
  // Sorted rank variables; node_vars[i - 1] is u_i of customer i ∈ C.
  std::vector<int> node_vars;
  absl::flat_hash_map<int, int> var_to_node;
  // δ⁺(i) and δ⁻(i), sorted, indexed by node (entry 0 is empty).
  std::vector<std::vector<int>> out_literals;
  std::vector<std::vector<int>> in_literals;
  // Variables of the internal arc literals.
  absl::flat_hash_set<int> internal_vars;

  int num_nodes() const { return node_vars.size() + 1; }
};

// Builds the customers C (sorted by variable index for determinism) and
// δ⁺(i), δ⁻(i) of a component. Returns std::nullopt if two arcs join the same
// ordered pair of customers (parallel internal arcs are not supported).
// `internal_arcs` must be sorted, so that parallel arcs are adjacent.
std::optional<ComponentGraph> BuildComponentGraph(
    std::vector<int> node_vars, absl::Span<const PrecedenceArc> internal_arcs) {
  DCHECK(absl::c_is_sorted(internal_arcs));
  ComponentGraph graph;
  absl::c_sort(node_vars);
  graph.node_vars = std::move(node_vars);
  for (int i = 0; i < graph.node_vars.size(); ++i) {
    graph.var_to_node[graph.node_vars[i]] = i + 1;
  }
  graph.out_literals.resize(graph.num_nodes());
  graph.in_literals.resize(graph.num_nodes());
  for (int a = 0; a < internal_arcs.size(); ++a) {
    const PrecedenceArc& arc = internal_arcs[a];
    if (a > 0 && arc.tail_var == internal_arcs[a - 1].tail_var &&
        arc.head_var == internal_arcs[a - 1].head_var) {
      return std::nullopt;
    }
    graph.out_literals[graph.var_to_node.at(arc.tail_var)].push_back(arc.lit);
    graph.in_literals[graph.var_to_node.at(arc.head_var)].push_back(arc.lit);
    graph.internal_vars.insert(PositiveRef(arc.lit));
  }
  for (int node = 1; node < graph.num_nodes(); ++node) {
    // Peeling guarantees that every customer has both kinds of arcs.
    DCHECK(!graph.out_literals[node].empty());
    DCHECK(!graph.in_literals[node].empty());
    absl::c_sort(graph.out_literals[node]);
    absl::c_sort(graph.in_literals[node]);
  }
  return graph;
}

// Degree group G⁺_i or G⁻_i matched to one side of a customer i.
struct DegreeMatch {
  GroupRef group = {.is_exo = false, .index = -1};
  std::vector<int> extras;  // Sorted: E⁺_i = G⁺_i \ δ⁺(i) or E⁻_i.
};

// Output of `MatchDegreeGroups()`.
struct DegreeGroupMatching {
  // Indexed by node (entry 0 is unused).
  std::vector<DegreeMatch> out_match;
  std::vector<DegreeMatch> in_match;
  absl::flat_hash_set<int> matched_exos;
  absl::flat_hash_set<int> matched_amos;
  bool has_out_amo = false;
  bool has_in_amo = false;
  std::vector<std::pair<int, int>> depot_out_arcs;  // (i, lit) for 0 -> i.
  std::vector<std::pair<int, int>> depot_in_arcs;   // (i, lit) for i -> 0.
  std::vector<std::pair<int, int>> self_loops;      // (i, lit) for i -> i.
};

// Matches the sorted `side_literals` (δ⁺(i) or δ⁻(i)) with the unique exo, or
// else the unique amo, containing them and no other internal arc literal (Lemma
// 1 (2)). Returns false if there is none, or if the group was already matched
// to another side. Otherwise fills `*match` and records the group.
bool MatchOneSide(absl::Span<const int> side_literals, bool outgoing,
                  const UnitConstraintCollector& unit,
                  const absl::flat_hash_set<int>& internal_vars,
                  DegreeGroupMatching* matching, DegreeMatch* match) {
  const int exo_idx = FindUniquePartitionConstraint(
      side_literals, unit.exos, unit.literal_to_exos, internal_vars);
  if (exo_idx != -1) {
    if (!matching->matched_exos.insert(exo_idx).second) return false;
    match->group = {.is_exo = true, .index = exo_idx};
  } else {
    const int amo_idx = FindUniquePartitionConstraint(
        side_literals, unit.amos, unit.literal_to_amos, internal_vars);
    if (amo_idx == -1 || !matching->matched_amos.insert(amo_idx).second) {
      return false;
    }
    match->group = {.is_exo = false, .index = amo_idx};
    (outgoing ? matching->has_out_amo : matching->has_in_amo) = true;
  }
  const absl::Span<const int> group = unit.Group(match->group);
  std::set_difference(group.begin(), group.end(), side_literals.begin(),
                      side_literals.end(), std::back_inserter(match->extras));
  return true;
}

// Matches G⁺_i and G⁻_i for every customer and classifies the extra literals
// with the self-loop rule of Lemma 1. Returns std::nullopt if a side cannot be
// matched, if a customer has several self-loop candidates, or if there is no
// depot arc in one direction.
std::optional<DegreeGroupMatching> MatchDegreeGroups(
    const ComponentGraph& graph, const UnitConstraintCollector& unit) {
  DegreeGroupMatching matching;
  matching.out_match.resize(graph.num_nodes());
  matching.in_match.resize(graph.num_nodes());
  for (int node = 1; node < graph.num_nodes(); ++node) {
    DegreeMatch& out = matching.out_match[node];
    DegreeMatch& in = matching.in_match[node];
    if (!MatchOneSide(graph.out_literals[node], /*outgoing=*/true, unit,
                      graph.internal_vars, &matching, &out) ||
        !MatchOneSide(graph.in_literals[node], /*outgoing=*/false, unit,
                      graph.internal_vars, &matching, &in)) {
      return std::nullopt;
    }
    std::vector<int> self_loop_literals;  // E⁺_i ∩ E⁻_i.
    absl::c_set_intersection(out.extras, in.extras,
                             std::back_inserter(self_loop_literals));
    if (self_loop_literals.size() > 1) return std::nullopt;
    for (const int lit : self_loop_literals) {
      matching.self_loops.push_back({node, lit});
    }
    for (const int lit : out.extras) {
      if (absl::c_linear_search(self_loop_literals, lit)) continue;
      matching.depot_in_arcs.push_back({node, lit});
    }
    for (const int lit : in.extras) {
      if (absl::c_linear_search(self_loop_literals, lit)) continue;
      matching.depot_out_arcs.push_back({node, lit});
    }
  }
  if (matching.depot_out_arcs.empty() || matching.depot_in_arcs.empty()) {
    return std::nullopt;
  }
  return matching;
}

// Returns true if a depot-arc variable is shared by two distinct customers
// (`node_a -> ... -> node_b`, `node_a != node_b`). This means that an internal
// arc whose precedence was simplified away (e.g. `linear: always true`) would
// be misclassified as parallel depot arcs; another rank-variable component
// (e.g. load instead of time) may still recover the full graph. Depot arcs of
// the same customer may share a variable (e.g. x_{0,i} = ¬x_{i,0}).
bool DepotArcsLinkTwoCustomers(const DegreeGroupMatching& matching) {
  absl::flat_hash_map<int, int> depot_in_var_to_node;
  depot_in_var_to_node.reserve(matching.depot_in_arcs.size());
  for (const auto& [node, lit] : matching.depot_in_arcs) {
    if (!depot_in_var_to_node.emplace(PositiveRef(lit), node).second) {
      return true;
    }
  }
  for (const auto& [node, lit] : matching.depot_out_arcs) {
    const auto it = depot_in_var_to_node.find(PositiveRef(lit));
    if (it != depot_in_var_to_node.end() && it->second != node) return true;
  }
  return false;
}

// Lemma 2 for a component where exactly one direction used an amo: the
// opposite (complete, all-exo) side plus a depot exo, and the partial side plus
// a depot exo or amo, must satisfy `VerifyClosedCountingPartition()`. Returns
// true iff the promotion is valid.
bool AmoSideIsClosedByCounting(const ComponentGraph& graph,
                               const DegreeGroupMatching& matching,
                               const UnitConstraintCollector& unit) {
  DCHECK_NE(matching.has_out_amo, matching.has_in_amo);
  const bool in_is_partial = matching.has_in_amo;
  std::vector<std::vector<int>> complete_side;
  std::vector<std::vector<int>> partial_side;
  for (int node = 1; node < graph.num_nodes(); ++node) {
    const DegreeMatch& complete =
        in_is_partial ? matching.out_match[node] : matching.in_match[node];
    const DegreeMatch& partial =
        in_is_partial ? matching.in_match[node] : matching.out_match[node];
    DCHECK(complete.group.is_exo);
    complete_side.push_back(unit.exos[complete.group.index]);
    const absl::Span<const int> partial_group = unit.Group(partial.group);
    partial_side.push_back(
        std::vector<int>(partial_group.begin(), partial_group.end()));
  }
  // The arcs leaving the depot (0 -> i) belong to the depot "out" group, and
  // the arcs entering it to the depot "in" group. The depot group on the
  // complete side must be an exo.
  std::vector<int> complete_depot_lits;
  std::vector<int> partial_depot_lits;
  for (const auto& [node, lit] :
       in_is_partial ? matching.depot_out_arcs : matching.depot_in_arcs) {
    complete_depot_lits.push_back(lit);
  }
  for (const auto& [node, lit] :
       in_is_partial ? matching.depot_in_arcs : matching.depot_out_arcs) {
    partial_depot_lits.push_back(lit);
  }
  if (complete_depot_lits.size() < 2 || partial_depot_lits.size() < 2) {
    return false;
  }
  absl::c_sort(complete_depot_lits);
  absl::c_sort(partial_depot_lits);
  const int complete_depot_exo =
      FindUniquePartitionConstraint(complete_depot_lits, unit.exos,
                                    unit.literal_to_exos, graph.internal_vars);
  if (complete_depot_exo == -1 ||
      matching.matched_exos.contains(complete_depot_exo)) {
    return false;
  }
  int partial_depot_idx = FindUniquePartitionConstraint(
      partial_depot_lits, unit.exos, unit.literal_to_exos, graph.internal_vars);
  const bool partial_depot_is_exo = partial_depot_idx != -1;
  if (!partial_depot_is_exo) {
    partial_depot_idx = FindUniquePartitionConstraint(
        partial_depot_lits, unit.amos, unit.literal_to_amos,
        graph.internal_vars);
  }
  if (partial_depot_idx == -1) return false;
  if (partial_depot_is_exo &&
      (matching.matched_exos.contains(partial_depot_idx) ||
       partial_depot_idx == complete_depot_exo)) {
    return false;
  }
  if (!partial_depot_is_exo &&
      matching.matched_amos.contains(partial_depot_idx)) {
    return false;
  }
  complete_side.push_back(unit.exos[complete_depot_exo]);
  partial_side.push_back(partial_depot_is_exo ? unit.exos[partial_depot_idx]
                                              : unit.amos[partial_depot_idx]);
  return VerifyClosedCountingPartition(complete_side, partial_side);
}

// Groups the (node, literal) `depot_arcs` by node. A node with several parallel
// depot arcs (e.g. arcs to several end-depot copies in a giant-tour model) gets
// a new literal `agg <=> OR(literals)`, which is also their sum since they all
// belong to the same degree group (Lemma 1 (a)). Returns one (node, literal)
// per node, sorted by node.
std::vector<std::pair<int, int>> CollapseParallelDepotArcs(
    PresolveContext* context,
    absl::Span<const std::pair<int, int>> depot_arcs) {
  absl::btree_map<int, std::vector<int>> node_to_literals;
  for (const auto& [node, lit] : depot_arcs) {
    node_to_literals[node].push_back(lit);
  }
  std::vector<std::pair<int, int>> collapsed;
  collapsed.reserve(node_to_literals.size());
  for (const auto& [node, literals] : node_to_literals) {
    if (literals.size() == 1) {
      collapsed.push_back({node, literals[0]});
      continue;
    }
    const int agg = context->NewBoolVar("routes: depot arc aggregation");
    context->AddConstraint([&](ConstraintProto* ct) {
      BoolArgumentProto* bool_or = ct->mutable_bool_or();
      bool_or->add_literals(NegatedRef(agg));
      for (const int lit : literals) bool_or->add_literals(lit);
    });
    for (const int lit : literals) context->AddImplication(lit, agg);
    context->solution_crush().SetVarToClause(agg, literals);
    collapsed.push_back({node, agg});
  }
  return collapsed;
}

// Adds the `routes` constraint of Lemma 1 (a): internal arcs, collapsed depot
// arcs and self-loops.
void AddRoutesConstraint(PresolveContext* context, const ComponentGraph& graph,
                         absl::Span<const PrecedenceArc> internal_arcs,
                         const DegreeGroupMatching& matching) {
  const std::vector<std::pair<int, int>> collapsed_out =
      CollapseParallelDepotArcs(context, matching.depot_out_arcs);
  const std::vector<std::pair<int, int>> collapsed_in =
      CollapseParallelDepotArcs(context, matching.depot_in_arcs);
  context->AddConstraint([&](ConstraintProto* new_ct) {
    RoutesConstraintProto* routes = new_ct->mutable_routes();
    const auto add_arc = [routes](int tail, int head, int lit) {
      routes->add_tails(tail);
      routes->add_heads(head);
      routes->add_literals(lit);
    };
    for (const PrecedenceArc& arc : internal_arcs) {
      add_arc(graph.var_to_node.at(arc.tail_var),
              graph.var_to_node.at(arc.head_var), arc.lit);
    }
    for (const auto& [node, lit] : collapsed_out) add_arc(0, node, lit);
    for (const auto& [node, lit] : collapsed_in) add_arc(node, 0, lit);
    for (const auto& [node, lit] : matching.self_loops) {
      add_arc(node, node, lit);
    }
  });
  context->UpdateRuleStats("routes: detected from linear and mtz");
}

// -----------------------------------------------------------------------------
// Lemma 1 (b): enforced linear constraints from the MTZ rows.
// -----------------------------------------------------------------------------

// Endpoints (tail_var, head_var) of the internal arcs, keyed by arc literal.
using ArcEndpoints = absl::flat_hash_map<int, std::pair<int, int>>;

// Returns the literal of variable `b_var` (in either polarity) that is an
// internal arc literal, or std::nullopt if none is.
std::optional<int> FindMtzArcLiteral(const ArcEndpoints& lit_to_endpoints,
                                     int b_var) {
  if (lit_to_endpoints.contains(b_var)) return b_var;
  const int neg = NegatedRef(b_var);
  if (lit_to_endpoints.contains(neg)) return neg;
  return std::nullopt;
}

// Emits `[enf_lit] => lb <= src.coeff * (src.v - src.u) <= ub`, dropping each
// bound already implied by Δ = [min_diff, max_diff], unless both are implied.
void AddEnforcedDifferenceConstraint(PresolveContext* context,
                                     const MtzLinearSource& src, int enf_lit,
                                     int64_t lb, int64_t ub, int64_t min_diff,
                                     int64_t max_diff) {
  if (lb <= min_diff) lb = kMinInt64;
  if (ub >= max_diff) ub = kMaxInt64;
  if (lb == kMinInt64 && ub == kMaxInt64) return;
  context->AddConstraint([&](ConstraintProto* new_ct) {
    new_ct->add_enforcement_literal(enf_lit);
    LinearConstraintProto* lin = new_ct->mutable_linear();
    lin->add_vars(src.v);
    lin->add_coeffs(src.coeff);
    lin->add_vars(src.u);
    lin->add_coeffs(-src.coeff);
    lin->add_domain(lb);
    lin->add_domain(ub);
  });
  context->UpdateRuleStats("routes: added enforced linear from mtz");
}

// Returns true iff the row `src` holds for every value of c * (v - u) in
// Δ = [min_diff, max_diff] when its arc literals are all false, i.e. when its
// Boolean terms sum to `false_term` (f in Lemma 1 (b)). The overflow
// precondition of the row guarantees that the sums below fit in int64.
bool MtzSourceIsTriviallySatisfied(const MtzLinearSource& src, int64_t min_diff,
                                   int64_t max_diff, int64_t false_term) {
  if (src.lhs != kMinInt64 && min_diff + false_term < src.lhs) return false;
  if (src.rhs != kMaxInt64 && max_diff + false_term > src.rhs) return false;
  return true;
}

// Returns `bound - term`, keeping an infinite `bound` infinite. Saturation can
// only loosen a finite bound, so the result stays a valid bound.
int64_t ShiftBound(int64_t bound, int64_t term) {
  return AtMinOrMaxInt64(bound) ? bound : CapSub(bound, term);
}

// Lemma 1 (b) for a 3-term row: emits the enforced constraint of its arc
// literal and removes the row when it is trivially satisfied otherwise.
void ReplaceThreeTermMtzRow(PresolveContext* context,
                            const MtzLinearSource& src,
                            const ArcEndpoints& lit_to_endpoints,
                            int64_t min_diff, int64_t max_diff) {
  const auto [b_var, c_b] = src.bool_terms[0];
  const std::optional<int> lit = FindMtzArcLiteral(lit_to_endpoints, b_var);
  if (!lit.has_value()) return;
  const int64_t true_term = RefIsPositive(*lit) ? c_b : 0;
  AddEnforcedDifferenceConstraint(
      context, src, *lit, ShiftBound(src.lhs, true_term),
      ShiftBound(src.rhs, true_term), min_diff, max_diff);
  const int64_t false_term = RefIsPositive(*lit) ? 0 : c_b;
  if (!MtzSourceIsTriviallySatisfied(src, min_diff, max_diff, false_term)) {
    return;
  }
  context->ClearConstraint(src.ct_index);
  context->UpdateRuleStats("routes: removed redundant big-M mtz linear");
}

// Lemma 1 (b) for a 4-term row: emits the enforced constraint of each of its
// arc literals. If the two literals are opposite arcs (a -> b) and (b -> a),
// each enforced constraint assumes the other literal false (sound since
// `routes` forbids the 2-cycle) and the row is removed when trivially
// satisfied; otherwise the other Boolean term is taken at its loosest value
// and the row is kept.
void ReplaceLiftedMtzRow(PresolveContext* context, const MtzLinearSource& src,
                         const ArcEndpoints& lit_to_endpoints, int64_t min_diff,
                         int64_t max_diff) {
  const std::optional<int> lits[2] = {
      FindMtzArcLiteral(lit_to_endpoints, src.bool_terms[0].first),
      FindMtzArcLiteral(lit_to_endpoints, src.bool_terms[1].first)};
  const int64_t coeffs[2] = {src.bool_terms[0].second,
                             src.bool_terms[1].second};
  const bool opposite_arcs = lits[0].has_value() && lits[1].has_value() &&
                             lit_to_endpoints.at(*lits[0]).first ==
                                 lit_to_endpoints.at(*lits[1]).second &&
                             lit_to_endpoints.at(*lits[0]).second ==
                                 lit_to_endpoints.at(*lits[1]).first;
  for (int i = 0; i < 2; ++i) {
    if (!lits[i].has_value()) continue;
    const int64_t true_term = RefIsPositive(*lits[i]) ? coeffs[i] : 0;
    int64_t lb_term = true_term;
    int64_t ub_term = true_term;
    if (opposite_arcs) {
      // `lits[i] == 1` forces `lits[1 - i] == 0`.
      const int64_t other_false_term =
          RefIsPositive(*lits[1 - i]) ? 0 : coeffs[1 - i];
      lb_term += other_false_term;
      ub_term += other_false_term;
    } else {
      lb_term += std::max<int64_t>(0, coeffs[1 - i]);
      ub_term += std::min<int64_t>(0, coeffs[1 - i]);
    }
    AddEnforcedDifferenceConstraint(
        context, src, *lits[i], ShiftBound(src.lhs, lb_term),
        ShiftBound(src.rhs, ub_term), min_diff, max_diff);
  }
  if (!opposite_arcs) return;
  const int64_t false_term = (RefIsPositive(*lits[0]) ? 0 : coeffs[0]) +
                             (RefIsPositive(*lits[1]) ? 0 : coeffs[1]);
  if (!MtzSourceIsTriviallySatisfied(src, min_diff, max_diff, false_term)) {
    return;
  }
  context->ClearConstraint(src.ct_index);
  context->UpdateRuleStats("routes: removed redundant lifted mtz linear");
}

// Applies Lemma 1 (b) to the MTZ rows implying a precedence of
// `internal_arcs`: adds the enforced binary linear constraints and removes the
// rows that became redundant.
void EmitEnforcedLinearFromMtzSources(
    PresolveContext* context, absl::Span<const PrecedenceArc> internal_arcs,
    const MtzPrecedences& mtz) {
  ArcEndpoints lit_to_endpoints;
  lit_to_endpoints.reserve(internal_arcs.size());
  std::vector<int> source_indices;
  for (const PrecedenceArc& arc : internal_arcs) {
    lit_to_endpoints[arc.lit] = {arc.tail_var, arc.head_var};
    const auto it = mtz.lit_to_sources.find(arc.lit);
    if (it == mtz.lit_to_sources.end()) continue;
    source_indices.insert(source_indices.end(), it->second.begin(),
                          it->second.end());
  }
  gtl::STLSortAndRemoveDuplicates(&source_indices);

  for (const int src_idx : source_indices) {
    const MtzLinearSource& src = mtz.sources[src_idx];
    // The overflow precondition of canonical linear constraints bounds every
    // partial sum of the row's term ranges, so Δ = [min_diff, max_diff] and
    // the sums in `MtzSourceIsTriviallySatisfied()` fit in int64.
    DCHECK(!context->PossibleIntegerOverflow(
        context->Constraint(src.ct_index).linear().vars(),
        context->Constraint(src.ct_index).linear().coeffs()));
    const int64_t min_diff =
        src.coeff * (context->MinOf(src.v) - context->MaxOf(src.u));
    const int64_t max_diff =
        src.coeff * (context->MaxOf(src.v) - context->MinOf(src.u));
    if (src.num_bool_terms == 1) {
      ReplaceThreeTermMtzRow(context, src, lit_to_endpoints, min_diff,
                             max_diff);
    } else {
      ReplaceLiftedMtzRow(context, src, lit_to_endpoints, min_diff, max_diff);
    }
  }
}

// Step R5 for one peeled component. Returns true iff a `routes` constraint was
// added. `used_vars` contains the literal variables of the previously added
// `routes` constraints, and is updated.
bool TryAddRoutesForComponent(PresolveContext* context,
                              std::vector<int> node_vars,
                              absl::Span<const PrecedenceArc> internal_arcs,
                              const UnitConstraintCollector& unit,
                              const MtzPrecedences& mtz,
                              absl::flat_hash_set<int>* used_vars) {
  const std::optional<ComponentGraph> graph =
      BuildComponentGraph(std::move(node_vars), internal_arcs);
  if (!graph.has_value()) return false;
  const std::optional<DegreeGroupMatching> matching =
      MatchDegreeGroups(*graph, unit);
  if (!matching.has_value() || DepotArcsLinkTwoCustomers(*matching)) {
    return false;
  }

  // At least one direction must be all exos (Lemma 1 (3), Lemma 2).
  if (matching->has_out_amo && matching->has_in_amo) return false;
  if (matching->has_out_amo || matching->has_in_amo) {
    if (!AmoSideIsClosedByCounting(*graph, *matching, unit)) return false;
    context->UpdateRuleStats("routes: promoted at_most_one by counting");
  }

  // Do not reuse literal variables claimed by another `routes` constraint.
  std::vector<int> all_literals;
  for (const PrecedenceArc& arc : internal_arcs)
    all_literals.push_back(arc.lit);
  for (const auto* arcs : {&matching->self_loops, &matching->depot_in_arcs,
                           &matching->depot_out_arcs}) {
    for (const auto& [node, lit] : *arcs) all_literals.push_back(lit);
  }
  if (absl::c_any_of(all_literals, [used_vars](int lit) {
        return used_vars->contains(PositiveRef(lit));
      })) {
    return false;
  }
  for (const int lit : all_literals) used_vars->insert(PositiveRef(lit));

  AddRoutesConstraint(context, *graph, internal_arcs, *matching);
  EmitEnforcedLinearFromMtzSources(context, internal_arcs, mtz);
  return true;
}

// =============================================================================
// Positional stage, Steps P1-P2: transition implications.
//
// Entering: the model. Leaving: `TransitionIndex`, e.g. for Example 4 the 48
// premise pairs {z_{i,t}, z_{j,(t+1) mod 4}}, each with consequent {x_{i,j}}.
// =============================================================================

// Smallest grid size m (a circuit through at least 3 nodes).
constexpr int kMinGridSize = 3;

// Minimum number of distinct premise pairs of a grid: (m - 1) * m * (m - 1)
// for m = kMinGridSize in fixed-depot mode (Example 5). The pairs
// {z_{i,t}, z_{j,t+1}} are distinct for distinct (i, j, t).
constexpr int kMinNumTransitionPairs =
    (kMinGridSize - 1) * kMinGridSize * (kMinGridSize - 1);

// An implication `z_a ∧ z_b => w` with positive premises z_a <= z_b.
struct ThreeLitImplication {
  int z_a;
  int z_b;
  int w;
};

// Step P1: extracts `z_a ∧ z_b => w` (z_a, z_b positive) from size-3
// `bool_or` ¬z_a ∨ ¬z_b ∨ w, and from size-3 unenforced linear constraints over
// Boolean variables `z_a + z_b - w <= 1` or the equivalent
// `-z_a - z_b + w >= -1`.
std::vector<ThreeLitImplication> CollectThreeLitImplications(
    const PresolveContext& context) {
  std::vector<ThreeLitImplication> implications;
  const auto add = [&implications](int z_a, int z_b, int w) {
    implications.push_back({std::min(z_a, z_b), std::max(z_a, z_b), w});
  };
  for (const int c : context.ConstraintsOfType(ConstraintProto::kBoolOr)) {
    const auto& lits = context.Constraint(c).bool_or().literals();
    if (lits.size() != 3) continue;
    // Any literal can be the consequent; the premises must be positive.
    for (int pos_idx = 0; pos_idx < 3; ++pos_idx) {
      const int z_a = NegatedRef(lits[(pos_idx + 1) % 3]);
      const int z_b = NegatedRef(lits[(pos_idx + 2) % 3]);
      if (RefIsPositive(z_a) && RefIsPositive(z_b)) {
        add(z_a, z_b, lits[pos_idx]);
      }
    }
  }
  for (const int c : context.ConstraintsOfType(ConstraintProto::kLinear)) {
    const ConstraintProto& ct = context.Constraint(c);
    const LinearConstraintProto& lin = ct.linear();
    if (HasEnforcementLiteral(ct) || lin.domain_size() != 2 ||
        lin.vars_size() != 3) {
      continue;
    }
    bool all_unit_bool = true;
    for (int i = 0; i < 3; ++i) {
      if (!context.CanBeUsedAsLiteral(lin.vars(i)) ||
          std::abs(lin.coeffs(i)) != 1) {
        all_unit_bool = false;
        break;
      }
    }
    if (!all_unit_bool) continue;
    const int64_t lhs = lin.domain(0);
    const int64_t rhs = lin.domain(1);
    for (int con_idx = 0; con_idx < 3; ++con_idx) {
      const int p1 = (con_idx + 1) % 3;
      const int p2 = (con_idx + 2) % 3;
      if (lin.coeffs(p1) == 1 && lin.coeffs(p2) == 1 &&
          lin.coeffs(con_idx) == -1 && rhs == 1 && lhs <= -1) {
        add(lin.vars(p1), lin.vars(p2), lin.vars(con_idx));
      } else if (lin.coeffs(p1) == -1 && lin.coeffs(p2) == -1 &&
                 lin.coeffs(con_idx) == 1 && lhs == -1 && rhs >= 1) {
        add(lin.vars(p1), lin.vars(p2), lin.vars(con_idx));
      }
    }
  }
  return implications;
}

// Output of Step P2.
struct TransitionIndex {
  // Unordered premise pair (a, b), a <= b -> sorted, distinct consequents.
  absl::flat_hash_map<std::pair<int, int>, std::vector<int>>
      pair_to_consequents;
  absl::flat_hash_set<int> premise_vars;
  // Premise variables, consequents and their negations: the literals that can
  // belong to a grid line or to a degree group of an arc literal.
  absl::flat_hash_set<int> relevant_literals;

  // Returns the consequents of the unordered pair {za, zb}, or nullptr.
  const std::vector<int>* Find(int za, int zb) const {
    const auto it =
        pair_to_consequents.find({std::min(za, zb), std::max(za, zb)});
    return it == pair_to_consequents.end() ? nullptr : &it->second;
  }
};

// Step P2: indexes the implications by unordered premise pair.
TransitionIndex BuildTransitionIndex(
    absl::Span<const ThreeLitImplication> implications) {
  TransitionIndex index;
  for (const auto& [z_a, z_b, w] : implications) {
    index.pair_to_consequents[{z_a, z_b}].push_back(w);
    index.premise_vars.insert(z_a);
    index.premise_vars.insert(z_b);
    index.relevant_literals.insert(z_a);
    index.relevant_literals.insert(z_b);
    index.relevant_literals.insert(w);
    index.relevant_literals.insert(NegatedRef(w));
  }
  for (auto& [key, consequents] : index.pair_to_consequents) {
    gtl::STLSortAndRemoveDuplicates(&consequents);
  }
  return index;
}

// =============================================================================
// Positional stage, Steps P3-P4: permutation grids.
//
// Entering: degree groups over the relevant literals. Leaving: for a seed exo,
// a `PermutationGrid` (Lemma 3 (1)), e.g. for Example 4 the 4 row exos and the
// 4 column amos with cells[i][t] = z_{i,t}.
// =============================================================================

// Output of Step P3: the "lines", i.e. the degree groups of size >= 3 whose
// literals are all positive premise variables.
struct GridLineIndex {
  std::vector<int> seed_exos;  // Increasing exo indices.
  absl::flat_hash_map<int, std::vector<int>> z_to_exos;
  absl::flat_hash_map<int, std::vector<int>> z_to_amos;
};

// Step P3.
GridLineIndex IndexGridLines(const UnitConstraintCollector& unit,
                             const absl::flat_hash_set<int>& premise_vars) {
  GridLineIndex index;
  const auto is_line = [&](absl::Span<const int> lits) {
    return lits.size() >= kMinGridSize && absl::c_all_of(lits, [&](int lit) {
             return RefIsPositive(lit) && premise_vars.contains(lit);
           });
  };
  for (int i = 0; i < unit.exos.size(); ++i) {
    if (!is_line(unit.exos[i])) continue;
    index.seed_exos.push_back(i);
    for (const int z : unit.exos[i]) index.z_to_exos[z].push_back(i);
  }
  for (int i = 0; i < unit.amos.size(); ++i) {
    if (!is_line(unit.amos[i])) continue;
    for (const int z : unit.amos[i]) index.z_to_amos[z].push_back(i);
  }
  return index;
}

// An m x m grid of distinct literals (Lemma 3 (1)).
struct PermutationGrid {
  int m;
  // cells[r][c] is the unique literal of rows[r] ∩ cols[c].
  std::vector<std::vector<int>> cells;
  std::vector<GroupRef> rows;  // m exos parallel to the seed.
  std::vector<GroupRef> cols;  // m exos or amos orthogonal to the seed.
};

// Returns the unique line of size `m` containing `z` among the exos not in
// `used_exos` and different from `excluded_exo`, plus (if `include_amos`) the
// amos not in `used_amos`. Returns std::nullopt if there is none or several.
std::optional<GroupRef> FindUniqueLineOfSize(
    int z, int m, int excluded_exo, bool include_amos,
    const UnitConstraintCollector& unit, const GridLineIndex& lines,
    const absl::flat_hash_set<int>& used_exos,
    const absl::flat_hash_set<int>& used_amos) {
  std::optional<GroupRef> result;
  int num_matches = 0;
  if (const auto it = lines.z_to_exos.find(z); it != lines.z_to_exos.end()) {
    for (const int idx : it->second) {
      if (idx == excluded_exo || unit.exos[idx].size() != m ||
          used_exos.contains(idx)) {
        continue;
      }
      result = GroupRef{.is_exo = true, .index = idx};
      ++num_matches;
    }
  }
  if (include_amos) {
    if (const auto it = lines.z_to_amos.find(z); it != lines.z_to_amos.end()) {
      for (const int idx : it->second) {
        if (unit.amos[idx].size() != m || used_amos.contains(idx)) continue;
        result = GroupRef{.is_exo = false, .index = idx};
        ++num_matches;
      }
    }
  }
  if (num_matches != 1) return std::nullopt;
  return result;
}

// Step P4: builds the grid of `seed_exo`. Each literal of the seed selects its
// unique orthogonal line (exo or amo), these lines must be distinct, and each
// literal of the first orthogonal line selects its unique parallel exo line.
// Returns std::nullopt unless the m^2 pairwise intersections are distinct
// single literals.
std::optional<PermutationGrid> FindPermutationGrid(
    int seed_exo, const UnitConstraintCollector& unit,
    const GridLineIndex& lines, const absl::flat_hash_set<int>& used_exos,
    const absl::flat_hash_set<int>& used_amos) {
  PermutationGrid grid;
  grid.m = unit.exos[seed_exo].size();
  const int m = grid.m;
  for (const int z : unit.exos[seed_exo]) {
    const std::optional<GroupRef> col = FindUniqueLineOfSize(
        z, m, /*excluded_exo=*/seed_exo,
        /*include_amos=*/true, unit, lines, used_exos, used_amos);
    if (!col.has_value()) return std::nullopt;
    grid.cols.push_back(*col);
  }
  {
    std::vector<GroupRef> sorted_cols = grid.cols;
    absl::c_sort(sorted_cols);
    if (absl::c_adjacent_find(sorted_cols) != sorted_cols.end()) {
      return std::nullopt;
    }
  }
  const int excluded_exo = grid.cols[0].is_exo ? grid.cols[0].index : -1;
  for (const int w : unit.Group(grid.cols[0])) {
    const std::optional<GroupRef> row =
        FindUniqueLineOfSize(w, m, excluded_exo, /*include_amos=*/false, unit,
                             lines, used_exos, used_amos);
    if (!row.has_value()) return std::nullopt;
    grid.rows.push_back(*row);
  }

  grid.cells.assign(m, std::vector<int>(m, -1));
  absl::flat_hash_set<int> grid_vars;
  for (int r = 0; r < m; ++r) {
    const absl::Span<const int> row = unit.Group(grid.rows[r]);
    for (int c = 0; c < m; ++c) {
      const absl::Span<const int> col = unit.Group(grid.cols[c]);
      int num_common = 0;
      int common = -1;
      for (const int z : row) {
        if (!std::binary_search(col.begin(), col.end(), z)) continue;
        common = z;
        if (++num_common > 1) break;
      }
      if (num_common != 1 || !grid_vars.insert(common).second) {
        return std::nullopt;
      }
      grid.cells[r][c] = common;
    }
  }
  return grid;
}

// Returns z for grid node `node` at grid column `slot` (the columns of the
// orientation are the unordered steps).
int GridLiteral(const PermutationGrid& grid, bool transpose, int node,
                int slot) {
  return transpose ? grid.cells[slot][node] : grid.cells[node][slot];
}

// =============================================================================
// Positional stage, Steps P5-P7: circuit on a grid.
//
// Entering: a `PermutationGrid` and an orientation. Leaving: a
// `PositionalCircuit` satisfying Lemma 3 (2) and (3), or nothing.
// =============================================================================

// The slots (grid columns) in step order s_0, ..., s_{m-1}.
struct StepOrder {
  std::vector<int> slots;
  bool is_cyclic;
};

// Step P5: slot s2 can follow slot s1 iff every pair of distinct nodes
// (i at s1, j at s2) is a premise pair. Returns the Hamiltonian cycle (cyclic
// mode, when no slot has a single neighbor) or path (fixed-depot mode, exactly
// two slots with a single neighbor) of this relation, or std::nullopt.
std::optional<StepOrder> FindStepOrder(const PermutationGrid& grid,
                                       bool transpose,
                                       const TransitionIndex& transitions) {
  const int m = grid.m;
  std::vector<std::vector<int>> next_slot_candidates(m);
  for (int s1 = 0; s1 < m; ++s1) {
    for (int s2 = 0; s2 < m; ++s2) {
      if (s1 == s2) continue;
      bool all_pairs_linked = true;
      for (int i = 0; i < m && all_pairs_linked; ++i) {
        for (int j = 0; j < m; ++j) {
          if (i == j) continue;
          if (transitions.Find(GridLiteral(grid, transpose, i, s1),
                               GridLiteral(grid, transpose, j, s2)) ==
              nullptr) {
            all_pairs_linked = false;
            break;
          }
        }
      }
      if (all_pairs_linked) next_slot_candidates[s1].push_back(s2);
    }
  }

  int start_slot = 0;
  int num_endpoints = 0;  // Slots with a single neighbor.
  for (int s = 0; s < m; ++s) {
    if (next_slot_candidates[s].size() != 1) continue;
    start_slot = s;
    ++num_endpoints;
  }
  if (num_endpoints != 0 && num_endpoints != 2) return std::nullopt;
  StepOrder order = {.slots = {}, .is_cyclic = num_endpoints == 0};
  std::vector<bool> visited(m, false);
  int cur = start_slot;
  int prev = -1;
  while (true) {
    order.slots.push_back(cur);
    visited[cur] = true;
    int next = -1;
    for (const int neighbor : next_slot_candidates[cur]) {
      if (neighbor != prev && !visited[neighbor]) {
        next = neighbor;
        break;
      }
    }
    if (next == -1) break;
    prev = cur;
    cur = next;
  }
  if (order.slots.size() != m) return std::nullopt;
  if (order.is_cyclic &&
      !absl::c_linear_search(next_slot_candidates[order.slots.back()],
                             order.slots.front())) {
    return std::nullopt;
  }
  return order;
}

// A detected positional circuit (Lemma 3).
struct PositionalCircuit {
  int m = 0;
  bool is_cyclic = false;
  std::vector<std::vector<int>> z;        // z[i][t] = z_{i,t}.
  std::vector<std::vector<int>> arc_lit;  // x_{i,j} for i != j, -1 if i == j.
  // Fixed-depot mode only (empty otherwise): x_{D,i} and x_{i,D}.
  std::vector<int> depot_out;
  std::vector<int> depot_in;
};

// Step P6: x_{i,j} is the unique consequent common to the premise pairs
// {z_{i,t}, z_{j,t+1}} of all steps t with a successor (Lemma 3 (2)). Returns
// std::nullopt if some x_{i,j} is not unique, or if two arcs share a variable.
std::optional<std::vector<std::vector<int>>> ExtractArcLiterals(
    absl::Span<const std::vector<int>> z, bool is_cyclic,
    const TransitionIndex& transitions) {
  const int m = z.size();
  const int num_steps = is_cyclic ? m : m - 1;
  std::vector<std::vector<int>> arc_lit(m, std::vector<int>(m, -1));
  absl::flat_hash_set<int> arc_vars;
  for (int i = 0; i < m; ++i) {
    for (int j = 0; j < m; ++j) {
      if (i == j) continue;
      std::vector<int> common;
      for (int t = 0; t < num_steps; ++t) {
        const std::vector<int>* consequents =
            transitions.Find(z[i][t], z[j][(t + 1) % m]);
        if (consequents == nullptr) return std::nullopt;
        if (t == 0) {
          common = *consequents;
        } else {
          std::vector<int> next_common;
          absl::c_set_intersection(common, *consequents,
                                   std::back_inserter(next_common));
          common = std::move(next_common);
        }
        if (common.empty()) return std::nullopt;
      }
      if (common.size() != 1) return std::nullopt;
      arc_lit[i][j] = common[0];
    }
  }
  for (int i = 0; i < m; ++i) {
    for (int j = 0; j < m; ++j) {
      if (i == j) continue;
      if (!arc_vars.insert(PositiveRef(arc_lit[i][j])).second) {
        return std::nullopt;
      }
    }
  }
  return arc_lit;
}

// Returns the sorted out-literals (if `outgoing`) or in-literals of grid node
// `i`.
std::vector<int> SortedInternalArcLiterals(
    absl::Span<const std::vector<int>> arc_lit, int i, bool outgoing) {
  std::vector<int> lits;
  for (int j = 0; j < arc_lit.size(); ++j) {
    if (i == j) continue;
    lits.push_back(outgoing ? arc_lit[i][j] : arc_lit[j][i]);
  }
  absl::c_sort(lits);
  return lits;
}

// Returns true iff some degree group contains all the sorted `lits`.
bool SomeDegreeGroupContains(absl::Span<const int> lits,
                             const UnitConstraintCollector& unit) {
  DCHECK_GE(lits.size(), 2);
  const auto contained_in = [&](const auto& literal_to_groups,
                                absl::Span<const std::vector<int>> groups) {
    const auto it = literal_to_groups.find(lits[0]);
    if (it == literal_to_groups.end()) return false;
    return absl::c_any_of(it->second, [&](int idx) {
      return std::includes(groups[idx].begin(), groups[idx].end(), lits.begin(),
                           lits.end());
    });
  };
  return contained_in(unit.literal_to_exos, unit.exos) ||
         contained_in(unit.literal_to_amos, unit.amos);
}

// Step P7, cyclic mode: returns true iff Lemma 3 (3) holds, i.e. every node's
// out-literals and in-literals each lie in a degree group.
bool AllNodesHaveUnitDegreeGroups(absl::Span<const std::vector<int>> arc_lit,
                                  const UnitConstraintCollector& unit) {
  for (int i = 0; i < arc_lit.size(); ++i) {
    if (!SomeDegreeGroupContains(SortedInternalArcLiterals(arc_lit, i, true),
                                 unit) ||
        !SomeDegreeGroupContains(SortedInternalArcLiterals(arc_lit, i, false),
                                 unit)) {
      return false;
    }
  }
  return true;
}

// Implications `a => b` from size-2 `bool_or`, single-enforced `bool_and` and
// unit binary linear constraints (and their contrapositives), collected on
// first use. Later model changes are not reflected: they only touch the
// literals of already detected grids.
class LazyBinaryImplications {
 public:
  explicit LazyBinaryImplications(const PresolveContext& context)
      : context_(context) {}

  // Returns true iff a == b or `a => b` is a collected implication.
  bool Implies(int a, int b) {
    if (a == b) return true;
    if (!implications_.has_value()) Collect();
    return implications_->contains({a, b});
  }

 private:
  void Collect();

  const PresolveContext& context_;
  std::optional<absl::flat_hash_set<std::pair<int, int>>> implications_;
};

void LazyBinaryImplications::Collect() {
  implications_.emplace();
  const auto add = [this](int a, int b) {
    implications_->insert({a, b});
    implications_->insert({NegatedRef(b), NegatedRef(a)});
  };
  for (const int c : context_.ConstraintsOfType(ConstraintProto::kBoolOr)) {
    const auto& lits = context_.Constraint(c).bool_or().literals();
    if (lits.size() == 2) add(NegatedRef(lits[0]), lits[1]);
  }
  for (const int c : context_.ConstraintsOfType(ConstraintProto::kBoolAnd)) {
    const ConstraintProto& ct = context_.Constraint(c);
    if (ct.enforcement_literal_size() != 1) continue;
    for (const int lit : ct.bool_and().literals()) {
      add(ct.enforcement_literal(0), lit);
    }
  }
  for (const int c : context_.ConstraintsOfType(ConstraintProto::kLinear)) {
    const ConstraintProto& ct = context_.Constraint(c);
    const LinearConstraintProto& lin = ct.linear();
    if (HasEnforcementLiteral(ct) || lin.domain_size() != 2 ||
        lin.vars_size() != 2 || !context_.CanBeUsedAsLiteral(lin.vars(0)) ||
        !context_.CanBeUsedAsLiteral(lin.vars(1))) {
      continue;
    }
    // `x - y <= 0` (x => y), or `-x + y >= 0` (x => y with swapped order).
    if (lin.coeffs(0) == 1 && lin.coeffs(1) == -1 && lin.domain(1) == 0 &&
        lin.domain(0) <= -1) {
      add(lin.vars(0), lin.vars(1));
    } else if (lin.coeffs(0) == -1 && lin.coeffs(1) == 1 &&
               lin.domain(0) == 0 && lin.domain(1) >= 1) {
      add(lin.vars(1), lin.vars(0));
    }
  }
}

// Fixed-depot mode, Lemma 3 (3) for one side of a node: finds a degree group
// (exos first, then amos) made of the sorted `internal_lits` plus one extra
// literal that is `z_lit` or implied by it. Returns this depot literal, or
// std::nullopt.
std::optional<int> FindDepotLiteral(absl::Span<const int> internal_lits,
                                    int z_lit,
                                    const UnitConstraintCollector& unit,
                                    LazyBinaryImplications* implications) {
  DCHECK_GE(internal_lits.size(), 2);
  const auto extra_literal =
      [&](absl::Span<const int> group) -> std::optional<int> {
    if (group.size() != internal_lits.size() + 1 ||
        !std::includes(group.begin(), group.end(), internal_lits.begin(),
                       internal_lits.end())) {
      return std::nullopt;
    }
    std::vector<int> diff;
    std::set_difference(group.begin(), group.end(), internal_lits.begin(),
                        internal_lits.end(), std::back_inserter(diff));
    DCHECK_EQ(diff.size(), 1);
    if (!implications->Implies(z_lit, diff[0])) return std::nullopt;
    return diff[0];
  };
  for (const bool use_exos : {true, false}) {
    const auto& literal_to_groups =
        use_exos ? unit.literal_to_exos : unit.literal_to_amos;
    const auto it = literal_to_groups.find(internal_lits[0]);
    if (it == literal_to_groups.end()) continue;
    for (const int idx : it->second) {
      const std::optional<int> extra =
          extra_literal(use_exos ? unit.exos[idx] : unit.amos[idx]);
      if (extra.has_value()) return extra;
    }
  }
  return std::nullopt;
}

// Step P7, fixed-depot mode: fills `circuit->depot_in[i]` (from the out-group
// of i and z_{i,m-1}) and `circuit->depot_out[i]` (from the in-group of i and
// z_{i,0}). Returns false if some depot literal is not found.
bool FindDepotArcLiterals(const UnitConstraintCollector& unit,
                          LazyBinaryImplications* implications,
                          PositionalCircuit* circuit) {
  const int m = circuit->m;
  circuit->depot_out.assign(m, -1);
  circuit->depot_in.assign(m, -1);
  for (int i = 0; i < m; ++i) {
    const std::optional<int> depot_in = FindDepotLiteral(
        SortedInternalArcLiterals(circuit->arc_lit, i, /*outgoing=*/true),
        circuit->z[i][m - 1], unit, implications);
    if (!depot_in.has_value()) return false;
    const std::optional<int> depot_out = FindDepotLiteral(
        SortedInternalArcLiterals(circuit->arc_lit, i, /*outgoing=*/false),
        circuit->z[i][0], unit, implications);
    if (!depot_out.has_value()) return false;
    circuit->depot_in[i] = *depot_in;
    circuit->depot_out[i] = *depot_out;
  }
  return true;
}

// Steps P5-P7 for one orientation of `grid`. In fixed-depot mode, both
// directions of the step path are tried.
std::optional<PositionalCircuit> FindCircuitOnGrid(
    const PermutationGrid& grid, bool transpose,
    const TransitionIndex& transitions, const UnitConstraintCollector& unit,
    LazyBinaryImplications* implications) {
  std::optional<StepOrder> order = FindStepOrder(grid, transpose, transitions);
  if (!order.has_value()) return std::nullopt;
  const int m = grid.m;
  for (const bool reverse : {false, true}) {
    if (reverse && order->is_cyclic) break;
    if (reverse) absl::c_reverse(order->slots);
    PositionalCircuit circuit;
    circuit.m = m;
    circuit.is_cyclic = order->is_cyclic;
    circuit.z.assign(m, std::vector<int>(m));
    for (int i = 0; i < m; ++i) {
      for (int t = 0; t < m; ++t) {
        circuit.z[i][t] = GridLiteral(grid, transpose, i, order->slots[t]);
      }
    }
    std::optional<std::vector<std::vector<int>>> arc_lit =
        ExtractArcLiterals(circuit.z, circuit.is_cyclic, transitions);
    if (!arc_lit.has_value()) continue;
    circuit.arc_lit = *std::move(arc_lit);
    if (circuit.is_cyclic) {
      if (!AllNodesHaveUnitDegreeGroups(circuit.arc_lit, unit)) continue;
    } else if (!FindDepotArcLiterals(unit, implications, &circuit)) {
      continue;
    }
    return circuit;
  }
  return std::nullopt;
}

// =============================================================================
// Positional stage, Step P8: circuit emission and grid removal (Lemma 3 (b)).
//
// Entering: a `PositionalCircuit`. Leaving: a new `circuit` constraint and, if
// the grid literals are used only by grid constraints, these literals removed
// and their postsolve reconstruction in the mapping model (Example 4: 16
// literals and 56 constraints removed).
// =============================================================================

// Adds the `circuit` constraint of Lemma 3 (a).
void AddCircuitConstraint(const PositionalCircuit& circuit,
                          PresolveContext* context) {
  const int m = circuit.m;
  // In fixed-depot mode, grid node i is circuit node i + 1.
  const int shift = circuit.is_cyclic ? 0 : 1;
  context->AddConstraint([&](ConstraintProto* new_ct) {
    CircuitConstraintProto* proto = new_ct->mutable_circuit();
    const auto add_arc = [proto](int tail, int head, int lit) {
      proto->add_tails(tail);
      proto->add_heads(head);
      proto->add_literals(lit);
    };
    for (int i = 0; i < m; ++i) {
      if (!circuit.is_cyclic) {
        add_arc(0, i + 1, circuit.depot_out[i]);
        add_arc(i + 1, 0, circuit.depot_in[i]);
      }
      for (int j = 0; j < m; ++j) {
        if (i == j) continue;
        add_arc(i + shift, j + shift, circuit.arc_lit[i][j]);
      }
    }
  });
  context->UpdateRuleStats("circuit: detected from positional matrix");
}

// Position of each grid literal, and the sorted rows (per node) and columns
// (per step) of the grid.
struct GridLiteralIndex {
  absl::flat_hash_map<int, std::pair<int, int>> z_to_node_step;
  std::vector<std::vector<int>> sorted_rows;  // sorted_rows[i] = {z_{i,*}}.
  std::vector<std::vector<int>> sorted_cols;  // sorted_cols[t] = {z_{*,t}}.
};

// Returns the index of the grid literals if they are all removable: positive,
// still used, unfixed [0, 1] representatives, and not in the search strategy.
std::optional<GridLiteralIndex> IndexRemovableGridLiterals(
    const PositionalCircuit& circuit, const PresolveContext& context) {
  const int m = circuit.m;
  const std::vector<bool> in_strategy = MarkSearchStrategyVariables(context);
  GridLiteralIndex index;
  index.z_to_node_step.reserve(m * m);
  index.sorted_rows.resize(m);
  index.sorted_cols.resize(m);
  for (int i = 0; i < m; ++i) {
    for (int t = 0; t < m; ++t) {
      const int z = circuit.z[i][t];
      if (context.VariableIsNotUsedAnymore(z) ||
          !context.VariableIsUnfixedRepresentative(z) ||
          context.DomainOf(z) != Domain(0, 1) || in_strategy[z]) {
        return std::nullopt;
      }
      index.z_to_node_step.emplace(z, std::pair<int, int>{i, t});
      index.sorted_rows[i].push_back(z);
      index.sorted_cols[t].push_back(z);
    }
  }
  for (int k = 0; k < m; ++k) {
    absl::c_sort(index.sorted_rows[k]);
    absl::c_sort(index.sorted_cols[k]);
  }
  return index;
}

// Recognizes the constraints allowed on grid literals by Lemma 3 (b).
class GridConstraintMatcher {
 public:
  GridConstraintMatcher(const PositionalCircuit& circuit,
                        const GridLiteralIndex& index)
      : circuit_(circuit), index_(index) {}

  // Returns true iff `ct` is a row/column constraint, a pairwise conflict in a
  // row or column, a transition clause of Lemma 3 (2), or (fixed-depot mode) a
  // depot implication of Lemma 3 (3).
  bool IsGridConstraint(const ConstraintProto& ct) const;

 private:
  // Returns true iff all literals are grid literals (positive ones if
  // `positive_only`) of a single row or of a single column.
  bool InOneRowOrColumn(absl::Span<const int> lits, bool positive_only) const;

  // Returns true iff `lits` is exactly one full row or column.
  bool IsFullRowOrColumn(absl::Span<const int> lits) const;

  // Returns true iff `z_a ∧ z_b => c_lit` is a transition of Lemma 3 (2), in
  // either order of the premises.
  bool IsTransition(int z_a, int z_b, int c_lit) const;

  // Returns true iff `z_var => target_lit` is a depot implication
  // z_{i,0} => x_{D,i} or z_{i,m-1} => x_{i,D} (fixed-depot mode only).
  bool IsDepotImplication(int z_var, int target_lit) const;

  bool IsGridBoolAnd(const ConstraintProto& ct) const;
  bool IsGridBoolOr(const ConstraintProto& ct) const;
  bool IsGridLinear(const ConstraintProto& ct) const;

  const PositionalCircuit& circuit_;
  const GridLiteralIndex& index_;
};

bool GridConstraintMatcher::InOneRowOrColumn(absl::Span<const int> lits,
                                             bool positive_only) const {
  // -2: not set yet; -1: not common to all literals.
  int common_node = -2;
  int common_step = -2;
  for (const int lit : lits) {
    if (positive_only && !RefIsPositive(lit)) return false;
    const auto it = index_.z_to_node_step.find(PositiveRef(lit));
    if (it == index_.z_to_node_step.end()) return false;
    const auto [node, step] = it->second;
    if (common_node == -2) {
      common_node = node;
      common_step = step;
    } else {
      if (common_node != node) common_node = -1;
      if (common_step != step) common_step = -1;
    }
  }
  return common_node >= 0 || common_step >= 0;
}

bool GridConstraintMatcher::IsFullRowOrColumn(
    absl::Span<const int> lits) const {
  if (lits.size() != circuit_.m) return false;
  std::vector<int> sorted(lits.begin(), lits.end());
  absl::c_sort(sorted);
  for (int k = 0; k < circuit_.m; ++k) {
    if (sorted == index_.sorted_rows[k] || sorted == index_.sorted_cols[k]) {
      return true;
    }
  }
  return false;
}

bool GridConstraintMatcher::IsTransition(int z_a, int z_b, int c_lit) const {
  const auto it_a = index_.z_to_node_step.find(z_a);
  const auto it_b = index_.z_to_node_step.find(z_b);
  if (it_a == index_.z_to_node_step.end() ||
      it_b == index_.z_to_node_step.end()) {
    return false;
  }
  const auto [node_a, step_a] = it_a->second;
  const auto [node_b, step_b] = it_b->second;
  if (node_a == node_b) return false;
  const int m = circuit_.m;
  const auto follows = [&](int from_step, int to_step) {
    return (circuit_.is_cyclic || from_step + 1 < m) &&
           to_step == (from_step + 1) % m;
  };
  return (follows(step_a, step_b) &&
          circuit_.arc_lit[node_a][node_b] == c_lit) ||
         (follows(step_b, step_a) && circuit_.arc_lit[node_b][node_a] == c_lit);
}

bool GridConstraintMatcher::IsDepotImplication(int z_var,
                                               int target_lit) const {
  if (circuit_.is_cyclic) return false;
  const auto it = index_.z_to_node_step.find(z_var);
  if (it == index_.z_to_node_step.end()) return false;
  const auto [node, step] = it->second;
  return (step == 0 && target_lit == circuit_.depot_out[node]) ||
         (step == circuit_.m - 1 && target_lit == circuit_.depot_in[node]);
}

// Accepts `[z] => (depot literal | ¬z' for z' in the row or column of z)`.
bool GridConstraintMatcher::IsGridBoolAnd(const ConstraintProto& ct) const {
  if (ct.enforcement_literal_size() != 1) return false;
  const int enf = ct.enforcement_literal(0);
  if (!RefIsPositive(enf)) return false;
  const auto it_enf = index_.z_to_node_step.find(enf);
  if (it_enf == index_.z_to_node_step.end()) return false;
  const auto [enf_node, enf_step] = it_enf->second;
  for (const int lit : ct.bool_and().literals()) {
    if (IsDepotImplication(enf, lit)) continue;
    if (RefIsPositive(lit)) return false;
    const auto it_other = index_.z_to_node_step.find(NegatedRef(lit));
    if (it_other == index_.z_to_node_step.end()) return false;
    const auto [other_node, other_step] = it_other->second;
    if (other_node != enf_node && other_step != enf_step) return false;
  }
  return true;
}

// Accepts a pairwise conflict `¬z1 ∨ ¬z2`, a depot implication `¬z ∨ x` and a
// transition `¬a ∨ ¬b ∨ c`.
bool GridConstraintMatcher::IsGridBoolOr(const ConstraintProto& ct) const {
  if (HasEnforcementLiteral(ct)) return false;
  const auto& lits = ct.bool_or().literals();
  if (lits.size() == 2) {
    if (!RefIsPositive(lits[0]) && !RefIsPositive(lits[1]) &&
        InOneRowOrColumn(lits, /*positive_only=*/false)) {
      return true;
    }
    for (int k = 0; k < 2; ++k) {
      if (!RefIsPositive(lits[k]) &&
          IsDepotImplication(NegatedRef(lits[k]), lits[1 - k])) {
        return true;
      }
    }
    return false;
  }
  if (lits.size() != 3) return false;
  for (int pos_idx = 0; pos_idx < 3; ++pos_idx) {
    const int a = NegatedRef(lits[(pos_idx + 1) % 3]);
    const int b = NegatedRef(lits[(pos_idx + 2) % 3]);
    if (RefIsPositive(a) && RefIsPositive(b) &&
        IsTransition(a, b, lits[pos_idx])) {
      return true;
    }
  }
  return false;
}

// Accepts the linear forms of the constraints accepted by `IsGridBoolOr()`
// plus row/column `sum == 1` and `sum <= 1` constraints.
bool GridConstraintMatcher::IsGridLinear(const ConstraintProto& ct) const {
  const LinearConstraintProto& lin = ct.linear();
  if (HasEnforcementLiteral(ct) || lin.domain_size() != 2) return false;
  const int64_t lhs = lin.domain(0);
  const int64_t rhs = lin.domain(1);
  if (lin.vars_size() == circuit_.m &&
      InOneRowOrColumn(lin.vars(), /*positive_only=*/true)) {
    const bool all_one =
        absl::c_all_of(lin.coeffs(), [](int64_t c) { return c == 1; });
    const bool all_neg =
        absl::c_all_of(lin.coeffs(), [](int64_t c) { return c == -1; });
    if ((all_one && lhs == 1 && rhs == 1) ||
        (all_neg && lhs == -1 && rhs == -1)) {
      return IsFullRowOrColumn(lin.vars());
    }
    return (all_one && lhs <= 0 && rhs == 1) ||
           (all_neg && lhs == -1 && rhs >= 0);
  }
  if (lin.vars_size() == 2) {
    const int v0 = lin.vars(0);
    const int v1 = lin.vars(1);
    const int64_t c0 = lin.coeffs(0);
    const int64_t c1 = lin.coeffs(1);
    if (std::abs(c0) == 1 && c0 == c1 &&
        InOneRowOrColumn(lin.vars(), /*positive_only=*/true)) {
      return (c0 == 1 && lhs <= 0 && rhs == 1) ||
             (c0 == -1 && lhs == -1 && rhs >= 0);
    }
    // `z - x <= 0` or `-z + x >= 0`, i.e. `z => x`.
    if (c0 == 1 && c1 == -1 && rhs == 0 && lhs <= -1 &&
        IsDepotImplication(v0, v1)) {
      return true;
    }
    return c0 == -1 && c1 == 1 && lhs == 0 && rhs >= 1 &&
           IsDepotImplication(v1, v0);
  }
  if (lin.vars_size() != 3) return false;
  for (int con_idx = 0; con_idx < 3; ++con_idx) {
    const int p1 = (con_idx + 1) % 3;
    const int p2 = (con_idx + 2) % 3;
    const int64_t c_con = lin.coeffs(con_idx);
    const int64_t c_p1 = lin.coeffs(p1);
    const int64_t c_p2 = lin.coeffs(p2);
    const bool is_implication =
        (c_p1 == 1 && c_p2 == 1 && c_con == -1 && rhs == 1 && lhs <= -1) ||
        (c_p1 == -1 && c_p2 == -1 && c_con == 1 && lhs == -1 && rhs >= 1);
    if (is_implication &&
        IsTransition(lin.vars(p1), lin.vars(p2), lin.vars(con_idx))) {
      return true;
    }
  }
  return false;
}

bool GridConstraintMatcher::IsGridConstraint(const ConstraintProto& ct) const {
  switch (ct.constraint_case()) {
    case ConstraintProto::kExactlyOne:
      return !HasEnforcementLiteral(ct) &&
             IsFullRowOrColumn(ct.exactly_one().literals());
    case ConstraintProto::kAtMostOne:
      return !HasEnforcementLiteral(ct) &&
             InOneRowOrColumn(ct.at_most_one().literals(),
                              /*positive_only=*/true);
    case ConstraintProto::kBoolAnd:
      return IsGridBoolAnd(ct);
    case ConstraintProto::kBoolOr:
      return IsGridBoolOr(ct);
    case ConstraintProto::kLinear:
      return IsGridLinear(ct);
    default:
      return false;
  }
}

// Adds `[enfs] => target_var == 1` to the mapping model.
void AddMappingImpliedBoolTrue(absl::Span<const int> enfs, int target_var,
                               PresolveContext* context) {
  ConstraintProto* map_ct = context->NewMappingConstraint(__FILE__, __LINE__);
  for (const int enf : enfs) map_ct->add_enforcement_literal(enf);
  LinearConstraintProto* lin = map_ct->mutable_linear();
  lin->add_vars(target_var);
  lin->add_coeffs(1);
  lin->add_domain(1);
  lin->add_domain(1);
}

// Pushes the postsolve reconstruction of Lemma 3 (b) into the mapping model.
// Postsolve runs it in reverse order, so it is pushed from the last step to
// the first: step 0 pins z_{0,0} (cyclic) or follows x_{D,i} (fixed-depot),
// then each step t >= 1 sets z_{j,t} from z_{i,t-1} ∧ x_{i,j}, and
// `exactly_one(z_{*,t})` zeroes the other literals of step t.
void AddGridReconstructionToMappingModel(const PositionalCircuit& circuit,
                                         PresolveContext* context) {
  const int m = circuit.m;
  for (int t = m - 1; t >= 0; --t) {
    ConstraintProto* map_exo =
        context->NewMappingConstraint(__FILE__, __LINE__);
    for (int i = 0; i < m; ++i) {
      map_exo->mutable_exactly_one()->add_literals(circuit.z[i][t]);
    }
    if (t > 0) {
      for (int i = 0; i < m; ++i) {
        for (int j = 0; j < m; ++j) {
          if (i == j) continue;
          AddMappingImpliedBoolTrue(
              {circuit.z[i][t - 1], circuit.arc_lit[i][j]}, circuit.z[j][t],
              context);
        }
      }
    } else if (circuit.is_cyclic) {
      AddMappingImpliedBoolTrue(/*enfs=*/{}, circuit.z[0][0], context);
    } else {
      for (int i = 0; i < m; ++i) {
        AddMappingImpliedBoolTrue({circuit.depot_out[i]}, circuit.z[i][0],
                                  context);
      }
    }
  }
}

// Step P8 (Lemma 3 (b)): removes the grid literals and all their constraints if
// they are only used by grid constraints, and reconstructs them in postsolve.
void TryRemovePositionalGrid(const PositionalCircuit& circuit,
                             PresolveContext* context) {
  if (context->params().keep_all_feasible_solutions_in_presolve() ||
      context->params().keep_symmetry_in_presolve() ||
      context->params().search_branching() == SatParameters::FIXED_SEARCH) {
    return;
  }
  const std::optional<GridLiteralIndex> index =
      IndexRemovableGridLiterals(circuit, *context);
  if (!index.has_value()) return;

  // The circuit literals must not be grid literals.
  const auto is_grid_literal = [&](int lit) {
    return index->z_to_node_step.contains(PositiveRef(lit));
  };
  for (int i = 0; i < circuit.m; ++i) {
    if (!circuit.is_cyclic && (is_grid_literal(circuit.depot_out[i]) ||
                               is_grid_literal(circuit.depot_in[i]))) {
      return;
    }
    for (int j = 0; j < circuit.m; ++j) {
      if (i != j && is_grid_literal(circuit.arc_lit[i][j])) return;
    }
  }

  std::vector<int> cts_to_check;
  for (const auto& [z, _] : index->z_to_node_step) {
    for (const int c : context->VarToConstraints(z)) {
      if (c < 0) return;  // Used in objective, assumptions, or affine relation.
      cts_to_check.push_back(c);
    }
  }
  gtl::STLSortAndRemoveDuplicates(&cts_to_check);
  if (cts_to_check.empty()) return;
  const GridConstraintMatcher matcher(circuit, *index);
  for (const int c : cts_to_check) {
    if (!matcher.IsGridConstraint(context->Constraint(c))) return;
  }

  AddGridReconstructionToMappingModel(circuit, context);
  for (const int c : cts_to_check) context->ClearConstraint(c);
  for (const auto& [z, _] : index->z_to_node_step) {
    DCHECK(context->VariableIsNotUsedAnymore(z));
    context->MarkVariableAsRemoved(z);
  }
  context->UpdateRuleStats(
      "circuit: removed redundant positional permutation matrix");
}

// Positional stage driver (Steps P1-P8): detects m x m positional permutation
// matrix encodings of Hamiltonian circuits (cyclic, or with a fixed depot
// outside the grid) and adds the corresponding `circuit` constraints.
void DetectPositionalCircuit(PresolveContext* context, TimeLimit* time_limit) {
  if (time_limit->LimitReached()) return;
  DCHECK(context->ConstraintsOfType(ConstraintProto::kRoutes).empty());
  DCHECK(context->ConstraintsOfType(ConstraintProto::kCircuit).empty());

  // Steps P1-P2.
  const TransitionIndex transitions =
      BuildTransitionIndex(CollectThreeLitImplications(*context));
  if (transitions.pair_to_consequents.size() < kMinNumTransitionPairs) return;

  // Step P3.
  const UnitConstraintCollector unit =
      CollectUnitConstraints(*context, &transitions.relevant_literals);
  if (unit.exos.size() < kMinGridSize) return;
  const GridLineIndex lines = IndexGridLines(unit, transitions.premise_vars);
  if (lines.seed_exos.size() < kMinGridSize) return;

  // Steps P4-P8.
  // TODO(user): calibrate DeterministicTimer.
  DeterministicTimer<{.scale = 5.0e-8}> timer(time_limit);
  LazyBinaryImplications implications(*context);
  absl::flat_hash_set<int> used_exos;
  absl::flat_hash_set<int> used_amos;
  std::vector<bool> exo_is_in_built_grid(unit.exos.size(), false);
  for (const int seed_exo : lines.seed_exos) {
    if (time_limit->LimitReached()) return;
    if (used_exos.contains(seed_exo) || exo_is_in_built_grid[seed_exo]) {
      continue;
    }
    const uint64_t m = unit.exos[seed_exo].size();
    timer.Advance(m);
    const std::optional<PermutationGrid> grid =
        FindPermutationGrid(seed_exo, unit, lines, used_exos, used_amos);
    if (!grid.has_value()) continue;
    // Seeding from another exo line of this grid would rebuild the same grid.
    for (const auto* refs : {&grid->rows, &grid->cols}) {
      for (const GroupRef& ref : *refs) {
        if (ref.is_exo) exo_is_in_built_grid[ref.index] = true;
      }
    }
    for (const bool transpose : {false, true}) {
      if (time_limit->LimitReached()) return;
      timer.Advance(m * m * m * m);
      const std::optional<PositionalCircuit> circuit =
          FindCircuitOnGrid(*grid, transpose, transitions, unit, &implications);
      if (!circuit.has_value()) continue;
      AddCircuitConstraint(*circuit, context);
      TryRemovePositionalGrid(*circuit, context);
      for (const GroupRef& ref : grid->rows) {
        if (ref.is_exo) used_exos.insert(ref.index);
      }
      for (const GroupRef& ref : grid->cols) {
        (ref.is_exo ? used_exos : used_amos).insert(ref.index);
      }
      break;
    }
  }
}

}  // namespace

// Driver: MTZ routes stage (Steps R1-R5), then positional stage if no `routes`
// constraint was added. See the header for the lemmas and complexity.
FeasibilityStatus DetectRoutesConstraints(PresolveContext* context,
                                          SolverLogger* logger,
                                          TimeLimit* time_limit) {
  if (time_limit->LimitReached()) return kOk;
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger time_logger(__FUNCTION__, logger, time_limit);

  // For simplicity, we do nothing if the model already contains a graph
  // constraint, which includes the ones added by a previous call.
  if (!context->ConstraintsOfType(ConstraintProto::kRoutes).empty() ||
      !context->ConstraintsOfType(ConstraintProto::kCircuit).empty()) {
    return kOk;
  }

  // Step R1. Scanning the small linear constraints before the degree groups
  // avoids collecting the groups on models without MTZ structure.
  const MtzPrecedences mtz = CollectMtzPrecedences(*context);
  if (mtz.arcs.empty()) {
    DetectPositionalCircuit(context, time_limit);
    return kOk;
  }

  // Step R2.
  const std::vector<PrecedenceArc> surviving_arcs =
      ArcsOfNonTrivialComponents(PeelAndFindComponents(mtz.arcs));
  if (surviving_arcs.empty()) {
    DetectPositionalCircuit(context, time_limit);
    return kOk;
  }

  // Step R3. A routes component needs at least 2 customers, each with an out
  // and an in group, and one exo per direction (Lemma 1 (3), Lemma 2).
  const UnitConstraintCollector unit =
      CollectUnitConstraints(*context, nullptr);
  if (unit.exos.size() + unit.amos.size() < 4 || unit.exos.size() < 2) {
    DetectPositionalCircuit(context, time_limit);
    return kOk;
  }

  // Step R4.
  std::vector<PrecedenceArc> filtered_arcs;
  filtered_arcs.reserve(surviving_arcs.size());
  for (const PrecedenceArc& arc : surviving_arcs) {
    if (unit.literal_to_exos.contains(arc.lit) ||
        unit.literal_to_amos.contains(arc.lit)) {
      filtered_arcs.push_back(arc);
    }
  }
  gtl::STLSortAndRemoveDuplicates(&filtered_arcs);
  PeeledComponents peeled = PeelAndFindComponents(filtered_arcs);

  // Step R5.
  absl::flat_hash_set<int> used_vars;  // Literal variables of added routes.
  bool detected_routes = false;
  for (int comp = 0; comp < peeled.component_vars.size(); ++comp) {
    if (peeled.component_vars[comp].size() < 2) continue;
    if (TryAddRoutesForComponent(
            context, std::move(peeled.component_vars[comp]),
            peeled.component_arcs[comp], unit, mtz, &used_vars)) {
      detected_routes = true;
    }
  }
  if (!detected_routes) DetectPositionalCircuit(context, time_limit);
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
