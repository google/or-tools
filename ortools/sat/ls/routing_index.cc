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

#include "ortools/sat/ls/routing_index.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/chain_timing.h"
#include "ortools/sat/ls/functional_dag.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

struct Dsu {
  explicit Dsu(int n) : parent(n) {
    std::iota(parent.begin(), parent.end(), 0);
  }
  int Find(int x) {
    while (parent[x] != x) {
      parent[x] = parent[parent[x]];
      x = parent[x];
    }
    return x;
  }
  void Unite(int a, int b) {
    a = Find(a);
    b = Find(b);
    if (a != b) parent[a] = b;
  }
  std::vector<int> parent;
};

int64_t FloorDiv(int64_t a, int64_t b) {
  DCHECK_GT(b, 0);
  int64_t q = a / b;
  int64_t r = a % b;
  if (r < 0) --q;
  return q;
}

int64_t CeilDiv(int64_t a, int64_t b) {
  DCHECK_GT(b, 0);
  int64_t q = a / b;
  int64_t r = a % b;
  if (r > 0) ++q;
  return q;
}

// Helper to test whether an enforcement literal list has exactly one non-fixed
// literal (ignoring presolve-fixed true literals). Returns the literal or
// kNoRouteLit if 0 or >= 2 active literals (or if any literal is fixed false).
int SingleActiveEnforcementLit(const ConstraintProto& ct,
                               const RoutingIndex& idx) {
  int found = kNoRouteLit;
  for (const int lit : ct.enforcement_literal()) {
    if (idx.LitIsFixedFalse(lit)) return kNoRouteLit;
    if (idx.LitIsFixedTrue(lit)) continue;
    if (found != kNoRouteLit) return kNoRouteLit;
    found = lit;
  }
  return found;
}

std::pair<int, int> PairActiveEnforcementLits(const ConstraintProto& ct,
                                              const RoutingIndex& idx) {
  int first = kNoRouteLit;
  int second = kNoRouteLit;
  for (const int lit : ct.enforcement_literal()) {
    if (idx.LitIsFixedFalse(lit)) return {kNoRouteLit, kNoRouteLit};
    if (idx.LitIsFixedTrue(lit)) continue;
    if (first == kNoRouteLit) {
      first = lit;
    } else if (second == kNoRouteLit) {
      second = lit;
    } else {
      return {kNoRouteLit, kNoRouteLit};
    }
  }
  if (second == kNoRouteLit) return {kNoRouteLit, kNoRouteLit};
  return {first, second};
}

// Pairs the start and end depots of a giant-tour circuit through the vehicle
// label propagated along arcs (MiniZinc-style `vehicle[succ[i]] =
// vehicle[i]`). After presolve, every arc `u -> e` into an end depot enforces
// `x_u == L`, and every arc `s -> v` out of a start depot enforces `x_v == L`,
// where `L` is the vehicle label. The label of a depot is the unique value
// enforced by all its non-depot arcs. Returns false, leaving the outputs
// untouched, unless all depots get a label and labels define a bijection;
// on success, vehicles are ordered by label.
bool PairGiantTourDepotsByLabel(const CpModelProto& model,
                                const RouteGraphPrimitive& g,
                                absl::Span<const std::pair<int, int>> wrap_arcs,
                                std::vector<int>* starts,
                                std::vector<int>* ends) {
  std::vector<int8_t> role(g.num_nodes, 0);  // 1 = start, 2 = end depot.
  for (const auto& [end, start] : wrap_arcs) {
    role[end] = 2;
    role[start] = 1;
  }
  // Single-variable equalities enforced by each relevant arc literal.
  absl::flat_hash_map<int, std::vector<int>> lit_to_arcs;
  for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
    const RouteArc& arc = g.arcs[a];
    if (arc.tail == arc.head || role[arc.tail] == role[arc.head]) continue;
    if (role[arc.head] == 2 || role[arc.tail] == 1) {
      lit_to_arcs[arc.lit].push_back(a);
    }
  }
  std::vector<std::vector<int64_t>> arc_values(g.arcs.size());
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.enforcement_literal_size() != 1) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() != 1 || lin.domain_size() != 2 ||
        lin.domain(0) != lin.domain(1) || lin.coeffs(0) == 0 ||
        lin.domain(0) % lin.coeffs(0) != 0) {
      continue;
    }
    const auto it = lit_to_arcs.find(ct.enforcement_literal(0));
    if (it == lit_to_arcs.end()) continue;
    for (const int a : it->second) {
      arc_values[a].push_back(lin.domain(0) / lin.coeffs(0));
    }
  }
  // Label of a depot = the single value common to all its customer arcs.
  std::vector<std::vector<int64_t>> common(g.num_nodes);
  std::vector<bool> seen(g.num_nodes, false);
  for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
    const RouteArc& arc = g.arcs[a];
    if (arc.tail == arc.head || role[arc.tail] == role[arc.head]) continue;
    const int depot = role[arc.head] == 2   ? arc.head
                      : role[arc.tail] == 1 ? arc.tail
                                            : -1;
    // Only customer arcs carry the label (depot -> depot arcs are skipped).
    if (depot < 0 || (role[arc.head] != 0 && role[arc.tail] != 0)) continue;
    std::vector<int64_t> values = arc_values[a];
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    if (!seen[depot]) {
      seen[depot] = true;
      common[depot] = std::move(values);
    } else {
      std::vector<int64_t> kept;
      std::set_intersection(common[depot].begin(), common[depot].end(),
                            values.begin(), values.end(),
                            std::back_inserter(kept));
      common[depot] = std::move(kept);
    }
  }
  // Other per-node equalities can also hold on every depot arc (e.g. a zero
  // waiting time into end depots): an ambiguous depot keeps only the values
  // that are labels of the opposite depot role.
  for (const int8_t ambiguous_role : {int8_t{1}, int8_t{2}}) {
    absl::flat_hash_set<int64_t> opposite_labels;
    for (int u = 0; u < g.num_nodes; ++u) {
      if (role[u] != 0 && role[u] != ambiguous_role && common[u].size() == 1) {
        opposite_labels.insert(common[u][0]);
      }
    }
    for (int u = 0; u < g.num_nodes; ++u) {
      if (role[u] != ambiguous_role || common[u].size() <= 1) continue;
      std::vector<int64_t> kept;
      for (const int64_t value : common[u]) {
        if (opposite_labels.contains(value)) kept.push_back(value);
      }
      common[u] = std::move(kept);
    }
  }
  // A depot left without a label (e.g. when presolve turned its label
  // equality into a bound) takes, by elimination, the only label of the
  // opposite role that no depot of its own role claims.
  for (const int8_t missing_role : {int8_t{1}, int8_t{2}}) {
    int unlabeled = -1;
    absl::flat_hash_set<int64_t> claimed;
    absl::flat_hash_set<int64_t> opposite;
    for (int u = 0; u < g.num_nodes; ++u) {
      if (role[u] == 0) continue;
      if (common[u].size() > 1) return false;
      if (role[u] != missing_role) {
        if (common[u].size() == 1) opposite.insert(common[u][0]);
      } else if (common[u].empty()) {
        if (unlabeled != -1) return false;
        unlabeled = u;
      } else {
        claimed.insert(common[u][0]);
      }
    }
    if (unlabeled == -1) continue;
    int64_t free_label = 0;
    int num_free = 0;
    for (const int64_t label : opposite) {
      if (!claimed.contains(label)) {
        free_label = label;
        ++num_free;
      }
    }
    if (num_free != 1) return false;
    common[unlabeled] = {free_label};
  }
  absl::flat_hash_map<int64_t, int> label_to_start;
  absl::flat_hash_map<int64_t, int> label_to_end;
  for (int u = 0; u < g.num_nodes; ++u) {
    if (role[u] == 0) continue;
    if (common[u].size() != 1) return false;
    auto& map = role[u] == 1 ? label_to_start : label_to_end;
    if (!map.insert({common[u][0], u}).second) return false;
  }
  if (label_to_start.size() != wrap_arcs.size() ||
      label_to_end.size() != wrap_arcs.size()) {
    return false;
  }
  std::vector<int64_t> labels;
  for (const auto& [label, start] : label_to_start) {
    if (!label_to_end.contains(label)) return false;
    labels.push_back(label);
  }
  std::sort(labels.begin(), labels.end());
  starts->clear();
  ends->clear();
  for (const int64_t label : labels) {
    starts->push_back(label_to_start[label]);
    ends->push_back(label_to_end[label]);
  }
  return true;
}

}  // namespace

bool RoutingIndex::LitIsFixedTrue(int lit) const {
  const int var = PositiveRef(lit);
  if (RefIsPositive(lit)) return var_min_[var] == 1;
  return var_max_[var] == 0;
}

bool RoutingIndex::LitIsFixedFalse(int lit) const {
  const int var = PositiveRef(lit);
  if (RefIsPositive(lit)) return var_max_[var] == 0;
  return var_min_[var] == 1;
}

std::pair<int, int> RoutingIndex::LitToArc(int lit) const {
  const int slot = LitToSlot(lit);
  if (slot < 0 || slot >= static_cast<int>(lit_to_arc_.size())) {
    return {-1, -1};
  }
  return lit_to_arc_[slot];
}

bool RoutingIndex::Build(const CpModelProto& model) {
  model_ = &model;
  graphs_.clear();
  dimensions_.clear();
  arc_var_eqs_.clear();
  arc_disjunctions_.clear();
  depot_degrees_.clear();
  arc_budgets_.clear();
  pickup_deliveries_.clear();
  objective_ = RoutingObjective();

  const int num_vars = model.variables_size();
  const int num_cts = model.constraints_size();
  is_owned_constraint_.assign(num_cts, false);
  is_redundant_constraint_.assign(num_cts, false);
  is_residual_constraint_.assign(num_cts, false);
  num_owned_constraints_ = 0;
  num_redundant_constraints_ = 0;
  num_residual_constraints_ = 0;
  lit_to_arc_.assign(2 * num_vars, {-1, -1});
  lit_to_all_arcs_.assign(2 * num_vars, {});
  var_to_arc_var_eq_.assign(num_vars, -1);

  InitVarDomains();
  ExtractRouteGraphs();
  if (graphs_.empty()) return false;

  ExtractArcDimensions();
  ClassifyDimensions();
  ExtractArcVarEqs();
  const size_t dims_before_split = dimensions_.size();
  ExtractSplitLinkDimensions();
  if (dimensions_.size() > dims_before_split) {
    ClassifyDimensions();
  }
  ExtractDepotDegreesAndBudgets();
  ExtractPickupDeliveries();
  DecomposeObjective();
  MarkRedundantConstraints();
  // Arc equalities first: their targets must not become FunctionalDag targets.
  ExtractArcEqualities();
  BuildFunctionalDagAndResidual();
  BuildNeighborLists();
  return true;
}

void RoutingIndex::ExtractArcEqualities() {
  const RouteGraphPrimitive& g = graphs_[0];
  arc_equalities_.assign(g.arcs.size(), {});
  has_arc_equalities_ = false;
  // Variables written by routing primitives are never overwritten.
  std::vector<bool> is_owned(model_->variables_size(), false);
  for (const ArcDimensionPrimitive& dim : dimensions_) {
    for (const int var : dim.node_var) {
      if (var >= 0) is_owned[var] = true;
    }
  }
  for (const ArcVarEqPrimitive& eq : arc_var_eqs_) is_owned[eq.var] = true;
  for (const RouteArc& arc : g.arcs) is_owned[PositiveRef(arc.lit)] = true;

  // Arc-group literals: exactly_one(~g, a_1, ..., a_k) with all a_i arcs of
  // graph 0 means g <=> OR(a_i). Fixed group literals are left alone (they
  // are never rewritten from the arcs).
  arc_groups_.clear();
  arc_to_groups_.assign(g.arcs.size(), {});
  absl::flat_hash_map<int, int> lit_to_group;
  for (const ConstraintProto& ct : model_->constraints()) {
    if (ct.constraint_case() != ConstraintProto::kExactlyOne ||
        !ct.enforcement_literal().empty()) {
      continue;
    }
    int group_lit = -1;
    std::vector<int> arcs;
    bool ok = true;
    for (const int lit : ct.exactly_one().literals()) {
      // A literal may be shared by several arcs of graph 0.
      const size_t num_arcs_before = arcs.size();
      for (const auto& [g_idx, a_idx] : lit_to_all_arcs_[LitToSlot(lit)]) {
        if (g_idx == 0) arcs.push_back(a_idx);
      }
      if (arcs.size() > num_arcs_before) continue;
      if (group_lit == -1 && !is_owned[PositiveRef(lit)] &&
          !VarIsFixed(PositiveRef(lit))) {
        group_lit = NegatedRef(lit);
      } else {
        ok = false;
        break;
      }
    }
    if (!ok || group_lit == -1 || arcs.empty() ||
        lit_to_group.contains(group_lit)) {
      continue;
    }
    lit_to_group[group_lit] = static_cast<int>(arc_groups_.size());
    for (const int a : arcs) {
      arc_to_groups_[a].push_back(static_cast<int>(arc_groups_.size()));
    }
    arc_groups_.push_back({group_lit, std::move(arcs)});
    is_owned[PositiveRef(group_lit)] = true;
  }

  // Candidate equalities and the arcs of graph 0 enforcing them.
  struct Candidate {
    std::vector<ArcEquality> eqs;
    std::vector<int> arcs;
  };
  std::vector<Candidate> candidates;
  for (const ConstraintProto& ct : model_->constraints()) {
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.enforcement_literal_size() != 1) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2 || lin.domain(0) != lin.domain(1)) continue;
    const int64_t rhs = lin.domain(0);
    Candidate cand;
    if (lin.vars_size() == 1) {
      if (lin.coeffs(0) == 0 || rhs % lin.coeffs(0) != 0 ||
          is_owned[lin.vars(0)]) {
        continue;
      }
      cand.eqs.push_back({lin.vars(0), -1, rhs / lin.coeffs(0)});
    } else if (lin.vars_size() == 2 && lin.coeffs(0) == -lin.coeffs(1) &&
               std::abs(lin.coeffs(0)) == 1) {
      // c * (x0 - x1) == rhs.
      const int x0 = lin.vars(0);
      const int x1 = lin.vars(1);
      const int64_t d = lin.coeffs(0) * rhs;
      if (!is_owned[x0]) cand.eqs.push_back({x0, x1, d});
      if (!is_owned[x1]) cand.eqs.push_back({x1, x0, -d});
    }
    if (cand.eqs.empty()) continue;
    const int enf = ct.enforcement_literal(0);
    for (const auto& [g_idx, a_idx] : lit_to_all_arcs_[LitToSlot(enf)]) {
      if (g_idx == 0) cand.arcs.push_back(a_idx);
    }
    // An equality enforced by a group literal holds when any of its arcs is.
    if (const auto it = lit_to_group.find(enf); it != lit_to_group.end()) {
      const std::vector<int>& group_arcs = arc_groups_[it->second].arcs;
      cand.arcs.insert(cand.arcs.end(), group_arcs.begin(), group_arcs.end());
    }
    if (!cand.arcs.empty()) candidates.push_back(std::move(cand));
  }

  // Node owning each variable: the unique node incident to every arc whose
  // equalities mention it (-1 if none or ambiguous).
  constexpr int kUnseen = -2;
  std::vector<std::array<int, 2>> var_nodes(model_->variables_size(),
                                            {kUnseen, kUnseen});
  auto restrict_to_arc = [&](int var, const RouteArc& arc) {
    std::array<int, 2>& nodes = var_nodes[var];
    if (nodes[0] == kUnseen) {
      nodes = {arc.tail, arc.head == arc.tail ? -1 : arc.head};
      return;
    }
    for (int& n : nodes) {
      if (n != arc.tail && n != arc.head) n = -1;
    }
  };
  for (const Candidate& cand : candidates) {
    for (const int a : cand.arcs) {
      for (const ArcEquality& eq : cand.eqs) {
        restrict_to_arc(eq.var_to, g.arcs[a]);
        if (eq.var_from >= 0) restrict_to_arc(eq.var_from, g.arcs[a]);
      }
    }
  }
  auto owner_node = [&](int var) {
    const std::array<int, 2>& nodes = var_nodes[var];
    if (nodes[0] >= 0 && nodes[1] < 0) return nodes[0];
    if (nodes[1] >= 0 && nodes[0] < 0) return nodes[1];
    return -1;
  };

  for (const Candidate& cand : candidates) {
    for (const int a : cand.arcs) {
      const RouteArc& arc = g.arcs[a];
      for (ArcEquality eq : cand.eqs) {
        if (eq.var_from < 0 || is_owned[eq.var_from]) {
          eq.oriented = true;
        } else if (arc.tail != arc.head) {
          const int from_node = owner_node(eq.var_from);
          const int to_node = owner_node(eq.var_to);
          if (from_node == arc.head && to_node == arc.tail) continue;
          eq.oriented = from_node == arc.tail && to_node == arc.head;
        }
        arc_equalities_[a].push_back(eq);
        has_arc_equalities_ = true;
      }
    }
  }
}

void RoutingIndex::UpdateArcGroupLiterals(
    absl::Span<const int64_t> committed,
    absl::flat_hash_map<int, int64_t>* overlay) const {
  if (arc_groups_.empty()) return;
  const RouteGraphPrimitive& g = graphs_[0];
  auto var_value = [&](int var) {
    const auto it = overlay->find(var);
    return it != overlay->end() ? it->second : committed[var];
  };
  auto lit_true = [&](int lit) {
    const int64_t v = var_value(PositiveRef(lit));
    return RefIsPositive(lit) ? v != 0 : v == 0;
  };
  // Groups touched by changed arc literals.
  absl::flat_hash_set<int> touched;
  for (const auto& [var, value] : *overlay) {
    for (const int lit : {var, NegatedRef(var)}) {
      for (const auto& [g_idx, a_idx] : lit_to_all_arcs_[LitToSlot(lit)]) {
        if (g_idx != 0) continue;
        touched.insert(arc_to_groups_[a_idx].begin(),
                       arc_to_groups_[a_idx].end());
      }
    }
  }
  for (const int gi : touched) {
    bool any = false;
    for (const int a : arc_groups_[gi].arcs) {
      if (lit_true(g.arcs[a].lit)) {
        any = true;
        break;
      }
    }
    const int lit = arc_groups_[gi].lit;
    (*overlay)[PositiveRef(lit)] = (RefIsPositive(lit) == any) ? 1 : 0;
  }
}

void RoutingIndex::PropagateArcEqualitiesAlongPath(
    absl::Span<const int> nodes, std::vector<int64_t>* values,
    std::vector<std::pair<int, int64_t>>* undo) const {
  const RouteGraphPrimitive& g = graphs_[0];
  std::vector<int64_t>& vals = *values;
  auto write = [&](int var, int64_t value) {
    if (vals[var] == value) return;
    if (undo != nullptr) undo->push_back({var, vals[var]});
    vals[var] = value;
  };
  // Re-evaluates a FunctionalDag-derived variable (and, first, its derived
  // inputs) from the current `vals`, once per pass.
  absl::flat_hash_set<int> evaluated;
  std::function<void(int)> refresh = [&](int var) {
    const int def_idx = functional_dag_.VarToDef(var);
    if (def_idx < 0 || !evaluated.insert(var).second) return;
    for (const int input : functional_dag_.defs()[def_idx].input_vars) {
      refresh(input);
    }
    int64_t value;
    if (functional_dag_.EvaluateDef(def_idx, vals, &value)) write(var, value);
  };
  // Variables assigned during this pass. Non-oriented equalities only flow
  // from them (or from fixed variables), as in `PropagateArcEqualities()`.
  absl::flat_hash_set<int> assigned;
  for (size_t i = 0; i + 1 < nodes.size(); ++i) {
    const int a = g.FindArc(nodes[i], nodes[i + 1]);
    if (a == kNoArc) continue;
    for (const ArcEquality& eq : arc_equalities_[a]) {
      if (var_min_[eq.var_to] == var_max_[eq.var_to]) continue;
      if (assigned.contains(eq.var_to)) continue;
      if (!eq.oriented && !assigned.contains(eq.var_from) &&
          var_min_[eq.var_from] != var_max_[eq.var_from]) {
        continue;
      }
      int64_t value = eq.delta;
      if (eq.var_from >= 0) {
        if (eq.oriented) refresh(eq.var_from);
        value = CapAdd(vals[eq.var_from], eq.delta);
      }
      write(eq.var_to,
            std::clamp(value, var_min_[eq.var_to], var_max_[eq.var_to]));
      assigned.insert(eq.var_to);
    }
  }
}

void RoutingIndex::PropagateArcEqualities(std::vector<int64_t>* sol) const {
  const RouteGraphPrimitive& g = graphs_[0];
  std::vector<int64_t>& values = *sol;
  // Seeds: fixed variables and constants of active arcs. Known values are
  // never overwritten, so the first derivation wins on (infeasible) cycles.
  std::vector<bool> known(values.size(), false);
  for (int v = 0; v < static_cast<int>(values.size()); ++v) {
    known[v] = var_min_[v] == var_max_[v];
  }
  absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>> edges;
  std::vector<int> queue;
  auto set = [&](int var, int64_t value) {
    if (known[var]) return;
    known[var] = true;
    values[var] = std::clamp(value, var_min_[var], var_max_[var]);
    queue.push_back(var);
  };
  for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
    if (arc_equalities_[a].empty()) continue;
    const int lit = g.arcs[a].lit;
    const int64_t lit_value = values[PositiveRef(lit)];
    if ((RefIsPositive(lit) ? lit_value : 1 - lit_value) == 0) continue;
    for (const ArcEquality& eq : arc_equalities_[a]) {
      if (eq.var_from < 0) {
        set(eq.var_to, eq.delta);
      } else {
        edges[eq.var_from].push_back({eq.var_to, eq.delta});
      }
    }
  }
  for (const auto& [from, out] : edges) {
    if (known[from]) queue.push_back(from);
  }
  for (int i = 0; i < static_cast<int>(queue.size()); ++i) {
    const int from = queue[i];
    const auto it = edges.find(from);
    if (it == edges.end()) continue;
    for (const auto& [to, delta] : it->second) {
      set(to, CapAdd(values[from], delta));
    }
  }
}

void RoutingIndex::InitVarDomains() {
  const int num_vars = model_->variables_size();
  var_min_.resize(num_vars);
  var_max_.resize(num_vars);
  var_is_holey_.assign(num_vars, false);
  for (int v = 0; v < num_vars; ++v) {
    const auto& dom = model_->variables(v).domain();
    if (dom.empty()) {
      var_min_[v] = 0;
      var_max_[v] = 0;
    } else {
      var_min_[v] = dom.Get(0);
      var_max_[v] = dom.Get(dom.size() - 1);
      var_is_holey_[v] = (dom.size() > 2);
    }
  }
}

void RoutingIndex::ExtractRouteGraphs() {
  // Signatures of previously extracted graphs (forward and reversed) to detect
  // duplicate/reverse circuits (e.g. fzn_vrp-submission, fzn_stochastic-vrp).
  struct ArcSig {
    int lit;
    int tail;
    int head;
    bool operator<(const ArcSig& o) const {
      return std::tie(lit, tail, head) < std::tie(o.lit, o.tail, o.head);
    }
    bool operator==(const ArcSig& o) const {
      return lit == o.lit && tail == o.tail && head == o.head;
    }
  };
  std::vector<std::vector<ArcSig>> seen_sigs;

  const int num_cts = model_->constraints_size();
  for (int c = 0; c < num_cts; ++c) {
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct)) continue;
    const bool is_routes = (ct.constraint_case() == ConstraintProto::kRoutes);
    const bool is_circuit = (ct.constraint_case() == ConstraintProto::kCircuit);
    if (!is_routes && !is_circuit) continue;

    const auto& tails = is_routes ? ct.routes().tails() : ct.circuit().tails();
    const auto& heads = is_routes ? ct.routes().heads() : ct.circuit().heads();
    const auto& lits =
        is_routes ? ct.routes().literals() : ct.circuit().literals();
    const int n_raw = lits.size();
    if (n_raw == 0) continue;

    // Build forward and reverse signatures over non-fixed-false arcs.
    std::vector<ArcSig> fwd_sig;
    std::vector<ArcSig> rev_sig;
    fwd_sig.reserve(n_raw);
    rev_sig.reserve(n_raw);
    for (int i = 0; i < n_raw; ++i) {
      const int lit = lits.Get(i);
      if (LitIsFixedFalse(lit)) continue;
      fwd_sig.push_back({lit, tails.Get(i), heads.Get(i)});
      rev_sig.push_back({lit, heads.Get(i), tails.Get(i)});
    }
    if (fwd_sig.empty()) continue;
    std::sort(fwd_sig.begin(), fwd_sig.end());
    std::sort(rev_sig.begin(), rev_sig.end());

    // Check against previously extracted graphs for duplicate/reverse copy.
    bool is_dup = false;
    for (const auto& prev : seen_sigs) {
      if (prev == fwd_sig || prev == rev_sig) {
        is_dup = true;
        break;
      }
    }
    if (is_dup) {
      is_redundant_constraint_[c] = true;
      continue;
    }
    seen_sigs.push_back(fwd_sig);

    RouteGraphPrimitive g;
    g.constraint_index = c;
    g.is_routes = is_routes;

    // Collect distinct proto node IDs in sorted order.
    std::vector<int> proto_nodes;
    proto_nodes.reserve(n_raw);
    for (int i = 0; i < n_raw; ++i) {
      if (LitIsFixedFalse(lits.Get(i))) continue;
      proto_nodes.push_back(tails.Get(i));
      proto_nodes.push_back(heads.Get(i));
    }
    std::sort(proto_nodes.begin(), proto_nodes.end());
    proto_nodes.erase(std::unique(proto_nodes.begin(), proto_nodes.end()),
                      proto_nodes.end());

    g.num_nodes = static_cast<int>(proto_nodes.size());
    if (g.num_nodes < 2) continue;
    g.dense_to_proto_node = proto_nodes;
    for (int i = 0; i < g.num_nodes; ++i) {
      g.proto_to_dense_node[proto_nodes[i]] = i;
    }

    g.is_depot.assign(g.num_nodes, false);
    g.is_optional.assign(g.num_nodes, false);
    g.self_arc_index.assign(g.num_nodes, kNoArc);
    g.self_arc_lit.assign(g.num_nodes, kNoRouteLit);
    g.fixed_next.assign(g.num_nodes, -1);
    g.fixed_prev.assign(g.num_nodes, -1);
    g.out_arcs.resize(g.num_nodes);
    g.in_arcs.resize(g.num_nodes);
    if (g.num_nodes <= RouteGraphPrimitive::kDenseMatrixMaxNodes) {
      g.arc_matrix.assign(g.num_nodes * g.num_nodes, kNoArc);
    }

    const int g_idx = static_cast<int>(graphs_.size());
    for (int i = 0; i < n_raw; ++i) {
      const int lit = lits.Get(i);
      if (LitIsFixedFalse(lit)) continue;
      const int u = g.proto_to_dense_node[tails.Get(i)];
      const int v = g.proto_to_dense_node[heads.Get(i)];
      const bool fixed_t = LitIsFixedTrue(lit);

      // Deduplicate identical (u, v) if presolve left duplicate entries.
      if (g.FindArc(u, v) != kNoArc) continue;

      const int a_idx = static_cast<int>(g.arcs.size());
      g.arcs.push_back(
          {.tail = u, .head = v, .lit = lit, .cost = 0, .fixed_true = fixed_t});
      g.out_arcs[u].push_back(a_idx);
      g.in_arcs[v].push_back(a_idx);
      if (!g.arc_matrix.empty()) {
        g.arc_matrix[u * g.num_nodes + v] = a_idx;
      } else {
        g.sparse_arc_map[(static_cast<int64_t>(u) << 32) |
                         static_cast<uint32_t>(v)] = a_idx;
      }

      if (u == v) {
        g.is_optional[u] = true;
        g.self_arc_index[u] = a_idx;
        g.self_arc_lit[u] = lit;
      } else if (fixed_t) {
        g.fixed_next[u] = v;
        g.fixed_prev[v] = u;
      }

      const int slot = LitToSlot(lit);
      if (slot >= 0 && slot < static_cast<int>(lit_to_arc_.size())) {
        if (lit_to_arc_[slot].first == -1) {
          lit_to_arc_[slot] = {g_idx, a_idx};
        }
        lit_to_all_arcs_[slot].push_back({g_idx, a_idx});
      }
    }

    // Determine depots and vehicle structure.
    if (is_routes) {
      auto it = g.proto_to_dense_node.find(0);
      const int depot = (it != g.proto_to_dense_node.end()) ? it->second : 0;
      g.single_depot = depot;
      g.is_depot[depot] = true;
      // Default vehicle count = number of non-depot nodes (upper bound);
      // tightened later by DepotDegreePrimitive.
      g.num_vehicles = std::max(1, g.num_nodes - 1);
      g.start_depots.assign(g.num_vehicles, depot);
      g.end_depots.assign(g.num_vehicles, depot);
    } else {
      // Detect giant-tour kCircuit: >= 2 fixed-true arcs e_v -> s_{v+1} where
      // e_v has out-degree 1 (only e_v -> s_{v+1}) and in-degree > 1 (customers
      // end here), and s_{v+1} has in-degree 1 and out-degree > 1 (customers
      // start here), preventing false positives on presolve-fixed TSP chains!
      std::vector<std::pair<int, int>> wrap_arcs;
      for (int u = 0; u < g.num_nodes; ++u) {
        const int v = g.fixed_next[u];
        if (v < 0 || v == u) continue;
        if (!g.is_optional[u] && !g.is_optional[v] &&
            g.out_arcs[u].size() == 1 && g.in_arcs[v].size() == 1 &&
            g.in_arcs[u].size() > 1 && g.out_arcs[v].size() > 1) {
          wrap_arcs.push_back({u, v});
        }
      }
      // Also detect giant-tour encoded by pure degree-1 boundary nodes where
      // out_arcs[e_v] = {e_v -> s_{v+1}} even if literal was not yet fixed!
      if (wrap_arcs.size() < 2) {
        wrap_arcs.clear();
        for (int u = 0; u < g.num_nodes; ++u) {
          if (g.is_optional[u] || g.out_arcs[u].size() != 1) continue;
          const int v = g.arcs[g.out_arcs[u][0]].head;
          if (v == u || g.is_optional[v] || g.in_arcs[v].size() != 1) continue;
          // Exclude chains where u has in-degree 1 and v has out-degree 1
          // (those are internal fixed customer chains, not depot wraps).
          if (g.in_arcs[u].size() > 1 && g.out_arcs[v].size() > 1) {
            wrap_arcs.push_back({u, v});
          }
        }
      }

      if (wrap_arcs.size() >= 2) {
        g.is_giant_tour = true;
        // Each wrap arc is (end_prev -> start_next). Match starts and ends
        // cleanly into V vehicles. Note: if wrap_arcs has V edges:
        //   end_0 -> start_1, end_1 -> start_2, ..., end_{V-1} -> start_0
        // we pair vehicle k with (start_k, end_k) such that wrap arc from
        // end_k leads to start_{(k+1)%V}.
        g.num_vehicles = static_cast<int>(wrap_arcs.size());
        std::sort(wrap_arcs.begin(), wrap_arcs.end());
        g.start_depots.resize(g.num_vehicles);
        g.end_depots.resize(g.num_vehicles);
        // The wrap arcs alone do not tell which end closes the route opened
        // by a start; use the propagated vehicle label when the model has one
        // and fall back to the id order otherwise.
        if (!PairGiantTourDepotsByLabel(*model_, g, wrap_arcs, &g.start_depots,
                                        &g.end_depots)) {
          for (int v = 0; v < g.num_vehicles; ++v) {
            g.start_depots[v] = wrap_arcs[v].second;
            g.end_depots[v] = wrap_arcs[(v + 1) % g.num_vehicles].first;
          }
        }
        for (int v = 0; v < g.num_vehicles; ++v) {
          g.is_depot[g.start_depots[v]] = true;
          g.is_depot[g.end_depots[v]] = true;
        }
      } else {
        // Single-tour kCircuit (TSP / ATSP / TSPTW / Orienteering / TPP).
        int anchor = 0;
        for (int u = 0; u < g.num_nodes; ++u) {
          if (!g.is_optional[u]) {
            anchor = u;
            break;
          }
        }
        g.num_vehicles = 1;
        g.start_depots = {anchor};
        g.end_depots = {anchor};
        g.is_depot[anchor] = !g.is_optional[anchor];
      }
    }

    is_owned_constraint_[c] = true;
    graphs_.push_back(std::move(g));
  }
}

void RoutingIndex::ExtractArcDimensions() {
  const int num_vars = model_->variables_size();
  const int num_cts = model_->constraints_size();

  // Raw 2-var arc-enforced linear difference records:
  //   arc_lit => x_a - x_b in [lb, ub]
  struct RawDiff {
    int ct_index;
    int graph_index;
    int arc_index;
    int var_a;
    int var_b;
    int64_t lb;
    int64_t ub;
  };
  std::vector<RawDiff> raw_diffs;

  // Raw 1-var arc-enforced linear bound records:
  //   arc_lit => x in [lb, ub]
  struct RawBound1 {
    int ct_index;
    int graph_index;
    int arc_index;
    int var;
    int64_t lb;
    int64_t ub;
  };
  std::vector<RawBound1> raw_bounds1;

  // Raw 2-arc consecutive chain 1-var bound records:
  //   (arc1 ∧ arc2) => x in [lb, ub]
  // where `arcs[arc1].head == arcs[arc2].tail` is a non-depot customer.
  struct RawBound2 {
    int ct_index;
    int graph_index;
    int arc1;
    int arc2;
    int var;
    int64_t lb;
    int64_t ub;
  };
  std::vector<RawBound2> raw_bounds2;

  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;  // Single interval RHS.
    const int64_t d_lb = lin.domain(0);
    const int64_t d_ub = lin.domain(1);

    const int enf = SingleActiveEnforcementLit(ct, *this);
    if (enf == kNoRouteLit) {
      // Check 2-arc consecutive chain 1-var bound: `(arc1 ∧ arc2) => x in
      // [lb, ub]`.
      if (lin.vars_size() != 1) continue;
      const auto [e1, e2] = PairActiveEnforcementLits(ct, *this);
      if (e1 == kNoRouteLit) continue;
      const auto [g1, a1_raw] = LitToArc(e1);
      const auto [g2, a2_raw] = LitToArc(e2);
      if (g1 < 0 || g1 != g2) continue;
      const RouteGraphPrimitive& g = graphs_[g1];
      const RouteArc& ra1 = g.arcs[a1_raw];
      const RouteArc& ra2 = g.arcs[a2_raw];
      if (ra1.tail == ra1.head || ra2.tail == ra2.head) continue;
      int arc1 = -1;
      int arc2 = -1;
      if (ra1.head == ra2.tail && !g.is_depot[ra1.head]) {
        arc1 = a1_raw;
        arc2 = a2_raw;
      } else if (ra2.head == ra1.tail && !g.is_depot[ra2.head]) {
        arc1 = a2_raw;
        arc2 = a1_raw;
      } else {
        continue;
      }
      const int v0 = lin.vars(0);
      const int64_t c0 = lin.coeffs(0);
      if (c0 == 0) continue;
      int64_t lb = kDimMinInf;
      int64_t ub = kDimMaxInf;
      if (c0 > 0) {
        lb = (d_lb <= kDimMinInf) ? kDimMinInf : CeilDiv(d_lb, c0);
        ub = (d_ub >= kDimMaxInf) ? kDimMaxInf : FloorDiv(d_ub, c0);
      } else {
        const int64_t s = -c0;
        lb = (d_ub >= kDimMaxInf) ? kDimMinInf : CeilDiv(-d_ub, s);
        ub = (d_lb <= kDimMinInf) ? kDimMaxInf : FloorDiv(-d_lb, s);
      }
      if (lb > ub) continue;
      raw_bounds2.push_back({c, g1, arc1, arc2, v0, lb, ub});
      continue;
    }
    const auto [g_idx, a_idx] = LitToArc(enf);
    if (g_idx < 0) continue;

    const RouteArc& arc = graphs_[g_idx].arcs[a_idx];
    if (arc.tail == arc.head) continue;  // Skip self-arcs for transitions.

    if (lin.vars_size() == 2) {
      const int v0 = lin.vars(0);
      const int v1 = lin.vars(1);
      const int64_t c0 = lin.coeffs(0);
      const int64_t c1 = lin.coeffs(1);
      if (c0 == 0 || c1 == 0 || c0 != -c1) continue;
      // Normalize to var_a - var_b in [lb, ub] with coeff +1, -1.
      int var_a = v0;
      int var_b = v1;
      int64_t scale = c0;
      if (scale < 0) {
        std::swap(var_a, var_b);
        scale = -scale;
      }
      const int64_t lb =
          (d_lb <= kDimMinInf) ? kDimMinInf : CeilDiv(d_lb, scale);
      const int64_t ub =
          (d_ub >= kDimMaxInf) ? kDimMaxInf : FloorDiv(d_ub, scale);
      if (lb > ub) continue;
      raw_diffs.push_back({c, g_idx, a_idx, var_a, var_b, lb, ub});
    } else if (lin.vars_size() == 1) {
      const int v0 = lin.vars(0);
      const int64_t c0 = lin.coeffs(0);
      if (c0 == 0) continue;
      int64_t lb = kDimMinInf;
      int64_t ub = kDimMaxInf;
      if (c0 > 0) {
        lb = (d_lb <= kDimMinInf) ? kDimMinInf : CeilDiv(d_lb, c0);
        ub = (d_ub >= kDimMaxInf) ? kDimMaxInf : FloorDiv(d_ub, c0);
      } else {
        const int64_t s = -c0;
        lb = (d_ub >= kDimMaxInf) ? kDimMinInf : CeilDiv(-d_ub, s);
        ub = (d_lb <= kDimMinInf) ? kDimMaxInf : FloorDiv(-d_lb, s);
      }
      if (lb > ub) continue;
      raw_bounds1.push_back({c, g_idx, a_idx, v0, lb, ub});
    }
  }

  if (raw_diffs.empty()) return;

  // Step 1: Infer (graph_index, dense_node) for every variable participating in
  // raw_diffs via majority voting over incident arcs (tail/head).
  // Key: var -> map of ((g_idx << 20) | node) -> vote count.
  std::vector<absl::flat_hash_map<int64_t, int>> var_node_votes(num_vars);
  std::vector<bool> in_raw_diff(num_vars, false);
  for (const RawDiff& rd : raw_diffs) {
    const RouteArc& arc = graphs_[rd.graph_index].arcs[rd.arc_index];
    const int64_t k_tail =
        (static_cast<int64_t>(rd.graph_index) << 20) | arc.tail;
    const int64_t k_head =
        (static_cast<int64_t>(rd.graph_index) << 20) | arc.head;
    ++var_node_votes[rd.var_a][k_tail];
    ++var_node_votes[rd.var_a][k_head];
    ++var_node_votes[rd.var_b][k_tail];
    ++var_node_votes[rd.var_b][k_head];
    in_raw_diff[rd.var_a] = true;
    in_raw_diff[rd.var_b] = true;
  }
  // Also let 1-var bounds vote for already-seen diff variables (helps degree-1
  // nodes!).
  for (const RawBound1& rb : raw_bounds1) {
    if (!in_raw_diff[rb.var]) continue;
    const RouteArc& arc = graphs_[rb.graph_index].arcs[rb.arc_index];
    const int64_t k_tail =
        (static_cast<int64_t>(rb.graph_index) << 20) | arc.tail;
    const int64_t k_head =
        (static_cast<int64_t>(rb.graph_index) << 20) | arc.head;
    ++var_node_votes[rb.var][k_tail];
    ++var_node_votes[rb.var][k_head];
  }

  std::vector<int> var_graph(num_vars, -1);
  std::vector<int> var_node(num_vars, -1);
  for (int v = 0; v < num_vars; ++v) {
    if (!in_raw_diff[v]) continue;
    int best_votes = 0;
    int second_votes = 0;
    int64_t best_key = -1;
    for (const auto& [key, cnt] : var_node_votes[v]) {
      if (cnt > best_votes) {
        second_votes = best_votes;
        best_votes = cnt;
        best_key = key;
      } else if (cnt > second_votes) {
        second_votes = cnt;
      }
    }
    if (best_votes >= 2 && best_votes > second_votes) {
      var_graph[v] = static_cast<int>(best_key >> 20);
      var_node[v] = static_cast<int>(best_key & ((1 << 20) - 1));
    }
  }

  // Iterative resolution for degree-1 / tied variables using resolved partners.
  for (int iter = 0; iter < 3; ++iter) {
    bool changed = false;
    for (const RawDiff& rd : raw_diffs) {
      const RouteArc& arc = graphs_[rd.graph_index].arcs[rd.arc_index];
      if (var_node[rd.var_a] >= 0 && var_node[rd.var_b] < 0 &&
          var_graph[rd.var_a] == rd.graph_index) {
        if (var_node[rd.var_a] == arc.tail) {
          var_graph[rd.var_b] = rd.graph_index;
          var_node[rd.var_b] = arc.head;
          changed = true;
        } else if (var_node[rd.var_a] == arc.head) {
          var_graph[rd.var_b] = rd.graph_index;
          var_node[rd.var_b] = arc.tail;
          changed = true;
        }
      } else if (var_node[rd.var_b] >= 0 && var_node[rd.var_a] < 0 &&
                 var_graph[rd.var_b] == rd.graph_index) {
        if (var_node[rd.var_b] == arc.tail) {
          var_graph[rd.var_a] = rd.graph_index;
          var_node[rd.var_a] = arc.head;
          changed = true;
        } else if (var_node[rd.var_b] == arc.head) {
          var_graph[rd.var_a] = rd.graph_index;
          var_node[rd.var_a] = arc.tail;
          changed = true;
        }
      }
    }
    if (!changed) break;
  }

  // A variable also used on arcs not incident to its node is shared by several
  // nodes (e.g. one vehicle label for a group of visits that must be on the
  // same route). A dimension (one value per node) cannot represent it.
  std::vector<bool> is_shared_var(num_vars, false);
  for (const RawDiff& rd : raw_diffs) {
    const RouteArc& arc = graphs_[rd.graph_index].arcs[rd.arc_index];
    for (const int v : {rd.var_a, rd.var_b}) {
      if (var_graph[v] == rd.graph_index && var_node[v] != arc.tail &&
          var_node[v] != arc.head) {
        is_shared_var[v] = true;
      }
    }
  }

  // Step 2: Cluster variables into connected dimension components via DSU.
  // Only unite variables belonging to the same graph and connected by valid
  // (tail, head) arc-enforced differences.
  Dsu dsu(num_vars);
  std::vector<int> valid_diff_indices;
  valid_diff_indices.reserve(raw_diffs.size());
  for (int i = 0; i < static_cast<int>(raw_diffs.size()); ++i) {
    const RawDiff& rd = raw_diffs[i];
    if (var_graph[rd.var_a] != rd.graph_index ||
        var_graph[rd.var_b] != rd.graph_index) {
      continue;
    }
    const RouteArc& arc = graphs_[rd.graph_index].arcs[rd.arc_index];
    const int na = var_node[rd.var_a];
    const int nb = var_node[rd.var_b];
    if ((na == arc.tail && nb == arc.head) ||
        (na == arc.head && nb == arc.tail)) {
      dsu.Unite(rd.var_a, rd.var_b);
      valid_diff_indices.push_back(i);
    }
  }

  // Group valid_diff_indices by DSU root.
  absl::flat_hash_map<int, std::vector<int>> comp_diffs;
  for (const int idx : valid_diff_indices) {
    const int root = dsu.Find(raw_diffs[idx].var_a);
    comp_diffs[root].push_back(idx);
  }

  // Sort component roots for deterministic dimension ordering across runs.
  std::vector<int> sorted_roots;
  sorted_roots.reserve(comp_diffs.size());
  for (const auto& [root, _] : comp_diffs) sorted_roots.push_back(root);
  std::sort(sorted_roots.begin(), sorted_roots.end());

  // Map each variable -> its final dimension index for attaching RawBound1.
  std::vector<int> var_to_dim(num_vars, -1);

  for (const int root : sorted_roots) {
    const auto& diff_idxs = comp_diffs[root];
    const int g_idx = raw_diffs[diff_idxs[0]].graph_index;
    const RouteGraphPrimitive& g = graphs_[g_idx];

    // Verify at most one variable per node in this component, and no variable
    // shared by several nodes.
    std::vector<int> node_var(g.num_nodes, -1);
    bool conflict = false;
    for (const int idx : diff_idxs) {
      const RawDiff& rd = raw_diffs[idx];
      for (const int v : {rd.var_a, rd.var_b}) {
        if (is_shared_var[v]) {
          conflict = true;
          break;
        }
        const int u = var_node[v];
        if (node_var[u] != -1 && node_var[u] != v) {
          conflict = true;
          break;
        }
        node_var[u] = v;
      }
      if (conflict) break;
    }
    if (conflict) continue;

    // Count increasing vs decreasing differences along (tail -> head):
    // rewrite each diff into c[head] - c[tail] in [d_min, d_max].
    int inc_count = 0;
    int dec_count = 0;
    for (const int idx : diff_idxs) {
      const RawDiff& rd = raw_diffs[idx];
      const RouteArc& arc = g.arcs[rd.arc_index];
      int64_t d_min = rd.lb;
      int64_t d_max = rd.ub;
      if (var_node[rd.var_a] == arc.tail) {
        // rd is c[tail] - c[head] in [lb, ub] => c[head] - c[tail] in [-ub,-lb]
        const int64_t new_min = (rd.ub >= kDimMaxInf) ? kDimMinInf : -rd.ub;
        const int64_t new_max = (rd.lb <= kDimMinInf) ? kDimMaxInf : -rd.lb;
        d_min = new_min;
        d_max = new_max;
      }
      if (d_min > 0) ++inc_count;
      if (d_max < 0) ++dec_count;
    }

    ArcDimensionPrimitive dim;
    dim.graph_index = g_idx;
    dim.negated_vars = (dec_count > inc_count);
    dim.node_var = std::move(node_var);
    dim.node_min.assign(g.num_nodes, 0);
    dim.node_max.assign(g.num_nodes, 0);
    dim.node_domains.assign(g.num_nodes, Domain(0, 0));
    dim.arc_min_delta.assign(g.arcs.size(), kDimMinInf);
    dim.arc_max_delta.assign(g.arcs.size(), kDimMaxInf);

    const int dim_idx = static_cast<int>(dimensions_.size());
    for (int u = 0; u < g.num_nodes; ++u) {
      const int v = dim.node_var[u];
      if (v >= 0) {
        var_to_dim[v] = dim_idx;
        Domain d = ReadDomainFromProto(model_->variables(v));
        if (dim.negated_vars) d = d.Negation();
        dim.node_domains[u] = d;
        dim.node_min[u] = d.Min();
        dim.node_max[u] = d.Max();
        if (d.NumIntervals() > 1) dim.has_holey_domains = true;
      } else {
        // Implicit/fixed depot node (no explicit CP-SAT variable): leave
        // [0, 0] for start depot (or unconstrained if non-depot).
        if (!g.is_depot[u]) {
          dim.node_min[u] = kDimMinInf;
          dim.node_max[u] = kDimMaxInf;
          dim.node_domains[u] = Domain(kDimMinInf, kDimMaxInf);
        }
      }
    }

    // Populate arc transitions in normalized y-space:
    //   y[head] - y[tail] in [d_min, d_max]
    for (const int idx : diff_idxs) {
      const RawDiff& rd = raw_diffs[idx];
      const RouteArc& arc = g.arcs[rd.arc_index];
      int64_t d_min = rd.lb;
      int64_t d_max = rd.ub;
      // Want c[head] - c[tail] in [d_min, d_max]:
      if (var_node[rd.var_a] == arc.tail) {
        const int64_t nm = (rd.ub >= kDimMaxInf) ? kDimMinInf : -rd.ub;
        const int64_t nx = (rd.lb <= kDimMinInf) ? kDimMaxInf : -rd.lb;
        d_min = nm;
        d_max = nx;
      }
      // If negated_vars, y = -c => y[head] - y[tail] = -(c[head] - c[tail]).
      if (dim.negated_vars) {
        const int64_t nm = (d_max >= kDimMaxInf) ? kDimMinInf : -d_max;
        const int64_t nx = (d_min <= kDimMinInf) ? kDimMaxInf : -d_min;
        d_min = nm;
        d_max = nx;
      }
      dim.arc_min_delta[rd.arc_index] =
          std::max(dim.arc_min_delta[rd.arc_index], d_min);
      dim.arc_max_delta[rd.arc_index] =
          std::min(dim.arc_max_delta[rd.arc_index], d_max);
      is_owned_constraint_[rd.ct_index] = true;
    }

    dimensions_.push_back(std::move(dim));
  }

  // Step 3: Attach 1-var arc-enforced bounds (e.g. cvrp_solomon depot
  // departure/return bounds `arc(0->u) => y[u] in [lb, ub]` or
  // `arc(u->0) => y[u] in [lb, ub]`).
  for (const RawBound1& rb : raw_bounds1) {
    if (is_owned_constraint_[rb.ct_index]) continue;
    const int d_idx = var_to_dim[rb.var];
    if (d_idx < 0) continue;
    ArcDimensionPrimitive& dim = dimensions_[d_idx];
    if (dim.graph_index != rb.graph_index) continue;
    const RouteGraphPrimitive& g = graphs_[rb.graph_index];
    const RouteArc& arc = g.arcs[rb.arc_index];
    const int u = var_node[rb.var];
    if (u != arc.tail && u != arc.head) continue;

    int64_t y_lb = rb.lb;
    int64_t y_ub = rb.ub;
    if (dim.negated_vars) {
      const int64_t nm = (rb.ub >= kDimMaxInf) ? kDimMinInf : -rb.ub;
      const int64_t nx = (rb.lb <= kDimMinInf) ? kDimMaxInf : -rb.lb;
      y_lb = nm;
      y_ub = nx;
    }

    const bool on_head = (u == arc.head);
    const int other = on_head ? arc.tail : arc.head;
    // If the other endpoint is a depot with implicit/fixed value, fold into
    // arc_min_delta / arc_max_delta directly when clean, AND also record in
    // arc_endpoint_bounds if non-trivial!
    if (g.is_depot[other] && dim.node_var[other] < 0) {
      if (on_head) {
        // arc(depot -> head) => y[head] in [y_lb, y_ub] (with y[depot] = 0).
        dim.arc_min_delta[rb.arc_index] =
            std::max(dim.arc_min_delta[rb.arc_index], y_lb);
        dim.arc_max_delta[rb.arc_index] =
            std::min(dim.arc_max_delta[rb.arc_index], y_ub);
      } else {
        // arc(tail -> depot) => y[tail] in [y_lb, y_ub].
        // Record as endpoint bound (and if y_ub < node_max[tail], return-to-
        // depot transit is implicitly depot_end_max - y_ub).
        dim.arc_endpoint_bounds.push_back(
            {rb.arc_index, /*on_head=*/false, y_lb, y_ub});
      }
    } else {
      dim.arc_endpoint_bounds.push_back({rb.arc_index, on_head, y_lb, y_ub});
    }
    is_owned_constraint_[rb.ct_index] = true;
  }

  // Step 3b: Attach 2-arc consecutive chain 1-var bounds
  // `(arc1 ∧ arc2) => y[u] in [lb, ub]` on incident nodes of the 2-arc chain.
  for (const RawBound2& rb : raw_bounds2) {
    if (is_owned_constraint_[rb.ct_index]) continue;
    const int d_idx = var_to_dim[rb.var];
    if (d_idx < 0) continue;
    ArcDimensionPrimitive& dim = dimensions_[d_idx];
    if (dim.graph_index != rb.graph_index) continue;
    const RouteGraphPrimitive& g = graphs_[rb.graph_index];
    const RouteArc& a1 = g.arcs[rb.arc1];
    const RouteArc& a2 = g.arcs[rb.arc2];
    const int u = var_node[rb.var];
    if (u != a1.tail && u != a1.head && u != a2.head) continue;

    int64_t y_lb = rb.lb;
    int64_t y_ub = rb.ub;
    if (dim.negated_vars) {
      const int64_t nm = (rb.ub >= kDimMaxInf) ? kDimMinInf : -rb.ub;
      const int64_t nx = (rb.lb <= kDimMinInf) ? kDimMaxInf : -rb.lb;
      y_lb = nm;
      y_ub = nx;
    }
    if (y_lb > dim.node_min[u] || y_ub < dim.node_max[u]) {
      dim.arc_pair_bounds.push_back({rb.arc1, rb.arc2, u, y_lb, y_ub});
    }
    is_owned_constraint_[rb.ct_index] = true;
  }
}

void RoutingIndex::ExtractSplitLinkDimensions() {
  if (arc_var_eqs_.empty()) return;
  const int num_vars = model_->variables_size();
  const int num_cts = model_->constraints_size();

  // Build O(1) lookup from `(ave_idx, arc_index)` -> transition value for all
  // `ArcVarEqPrimitive`s (both outgoing `!by_head` and incoming `by_head`).
  std::vector<absl::flat_hash_map<int, int64_t>> ave_arc_val(
      arc_var_eqs_.size());
  for (size_t i = 0; i < arc_var_eqs_.size(); ++i) {
    ave_arc_val[i].reserve(arc_var_eqs_[i].arc_values.size());
    for (const auto& [a_idx, val] : arc_var_eqs_[i].arc_values) {
      ave_arc_val[i][a_idx] = val;
    }
  }

  // Track already-claimed dimension variables so we don't duplicate them.
  std::vector<bool> is_existing_dim_var(num_vars, false);
  for (const ArcDimensionPrimitive& dim : dimensions_) {
    for (const int v : dim.node_var) {
      if (v >= 0) is_existing_dim_var[v] = true;
    }
  }

  // 1) Collect outgoing SplitLinks (`!ave.by_head`):
  //    - Direct `ave` variable itself (`y_var = -1`, `ct_index = -1`).
  //    - 3-var `y + ave - out <= 0` / `== 0` (`fzn_cvrp` customer nodes).
  //    - 2-var `ave - out <= -c` / `== -c` (`fzn_cvrp` fixed-0 start depots).
  //    - 2-var `y - out <= -c` / `== -c` (presolve-fixed constant `ave = c`).
  struct OutLink {
    int y_var = -1;  // -1 if fixed-0 depot start.
    int ave_idx = -1;
    int64_t const_offset = 0;  // Used when `ave_idx == -1` or `y_var == -1`.
    int ct_index = -1;
    bool is_exact_eq = false;
  };
  absl::flat_hash_map<int, OutLink> var_to_out_link;
  absl::flat_hash_map<int, OutLink> var_to_const_out_link;
  for (size_t i = 0; i < arc_var_eqs_.size(); ++i) {
    if (!arc_var_eqs_[i].by_head && arc_var_eqs_[i].var >= 0) {
      var_to_out_link[arc_var_eqs_[i].var] = {.y_var = -1,
                                              .ave_idx = static_cast<int>(i),
                                              .const_offset = 0,
                                              .ct_index = -1,
                                              .is_exact_eq = true};
    }
  }

  // 2) Collect incoming `lin_max` links:
  //    - Simple: `y_target = max(const_floor, in_var)` ->
  //    `var_to_in_max[in_var]`
  //    - Direct-sum (`fzn_2025_tsptw` Form B3):
  //      `y_target = max(const_floor, prev_var + ave_var)` -> `var_to_in_link`
  struct InMaxLink {
    int y_var = -1;
    int64_t floor_val = kDimMinInf;
    int ct_index = -1;
  };
  absl::flat_hash_map<int, InMaxLink> var_to_in_max;

  struct InLink {
    int y_var = -1;
    int ave_idx = -1;
    int arr_var = -1;  // Intermediate `arrival` var if Form B1, else -1.
    int sum_ct = -1;
    int max_ct = -1;
    bool is_in_max = false;
    bool is_exact = false;
  };
  absl::flat_hash_map<int, InLink> var_to_in_link;
  absl::flat_hash_map<int, InLink> var_to_rev_in_link;

  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct) ||
        ct.constraint_case() != ConstraintProto::kLinMax) {
      continue;
    }
    const LinearArgumentProto& lm = ct.lin_max();
    if (lm.target().vars_size() != 1 || lm.target().coeffs(0) != 1 ||
        lm.target().offset() != 0 || lm.exprs_size() != 2) {
      continue;
    }
    const int y_v = lm.target().vars(0);
    if (is_existing_dim_var[y_v]) continue;
    int in_v = -1;
    int sum_v0 = -1;
    int sum_v1 = -1;
    int64_t fl = kDimMinInf;
    bool has_const = false;
    bool ok = true;
    for (int k = 0; k < 2; ++k) {
      const LinearExpressionProto& ex = lm.exprs(k);
      if (ex.vars_size() == 0) {
        fl = ex.offset();
        has_const = true;
      } else if (ex.vars_size() == 1 && ex.coeffs(0) == 1 && ex.offset() == 0) {
        in_v = ex.vars(0);
      } else if (ex.vars_size() == 2 && ex.coeffs(0) == 1 &&
                 ex.coeffs(1) == 1 && ex.offset() == 0) {
        sum_v0 = ex.vars(0);
        sum_v1 = ex.vars(1);
      } else {
        ok = false;
      }
    }
    if (!ok || !has_const) continue;
    // Only absorb `y_v = max(fl, ...)` when `fl <= var_min_[y_v]` so `y_v`'s
    // domain already enforces the floor `fl` cleanly.
    if (fl > var_min_[y_v]) continue;
    if (in_v >= 0 && in_v != y_v) {
      var_to_in_max[in_v] = {y_v, fl, c};
    } else if (sum_v0 >= 0 && sum_v1 >= 0) {
      const int ave0 = var_to_arc_var_eq_[sum_v0];
      const int ave1 = var_to_arc_var_eq_[sum_v1];
      auto record_sum_max = [&](int prev_v, int ave_idx) {
        auto& tbl =
            arc_var_eqs_[ave_idx].by_head ? var_to_in_link : var_to_rev_in_link;
        tbl[prev_v] = {.y_var = y_v,
                       .ave_idx = ave_idx,
                       .arr_var = -1,
                       .sum_ct = -1,
                       .max_ct = c,
                       .is_in_max = true,
                       .is_exact = false};
      };
      if (ave0 >= 0 && sum_v1 != y_v) {
        record_sum_max(sum_v1, ave0);
      } else if (ave1 >= 0 && sum_v0 != y_v) {
        record_sum_max(sum_v0, ave1);
      }
    }
  }

  // Scan unowned non-enforced linear constraints for outgoing (`!by_head`) and
  // incoming (`by_head`) SplitLinks, plus candidate 2-var sum bounds.
  struct SumBoundCand {
    int ct_index;
    int prev_var;
    int ave_var;
    int64_t lo;
    int64_t hi;
  };
  std::vector<SumBoundCand> sum_bound_cands;

  auto safe_neg = [](int64_t x) -> int64_t {
    if (x <= kDimMinInf) return kDimMaxInf;
    if (x >= kDimMaxInf) return kDimMinInf;
    return -x;
  };

  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct) ||
        ct.constraint_case() != ConstraintProto::kLinear) {
      continue;
    }
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;

    if (lin.vars_size() == 2) {
      const int64_t c0 = lin.coeffs(0);
      const int64_t c1 = lin.coeffs(1);
      if (std::abs(c0) != 1 || std::abs(c1) != 1) continue;
      const int v0 = lin.vars(0);
      const int v1 = lin.vars(1);
      if (c0 == c1) {
        // Candidate 2-var sum bound `prev + ave in [lo, hi]` (Form B3 residual
        // left when presolve substitutes `arrival` out of `lin_max`).
        const int64_t lo = (c0 > 0) ? lin.domain(0) : safe_neg(lin.domain(1));
        const int64_t hi = (c0 > 0) ? lin.domain(1) : safe_neg(lin.domain(0));
        if (var_to_arc_var_eq_[v0] >= 0) {
          sum_bound_cands.push_back({c, v1, v0, lo, hi});
        } else if (var_to_arc_var_eq_[v1] >= 0) {
          sum_bound_cands.push_back({c, v0, v1, lo, hi});
        }
        continue;
      }
      // `c0 == -c1`: check `ave - out <= -const_offset` (`fzn_cvrp` start
      // depot where `y[start_depot] == 0` was folded out!).
      int ave_pos = -1;
      for (int k = 0; k < 2; ++k) {
        const int v = lin.vars(k);
        if (var_to_arc_var_eq_[v] >= 0 &&
            !arc_var_eqs_[var_to_arc_var_eq_[v]].by_head) {
          ave_pos = k;
          break;
        }
      }
      if (ave_pos >= 0) {
        const int out_v = lin.vars(1 - ave_pos);
        if (!is_existing_dim_var[out_v] && !var_to_out_link.contains(out_v)) {
          const int64_t ca = lin.coeffs(ave_pos);
          const int64_t lb = (ca > 0) ? lin.domain(0) : safe_neg(lin.domain(1));
          const int64_t ub = (ca > 0) ? lin.domain(1) : safe_neg(lin.domain(0));
          if (ub <= 0 && ub > kDimMinInf) {
            var_to_out_link[out_v] = {
                .y_var = -1,
                .ave_idx = var_to_arc_var_eq_[lin.vars(ave_pos)],
                .const_offset = -ub,
                .ct_index = c,
                .is_exact_eq = (lb == ub)};
          }
        }
      } else if (!is_existing_dim_var[v0] && !is_existing_dim_var[v1]) {
        // Candidate constant-offset `y - out <= -const_offset` (e.g. when
        // presolve fixed `ave` to a constant `c > 0` on `fzn_cvrp`).
        // Normalize `c0*(v0 - v1) in [d_lo, d_hi]` -> `v0 - v1 in [lb, ub]`.
        const int64_t lb = (c0 > 0) ? lin.domain(0) : safe_neg(lin.domain(1));
        const int64_t ub = (c0 > 0) ? lin.domain(1) : safe_neg(lin.domain(0));
        if (ub <= 0 && ub > kDimMinInf) {
          var_to_const_out_link[v1] = {.y_var = v0,
                                       .ave_idx = -1,
                                       .const_offset = -ub,
                                       .ct_index = c,
                                       .is_exact_eq = (lb == ub)};
        } else if (lb >= 0 && lb < kDimMaxInf) {
          var_to_const_out_link[v0] = {.y_var = v1,
                                       .ave_idx = -1,
                                       .const_offset = lb,
                                       .ct_index = c,
                                       .is_exact_eq = (lb == ub)};
        }
      }
      continue;
    }

    if (lin.vars_size() != 3) continue;
    // Match `s*(x + ave - z) in [d_lo, d_hi]` with unit coeffs.
    int ave_pos = -1;
    for (int k = 0; k < 3; ++k) {
      const int v = lin.vars(k);
      if (var_to_arc_var_eq_[v] >= 0 && std::abs(lin.coeffs(k)) == 1) {
        ave_pos = k;
        break;
      }
    }
    if (ave_pos < 0) continue;
    const int ave_idx = var_to_arc_var_eq_[lin.vars(ave_pos)];
    const int i0 = (ave_pos + 1) % 3;
    const int i1 = (ave_pos + 2) % 3;
    const int64_t ca = lin.coeffs(ave_pos);
    const int64_t c0 = lin.coeffs(i0);
    const int64_t c1 = lin.coeffs(i1);
    if (std::abs(c0) != 1 || std::abs(c1) != 1 || c0 != -c1) continue;
    // Variable with same sign as `ave` is `x_v` (`y` or `prev`), opposite is
    // `z_v`.
    const int x_v = (c0 == ca) ? lin.vars(i0) : lin.vars(i1);
    const int z_v = (c0 == ca) ? lin.vars(i1) : lin.vars(i0);
    // Normalize `ca*(x_v + ave - z_v) in [d_lo, d_hi]` -> `x_v + ave - z_v in
    // [lb, ub]`.
    const int64_t lb = (ca > 0) ? lin.domain(0) : safe_neg(lin.domain(1));
    const int64_t ub = (ca > 0) ? lin.domain(1) : safe_neg(lin.domain(0));
    if (ub != 0) continue;  // Need `z_v >= x_v + ave`.
    const bool is_exact = (lb == 0);

    if (!arc_var_eqs_[ave_idx].by_head) {
      if (!is_existing_dim_var[x_v] && !is_existing_dim_var[z_v]) {
        var_to_out_link[z_v] = {.y_var = x_v,
                                .ave_idx = ave_idx,
                                .const_offset = 0,
                                .ct_index = c,
                                .is_exact_eq = is_exact};
      }
      // Also record as reversed predecessor-circuit InLink (`fzn_2025_tsptw`):
      // `arr_v == prev_v + ave_v` (with optional `y_v = max(e_v, arr_v)`).
      int y_v = z_v;
      int arr_v = -1;
      int max_ct = -1;
      bool is_in_max = false;
      if (const auto mit = var_to_in_max.find(z_v);
          mit != var_to_in_max.end()) {
        y_v = mit->second.y_var;
        arr_v = z_v;
        max_ct = mit->second.ct_index;
        is_in_max = true;
      }
      if (!is_existing_dim_var[y_v]) {
        var_to_rev_in_link[x_v] = {.y_var = y_v,
                                   .ave_idx = ave_idx,
                                   .arr_var = arr_v,
                                   .sum_ct = c,
                                   .max_ct = max_ct,
                                   .is_in_max = is_in_max,
                                   .is_exact = is_exact};
      }
    } else {
      // Incoming `by_head` SplitLink: `z_v >= x_v + ave` (Forms B1 & B2).
      int y_v = z_v;
      int arr_v = -1;
      int max_ct = -1;
      bool is_in_max = false;
      if (const auto mit = var_to_in_max.find(z_v);
          mit != var_to_in_max.end()) {
        y_v = mit->second.y_var;
        arr_v = z_v;
        max_ct = mit->second.ct_index;
        is_in_max = true;
      }
      if (is_existing_dim_var[y_v]) continue;
      var_to_in_link[x_v] = {.y_var = y_v,
                             .ave_idx = ave_idx,
                             .arr_var = arr_v,
                             .sum_ct = c,
                             .max_ct = max_ct,
                             .is_in_max = is_in_max,
                             .is_exact = is_exact};
    }
  }

  // 3) Match unclaimed 1-var & 2-var enforced equalities on graph arcs.
  struct SplitTrans {
    int ct_index;
    int graph_index;
    int arc_index;
    int tail_u;
    int head_v;
    int y_u;       // -1 if fixed-0 start depot.
    int y_v;       // Canonical node var at `head_v` (or depot_end_var).
    int out_var;   // Outgoing aux var at `tail_u`, or -1.
    int in_var;    // Incoming `arrival` aux var at `head_v`, or -1.
    int prev_var;  // Incoming `prev_dep` aux var at `head_v` (`by_head`), or
                   // -1.
    int64_t d_uv;
    bool is_exact_out;
    bool is_in_max;
    int out_ct;
    int in_ct;
    int extra_ct;
    bool is_reversed = false;
  };
  std::vector<SplitTrans> transitions;

  // Track candidate return-to-depot / const-offset 2-var enforced equalities
  // for a second pass once primary transitions identify canonical `y` vars.
  struct DeferredEq {
    int ct_index;
    int graph_index;
    int arc_index;
    int tail_u;
    int head_v;
    int va;
    int vb;
  };
  std::vector<DeferredEq> deferred_eqs;

  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const int enf = SingleActiveEnforcementLit(ct, *this);
    if (enf == kNoRouteLit) continue;
    const auto [g_idx, a_idx] = LitToArc(enf);
    if (g_idx < 0) continue;
    const RouteArc& arc = graphs_[g_idx].arcs[a_idx];
    if (arc.tail == arc.head) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;

    // 3a) 1-var enforced equality `arc(depot -> v) => prev_v == c0` (`by_head`)
    //     OR reversed `arc(v -> depot) => prev_v == c0` (`!by_head`).
    if (lin.vars_size() == 1 && lin.domain(0) == lin.domain(1) &&
        std::abs(lin.coeffs(0)) == 1) {
      const int prev_cand = lin.vars(0);
      const int64_t c0 = lin.domain(0) / lin.coeffs(0);
      bool matched = false;
      if (const auto iit = var_to_in_link.find(prev_cand);
          iit != var_to_in_link.end()) {
        const InLink& il = iit->second;
        const ArcVarEqPrimitive& ave = arc_var_eqs_[il.ave_idx];
        if (ave.graph_index == g_idx && ave.node == arc.head) {
          const auto vit = ave_arc_val[il.ave_idx].find(a_idx);
          if (vit != ave_arc_val[il.ave_idx].end() &&
              !is_existing_dim_var[il.y_var]) {
            transitions.push_back({.ct_index = c,
                                   .graph_index = g_idx,
                                   .arc_index = a_idx,
                                   .tail_u = arc.tail,
                                   .head_v = arc.head,
                                   .y_u = -1,
                                   .y_v = il.y_var,
                                   .out_var = -1,
                                   .in_var = il.arr_var,
                                   .prev_var = prev_cand,
                                   .d_uv = CapAdd(c0, vit->second),
                                   .is_exact_out = il.is_exact,
                                   .is_in_max = il.is_in_max,
                                   .out_ct = il.sum_ct,
                                   .in_ct = il.max_ct,
                                   .extra_ct = -1,
                                   .is_reversed = false});
            matched = true;
          }
        }
      }
      if (!matched) {
        if (const auto rit = var_to_rev_in_link.find(prev_cand);
            rit != var_to_rev_in_link.end()) {
          const InLink& il = rit->second;
          const ArcVarEqPrimitive& ave = arc_var_eqs_[il.ave_idx];
          if (ave.graph_index == g_idx && ave.node == arc.tail) {
            const auto vit = ave_arc_val[il.ave_idx].find(a_idx);
            if (vit != ave_arc_val[il.ave_idx].end() &&
                !is_existing_dim_var[il.y_var]) {
              transitions.push_back({.ct_index = c,
                                     .graph_index = g_idx,
                                     .arc_index = a_idx,
                                     .tail_u = arc.tail,
                                     .head_v = arc.head,
                                     .y_u = il.y_var,
                                     .y_v = -1,
                                     .out_var = -1,
                                     .in_var = il.arr_var,
                                     .prev_var = prev_cand,
                                     .d_uv = CapAdd(c0, vit->second),
                                     .is_exact_out = il.is_exact,
                                     .is_in_max = il.is_in_max,
                                     .out_ct = il.sum_ct,
                                     .in_ct = il.max_ct,
                                     .extra_ct = -1,
                                     .is_reversed = true});
            }
          }
        }
      }
      continue;
    }

    if (lin.vars_size() != 2) continue;
    if (lin.domain(0) != 0 || lin.domain(1) != 0) continue;
    if (lin.coeffs(0) == 0 || lin.coeffs(0) != -lin.coeffs(1)) continue;

    const int va = lin.vars(0);
    const int vb = lin.vars(1);

    // 3b) Try outgoing SplitLink `arc(u->v) => out_u == in_v`.
    auto try_out_orient = [&](int out_cand, int in_cand) -> bool {
      const auto oit = var_to_out_link.find(out_cand);
      if (oit == var_to_out_link.end()) return false;
      const OutLink& ol = oit->second;
      const ArcVarEqPrimitive& ave = arc_var_eqs_[ol.ave_idx];
      if (ave.graph_index != g_idx || ave.node != arc.tail) return false;
      const auto vit = ave_arc_val[ol.ave_idx].find(a_idx);
      if (vit == ave_arc_val[ol.ave_idx].end()) return false;

      int y_v = in_cand;
      bool is_in_max = false;
      int in_ct = -1;
      if (const auto mit = var_to_in_max.find(in_cand);
          mit != var_to_in_max.end()) {
        y_v = mit->second.y_var;
        is_in_max = true;
        in_ct = mit->second.ct_index;
      }
      if (is_existing_dim_var[y_v]) return false;
      transitions.push_back({.ct_index = c,
                             .graph_index = g_idx,
                             .arc_index = a_idx,
                             .tail_u = arc.tail,
                             .head_v = arc.head,
                             .y_u = ol.y_var,
                             .y_v = y_v,
                             .out_var = (ol.ct_index >= 0) ? out_cand : -1,
                             .in_var = is_in_max ? in_cand : -1,
                             .prev_var = -1,
                             .d_uv = CapAdd(ol.const_offset, vit->second),
                             .is_exact_out = ol.is_exact_eq,
                             .is_in_max = is_in_max,
                             .out_ct = ol.ct_index,
                             .in_ct = in_ct,
                             .extra_ct = -1,
                             .is_reversed = false});
      return true;
    };

    // 3c) Try incoming `by_head` SplitLink `arc(u->v) => y_u == prev_v`.
    auto try_in_orient = [&](int y_u_cand, int prev_cand) -> bool {
      const auto iit = var_to_in_link.find(prev_cand);
      if (iit == var_to_in_link.end()) return false;
      const InLink& il = iit->second;
      const ArcVarEqPrimitive& ave = arc_var_eqs_[il.ave_idx];
      if (ave.graph_index != g_idx || ave.node != arc.head) return false;
      const auto vit = ave_arc_val[il.ave_idx].find(a_idx);
      if (vit == ave_arc_val[il.ave_idx].end()) return false;
      if (is_existing_dim_var[y_u_cand] || is_existing_dim_var[il.y_var]) {
        return false;
      }
      transitions.push_back({.ct_index = c,
                             .graph_index = g_idx,
                             .arc_index = a_idx,
                             .tail_u = arc.tail,
                             .head_v = arc.head,
                             .y_u = y_u_cand,
                             .y_v = il.y_var,
                             .out_var = -1,
                             .in_var = il.arr_var,
                             .prev_var = prev_cand,
                             .d_uv = vit->second,
                             .is_exact_out = il.is_exact,
                             .is_in_max = il.is_in_max,
                             .out_ct = il.sum_ct,
                             .in_ct = il.max_ct,
                             .extra_ct = -1,
                             .is_reversed = false});
      return true;
    };

    // 3c') Try reversed predecessor-circuit SplitLink (`fzn_2025_tsptw`):
    //      `arc(tail=v -> head=u) => prev_v == y_u` with `y_v >= prev_v +
    //      ave[v]`.
    auto try_rev_in_orient = [&](int prev_cand, int y_head_cand) -> bool {
      const auto rit = var_to_rev_in_link.find(prev_cand);
      if (rit == var_to_rev_in_link.end()) return false;
      const InLink& il = rit->second;
      const ArcVarEqPrimitive& ave = arc_var_eqs_[il.ave_idx];
      if (ave.graph_index != g_idx || ave.node != arc.tail) return false;
      const auto vit = ave_arc_val[il.ave_idx].find(a_idx);
      if (vit == ave_arc_val[il.ave_idx].end()) return false;
      if (is_existing_dim_var[y_head_cand] || is_existing_dim_var[il.y_var]) {
        return false;
      }
      transitions.push_back({.ct_index = c,
                             .graph_index = g_idx,
                             .arc_index = a_idx,
                             .tail_u = arc.tail,
                             .head_v = arc.head,
                             .y_u = il.y_var,
                             .y_v = y_head_cand,
                             .out_var = -1,
                             .in_var = il.arr_var,
                             .prev_var = prev_cand,
                             .d_uv = vit->second,
                             .is_exact_out = il.is_exact,
                             .is_in_max = il.is_in_max,
                             .out_ct = il.sum_ct,
                             .in_ct = il.max_ct,
                             .extra_ct = -1,
                             .is_reversed = true});
      return true;
    };

    if (!try_out_orient(va, vb) && !try_out_orient(vb, va) &&
        !try_in_orient(va, vb) && !try_in_orient(vb, va) &&
        !try_rev_in_orient(va, vb) && !try_rev_in_orient(vb, va)) {
      deferred_eqs.push_back({c, g_idx, a_idx, arc.tail, arc.head, va, vb});
    }
  }
  if (transitions.empty()) return;

  // 3d) Resolve deferred equalities against already-discovered canonical `y`
  //     variables:
  //     - Constant-offset outgoing SplitLink (`y_u - out_u <= -c`, `out_u ==
  //     y_v`).
  //     - Return-to-depot `by_head` link (`arc(u -> depot) => y_u ==
  //     prev_depot`).
  //     - Reversed start-depot link (`arc(depot -> u) => prev_depot == y_u`).
  absl::flat_hash_set<int> known_fwd_y_vars;
  absl::flat_hash_set<int> known_rev_y_vars;
  for (const SplitTrans& st : transitions) {
    auto& s = st.is_reversed ? known_rev_y_vars : known_fwd_y_vars;
    if (st.y_u >= 0) s.insert(st.y_u);
    if (st.y_v >= 0) s.insert(st.y_v);
  }
  for (const DeferredEq& de : deferred_eqs) {
    auto try_const_out = [&](int out_cand, int in_cand) -> bool {
      const auto cit = var_to_const_out_link.find(out_cand);
      if (cit == var_to_const_out_link.end()) return false;
      const OutLink& ol = cit->second;
      if (!known_fwd_y_vars.contains(ol.y_var) ||
          !known_fwd_y_vars.contains(in_cand)) {
        return false;
      }
      transitions.push_back({.ct_index = de.ct_index,
                             .graph_index = de.graph_index,
                             .arc_index = de.arc_index,
                             .tail_u = de.tail_u,
                             .head_v = de.head_v,
                             .y_u = ol.y_var,
                             .y_v = in_cand,
                             .out_var = out_cand,
                             .in_var = -1,
                             .prev_var = -1,
                             .d_uv = ol.const_offset,
                             .is_exact_out = ol.is_exact_eq,
                             .is_in_max = false,
                             .out_ct = ol.ct_index,
                             .in_ct = -1,
                             .extra_ct = -1,
                             .is_reversed = false});
      return true;
    };
    if (try_const_out(de.va, de.vb) || try_const_out(de.vb, de.va)) continue;

    const RouteGraphPrimitive& g = graphs_[de.graph_index];
    const int depot_node = (g.single_depot >= 0)
                               ? g.single_depot
                               : (g.num_vehicles == 1 && !g.start_depots.empty()
                                      ? g.start_depots[0]
                                      : -1);
    if (!g.is_giant_tour && depot_node >= 0 && de.head_v == depot_node) {
      auto try_depot_ret = [&](int y_u_cand, int ret_var) -> bool {
        if (!known_fwd_y_vars.contains(y_u_cand) ||
            known_fwd_y_vars.contains(ret_var) ||
            is_existing_dim_var[ret_var]) {
          return false;
        }
        transitions.push_back({.ct_index = de.ct_index,
                               .graph_index = de.graph_index,
                               .arc_index = de.arc_index,
                               .tail_u = de.tail_u,
                               .head_v = de.head_v,
                               .y_u = y_u_cand,
                               .y_v = ret_var,
                               .out_var = -1,
                               .in_var = -1,
                               .prev_var = -1,
                               .d_uv = 0,
                               .is_exact_out = true,
                               .is_in_max = false,
                               .out_ct = -1,
                               .in_ct = -1,
                               .extra_ct = -1,
                               .is_reversed = false});
        return true;
      };
      if (try_depot_ret(de.va, de.vb) || try_depot_ret(de.vb, de.va)) continue;
    }
    if (!g.is_giant_tour && depot_node >= 0 && de.tail_u == depot_node) {
      // Collect candidates per `start_var` first? Checked cleanly below by
      // verifying `start_var` appears on at least 2 `depot -> *` arcs, or
      // simply ignoring extra unrelated `start_var`s if a majority exists.
      auto try_rev_depot_start = [&](int y_head_cand, int start_var) -> bool {
        if (!known_rev_y_vars.contains(y_head_cand) ||
            known_rev_y_vars.contains(start_var) ||
            is_existing_dim_var[start_var]) {
          return false;
        }
        transitions.push_back({.ct_index = de.ct_index,
                               .graph_index = de.graph_index,
                               .arc_index = de.arc_index,
                               .tail_u = de.tail_u,
                               .head_v = de.head_v,
                               .y_u = start_var,
                               .y_v = y_head_cand,
                               .out_var = -1,
                               .in_var = -1,
                               .prev_var = -1,
                               .d_uv = 0,
                               .is_exact_out = true,
                               .is_in_max = false,
                               .out_ct = -1,
                               .in_ct = -1,
                               .extra_ct = -1,
                               .is_reversed = true});
        return true;
      };
      if (!try_rev_depot_start(de.va, de.vb)) {
        try_rev_depot_start(de.vb, de.va);
      }
    }
  }

  // 4) Cluster transitions per graph via DSU on canonical node variables `y_u`,
  //    `y_v` (ignoring `y_u == -1` fixed-0 depot starts).
  Dsu dsu(num_vars);
  for (const SplitTrans& st : transitions) {
    if (st.y_u >= 0 && st.y_v >= 0) {
      dsu.Unite(st.y_u, st.y_v);
    }
  }
  absl::flat_hash_map<int, std::vector<int>> comp_trans;
  for (int i = 0; i < static_cast<int>(transitions.size()); ++i) {
    const int anchor =
        (transitions[i].y_v >= 0) ? transitions[i].y_v : transitions[i].y_u;
    if (anchor >= 0) comp_trans[dsu.Find(anchor)].push_back(i);
  }
  std::vector<int> sorted_roots;
  sorted_roots.reserve(comp_trans.size());
  for (const auto& [r, _] : comp_trans) sorted_roots.push_back(r);
  std::sort(sorted_roots.begin(), sorted_roots.end());

  for (const int root : sorted_roots) {
    const auto& idxs = comp_trans[root];
    if (idxs.size() < 2) continue;
    const int g_idx = transitions[idxs[0]].graph_index;
    const bool is_rev_comp = transitions[idxs[0]].is_reversed;
    const RouteGraphPrimitive& g = graphs_[g_idx];
    const int depot_node = (g.single_depot >= 0)
                               ? g.single_depot
                               : (g.num_vehicles == 1 && !g.start_depots.empty()
                                      ? g.start_depots[0]
                                      : -1);

    ArcDimensionPrimitive dim;
    dim.graph_index = g_idx;
    dim.negated_vars = is_rev_comp;
    dim.node_var.assign(g.num_nodes, -1);
    dim.split_out_var.assign(g.num_nodes, -1);
    dim.split_in_var.assign(g.num_nodes, -1);
    dim.split_prev_var.assign(g.num_nodes, -1);
    dim.node_min.assign(g.num_nodes, 0);
    dim.node_max.assign(g.num_nodes, 0);
    dim.node_domains.assign(g.num_nodes, Domain(0, 0));
    dim.arc_min_delta.assign(g.arcs.size(), kDimMinInf);
    dim.arc_max_delta.assign(g.arcs.size(), kDimMaxInf);

    bool conflict = false;
    bool has_split_out = false;
    bool has_split_in = false;
    bool has_split_prev = false;
    for (const int ti : idxs) {
      const SplitTrans& st = transitions[ti];
      if (st.graph_index != g_idx || st.is_reversed != is_rev_comp) {
        conflict = true;
        break;
      }
      if (is_rev_comp) {
        // Reversed predecessor circuit: `y[tail_u] >= y[head_v] + d`
        // (i.e. `z[head_v] >= z[tail_u] + d` with `z = -y`).
        if (!g.is_giant_tour && depot_node >= 0 && st.tail_u == depot_node &&
            st.y_u >= 0) {
          bool used_as_head = false;
          for (const int tj : idxs) {
            if (transitions[tj].y_v == st.y_u) {
              used_as_head = true;
              break;
            }
          }
          if (!used_as_head) {
            if (dim.depot_start_var == -1) {
              dim.depot_start_var = st.y_u;
            } else if (dim.depot_start_var != st.y_u) {
              // Ignore secondary non-depot-start deferred equalities cleanly.
              continue;
            }
          } else {
            dim.node_var[st.tail_u] = st.y_u;
          }
        } else if (st.y_u >= 0) {
          if (dim.node_var[st.tail_u] != -1 &&
              dim.node_var[st.tail_u] != st.y_u) {
            conflict = true;
            break;
          }
          dim.node_var[st.tail_u] = st.y_u;
        }
        if (st.y_v >= 0) {
          if (dim.node_var[st.head_v] != -1 &&
              dim.node_var[st.head_v] != st.y_v) {
            conflict = true;
            break;
          }
          dim.node_var[st.head_v] = st.y_v;
        }
        if (st.in_var >= 0) {
          if (dim.split_in_var[st.tail_u] != -1 &&
              dim.split_in_var[st.tail_u] != st.in_var) {
            conflict = true;
            break;
          }
          dim.split_in_var[st.tail_u] = st.in_var;
          has_split_in = true;
        }
        if (st.prev_var >= 0) {
          if (dim.split_prev_var[st.tail_u] != -1 &&
              dim.split_prev_var[st.tail_u] != st.prev_var) {
            conflict = true;
            break;
          }
          dim.split_prev_var[st.tail_u] = st.prev_var;
          has_split_prev = true;
        }
        continue;
      }

      if (st.y_u >= 0) {
        if (dim.node_var[st.tail_u] != -1 &&
            dim.node_var[st.tail_u] != st.y_u) {
          conflict = true;
          break;
        }
        dim.node_var[st.tail_u] = st.y_u;
      }
      // Single-depot return-to-depot arrival var (`fzn_tsptw`): when `head_v`
      // is the single depot with fixed-0 start (`node_var[depot] == -1`) and
      // `st.y_v` never appears as a `y_u`, record it as `depot_end_var`.
      if (!g.is_giant_tour && g.num_vehicles == 1 && depot_node >= 0 &&
          st.head_v == depot_node && dim.node_var[st.head_v] == -1) {
        bool used_as_tail = false;
        for (const int tj : idxs) {
          if (transitions[tj].y_u == st.y_v) {
            used_as_tail = true;
            break;
          }
        }
        if (!used_as_tail) {
          if (dim.depot_end_var != -1 && dim.depot_end_var != st.y_v) {
            conflict = true;
            break;
          }
          dim.depot_end_var = st.y_v;
        } else {
          dim.node_var[st.head_v] = st.y_v;
        }
      } else {
        if (dim.node_var[st.head_v] != -1 &&
            dim.node_var[st.head_v] != st.y_v) {
          conflict = true;
          break;
        }
        dim.node_var[st.head_v] = st.y_v;
      }
      if (st.out_var >= 0) {
        if (dim.split_out_var[st.tail_u] != -1 &&
            dim.split_out_var[st.tail_u] != st.out_var) {
          conflict = true;
          break;
        }
        dim.split_out_var[st.tail_u] = st.out_var;
        has_split_out = true;
      }
      if (st.in_var >= 0) {
        if (dim.split_in_var[st.head_v] != -1 &&
            dim.split_in_var[st.head_v] != st.in_var) {
          conflict = true;
          break;
        }
        dim.split_in_var[st.head_v] = st.in_var;
        has_split_in = true;
      }
      if (st.prev_var >= 0) {
        if (dim.split_prev_var[st.head_v] != -1 &&
            dim.split_prev_var[st.head_v] != st.prev_var) {
          conflict = true;
          break;
        }
        dim.split_prev_var[st.head_v] = st.prev_var;
        has_split_prev = true;
      }
    }
    if (conflict) continue;

    for (int u = 0; u < g.num_nodes; ++u) {
      const int v = dim.node_var[u];
      if (v >= 0) {
        Domain d = ReadDomainFromProto(model_->variables(v));
        if (dim.negated_vars) d = d.Negation();
        dim.node_domains[u] = d;
        dim.node_min[u] = d.Min();
        dim.node_max[u] = d.Max();
        if (d.NumIntervals() > 1) dim.has_holey_domains = true;
      } else if (!g.is_depot[u]) {
        dim.node_min[u] = kDimMinInf;
        dim.node_max[u] = kDimMaxInf;
        dim.node_domains[u] = Domain(kDimMinInf, kDimMaxInf);
      }
    }
    if (dim.depot_end_var >= 0) {
      dim.depot_end_max = var_max_[dim.depot_end_var];
    }
    if (dim.depot_start_var >= 0 && dim.negated_vars) {
      dim.depot_start_min = -var_max_[dim.depot_start_var];
      dim.depot_start_max = -var_min_[dim.depot_start_var];
      dim.depot_end_max = 0;
    }

    for (const int ti : idxs) {
      const SplitTrans& st = transitions[ti];
      if (is_rev_comp && !g.is_giant_tour && depot_node >= 0 &&
          st.tail_u == depot_node && st.y_u >= 0 &&
          st.y_u != dim.depot_start_var && dim.node_var[depot_node] != st.y_u) {
        continue;
      }
      dim.arc_min_delta[st.arc_index] =
          std::max(dim.arc_min_delta[st.arc_index], st.d_uv);
      // When `y == prev + d` is exact because `early[y]` was 0 (or tightened
      // by presolve to `<= min_pred(y_min[pred] + d)`), earliest-arrival
      // evaluation never waits at `y` (`max(early, prev + d) == prev + d`), so
      // `arc_max_delta` is redundant and omitting it preserves `kTimeWindow`!
      bool auto_exact_no_wait = false;
      if (st.is_exact_out && !st.is_in_max && st.d_uv >= 0) {
        if (is_rev_comp && st.y_u >= 0) {
          const int64_t pred_min = (st.y_v >= 0) ? var_min_[st.y_v] : 0;
          if (CapAdd(pred_min, st.d_uv) >= var_min_[st.y_u]) {
            auto_exact_no_wait = true;
          }
        } else if (!is_rev_comp && st.y_v >= 0) {
          const int64_t pred_min = (st.y_u >= 0) ? var_min_[st.y_u] : 0;
          if (CapAdd(pred_min, st.d_uv) >= var_min_[st.y_v]) {
            auto_exact_no_wait = true;
          }
        }
      }
      if (st.is_exact_out && !st.is_in_max && !auto_exact_no_wait &&
          st.y_v != dim.depot_end_var && st.y_u != dim.depot_start_var &&
          dim.node_var[st.head_v] >= 0 && dim.node_var[st.tail_u] >= 0) {
        dim.arc_max_delta[st.arc_index] =
            std::min(dim.arc_max_delta[st.arc_index], st.d_uv);
      }
      is_owned_constraint_[st.ct_index] = true;
      if (st.out_ct >= 0) is_owned_constraint_[st.out_ct] = true;
      if (st.in_ct >= 0) is_owned_constraint_[st.in_ct] = true;
      if (st.extra_ct >= 0) is_owned_constraint_[st.extra_ct] = true;
    }

    // Mark provably-redundant 2-var sum bounds `prev_v + ave_v in [lo, hi]`
    // left over when presolve substitutes `arrival[v]` out of `lin_max`.
    if (has_split_prev) {
      for (const SumBoundCand& sb : sum_bound_cands) {
        if (is_owned_constraint_[sb.ct_index] ||
            is_redundant_constraint_[sb.ct_index]) {
          continue;
        }
        const int ave_idx = var_to_arc_var_eq_[sb.ave_var];
        if (ave_idx < 0) continue;
        const ArcVarEqPrimitive& ave = arc_var_eqs_[ave_idx];
        if (ave.graph_index != g_idx) continue;
        const int v = ave.node;
        if (dim.split_prev_var[v] != sb.prev_var || dim.node_var[v] < 0) {
          continue;
        }
        const int64_t y_v_max =
            dim.negated_vars ? -dim.node_min[v] : dim.node_max[v];
        if (sb.hi < y_v_max) continue;
        bool lb_guaranteed = true;
        const auto& adj = is_rev_comp ? g.out_arcs[v] : g.in_arcs[v];
        for (const int a : adj) {
          const int u = is_rev_comp ? g.arcs[a].head : g.arcs[a].tail;
          if (u == v) continue;
          if (dim.arc_min_delta[a] <= kDimMinInf ||
              (dim.node_var[u] < 0 && !g.is_depot[u])) {
            lb_guaranteed = false;
            break;
          }
          const int64_t u_min =
              (dim.node_var[u] >= 0)
                  ? (dim.negated_vars ? -dim.node_max[u] : dim.node_min[u])
                  : (dim.negated_vars ? 0 : dim.depot_start_min);
          if (CapAdd(u_min, dim.arc_min_delta[a]) < sb.lo) {
            lb_guaranteed = false;
            break;
          }
        }
        if (lb_guaranteed) {
          is_redundant_constraint_[sb.ct_index] = true;
        }
      }
    }

    if (!has_split_out) dim.split_out_var.clear();
    if (!has_split_in) dim.split_in_var.clear();
    if (!has_split_prev) dim.split_prev_var.clear();
    dimensions_.push_back(std::move(dim));
  }
}

void RoutingIndex::ClassifyDimensions() {
  for (ArcDimensionPrimitive& dim : dimensions_) {
    const RouteGraphPrimitive& g = graphs_[dim.graph_index];
    // Check if dimension already classified and endpoint caches built? Re-run
    // cleanly for all dimensions (fast O(|arcs|)).
    dim.arc_tail_lb.clear();
    dim.arc_tail_ub.clear();
    dim.arc_head_lb.clear();
    dim.arc_head_ub.clear();
    dim.arc_has_pair_bound.clear();
    dim.arc_pair_bounds_map.clear();
    dim.has_negative_transit = false;
    dim.has_upper_delta = false;

    // Check transitions across all active non-self arcs with defined deltas.
    for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
      const RouteArc& arc = g.arcs[a];
      if (arc.tail == arc.head) continue;
      const int64_t d_min = dim.arc_min_delta[a];
      const int64_t d_max = dim.arc_max_delta[a];
      if (d_min > kDimMinInf && d_min < 0) {
        dim.has_negative_transit = true;
      }
      // Check if d_max is genuinely constraining (tighter than
      // node_max[head] - node_min[tail], or tighter than node_max[head] on an
      // implicit-depot departure arc).
      if (d_max < kDimMaxInf && dim.node_var[arc.head] >= 0) {
        if (dim.node_var[arc.tail] >= 0) {
          const int64_t trivial_max =
              CapSub(dim.node_max[arc.head], dim.node_min[arc.tail]);
          if (d_max < trivial_max) {
            dim.has_upper_delta = true;
          }
        } else if (g.is_depot[arc.tail] && d_max < dim.node_max[arc.head]) {
          dim.has_upper_delta = true;
        }
      }
      // Also check depot-departure upper bound (e.g. solomon `arc(0->u) =>
      // load[u] <= d_u`). Notice if load[u] == d_u on departure, that's exact
      // initial load, NOT a restrictive upper delta for pure capacity!
    }

    // Check for kPureCapacity:
    // Every non-depot node v has a constant demand d[v] >= 0 on all incoming
    // arcs (u -> v) (with u != v), all non-depot nodes share a common upper
    // bound Q = node_max[v], node_min[v] <= d[v], no holey domains, no negative
    // transits, and any finite arc_max_delta equals arc_min_delta (exact
    // cumulative load equality `load[v] == load[u] + d[v]`, which is
    // automatically satisfied by prefix loads when sum <= Q).
    bool has_strict_upper_delta = false;
    for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
      const RouteArc& arc = g.arcs[a];
      if (arc.tail == arc.head) continue;
      const int64_t d_min = dim.arc_min_delta[a];
      const int64_t d_max = dim.arc_max_delta[a];
      if (d_max < kDimMaxInf && dim.node_var[arc.tail] >= 0 &&
          dim.node_var[arc.head] >= 0) {
        const int64_t trivial_max =
            CapSub(dim.node_max[arc.head], dim.node_min[arc.tail]);
        if (d_max < trivial_max && d_max != d_min) {
          has_strict_upper_delta = true;
          break;
        }
      }
    }
    bool is_pure_cap = !dim.has_holey_domains && !dim.has_negative_transit &&
                       !has_strict_upper_delta && dim.arc_pair_bounds.empty();

    // Endpoint bounds on arcs that keep a load-difference constraint must be
    // trivial. Arcs without one (`arc_min_delta == kDimMinInf`, e.g. presolve
    // replaced `load[v] >= load[u] + d[v]` by `arc => load[u] == d[u] &&
    // load[v] == Q` when `d[u] + d[v] == Q`) are checked below once demands
    // are known: their bounds must be implied by prefix-load semantics.
    if (is_pure_cap) {
      for (const auto& eb : dim.arc_endpoint_bounds) {
        const RouteArc& arc = g.arcs[eb.arc_index];
        if (!g.is_depot[arc.tail] && !g.is_depot[arc.head] &&
            dim.arc_min_delta[eb.arc_index] <= kDimMinInf) {
          continue;
        }
        const int u = eb.on_head ? arc.head : arc.tail;
        if (eb.lb > dim.node_min[u] || eb.ub < dim.node_max[u]) {
          is_pure_cap = false;
          break;
        }
      }
    }

    int64_t common_cap = -1;
    std::vector<int64_t> head_demand(g.num_nodes, -1);
    if (is_pure_cap) {
      for (int u = 0; u < g.num_nodes; ++u) {
        if (g.is_depot[u]) continue;
        if (dim.node_var[u] < 0) {
          is_pure_cap = false;
          break;
        }
        if (common_cap == -1) {
          common_cap = dim.node_max[u];
        } else if (dim.node_max[u] != common_cap) {
          is_pure_cap = false;
          break;
        }
      }
    }
    if (is_pure_cap && common_cap > 0) {
      for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
        const RouteArc& arc = g.arcs[a];
        if (arc.tail == arc.head) continue;
        if (g.is_depot[arc.head]) continue;
        if (dim.arc_min_delta[a] <= kDimMinInf) {
          // No explicit difference constraint on this arc: the head demand is
          // inferred from other arcs (or node_min), and endpoint bounds of
          // customer -> customer arcs are verified as implied below.
          continue;
        }
        const int64_t d = dim.arc_min_delta[a];
        if (d < 0) {
          is_pure_cap = false;
          break;
        }
        if (head_demand[arc.head] == -1) {
          head_demand[arc.head] = d;
        } else if (head_demand[arc.head] != d) {
          is_pure_cap = false;
          break;
        }
      }
    }
    if (is_pure_cap && common_cap > 0) {
      for (int u = 0; u < g.num_nodes; ++u) {
        if (g.is_depot[u]) {
          head_demand[u] = 0;
          continue;
        }
        if (head_demand[u] < 0)
          head_demand[u] = std::max<int64_t>(0, dim.node_min[u]);
        // Must have node_min[u] <= head_demand[u] (no extra release window!).
        if (dim.node_min[u] > head_demand[u]) {
          is_pure_cap = false;
          break;
        }
      }
      // With head demands, the first customer of a route must have a load of at
      // least its demand. When `node_min[u] < d[u]`, this must be enforced by
      // the depot -> u arcs. Otherwise, the model allows one more unit per
      // route (e.g. a tail-demand model with uniform demands, whose arc deltas
      // look like head demands) and is handled by the tail-demand detection.
      if (is_pure_cap) {
        for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
          const RouteArc& arc = g.arcs[a];
          if (!g.is_depot[arc.tail] || g.is_depot[arc.head]) continue;
          const int u = arc.head;
          if (dim.node_min[u] >= head_demand[u]) continue;
          const int64_t depot_min =
              dim.node_var[arc.tail] >= 0 ? dim.node_min[arc.tail] : 0;
          if (dim.arc_min_delta[a] <= kDimMinInf ||
              CapAdd(depot_min, dim.arc_min_delta[a]) < head_demand[u]) {
            is_pure_cap = false;
            break;
          }
        }
      }
      // Customer -> customer arcs without a difference constraint: when the
      // arc is used, prefix loads give `load[u] in [d[u], Q - d[v]]` and
      // `load[v] in [d[u] + d[v], Q]`; every endpoint bound must contain
      // that range so the bound is implied by pure-capacity semantics.
      if (is_pure_cap) {
        for (const auto& eb : dim.arc_endpoint_bounds) {
          const RouteArc& arc = g.arcs[eb.arc_index];
          if (g.is_depot[arc.tail] || g.is_depot[arc.head] ||
              dim.arc_min_delta[eb.arc_index] > kDimMinInf) {
            continue;
          }
          const int64_t du = head_demand[arc.tail];
          const int64_t dv = head_demand[arc.head];
          const int64_t lo = eb.on_head ? CapAdd(du, dv) : du;
          const int64_t hi = eb.on_head ? common_cap : CapSub(common_cap, dv);
          if (eb.lb > lo || eb.ub < hi) {
            is_pure_cap = false;
            break;
          }
        }
      }
    } else {
      is_pure_cap = false;
    }

    if (is_pure_cap) {
      dim.kind = ArcDimensionPrimitive::Kind::kPureCapacity;
      dim.is_tail_demand = false;
      dim.vehicle_capacity = common_cap;
      dim.node_demand = std::move(head_demand);
      continue;
    }

    // Also check tail-demand kPureCapacity (load BEFORE visiting u):
    //   arc(u -> v) => y[v] - y[u] >= d[u]  and  y[u] in [<= 0, Q - d[u]]
    // (common in CVRP Uchoa, Eil, Tai, and Solomon models).
    bool is_tail_cap = !dim.has_holey_domains && !dim.has_negative_transit &&
                       !has_strict_upper_delta && dim.arc_pair_bounds.empty();
    if (is_tail_cap) {
      for (const auto& eb : dim.arc_endpoint_bounds) {
        const RouteArc& arc = g.arcs[eb.arc_index];
        const int u = eb.on_head ? arc.head : arc.tail;
        if (eb.lb > dim.node_min[u] || eb.ub < dim.node_max[u]) {
          is_tail_cap = false;
          break;
        }
      }
    }
    std::vector<int64_t> tail_demand(g.num_nodes, -1);
    int64_t tail_cap = -1;
    if (is_tail_cap) {
      for (int u = 0; u < g.num_nodes; ++u) {
        if (g.is_depot[u]) {
          if (dim.node_var[u] >= 0 && dim.node_min[u] < 0) {
            is_tail_cap = false;
            break;
          }
          continue;
        }
        if (dim.node_var[u] < 0 || dim.node_min[u] != 0) {
          is_tail_cap = false;
          break;
        }
      }
    }
    if (is_tail_cap) {
      for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
        const RouteArc& arc = g.arcs[a];
        if (arc.tail == arc.head) continue;
        if (g.is_depot[arc.tail]) {
          if (dim.arc_min_delta[a] > 0) {
            is_tail_cap = false;
            break;
          }
          continue;
        }
        if (g.is_depot[arc.head]) continue;
        const int64_t d = dim.arc_min_delta[a];
        if (d < 0) {
          is_tail_cap = false;
          break;
        }
        if (tail_demand[arc.tail] == -1) {
          tail_demand[arc.tail] = d;
        } else if (tail_demand[arc.tail] != d) {
          is_tail_cap = false;
          break;
        }
      }
    }
    if (is_tail_cap) {
      for (int u = 0; u < g.num_nodes; ++u) {
        if (g.is_depot[u] || tail_demand[u] < 0) continue;
        const int64_t cap_u = CapAdd(dim.node_max[u], tail_demand[u]);
        if (tail_cap == -1) {
          tail_cap = cap_u;
        } else if (cap_u != tail_cap) {
          is_tail_cap = false;
          break;
        }
      }
    }
    if (is_tail_cap && tail_cap > 0) {
      for (int u = 0; u < g.num_nodes; ++u) {
        if (g.is_depot[u]) {
          if (dim.node_var[u] >= 0 && dim.node_max[u] < tail_cap) {
            is_tail_cap = false;
            break;
          }
          tail_demand[u] = 0;
          continue;
        }
        if (tail_demand[u] < 0) {
          tail_demand[u] = tail_cap - dim.node_max[u];
          if (tail_demand[u] < 0) {
            is_tail_cap = false;
            break;
          }
        }
      }
      // Verify return-to-depot arcs don't require extra delta beyond
      // `tail_demand[u]`.
      if (is_tail_cap) {
        for (int a = 0; a < static_cast<int>(g.arcs.size()); ++a) {
          const RouteArc& arc = g.arcs[a];
          if (arc.tail == arc.head || g.is_depot[arc.tail] ||
              !g.is_depot[arc.head]) {
            continue;
          }
          if (dim.arc_min_delta[a] > tail_demand[arc.tail]) {
            is_tail_cap = false;
            break;
          }
        }
      }
    } else {
      is_tail_cap = false;
    }
    if (is_tail_cap) {
      dim.kind = ArcDimensionPrimitive::Kind::kPureCapacity;
      dim.is_tail_demand = true;
      dim.vehicle_capacity = tail_cap;
      dim.node_demand = std::move(tail_demand);
      continue;
    }

    // Check for kTimeWindow: single interval windows, non-negative transits,
    // no finite upper delta between customers, no lower-bound endpoint tweaks.
    bool is_tw = !dim.has_holey_domains && !dim.has_negative_transit &&
                 !dim.has_upper_delta && dim.arc_pair_bounds.empty();
    if (is_tw) {
      // Fold return-to-depot upper bounds `arc(u->depot) => y[u] <= ub` into
      // depot_end_max + arc_min_delta[u->depot] if consistent!
      int64_t max_end = 0;
      for (int u = 0; u < g.num_nodes; ++u) {
        if (dim.node_var[u] >= 0) max_end = std::max(max_end, dim.node_max[u]);
      }
      for (const auto& eb : dim.arc_endpoint_bounds) {
        const RouteArc& arc = g.arcs[eb.arc_index];
        if (!eb.on_head && g.is_depot[arc.head] &&
            eb.lb <= dim.node_min[arc.tail] && eb.ub < kDimMaxInf) {
          max_end = std::max(max_end, eb.ub);
        } else if (eb.lb > dim.node_min[eb.on_head ? arc.head : arc.tail] ||
                   eb.ub < dim.node_max[eb.on_head ? arc.head : arc.tail]) {
          // Non-return-to-depot endpoint tightening -> general cumul.
          is_tw = false;
          break;
        }
      }
      if (is_tw) {
        // Check if depot has explicit start bounds; preserve SplitLink
        // `depot_start_var`/`depot_end_var` bounds if already populated!
        if (dim.depot_start_var < 0 && dim.depot_end_var < 0) {
          if (g.single_depot >= 0 && dim.node_var[g.single_depot] >= 0) {
            dim.depot_start_min = dim.node_min[g.single_depot];
            dim.depot_start_max = dim.node_max[g.single_depot];
            dim.depot_end_max = std::max(dim.node_max[g.single_depot], max_end);
          } else if (!g.is_giant_tour && !g.start_depots.empty() &&
                     dim.node_var[g.start_depots[0]] >= 0) {
            dim.depot_start_min = dim.node_min[g.start_depots[0]];
            dim.depot_start_max = dim.node_max[g.start_depots[0]];
            dim.depot_end_max =
                std::max(dim.node_max[g.start_depots[0]], max_end);
          } else {
            dim.depot_start_min = 0;
            dim.depot_start_max = 0;
            dim.depot_end_max = max_end;
          }
        }
        // Fold return-to-depot `y[tail] <= eb.ub` into `arc_min_delta` relative
        // to `depot_end_max`: y[tail] + (depot_end_max - eb.ub) <=
        // depot_end_max
        for (const auto& eb : dim.arc_endpoint_bounds) {
          const RouteArc& arc = g.arcs[eb.arc_index];
          if (!eb.on_head && g.is_depot[arc.head] && eb.ub < kDimMaxInf) {
            const int64_t ret_dur =
                std::max<int64_t>(0, dim.depot_end_max - eb.ub);
            dim.arc_min_delta[eb.arc_index] =
                std::max(dim.arc_min_delta[eb.arc_index], ret_dur);
          }
        }
        dim.kind = ArcDimensionPrimitive::Kind::kTimeWindow;
        continue;
      }
    }

    dim.kind = ArcDimensionPrimitive::Kind::kGeneralCumul;
    if (!dim.arc_endpoint_bounds.empty()) {
      dim.arc_tail_lb.assign(g.arcs.size(), kDimMinInf);
      dim.arc_tail_ub.assign(g.arcs.size(), kDimMaxInf);
      dim.arc_head_lb.assign(g.arcs.size(), kDimMinInf);
      dim.arc_head_ub.assign(g.arcs.size(), kDimMaxInf);
      for (const auto& eb : dim.arc_endpoint_bounds) {
        if (eb.on_head) {
          dim.arc_head_lb[eb.arc_index] =
              std::max(dim.arc_head_lb[eb.arc_index], eb.lb);
          dim.arc_head_ub[eb.arc_index] =
              std::min(dim.arc_head_ub[eb.arc_index], eb.ub);
        } else {
          dim.arc_tail_lb[eb.arc_index] =
              std::max(dim.arc_tail_lb[eb.arc_index], eb.lb);
          dim.arc_tail_ub[eb.arc_index] =
              std::min(dim.arc_tail_ub[eb.arc_index], eb.ub);
        }
      }
    }
    if (!dim.arc_pair_bounds.empty()) {
      dim.arc_has_pair_bound.assign(g.arcs.size(), 0);
      for (const auto& pb : dim.arc_pair_bounds) {
        dim.arc_has_pair_bound[pb.arc1] = 1;
        ArcDimensionPrimitive::ArcPairWindow& w =
            dim.arc_pair_bounds_map[{pb.arc1, pb.arc2}];
        const RouteArc& a1 = g.arcs[pb.arc1];
        const RouteArc& a2 = g.arcs[pb.arc2];
        if (pb.node == a1.tail) {
          w.tail_lb = std::max(w.tail_lb, pb.lb);
          w.tail_ub = std::min(w.tail_ub, pb.ub);
        } else if (pb.node == a1.head) {
          w.mid_lb = std::max(w.mid_lb, pb.lb);
          w.mid_ub = std::min(w.mid_ub, pb.ub);
        } else if (pb.node == a2.head) {
          w.head_lb = std::max(w.head_lb, pb.lb);
          w.head_ub = std::min(w.head_ub, pb.ub);
        }
      }
    }
  }
}

void RoutingIndex::ExtractArcVarEqs() {
  const int num_vars = model_->variables_size();
  const int num_cts = model_->constraints_size();

  // Collect variables already claimed by dimensions so we never hijack them.
  std::vector<bool> is_dim_var(num_vars, false);
  for (const auto& dim : dimensions_) {
    for (const int v : dim.node_var) {
      if (v >= 0) is_dim_var[v] = true;
    }
  }

  // First detect presolve-merged arc-disjunction helper literals:
  //   `exactly_one { -h, a_1, a_2, ..., a_k }` (meaning `h <=> OR_i a_i`)
  // where every a_i is an arc of the same graph and same tail (or head) node
  // (e.g. fzn_mario equal-weight outgoing arcs).
  struct HelperDisj {
    int ct_index = -1;
    int graph_index = -1;
    std::vector<int> arc_indices;
  };
  absl::flat_hash_map<int, HelperDisj> helper_lit_to_arcs;
  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct) ||
        ct.constraint_case() != ConstraintProto::kExactlyOne) {
      continue;
    }
    const auto& lits = ct.exactly_one().literals();
    if (lits.size() < 2) continue;
    int helper_lit = kNoRouteLit;
    int target_g = -1;
    int common_tail = -2;
    int common_head = -2;
    std::vector<int> arcs;
    bool ok = true;
    for (const int lit : lits) {
      if (LitIsFixedFalse(lit)) continue;
      const auto [gi, ai] = LitToArc(lit);
      if (gi >= 0) {
        if (target_g == -1) target_g = gi;
        if (gi != target_g) {
          ok = false;
          break;
        }
        const RouteArc& arc = graphs_[gi].arcs[ai];
        if (common_tail == -2)
          common_tail = arc.tail;
        else if (common_tail != arc.tail)
          common_tail = -1;
        if (common_head == -2)
          common_head = arc.head;
        else if (common_head != arc.head)
          common_head = -1;
        arcs.push_back(ai);
      } else {
        if (helper_lit != kNoRouteLit) {
          ok = false;
          break;
        }
        // In `exactly_one { -h, a_1, ... }`, h = NegatedRef(lit).
        helper_lit = NegatedRef(lit);
      }
    }
    if (ok && helper_lit != kNoRouteLit && target_g >= 0 && !arcs.empty() &&
        (common_tail >= 0 || common_head >= 0)) {
      const RouteGraphPrimitive& g = graphs_[target_g];
      const bool valid_mutex =
          (common_tail >= 0 && common_tail != g.single_depot) ||
          (common_head >= 0 && common_head != g.single_depot);
      if (valid_mutex) {
        helper_lit_to_arcs[helper_lit] = {c, target_g, arcs};
        arc_disjunctions_.push_back({helper_lit, target_g, std::move(arcs)});
        is_owned_constraint_[c] = true;
      }
    }
  }

  // Group `arc_lit => var == val` (and `helper_lit => var == val`) by var.
  struct Entry {
    int ct_index;
    int graph_index;
    int arc_index;
    int64_t val;
    int helper_ct_index;  // -1 if direct arc literal.
  };
  absl::flat_hash_map<int, std::vector<Entry>> var_entries;
  // Also record complementary `~enf => var in D` constraints to mark redundant
  // once `var` is proven a complete ArcVarEqPrimitive.
  struct CompEntry {
    int ct_index;
    int enf_lit;  // The negated enforcement literal (`~arc` or `~helper`).
    int graph_index;
    std::vector<int> arc_indices;
  };
  absl::flat_hash_map<int, std::vector<CompEntry>> var_comp_entries;

  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const int enf = SingleActiveEnforcementLit(ct, *this);
    if (enf == kNoRouteLit) continue;

    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() != 1) continue;
    const int v = lin.vars(0);
    if (is_dim_var[v] || VarIsFixed(v)) continue;
    const int64_t coeff = lin.coeffs(0);
    if (coeff == 0) continue;

    // Check positive `enf => var == val` (either direct arc or helper disj).
    if (lin.domain_size() == 2 && lin.domain(0) == lin.domain(1) &&
        lin.domain(0) % coeff == 0) {
      const int64_t val = lin.domain(0) / coeff;
      const auto [g_idx, a_idx] = LitToArc(enf);
      if (g_idx >= 0) {
        var_entries[v].push_back({c, g_idx, a_idx, val, -1});
        continue;
      }
      const auto hit = helper_lit_to_arcs.find(enf);
      if (hit != helper_lit_to_arcs.end()) {
        for (const int ai : hit->second.arc_indices) {
          var_entries[v].push_back(
              {c, hit->second.graph_index, ai, val, hit->second.ct_index});
        }
        continue;
      }
    }

    // Check complementary `~enf => var in D` (where `~enf` is negated arc or
    // negated helper).
    const int pos_enf = NegatedRef(enf);
    const auto [ng_idx, na_idx] = LitToArc(pos_enf);
    if (ng_idx >= 0) {
      var_comp_entries[v].push_back({c, enf, ng_idx, {na_idx}});
    } else {
      const auto hit = helper_lit_to_arcs.find(pos_enf);
      if (hit != helper_lit_to_arcs.end()) {
        var_comp_entries[v].push_back(
            {c, enf, hit->second.graph_index, hit->second.arc_indices});
      }
    }
  }

  std::vector<int> sorted_ave_vars;
  sorted_ave_vars.reserve(var_entries.size());
  for (const auto& [v, _] : var_entries) sorted_ave_vars.push_back(v);
  std::sort(sorted_ave_vars.begin(), sorted_ave_vars.end());

  for (const int v : sorted_ave_vars) {
    const auto& entries = var_entries[v];
    if (entries.size() < 2) continue;
    const int g_idx = entries[0].graph_index;
    const RouteGraphPrimitive& g = graphs_[g_idx];
    const int tail0 = g.arcs[entries[0].arc_index].tail;
    const int head0 = g.arcs[entries[0].arc_index].head;
    bool same_tail = true;
    bool same_head = true;
    for (const auto& e : entries) {
      if (e.graph_index != g_idx) {
        same_tail = same_head = false;
        break;
      }
      if (g.arcs[e.arc_index].tail != tail0) same_tail = false;
      if (g.arcs[e.arc_index].head != head0) same_head = false;
    }
    if (!same_tail && !same_head) continue;

    ArcVarEqPrimitive ave;
    ave.var = v;
    ave.graph_index = g_idx;
    ave.by_head = !same_tail;
    ave.node = same_tail ? tail0 : head0;

    absl::flat_hash_map<int, int64_t> arc_to_val;
    bool consistent = true;
    for (const auto& e : entries) {
      auto [it, inserted] = arc_to_val.emplace(e.arc_index, e.val);
      if (!inserted && it->second != e.val) {
        consistent = false;
        break;
      }
    }
    if (!consistent) continue;

    for (const auto& [a_idx, val] : arc_to_val) {
      ave.arc_values.push_back({a_idx, val});
    }
    std::sort(ave.arc_values.begin(), ave.arc_values.end());
    const auto& inc_arcs =
        ave.by_head ? g.in_arcs[ave.node] : g.out_arcs[ave.node];
    ave.complete = (arc_to_val.size() == inc_arcs.size());

    // Mark the `arc => var == val` constraints owned.
    for (const auto& e : entries) {
      is_owned_constraint_[e.ct_index] = true;
    }
    // If complete, verify and mark complementary `~enf => var in D` redundant
    // whenever every OTHER arc's mapped value is contained in D!
    if (ave.complete) {
      const auto cit = var_comp_entries.find(v);
      if (cit != var_comp_entries.end()) {
        for (const CompEntry& ce : cit->second) {
          if (ce.graph_index != g_idx) continue;
          const ConstraintProto& ct = model_->constraints(ce.ct_index);
          const LinearConstraintProto& lin = ct.linear();
          const int64_t coeff = lin.coeffs(0);
          const Domain rhs = ReadDomainFromProto(lin);
          absl::flat_hash_set<int> excluded(ce.arc_indices.begin(),
                                            ce.arc_indices.end());
          bool all_other_ok = true;
          for (const auto& [a_idx, val] : arc_to_val) {
            if (excluded.contains(a_idx)) continue;
            if (!rhs.Contains(CapProd(coeff, val))) {
              all_other_ok = false;
              break;
            }
          }
          if (all_other_ok) {
            is_redundant_constraint_[ce.ct_index] = true;
          }
        }
      }
      // Also mark helper `exactly_one` definitions owned if the helper var
      // only appears in owned/redundant constraints (checked conservatively via
      // helper_ct_index below — wait: keep helper_ct in FunctionalDag or mark
      // owned if we set helper values in WriteSolution!).
    }
    var_to_arc_var_eq_[v] = static_cast<int>(arc_var_eqs_.size());
    arc_var_eqs_.push_back(std::move(ave));
  }
}

void RoutingIndex::ExtractDepotDegreesAndBudgets() {
  const int num_cts = model_->constraints_size();
  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct)) continue;
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2 || lin.vars_size() == 0) continue;

    // 1) Check DepotDegreePrimitive: sum_{a in depot_out (or depot_in)} x_a
    //    in [min_v, max_v].
    bool all_same_graph = true;
    int target_g = -1;
    bool all_depot_out = true;
    bool all_depot_in = true;
    int64_t unit_sign = 0;
    absl::flat_hash_set<int> seen_arcs;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int var = lin.vars(i);
      const int64_t coeff = lin.coeffs(i);
      if (coeff != 1 && coeff != -1) {
        all_depot_out = all_depot_in = false;
        break;
      }
      if (unit_sign == 0) unit_sign = coeff;
      if (coeff != unit_sign) {
        all_depot_out = all_depot_in = false;
        break;
      }
      auto [g_idx, a_idx] = LitToArc(var);
      if (g_idx < 0) {
        // Also check negated literal.
        auto [ng_idx, na_idx] = LitToArc(NegatedRef(var));
        if (ng_idx >= 0) {
          all_depot_out = all_depot_in = false;
          break;
        }
        all_depot_out = all_depot_in = false;
        break;
      }
      if (target_g == -1) target_g = g_idx;
      if (g_idx != target_g) {
        all_same_graph = false;
        break;
      }
      const RouteGraphPrimitive& g = graphs_[g_idx];
      if (g.single_depot < 0) {
        all_depot_out = all_depot_in = false;
        break;
      }
      const RouteArc& arc = g.arcs[a_idx];
      if (arc.tail != g.single_depot || arc.head == g.single_depot) {
        all_depot_out = false;
      }
      if (arc.head != g.single_depot || arc.tail == g.single_depot) {
        all_depot_in = false;
      }
      seen_arcs.insert(a_idx);
    }

    if (all_same_graph && target_g >= 0 && (all_depot_out || all_depot_in)) {
      RouteGraphPrimitive& g = graphs_[target_g];
      const int expected =
          all_depot_out ? static_cast<int>(g.out_arcs[g.single_depot].size())
                        : static_cast<int>(g.in_arcs[g.single_depot].size());
      // Account for optional self-arc on depot if any.
      const int expected_non_self =
          expected - (g.self_arc_index[g.single_depot] != kNoArc ? 1 : 0);
      // Presolve removes fixed-true depot arcs from the linear and shifts its
      // domain, e.g. `sum of 90 free depot arcs <= 15` with 10 fixed-true
      // depot arcs means at most 25 vehicles.
      int num_fixed_true = 0;
      for (const int a : all_depot_out ? g.out_arcs[g.single_depot]
                                       : g.in_arcs[g.single_depot]) {
        if (g.arcs[a].fixed_true && !seen_arcs.contains(a) &&
            g.arcs[a].tail != g.arcs[a].head) {
          ++num_fixed_true;
        }
      }
      if (static_cast<int>(seen_arcs.size()) + num_fixed_true ==
          expected_non_self) {
        int64_t lo = lin.domain(0);
        int64_t hi = lin.domain(1);
        if (unit_sign < 0) {
          std::swap(lo, hi);
          lo = CapOpp(lo);
          hi = CapOpp(hi);
        }
        lo = CapAdd(lo, num_fixed_true);
        hi = CapAdd(hi, num_fixed_true);
        DepotDegreePrimitive dd;
        dd.graph_index = target_g;
        dd.constraint_index = c;
        dd.min_vehicles = static_cast<int>(std::max<int64_t>(0, lo));
        dd.max_vehicles =
            static_cast<int>(std::min<int64_t>(g.num_nodes - 1, hi));
        if (dd.max_vehicles < g.num_vehicles) {
          g.num_vehicles = std::max(1, dd.max_vehicles);
          g.start_depots.assign(g.num_vehicles, g.single_depot);
          g.end_depots.assign(g.num_vehicles, g.single_depot);
        }
        depot_degrees_.push_back(dd);
        is_owned_constraint_[c] = true;
        continue;
      }
    }

    // 2) Check GlobalArcBudgetPrimitive: sum_i w_i * x_i <= B (where every x_i
    //    is either an arc literal or a complete ArcVarEq on the same graph).
    int budget_g = -1;
    bool all_arc_or_ave = true;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = lin.vars(i);
      if (VarIsFixed(v)) continue;
      int g_v = -1;
      if (const auto [ga, aa] = LitToArc(v); ga >= 0) {
        g_v = ga;
      } else if (const auto [nga, naa] = LitToArc(NegatedRef(v)); nga >= 0) {
        g_v = nga;
      } else if (var_to_arc_var_eq_[v] >= 0 &&
                 arc_var_eqs_[var_to_arc_var_eq_[v]].complete) {
        g_v = arc_var_eqs_[var_to_arc_var_eq_[v]].graph_index;
      } else {
        all_arc_or_ave = false;
        break;
      }
      if (budget_g == -1) budget_g = g_v;
      if (g_v != budget_g) {
        all_arc_or_ave = false;
        break;
      }
    }

    if (all_arc_or_ave && budget_g >= 0) {
      const RouteGraphPrimitive& g = graphs_[budget_g];
      // Require upper-bounded (no tight non-trivial lower bound unless
      // flipped).
      const bool has_lb = (lin.domain(0) > kDimMinInf);
      const bool has_ub = (lin.domain(1) < kDimMaxInf);
      // Compute trivial min of LHS to see if domain(0) is vacuous.
      int64_t lhs_min = 0;
      for (int i = 0; i < lin.vars_size(); ++i) {
        const int v = lin.vars(i);
        const int64_t w = lin.coeffs(i);
        lhs_min = CapAdd(lhs_min, w >= 0 ? CapProd(w, var_min_[v])
                                         : CapProd(w, var_max_[v]));
      }
      if (has_ub && (!has_lb || lin.domain(0) <= lhs_min)) {
        GlobalArcBudgetPrimitive bud;
        bud.graph_index = budget_g;
        bud.constraint_index = c;
        bud.max_budget = lin.domain(1);
        bud.arc_weights.assign(g.arcs.size(), 0);
        for (int i = 0; i < lin.vars_size(); ++i) {
          const int v = lin.vars(i);
          const int64_t w = lin.coeffs(i);
          if (VarIsFixed(v)) {
            bud.constant_offset =
                CapAdd(bud.constant_offset, CapProd(w, var_min_[v]));
          } else if (const auto [ga, aa] = LitToArc(v); ga == budget_g) {
            bud.arc_weights[aa] = CapAdd(bud.arc_weights[aa], w);
          } else if (const auto [nga, naa] = LitToArc(NegatedRef(v));
                     nga == budget_g) {
            bud.constant_offset = CapAdd(bud.constant_offset, w);
            bud.arc_weights[naa] = CapSub(bud.arc_weights[naa], w);
          } else {
            const ArcVarEqPrimitive& ave = arc_var_eqs_[var_to_arc_var_eq_[v]];
            for (const auto& [a_idx, val] : ave.arc_values) {
              bud.arc_weights[a_idx] =
                  CapAdd(bud.arc_weights[a_idx], CapProd(w, val));
            }
          }
        }
        arc_budgets_.push_back(std::move(bud));
        is_owned_constraint_[c] = true;
      }
    }
  }
}

void RoutingIndex::ExtractPickupDeliveries() {
  // Detect unconditional cross-node precedences `y[d] - y[p] >= min_lag` on
  // time dimensions (for PDPTW models).
  const int num_vars = model_->variables_size();
  std::vector<std::pair<int, int>> var_to_dim_node(num_vars, {-1, -1});
  for (int d = 0; d < static_cast<int>(dimensions_.size()); ++d) {
    const auto& dim = dimensions_[d];
    for (int u = 0; u < static_cast<int>(dim.node_var.size()); ++u) {
      if (dim.node_var[u] >= 0) var_to_dim_node[dim.node_var[u]] = {d, u};
    }
  }

  const int num_cts = model_->constraints_size();
  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);
    if (HasEnforcementLiteral(ct)) continue;
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.vars_size() != 2 || lin.domain_size() != 2) continue;
    const int v0 = lin.vars(0);
    const int v1 = lin.vars(1);
    const int64_t c0 = lin.coeffs(0);
    const int64_t c1 = lin.coeffs(1);
    if (c0 != -c1 || (c0 != 1 && c0 != -1)) continue;
    const auto [d0, u0] = var_to_dim_node[v0];
    const auto [d1, u1] = var_to_dim_node[v1];
    if (d0 < 0 || d0 != d1 || u0 == u1) continue;

    // Normalize to c[v_pos] - c[v_neg] in [lb, ub].
    int vp = (c0 > 0) ? u0 : u1;
    int vn = (c0 > 0) ? u1 : u0;
    int64_t lb = lin.domain(0);
    int64_t ub = lin.domain(1);
    if (dimensions_[d0].negated_vars) {
      std::swap(vp, vn);
    }
    if (lb >= 0 && ub >= kDimMaxInf) {
      // y[vp] - y[vn] >= lb => vn precedes vp.
      PickupDeliveryPrimitive pd;
      pd.graph_index = dimensions_[d0].graph_index;
      pd.pickup_node = vn;
      pd.delivery_node = vp;
      pd.time_dim_index = d0;
      pd.min_lag = lb;
      pickup_deliveries_.push_back(pd);
    }
  }
}

void RoutingIndex::DecomposeObjective() {
  const int num_vars = model_->variables_size();
  objective_.residual_obj_coeffs.assign(num_vars, 0);
  if (!model_->has_objective()) {
    objective_.has_objective = false;
    objective_.is_pure_arc_cost = true;
    return;
  }
  objective_.has_objective = true;
  const CpObjectiveProto& obj = model_->objective();

  // Map dimension variables (including `depot_end_var`) for quick lookup.
  std::vector<std::pair<int, int>> var_to_dim_node(num_vars, {-1, -1});
  for (int d = 0; d < static_cast<int>(dimensions_.size()); ++d) {
    const ArcDimensionPrimitive& dim = dimensions_[d];
    for (int u = 0; u < static_cast<int>(dim.node_var.size()); ++u) {
      if (dim.node_var[u] >= 0) {
        var_to_dim_node[dim.node_var[u]] = {d, u};
      }
    }
    const RouteGraphPrimitive& dg = graphs_[dim.graph_index];
    const int depot_node =
        (dg.single_depot >= 0)
            ? dg.single_depot
            : (dg.num_vehicles == 1 && !dg.start_depots.empty()
                   ? dg.start_depots[0]
                   : -1);
    if (dim.depot_end_var >= 0 && depot_node >= 0) {
      var_to_dim_node[dim.depot_end_var] = {d, depot_node};
    }
    if (dim.depot_start_var >= 0 && depot_node >= 0) {
      var_to_dim_node[dim.depot_start_var] = {d, depot_node};
    }
  }

  for (int i = 0; i < obj.vars_size(); ++i) {
    const int v = obj.vars(i);
    const int64_t coeff = obj.coeffs(i);
    if (coeff == 0) continue;
    if (VarIsFixed(v)) {
      objective_.constant_offset =
          CapAdd(objective_.constant_offset, CapProd(coeff, var_min_[v]));
      continue;
    }

    // Check positive arc literal (in graph 0 only to avoid multi-graph
    // ambiguity; for multi-graph, only fold if unique to one graph).
    const int pos_slot = LitToSlot(v);
    const int neg_slot = LitToSlot(NegatedRef(v));
    if (pos_slot < static_cast<int>(lit_to_all_arcs_.size()) &&
        lit_to_all_arcs_[pos_slot].size() == 1 &&
        lit_to_all_arcs_[neg_slot].empty()) {
      const auto [g_idx, a_idx] = lit_to_all_arcs_[pos_slot][0];
      graphs_[g_idx].arcs[a_idx].cost =
          CapAdd(graphs_[g_idx].arcs[a_idx].cost, coeff);
      continue;
    }
    if (neg_slot < static_cast<int>(lit_to_all_arcs_.size()) &&
        lit_to_all_arcs_[neg_slot].size() == 1 &&
        lit_to_all_arcs_[pos_slot].empty()) {
      const auto [g_idx, a_idx] = lit_to_all_arcs_[neg_slot][0];
      objective_.constant_offset = CapAdd(objective_.constant_offset, coeff);
      graphs_[g_idx].arcs[a_idx].cost =
          CapSub(graphs_[g_idx].arcs[a_idx].cost, coeff);
      continue;
    }

    // Check complete ArcVarEq variable.
    if (var_to_arc_var_eq_[v] >= 0 &&
        arc_var_eqs_[var_to_arc_var_eq_[v]].complete) {
      const ArcVarEqPrimitive& ave = arc_var_eqs_[var_to_arc_var_eq_[v]];
      RouteGraphPrimitive& g = graphs_[ave.graph_index];
      for (const auto& [a_idx, val] : ave.arc_values) {
        g.arcs[a_idx].cost = CapAdd(g.arcs[a_idx].cost, CapProd(coeff, val));
      }
      continue;
    }

    // Check dimension node variable.
    if (var_to_dim_node[v].first >= 0) {
      const auto [d_idx, u] = var_to_dim_node[v];
      const int64_t y_coeff = dimensions_[d_idx].negated_vars ? -coeff : coeff;
      objective_.dim_terms.push_back({d_idx, u, y_coeff});
      continue;
    }

    objective_.residual_obj_coeffs[v] =
        CapAdd(objective_.residual_obj_coeffs[v], coeff);
  }

  // Fold pure additive route-cost accumulator dimensions (e.g., `fzn_cvrp`
  // giant-tour `cum_dist` where `start_depot == 0`, customer `node_min <= 0`,
  // non-negative `arc_min_delta`, and `OBJ += W * sum_{end_depot}
  // y[end_depot]`) directly into `g.arcs[a].cost` so HGS optimizes exact
  // distance in O(1)!
  if (!objective_.dim_terms.empty()) {
    for (int d = 0; d < static_cast<int>(dimensions_.size()); ++d) {
      ArcDimensionPrimitive& dim = dimensions_[d];
      RouteGraphPrimitive& g = graphs_[dim.graph_index];
      if (!g.is_giant_tour || dim.negated_vars || dim.has_negative_transit ||
          dim.has_holey_domains || dim.has_upper_delta ||
          !dim.arc_endpoint_bounds.empty() || !dim.arc_pair_bounds.empty()) {
        continue;
      }
      bool ok = true;
      for (const int sd : g.start_depots) {
        if (dim.node_var[sd] >= 0 &&
            (dim.node_min[sd] != 0 || dim.node_max[sd] != 0)) {
          ok = false;
          break;
        }
      }
      for (int u = 0; u < g.num_nodes && ok; ++u) {
        if (!g.is_depot[u] && dim.node_min[u] > 0) ok = false;
      }
      for (const int ed : g.end_depots) {
        if (dim.node_var[ed] >= 0 && dim.node_min[ed] > 0) ok = false;
      }
      if (!ok) continue;
      int64_t common_w = 0;
      absl::flat_hash_set<int> covered_ends;
      for (const auto& term : objective_.dim_terms) {
        if (term.dim_index != d) continue;
        if (term.coeff <= 0 || !g.is_depot[term.node]) {
          ok = false;
          break;
        }
        if (common_w == 0) common_w = term.coeff;
        if (term.coeff != common_w) {
          ok = false;
          break;
        }
        covered_ends.insert(term.node);
      }
      if (!ok || common_w <= 0 ||
          static_cast<int>(covered_ends.size()) !=
              static_cast<int>(g.end_depots.size())) {
        continue;
      }
      for (const int ed : g.end_depots) {
        if (!covered_ends.contains(ed)) {
          ok = false;
          break;
        }
      }
      if (!ok) continue;
      for (size_t a = 0; a < g.arcs.size(); ++a) {
        if (dim.arc_min_delta[a] > kDimMinInf) {
          g.arcs[a].cost =
              CapAdd(g.arcs[a].cost, CapProd(common_w, dim.arc_min_delta[a]));
        }
      }
      dim.is_additive_cost_dim = true;
      int new_size = 0;
      for (int i = 0; i < static_cast<int>(objective_.dim_terms.size()); ++i) {
        if (objective_.dim_terms[i].dim_index != d) {
          objective_.dim_terms[new_size++] = objective_.dim_terms[i];
        }
      }
      objective_.dim_terms.resize(new_size);
    }
  }

  objective_.num_residual_obj_vars = 0;
  for (int v = 0; v < num_vars; ++v) {
    if (objective_.residual_obj_coeffs[v] != 0) {
      ++objective_.num_residual_obj_vars;
    }
  }
  objective_.is_pure_arc_cost =
      (objective_.num_residual_obj_vars == 0 && objective_.dim_terms.empty());

  dim_node_obj_coeff_.assign(dimensions_.size(), {});
  for (const RoutingObjective::DimVarObjTerm& term : objective_.dim_terms) {
    std::vector<int64_t>& coeffs = dim_node_obj_coeff_[term.dim_index];
    if (coeffs.empty()) {
      coeffs.assign(graphs_[dimensions_[term.dim_index].graph_index].num_nodes,
                    0);
    }
    coeffs[term.node] = CapAdd(coeffs[term.node], term.coeff);
  }
}

bool RoutingIndex::HasOptimallyTimedObjective(int d) const {
  const absl::Span<const int64_t> coeffs = dim_node_obj_coeff_[d];
  if (coeffs.empty()) return false;
  const ArcDimensionPrimitive& dim = dimensions_[d];
  if (dim.has_holey_domains || dim.has_upper_delta || dim.is_reverse_flow ||
      dim.depot_start_var >= 0 || dim.depot_end_var >= 0) {
    return false;
  }
  const RouteGraphPrimitive& g = graphs_[dim.graph_index];
  for (int u = 0; u < g.num_nodes; ++u) {
    if (coeffs[u] != 0 && (dim.node_var[u] < 0 || g.is_optional[u])) {
      return false;
    }
  }
  return true;
}

bool RoutingIndex::OptimalDimensionTimes(int dim_index,
                                         absl::Span<const int> nodes,
                                         absl::Span<const int64_t> node_coeff,
                                         absl::Span<const int64_t> y_lo,
                                         absl::Span<const int64_t> y_hi,
                                         std::vector<int64_t>* y,
                                         int64_t* cost) const {
  const ArcDimensionPrimitive& dim = dimensions_[dim_index];
  const RouteGraphPrimitive& g = graphs_[dim.graph_index];
  // Visits are the nodes with a cumul variable (plus a variable-less start
  // depot). Consecutive visits are separated by the sum of the minimum transits
  // in between; a missing transit leaves them unconstrained.
  constexpr int64_t kNoGap = -(int64_t{1} << 50);
  std::vector<ChainTiming::Visit> visits;
  std::vector<int64_t> gaps;
  std::vector<int> visit_nodes;
  int64_t pending_gap = 0;
  bool chained = true;
  for (size_t i = 0; i < nodes.size(); ++i) {
    const int u = nodes[i];
    if (i > 0) {
      const int a = g.FindArc(nodes[i - 1], u);
      if (a == kNoArc || dim.arc_min_delta[a] <= kDimMinInf) {
        chained = false;
      } else {
        pending_gap = CapAdd(pending_gap, dim.arc_min_delta[a]);
      }
    }
    ChainTiming::Visit visit;
    if (dim.node_var[u] >= 0) {
      visit.lb = y_lo.empty() ? dim.node_min[u] : y_lo[u];
      visit.ub = y_hi.empty() ? dim.node_max[u] : y_hi[u];
    } else if (i == 0 && g.is_depot[u]) {
      visit.lb = dim.depot_start_min;
      visit.ub = dim.depot_start_max;
    } else {
      continue;
    }
    visit.linear_cost = dim.node_var[u] >= 0 ? node_coeff[u] : 0;
    if (!visits.empty()) gaps.push_back(chained ? pending_gap : kNoGap);
    pending_gap = 0;
    chained = true;
    visits.push_back(visit);
    visit_nodes.push_back(u);
  }
  y->assign(g.num_nodes, 0);
  std::vector<int64_t> times;
  ChainTiming dp;
  const bool feasible = dp.Solve(visits, gaps, &times, cost);
  if (!feasible) {
    // Earliest times ignoring the upper bounds (lateness is handled by the
    // time-window filters).
    times.assign(visits.size(), 0);
    *cost = 0;
    for (size_t k = 0; k < visits.size(); ++k) {
      times[k] =
          k == 0 ? visits[0].lb
                 : std::max(visits[k].lb, CapAdd(times[k - 1], gaps[k - 1]));
      *cost = CapAdd(*cost, CapProd(visits[k].linear_cost, times[k]));
    }
  }
  for (size_t k = 0; k < visits.size(); ++k) (*y)[visit_nodes[k]] = times[k];
  return feasible;
}

void RoutingIndex::MarkRedundantConstraints() {
  // Precompute mandatory node count per graph so 2-cycle redundancy is only
  // applied when a 2-cycle is genuinely forbidden by routes/circuit!
  std::vector<int> graph_num_mandatory(graphs_.size(), 0);
  for (size_t gi = 0; gi < graphs_.size(); ++gi) {
    for (int u = 0; u < graphs_[gi].num_nodes; ++u) {
      if (!graphs_[gi].is_optional[u]) ++graph_num_mandatory[gi];
    }
  }
  // Helper checking whether two arcs `a1` and `a2` of graph `g_idx` are
  // provably mutually exclusive via graph degree, 2-cycle elimination, or
  // consecutive-chain capacity/time-window infeasibility.
  auto arcs_mutually_exclusive = [&](int g_idx, int a1_idx,
                                     int a2_idx) -> bool {
    if (a1_idx == a2_idx) return false;
    const RouteGraphPrimitive& g = graphs_[g_idx];
    const RouteArc& a1 = g.arcs[a1_idx];
    const RouteArc& a2 = g.arcs[a2_idx];
    if (a1.tail == a2.tail && a1.head != a2.head && a1.tail != g.single_depot) {
      return true;
    }
    if (a1.head == a2.head && a1.tail != a2.tail && a1.head != g.single_depot) {
      return true;
    }
    // Check exact non-depot 2-cycle elimination: in a single kCircuit, a
    // 2-cycle u <-> v (u != v) is provably forbidden iff at least one mandatory
    // node lies outside {u, v} (e.g., mandatory depot with optional customers
    // in `tsp_tardiness_sat`, or >= 3 mandatory nodes).
    const int other_mandatory = graph_num_mandatory[g_idx] -
                                (!g.is_optional[a1.tail] ? 1 : 0) -
                                (!g.is_optional[a1.head] ? 1 : 0);
    if (a1.tail == a2.head && a1.head == a2.tail && a1.tail != a1.head &&
        a1.tail != g.single_depot && a1.head != g.single_depot &&
        (g.is_routes || other_mandatory >= 1)) {
      return true;
    }
    // Check if a1 -> a2 (or a2 -> a1) forms a 2-arc chain x -> y -> z through
    // a non-depot y that violates a kPureCapacity or kTimeWindow dimension!
    auto chain_infeasible = [&](int idx1, int idx2) -> bool {
      const RouteArc& e1 = g.arcs[idx1];
      const RouteArc& e2 = g.arcs[idx2];
      if (e1.head != e2.tail || g.is_depot[e1.head] || e1.tail == e1.head ||
          e2.tail == e2.head) {
        return false;
      }
      const int x = e1.tail;
      const int y = e1.head;
      const int z = e2.head;
      for (const ArcDimensionPrimitive& dim : dimensions_) {
        if (dim.graph_index != g_idx) continue;
        if (dim.kind == ArcDimensionPrimitive::Kind::kPureCapacity) {
          const int64_t dx = g.is_depot[x] ? 0 : dim.node_demand[x];
          const int64_t dy = dim.node_demand[y];
          const int64_t dz = g.is_depot[z] ? 0 : dim.node_demand[z];
          if (CapAdd(CapAdd(dx, dy), dz) > dim.vehicle_capacity) return true;
        } else if (dim.kind == ArcDimensionPrimitive::Kind::kTimeWindow ||
                   (dim.kind == ArcDimensionPrimitive::Kind::kGeneralCumul &&
                    !dim.has_negative_transit)) {
          if (dim.node_var[y] < 0 || dim.arc_min_delta[idx1] <= kDimMinInf ||
              dim.arc_min_delta[idx2] <= kDimMinInf) {
            continue;
          }
          const int64_t tx =
              (dim.node_var[x] >= 0)
                  ? dim.node_min[x]
                  : (g.is_depot[x] ? dim.depot_start_min : kDimMinInf);
          if (tx <= kDimMinInf) continue;
          const int64_t d1 = dim.arc_min_delta[idx1];
          const int64_t d2 = dim.arc_min_delta[idx2];
          int64_t ty = std::max(dim.node_min[y], CapAdd(tx, d1));
          if (!dim.arc_head_lb.empty() && dim.arc_head_lb[idx1] > ty) {
            ty = dim.arc_head_lb[idx1];
          }
          if (ty > dim.node_max[y]) return true;
          if (!dim.arc_tail_ub.empty() && ty > dim.arc_tail_ub[idx2]) {
            return true;
          }
          const int64_t tz = CapAdd(ty, d2);
          int64_t z_max =
              (g.is_depot[z] && (dim.node_var[z] < 0 || !g.is_giant_tour))
                  ? dim.depot_end_max
                  : dim.node_max[z];
          if (!dim.arc_head_ub.empty() && dim.arc_head_ub[idx2] < z_max) {
            z_max = dim.arc_head_ub[idx2];
          }
          if (tz > z_max) return true;
        }
      }
      return false;
    };
    return chain_infeasible(a1_idx, a2_idx) || chain_infeasible(a2_idx, a1_idx);
  };

  const int num_cts = model_->constraints_size();
  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c] || is_redundant_constraint_[c]) continue;
    const ConstraintProto& ct = model_->constraints(c);

    // 1) Enforced bool_and: `arc(u->v) => !arc_2, !arc_3, ...`
    if (ct.constraint_case() == ConstraintProto::kBoolAnd &&
        ct.enforcement_literal_size() == 1) {
      const int enf = ct.enforcement_literal(0);
      const auto [g_idx, a_idx] = LitToArc(enf);
      if (g_idx < 0) continue;
      bool all_implied = true;
      for (const int rhs_lit : ct.bool_and().literals()) {
        const auto [g2, a2_idx] = LitToArc(NegatedRef(rhs_lit));
        if (g2 != g_idx || !arcs_mutually_exclusive(g_idx, a_idx, a2_idx)) {
          all_implied = false;
          break;
        }
      }
      if (all_implied) {
        is_redundant_constraint_[c] = true;
      }
      continue;
    }

    // 2) at_most_one (or size-2 bool_or {!a, !b}) over arcs of a single graph:
    //    - subset of out_arcs[u] or in_arcs[u] (for u != single_depot), OR
    //    - every pair is mutually exclusive via degree / 2-cycle / capacity /
    //    TW.
    if ((ct.constraint_case() == ConstraintProto::kAtMostOne ||
         (ct.constraint_case() == ConstraintProto::kBoolOr &&
          ct.bool_or().literals_size() == 2)) &&
        !HasEnforcementLiteral(ct)) {
      const bool is_neg_or = (ct.constraint_case() == ConstraintProto::kBoolOr);
      const auto& raw_lits =
          is_neg_or ? ct.bool_or().literals() : ct.at_most_one().literals();
      if (raw_lits.size() < 2) continue;
      int g_idx = -1;
      bool all_arcs = true;
      int common_tail = -2;
      int common_head = -2;
      std::vector<int> arc_ids;
      arc_ids.reserve(raw_lits.size());
      for (const int raw_lit : raw_lits) {
        const int lit = is_neg_or ? NegatedRef(raw_lit) : raw_lit;
        const auto [gi, ai] = LitToArc(lit);
        if (gi < 0) {
          all_arcs = false;
          break;
        }
        if (g_idx == -1) g_idx = gi;
        if (gi != g_idx) {
          all_arcs = false;
          break;
        }
        arc_ids.push_back(ai);
        const RouteArc& arc = graphs_[g_idx].arcs[ai];
        if (common_tail == -2)
          common_tail = arc.tail;
        else if (common_tail != arc.tail)
          common_tail = -1;
        if (common_head == -2)
          common_head = arc.head;
        else if (common_head != arc.head)
          common_head = -1;
      }
      if (all_arcs && g_idx >= 0) {
        const RouteGraphPrimitive& g = graphs_[g_idx];
        if ((common_tail >= 0 && common_tail != g.single_depot) ||
            (common_head >= 0 && common_head != g.single_depot)) {
          is_redundant_constraint_[c] = true;
          continue;
        }
        if (arc_ids.size() <= 256) {
          bool all_pairs_mutex = true;
          for (size_t i = 0; i < arc_ids.size() && all_pairs_mutex; ++i) {
            for (size_t j = i + 1; j < arc_ids.size(); ++j) {
              if (!arcs_mutually_exclusive(g_idx, arc_ids[i], arc_ids[j])) {
                all_pairs_mutex = false;
                break;
              }
            }
          }
          if (all_pairs_mutex) {
            is_redundant_constraint_[c] = true;
            continue;
          }
        }
      }
      if (!is_neg_or) continue;
    }

    // 3) exactly_one or bool_or covering the COMPLETE out_arcs[u] or in_arcs[u]
    //    of a non-single-depot node u.
    if ((ct.constraint_case() == ConstraintProto::kExactlyOne ||
         ct.constraint_case() == ConstraintProto::kBoolOr) &&
        !HasEnforcementLiteral(ct)) {
      const auto& lits = (ct.constraint_case() == ConstraintProto::kExactlyOne)
                             ? ct.exactly_one().literals()
                             : ct.bool_or().literals();
      if (lits.empty()) continue;
      int g_idx = -1;
      bool all_arcs = true;
      int common_tail = -2;
      int common_head = -2;
      absl::flat_hash_set<int> seen;
      for (const int lit : lits) {
        if (LitIsFixedFalse(lit)) continue;
        const auto [gi, ai] = LitToArc(lit);
        if (gi < 0) {
          all_arcs = false;
          break;
        }
        if (g_idx == -1) g_idx = gi;
        if (gi != g_idx) {
          all_arcs = false;
          break;
        }
        const RouteArc& arc = graphs_[g_idx].arcs[ai];
        if (common_tail == -2)
          common_tail = arc.tail;
        else if (common_tail != arc.tail)
          common_tail = -1;
        if (common_head == -2)
          common_head = arc.head;
        else if (common_head != arc.head)
          common_head = -1;
        seen.insert(ai);
      }
      if (!all_arcs || g_idx < 0) continue;
      const RouteGraphPrimitive& g = graphs_[g_idx];
      if (common_tail >= 0 && common_tail != g.single_depot &&
          seen.size() == g.out_arcs[common_tail].size()) {
        is_redundant_constraint_[c] = true;
      } else if (common_head >= 0 && common_head != g.single_depot &&
                 seen.size() == g.in_arcs[common_head].size()) {
        is_redundant_constraint_[c] = true;
      }
    }
  }
}

void RoutingIndex::BuildFunctionalDagAndResidual() {
  const int num_vars = model_->variables_size();
  const int num_cts = model_->constraints_size();

  // Decision variables already controlled by RouteGraph + ArcDimension +
  // ArcVarEq must NOT be overwritten as FunctionalDag targets.
  std::vector<bool> decision_vars(num_vars, false);
  for (const auto& g : graphs_) {
    for (const auto& arc : g.arcs) {
      decision_vars[PositiveRef(arc.lit)] = true;
    }
  }
  for (const auto& dim : dimensions_) {
    for (const int v : dim.node_var) {
      if (v >= 0) decision_vars[v] = true;
    }
    if (dim.depot_end_var >= 0) decision_vars[dim.depot_end_var] = true;
    if (dim.depot_start_var >= 0) decision_vars[dim.depot_start_var] = true;
    for (const int v : dim.split_out_var) {
      if (v >= 0) decision_vars[v] = true;
    }
    for (const int v : dim.split_in_var) {
      if (v >= 0) decision_vars[v] = true;
    }
    for (const int v : dim.split_prev_var) {
      if (v >= 0) decision_vars[v] = true;
    }
  }
  for (const auto& ave : arc_var_eqs_) {
    if (ave.var >= 0) decision_vars[ave.var] = true;
  }
  for (const auto& ad : arc_disjunctions_) {
    decision_vars[PositiveRef(ad.helper_lit)] = true;
  }
  // Side variables set by the equalities of the active arcs (e.g. vehicle
  // labels) are propagated by `PropagateArcEqualities()`.
  for (const auto& eqs : arc_equalities_) {
    for (const ArcEquality& eq : eqs) decision_vars[eq.var_to] = true;
  }
  for (const ArcGroup& group : arc_groups_) {
    decision_vars[PositiveRef(group.lit)] = true;
  }

  std::vector<bool> skip_cts(num_cts, false);
  for (int c = 0; c < num_cts; ++c) {
    skip_cts[c] = is_owned_constraint_[c] || is_redundant_constraint_[c];
  }

  functional_dag_.Build(*model_, decision_vars, skip_cts);

  num_owned_constraints_ = 0;
  num_redundant_constraints_ = 0;
  num_residual_constraints_ = 0;
  for (int c = 0; c < num_cts; ++c) {
    if (is_owned_constraint_[c]) {
      ++num_owned_constraints_;
    } else if (is_redundant_constraint_[c]) {
      ++num_redundant_constraints_;
    } else if (functional_dag_.IsConsumedConstraint(c)) {
      ++num_owned_constraints_;
    } else {
      is_residual_constraint_[c] = true;
      ++num_residual_constraints_;
    }
  }

  residual_evaluator_.Build(*model_, is_residual_constraint_,
                            objective_.residual_obj_coeffs);
}

void RoutingIndex::BuildNeighborLists() {
  constexpr int kMaxGranularNeighbors = 40;
  for (RouteGraphPrimitive& g : graphs_) {
    g.neighbors.assign(g.num_nodes, {});
    std::vector<std::pair<int64_t, int>> cands;
    for (int u = 0; u < g.num_nodes; ++u) {
      cands.clear();
      cands.reserve(g.out_arcs[u].size());
      for (const int a_idx : g.out_arcs[u]) {
        const RouteArc& arc = g.arcs[a_idx];
        if (arc.head == u || g.is_depot[arc.head]) continue;
        cands.push_back({arc.cost, arc.head});
      }
      if (static_cast<int>(cands.size()) > kMaxGranularNeighbors) {
        std::nth_element(cands.begin(), cands.begin() + kMaxGranularNeighbors,
                         cands.end());
        cands.resize(kMaxGranularNeighbors);
      }
      std::sort(cands.begin(), cands.end());
      g.neighbors[u].reserve(cands.size());
      for (const auto& [cost, v] : cands) {
        g.neighbors[u].push_back(v);
      }
    }
  }
}

FlatPathState RoutingIndex::CreateEmptyPathState(int graph_index) const {
  DCHECK_GE(graph_index, 0);
  DCHECK_LT(graph_index, static_cast<int>(graphs_.size()));
  const RouteGraphPrimitive& g = graphs_[graph_index];
  FlatPathState state;
  state.Init(g.num_nodes, g.start_depots, g.end_depots);
  std::vector<std::vector<int>> empty_routes(g.num_vehicles);
  for (int v = 0; v < g.num_vehicles; ++v) {
    empty_routes[v] = {g.start_depots[v], g.end_depots[v]};
  }
  state.ResetRoutes(empty_routes);
  return state;
}

bool RoutingIndex::WriteSolution(const FlatPathState& state,
                                 std::vector<int64_t>* sol,
                                 absl::Span<const int64_t> base) const {
  DCHECK(!graphs_.empty());
  const RouteGraphPrimitive& g = graphs_[0];
  const int num_vars = model_->variables_size();
  DCHECK(base.empty() || static_cast<int>(base.size()) == num_vars);
  if (base.empty()) {
    sol->assign(var_min_.begin(), var_min_.end());
  } else {
    sol->assign(base.begin(), base.end());
  }

  // 1) Set all arc literals in graph 0 to FALSE first, then activate arcs along
  //    routes, self-arcs for unperformed optional nodes, and giant-tour wrap
  //    arcs.
  auto set_lit = [&](int lit, bool value) {
    const int var = PositiveRef(lit);
    (*sol)[var] = RefIsPositive(lit) ? (value ? 1 : 0) : (value ? 0 : 1);
  };
  for (const RouteArc& arc : g.arcs) {
    set_lit(arc.lit, false);
  }

  // Track active outgoing/incoming arc per node for ArcVarEq lookup.
  std::vector<int> active_out_arc(g.num_nodes, kNoArc);
  std::vector<int> active_in_arc(g.num_nodes, kNoArc);
  std::vector<bool> node_visited(g.num_nodes, false);

  for (int p = 0; p < state.num_paths(); ++p) {
    const auto nodes = state.PathNodes(p);
    if (nodes.size() < 2) return false;
    if (nodes.size() == 2) {
      // Empty route (start_depot -> end_depot).
      if (g.is_giant_tour) {
        const int a = g.FindArc(nodes[0], nodes[1]);
        if (a == kNoArc) return false;
        set_lit(g.arcs[a].lit, true);
        active_out_arc[nodes[0]] = a;
        active_in_arc[nodes[1]] = a;
        node_visited[nodes[0]] = true;
        node_visited[nodes[1]] = true;
      } else if (!g.is_routes && g.single_depot < 0) {
        // Empty single-tour circuit: anchor self-arc if optional.
        if (g.self_arc_index[nodes[0]] != kNoArc) {
          const int sa = g.self_arc_index[nodes[0]];
          set_lit(g.arcs[sa].lit, true);
          active_out_arc[nodes[0]] = sa;
          active_in_arc[nodes[0]] = sa;
        }
      }
      continue;
    }

    for (size_t i = 0; i + 1 < nodes.size(); ++i) {
      const int u = nodes[i];
      const int v = nodes[i + 1];
      const int a = g.FindArc(u, v);
      if (a == kNoArc) return false;
      set_lit(g.arcs[a].lit, true);
      active_out_arc[u] = a;
      active_in_arc[v] = a;
      node_visited[u] = true;
      node_visited[v] = true;
    }
  }

  // Giant-tour wrap-around arcs: end_depots[v] -> start_depots[(v+1)%V].
  if (g.is_giant_tour) {
    for (int v = 0; v < g.num_vehicles; ++v) {
      const int e = g.end_depots[v];
      const int next_s = g.start_depots[(v + 1) % g.num_vehicles];
      const int a = g.FindArc(e, next_s);
      if (a == kNoArc) return false;
      set_lit(g.arcs[a].lit, true);
      active_out_arc[e] = a;
      active_in_arc[next_s] = a;
    }
  }

  // Optional unvisited nodes take their self-arc.
  for (int u = 0; u < g.num_nodes; ++u) {
    if (node_visited[u] || g.is_depot[u]) continue;
    if (!g.is_optional[u] || g.self_arc_index[u] == kNoArc) return false;
    const int sa = g.self_arc_index[u];
    set_lit(g.arcs[sa].lit, true);
    active_out_arc[u] = sa;
    active_in_arc[u] = sa;
  }
  // If single_depot kRoutes has an optional self-arc on depot and 0 active
  // routes, activate it if needed.
  if (g.is_routes && g.single_depot >= 0 && !node_visited[g.single_depot] &&
      g.self_arc_index[g.single_depot] != kNoArc) {
    const int sa = g.self_arc_index[g.single_depot];
    set_lit(g.arcs[sa].lit, true);
  }

  // 2) Compute feasible cumul values for every ArcDimensionPrimitive on graph 0
  //    using forward earliest + backward clamping (handles finite max_delta and
  //    negated_vars!).
  for (const ArcDimensionPrimitive& dim : dimensions_) {
    if (dim.graph_index != 0) continue;
    std::vector<int64_t> y_lo = dim.node_min;
    std::vector<int64_t> y_hi = dim.node_max;

    // Tighten active endpoint bounds first (including any 2+-literal enforced
    // 1-var residual bounds on dimension variables whose enforcements are
    // true).
    for (const auto& eb : dim.arc_endpoint_bounds) {
      const RouteArc& arc = g.arcs[eb.arc_index];
      if (active_out_arc[arc.tail] == eb.arc_index ||
          (g.is_routes && arc.tail == g.single_depot &&
           active_in_arc[arc.head] == eb.arc_index) ||
          (g.is_routes && arc.head == g.single_depot &&
           active_out_arc[arc.tail] == eb.arc_index)) {
        const int u = eb.on_head ? arc.head : arc.tail;
        y_lo[u] = std::max(y_lo[u], eb.lb);
        y_hi[u] = std::min(y_hi[u], eb.ub);
        if (y_lo[u] > y_hi[u]) return false;
      }
    }
    auto is_arc_active = [&](int a_idx) {
      const RouteArc& arc = g.arcs[a_idx];
      return active_out_arc[arc.tail] == a_idx ||
             (g.is_routes && arc.tail == g.single_depot &&
              active_in_arc[arc.head] == a_idx);
    };
    for (const auto& pb : dim.arc_pair_bounds) {
      if (is_arc_active(pb.arc1) && is_arc_active(pb.arc2)) {
        y_lo[pb.node] = std::max(y_lo[pb.node], pb.lb);
        y_hi[pb.node] = std::min(y_hi[pb.node], pb.ub);
        if (y_lo[pb.node] > y_hi[pb.node]) return false;
      }
    }
    if (!is_pure()) {
      // Map dim var -> dense node for tightening active multi-lit residual
      // 1-var bounds (e.g. cvrp_solomon presolve transitive 2-arc bounds).
      absl::flat_hash_map<int, int> v_to_node;
      for (int u = 0; u < g.num_nodes; ++u) {
        if (dim.node_var[u] >= 0) v_to_node[dim.node_var[u]] = u;
      }
      for (int c = 0; c < model_->constraints_size(); ++c) {
        if (!is_residual_constraint_[c]) continue;
        const ConstraintProto& ct = model_->constraints(c);
        if (ct.constraint_case() != ConstraintProto::kLinear) continue;
        const LinearConstraintProto& lin = ct.linear();
        if (lin.vars_size() != 1 || lin.domain_size() != 2) continue;
        const auto it = v_to_node.find(lin.vars(0));
        if (it == v_to_node.end()) continue;
        bool all_enf_true = true;
        for (const int lit : ct.enforcement_literal()) {
          const int var = PositiveRef(lit);
          const bool val =
              RefIsPositive(lit) ? ((*sol)[var] != 0) : ((*sol)[var] == 0);
          if (!val) {
            all_enf_true = false;
            break;
          }
        }
        if (!all_enf_true) continue;
        const int64_t coeff = lin.coeffs(0);
        if (coeff == 0) continue;
        const int64_t d_lo = lin.domain(0);
        const int64_t d_hi = lin.domain(1);
        int64_t lb = kDimMinInf;
        int64_t ub = kDimMaxInf;
        if (coeff > 0) {
          lb = (d_lo <= kDimMinInf) ? kDimMinInf : CeilDiv(d_lo, coeff);
          ub = (d_hi >= kDimMaxInf) ? kDimMaxInf : FloorDiv(d_hi, coeff);
        } else {
          const int64_t s = -coeff;
          lb = (d_hi >= kDimMaxInf) ? kDimMinInf : CeilDiv(-d_hi, s);
          ub = (d_lo <= kDimMinInf) ? kDimMaxInf : FloorDiv(-d_lo, s);
        }
        if (dim.negated_vars) {
          const int64_t nl = (ub >= kDimMaxInf) ? kDimMinInf : -ub;
          const int64_t nu = (lb <= kDimMinInf) ? kDimMaxInf : -lb;
          lb = nl;
          ub = nu;
        }
        const int u = it->second;
        y_lo[u] = std::max(y_lo[u], lb);
        y_hi[u] = std::min(y_hi[u], ub);
        if (y_lo[u] > y_hi[u]) return false;
      }
    }

    // Forward + backward propagation along each active path.
    for (int p = 0; p < state.num_paths(); ++p) {
      const auto nodes = state.PathNodes(p);
      if (nodes.size() <= 2 && !g.is_giant_tour) continue;
      // Forward pass: tighten y_lo[v] >= y_lo[u] + min_delta,
      //               y_hi[v] <= y_hi[u] + max_delta.
      // Reversed predecessor-circuit SplitLink (`negated_vars &&
      // depot_start_var`): assign original departure times `y` backwards from
      // `nodes.back()` (=0) down to `nodes[0]` (`depot_start_var =
      // y[nodes[1]]`) so `prev_dep[0]` attains its exact minimum value
      // `-TimeWarpSummary::latest`.
      auto in_var_domain = [&](int v, int64_t val) -> bool {
        if (val < var_min_[v] || val > var_max_[v]) return false;
        const auto& dom = model_->variables(v).domain();
        if (dom.size() == 2) return true;
        return DomainInProtoContains(model_->variables(v), val);
      };
      if (dim.negated_vars && dim.depot_start_var >= 0 && nodes.size() >= 2) {
        int64_t y_next = 0;
        for (int i = static_cast<int>(nodes.size()) - 2; i >= 1; --i) {
          const int u = nodes[i];
          const int next_u = nodes[i + 1];
          const int a = g.FindArc(u, next_u);
          if (a == kNoArc) return false;
          const int64_t d_a =
              (dim.arc_min_delta[a] > kDimMinInf) ? dim.arc_min_delta[a] : 0;
          const int64_t arr = CapAdd(y_next, d_a);
          if (!dim.split_prev_var.empty() && dim.split_prev_var[u] >= 0) {
            const int pv = dim.split_prev_var[u];
            if (!in_var_domain(pv, y_next)) return false;
            (*sol)[pv] = y_next;
          }
          if (!dim.split_in_var.empty() && dim.split_in_var[u] >= 0) {
            const int iv = dim.split_in_var[u];
            if (!in_var_domain(iv, arr)) return false;
            (*sol)[iv] = arr;
          }
          int64_t dep = arr;
          if (dim.node_var[u] >= 0) {
            const int v = dim.node_var[u];
            const int64_t orig_lo = std::max(var_min_[v], -y_hi[u]);
            const int64_t orig_hi = std::min(var_max_[v], -y_lo[u]);
            dep = std::max(orig_lo, arr);
            if (dim.arc_max_delta[a] < kDimMaxInf) {
              const int64_t max_dep = CapAdd(y_next, dim.arc_max_delta[a]);
              if (dep > max_dep) return false;
            }
            if (dim.has_holey_domains) {
              const Domain orig = dim.node_domains[u].Negation();
              const Domain inter = orig.IntersectionWith(Domain(dep, orig_hi));
              if (inter.IsEmpty()) return false;
              dep = inter.Min();
            }
            if (dep > orig_hi) return false;
            (*sol)[v] = dep;
          }
          y_next = dep;
        }
        if (!in_var_domain(dim.depot_start_var, y_next)) {
          return false;
        }
        (*sol)[dim.depot_start_var] = y_next;
        continue;
      }

      for (size_t i = 0; i + 1 < nodes.size(); ++i) {
        const int u = nodes[i];
        const int v = nodes[i + 1];
        const int a = g.FindArc(u, v);
        if (a == kNoArc) return false;
        const int64_t d_min = dim.arc_min_delta[a];
        const int64_t d_max = dim.arc_max_delta[a];
        if (dim.node_var[v] >= 0) {
          if (d_min > kDimMinInf && (dim.node_var[u] >= 0 || g.is_depot[u])) {
            const int64_t base =
                (dim.node_var[u] >= 0) ? y_lo[u] : dim.depot_start_min;
            y_lo[v] = std::max(y_lo[v], CapAdd(base, d_min));
          }
          if (d_max < kDimMaxInf && (dim.node_var[u] >= 0 || g.is_depot[u])) {
            const int64_t base =
                (dim.node_var[u] >= 0) ? y_hi[u] : dim.depot_start_max;
            y_hi[v] = std::min(y_hi[v], CapAdd(base, d_max));
          }
          if (dim.has_holey_domains) {
            const Domain inter =
                dim.node_domains[v].IntersectionWith(Domain(y_lo[v], y_hi[v]));
            if (inter.IsEmpty()) return false;
            y_lo[v] = inter.Min();
            y_hi[v] = inter.Max();
          }
          if (y_lo[v] > y_hi[v]) return false;
        }
      }
      // Backward pass: tighten y_hi[u] <= y_hi[v] - min_delta,
      //                y_lo[u] >= y_lo[v] - max_delta.
      for (int i = static_cast<int>(nodes.size()) - 2; i >= 0; --i) {
        const int u = nodes[i];
        const int v = nodes[i + 1];
        const int a = g.FindArc(u, v);
        const int64_t d_min = dim.arc_min_delta[a];
        const int64_t d_max = dim.arc_max_delta[a];
        if (dim.node_var[u] >= 0 && dim.node_var[v] >= 0) {
          if (d_min > kDimMinInf) {
            y_hi[u] = std::min(y_hi[u], CapSub(y_hi[v], d_min));
          }
          if (d_max < kDimMaxInf) {
            y_lo[u] = std::max(y_lo[u], CapSub(y_lo[v], d_max));
          }
          if (dim.has_holey_domains) {
            const Domain inter =
                dim.node_domains[u].IntersectionWith(Domain(y_lo[u], y_hi[u]));
            if (inter.IsEmpty()) return false;
            y_lo[u] = inter.Min();
            y_hi[u] = inter.Max();
          }
          if (y_lo[u] > y_hi[u]) return false;
        }
      }

      // With objective terms on the cumuls, place them optimally inside the
      // tightened windows (convex DP along the route).
      const int dim_index = static_cast<int>(&dim - dimensions_.data());
      bool placed = false;
      if (HasOptimallyTimedObjective(dim_index)) {
        std::vector<int64_t> y_opt;
        int64_t unused_cost;
        if (OptimalDimensionTimes(dim_index, nodes,
                                  dim_node_obj_coeff_[dim_index], y_lo, y_hi,
                                  &y_opt, &unused_cost)) {
          for (const int u : nodes) {
            if (dim.node_var[u] < 0) continue;
            (*sol)[dim.node_var[u]] = dim.negated_vars ? -y_opt[u] : y_opt[u];
          }
          placed = true;
        }
      }

      // Otherwise, pick the earliest valid y[v] (respecting arc_min_delta and
      // node_domains).
      for (size_t i = 0; !placed && i < nodes.size(); ++i) {
        const int u = nodes[i];
        if (dim.node_var[u] < 0) continue;
        int64_t val = y_lo[u];
        if (i > 0) {
          const int prev = nodes[i - 1];
          const int a = g.FindArc(prev, u);
          if (dim.node_var[prev] >= 0 && dim.arc_min_delta[a] > kDimMinInf) {
            const int64_t prev_y = dim.negated_vars
                                       ? -(*sol)[dim.node_var[prev]]
                                       : (*sol)[dim.node_var[prev]];
            val = std::max(val, CapAdd(prev_y, dim.arc_min_delta[a]));
          }
        }
        if (dim.has_holey_domains) {
          const Domain inter =
              dim.node_domains[u].IntersectionWith(Domain(val, y_hi[u]));
          if (inter.IsEmpty()) return false;
          val = inter.Min();
        }
        if (val > y_hi[u]) return false;
        (*sol)[dim.node_var[u]] = dim.negated_vars ? -val : val;
      }
      // Populate SplitLink auxiliary variables (`depot_end_var`,
      // `split_out_var`, `split_in_var`, `split_prev_var`) along the active
      // path.
      for (size_t i = 0; i + 1 < nodes.size(); ++i) {
        const int u = nodes[i];
        const int v = nodes[i + 1];
        const int a = g.FindArc(u, v);
        if (a == kNoArc || dim.arc_min_delta[a] <= kDimMinInf) continue;
        const int64_t yu = (dim.node_var[u] >= 0)
                               ? (dim.negated_vars ? -(*sol)[dim.node_var[u]]
                                                   : (*sol)[dim.node_var[u]])
                               : 0;
        const int64_t next_y = CapAdd(yu, dim.arc_min_delta[a]);
        const bool has_in_v =
            (!dim.split_in_var.empty() && dim.split_in_var[v] >= 0);
        if (!dim.split_out_var.empty() && dim.split_out_var[u] >= 0) {
          const int ov = dim.split_out_var[u];
          const int64_t out_val =
              (!has_in_v && dim.node_var[v] >= 0)
                  ? (dim.negated_vars ? -(*sol)[dim.node_var[v]]
                                      : (*sol)[dim.node_var[v]])
                  : next_y;
          if (!in_var_domain(ov, out_val)) return false;
          (*sol)[ov] = out_val;
        }
        if (has_in_v) {
          const int iv = dim.split_in_var[v];
          if (!in_var_domain(iv, next_y)) return false;
          (*sol)[iv] = next_y;
        }
        if (!dim.split_prev_var.empty() && dim.split_prev_var[v] >= 0) {
          const int pv = dim.split_prev_var[v];
          if (!in_var_domain(pv, yu)) return false;
          (*sol)[pv] = yu;
        }
        const int depot_node =
            (g.single_depot >= 0)
                ? g.single_depot
                : (g.num_vehicles == 1 && !g.start_depots.empty()
                       ? g.start_depots[0]
                       : -1);
        if (i + 2 == nodes.size() && dim.depot_end_var >= 0 &&
            v == depot_node) {
          if (next_y > dim.depot_end_max) return false;
          if (!in_var_domain(dim.depot_end_var, next_y)) return false;
          (*sol)[dim.depot_end_var] = next_y;
        }
      }
    }
    // Unvisited nodes get their domain min.
    for (int u = 0; u < g.num_nodes; ++u) {
      if (node_visited[u] || dim.node_var[u] < 0) continue;
      (*sol)[dim.node_var[u]] =
          dim.negated_vars ? -dim.node_min[u] : dim.node_min[u];
    }
  }

  // 3) Populate ArcVarEqPrimitive and ArcDisjunction helper variables.
  for (const ArcVarEqPrimitive& ave : arc_var_eqs_) {
    if (ave.graph_index != 0) continue;
    const int active_a =
        ave.by_head ? active_in_arc[ave.node] : active_out_arc[ave.node];
    for (const auto& [a_idx, val] : ave.arc_values) {
      if (a_idx == active_a) {
        (*sol)[ave.var] = val;
        break;
      }
    }
  }
  for (const ArcDisjunction& ad : arc_disjunctions_) {
    if (ad.graph_index != 0) continue;
    bool any_true = false;
    for (const int a_idx : ad.arc_indices) {
      const int lit = g.arcs[a_idx].lit;
      const int var = PositiveRef(lit);
      const bool active =
          RefIsPositive(lit) ? ((*sol)[var] != 0) : ((*sol)[var] == 0);
      if (active) {
        any_true = true;
        break;
      }
    }
    set_lit(ad.helper_lit, any_true);
  }

  // 4) Propagate the equalities enforced by active arcs (e.g. vehicle labels),
  //    then FunctionalDag derived variables.
  for (const ArcGroup& group : arc_groups_) {
    bool any = false;
    for (const int a : group.arcs) {
      const int lit = g.arcs[a].lit;
      const int64_t v = (*sol)[PositiveRef(lit)];
      if (RefIsPositive(lit) ? v != 0 : v == 0) {
        any = true;
        break;
      }
    }
    (*sol)[PositiveRef(group.lit)] = (RefIsPositive(group.lit) == any) ? 1 : 0;
  }
  if (has_arc_equalities_) {
    PropagateArcEqualities(sol);
    // Oriented equalities with FunctionalDag-derived sources (e.g. time
    // chains) need the derived values, updated in route order.
    for (int p = 0; p < state.num_paths(); ++p) {
      PropagateArcEqualitiesAlongPath(state.PathNodes(p), sol, nullptr);
    }
  }
  if (!functional_dag_.PropagateAll(absl::MakeSpan(*sol))) return false;
  return true;
}

bool RoutingIndex::ExtractStateFromSolution(int graph_index,
                                            const std::vector<int64_t>& sol,
                                            FlatPathState* state) const {
  if (graph_index < 0 || graph_index >= static_cast<int>(graphs_.size())) {
    return false;
  }
  const RouteGraphPrimitive& g = graphs_[graph_index];
  auto lit_is_true = [&](int lit) -> bool {
    const int v = PositiveRef(lit);
    return RefIsPositive(lit) ? (sol[v] != 0) : (sol[v] == 0);
  };

  std::vector<int> next_node(g.num_nodes, -1);
  std::vector<int> depot_starts;
  for (const RouteArc& arc : g.arcs) {
    if (!lit_is_true(arc.lit)) continue;
    if (arc.tail == arc.head) continue;  // Self-arc = unvisited.
    if (g.is_routes && arc.tail == g.single_depot) {
      depot_starts.push_back(arc.head);
    } else {
      next_node[arc.tail] = arc.head;
    }
  }

  *state = CreateEmptyPathState(graph_index);
  std::vector<std::vector<int>> routes(g.num_vehicles);
  std::vector<bool> visited(g.num_nodes, false);

  if (g.is_routes) {
    for (int p = 0; p < g.num_vehicles; ++p) {
      routes[p] = {g.start_depots[p], g.end_depots[p]};
    }
    int p = 0;
    for (const int first : depot_starts) {
      if (p >= g.num_vehicles) return false;
      routes[p].clear();
      routes[p].push_back(g.start_depots[p]);
      int cur = first;
      while (cur != g.single_depot) {
        if (cur < 0 || visited[cur]) return false;
        visited[cur] = true;
        routes[p].push_back(cur);
        cur = next_node[cur];
      }
      routes[p].push_back(g.end_depots[p]);
      ++p;
    }
    state->ResetRoutes(routes);
    return true;
  }

  // kCircuit (single tour or giant tour).
  for (int p = 0; p < g.num_vehicles; ++p) {
    const int s = g.start_depots[p];
    const int e = g.end_depots[p];
    routes[p].push_back(s);
    int cur = next_node[s];
    if (cur >= 0) {
      while (cur != e) {
        if (cur < 0 || visited[cur]) return false;
        visited[cur] = true;
        routes[p].push_back(cur);
        cur = next_node[cur];
      }
    }
    routes[p].push_back(e);
  }
  state->ResetRoutes(routes);
  return true;
}

std::string RoutingIndex::SummaryString() const {
  if (graphs_.empty()) return "graphs=0 [UNSUPPORTED]";
  const RouteGraphPrimitive& g = graphs_[0];
  int n_cap = 0, n_tw = 0, n_gen = 0;
  // Detected vehicle capacities, prefixed by `h` (head) or `t` (tail demand).
  std::string caps;
  for (const auto& d : dimensions_) {
    if (d.kind == ArcDimensionPrimitive::Kind::kPureCapacity) {
      absl::StrAppend(&caps, caps.empty() ? "" : ",",
                      d.is_tail_demand ? "t" : "h", d.vehicle_capacity);
    }
  }
  for (const auto& d : dimensions_) {
    if (d.kind == ArcDimensionPrimitive::Kind::kPureCapacity)
      ++n_cap;
    else if (d.kind == ArcDimensionPrimitive::Kind::kTimeWindow)
      ++n_tw;
    else
      ++n_gen;
  }
  int n_opt = 0;
  for (const bool o : g.is_optional) {
    if (o) ++n_opt;
  }
  return absl::StrCat(
      "graphs=", graphs_.size(), " kind=",
      g.is_routes ? "routes" : (g.is_giant_tour ? "giant_circuit" : "circuit"),
      " nodes=", g.num_nodes, " arcs=", g.arcs.size(), " veh=", g.num_vehicles,
      " opt=", n_opt, " dims=", dimensions_.size(), "(cap=", n_cap,
      ",tw=", n_tw, ",gen=", n_gen, ")", caps.empty() ? "" : " Q=", caps,
      " ave=", arc_var_eqs_.size(), " dd=", depot_degrees_.size(),
      " bud=", arc_budgets_.size(), " pd=", pickup_deliveries_.size(),
      " fdag=", functional_dag_.num_defs(), " owned=", num_owned_constraints_,
      " red=", num_redundant_constraints_,
      " residual=", num_residual_constraints_,
      " res_obj=", objective_.num_residual_obj_vars,
      " dim_obj=", objective_.dim_terms.size(),
      is_pure() ? " [PURE]" : " [SEMI-PURE]");
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
