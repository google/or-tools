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

#include "ortools/sat/presolve/cp_model_detect_routes.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <limits>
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
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

// A strict precedence `lit => tail_var < head_var` between two integer
// variables (typically the MTZ "cumul" or "rank" variables of two nodes).
struct PrecedenceArc {
  int tail_var;
  int head_var;
  int lit;

  bool operator<(const PrecedenceArc& other) const {
    return std::tie(tail_var, head_var, lit) <
           std::tie(other.tail_var, other.head_var, other.lit);
  }
  bool operator==(const PrecedenceArc& other) const {
    return std::tie(tail_var, head_var, lit) ==
           std::tie(other.tail_var, other.head_var, other.lit);
  }
};

// Returns true if no two literals in `literals` share the same variable. This
// rules out both duplicate literals and a literal appearing with its negation.
bool LiteralsHaveDistinctVariables(absl::Span<const int> literals) {
  std::vector<int> vars;
  vars.reserve(literals.size());
  for (const int lit : literals) vars.push_back(PositiveRef(lit));
  absl::c_sort(vars);
  return absl::c_adjacent_find(vars) == vars.end();
}

// Groups the (node, literal) `depot_arcs` by node. A node with several parallel
// depot arcs (e.g. arcs to several end-depot copies in a giant-tour model) gets
// a new literal `agg <=> OR(literals)`. Note that `agg` is the sum of these
// literals since they all belong to the same exactly_one constraint.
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

struct PeeledComponents {
  std::vector<std::vector<int>> component_vars;
  std::vector<std::vector<PrecedenceArc>> component_arcs;
};

// Iteratively removes variables without incoming or outgoing precedence
// (typically the depot copies of giant-tour formulations, whose arcs become
// depot arcs below) and returns the connected components of the remaining
// precedence graph. Preserves the input arc ordering within each component.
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
    if (!arc_is_removed[a]) {
      cc_finder.AddEdge(arc_tail[a], arc_head[a]);
      has_surviving_arc = true;
    }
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

}  // namespace

// Detects vehicle routing problems encoded with degree constraints and
// Miller-Tucker-Zemlin (MTZ) subtour elimination constraints, and adds the
// corresponding (redundant) native routes constraint. More precisely, we look
// for N >= 2 integer variables u_1, ..., u_N (one per customer node) such that:
//   - Each arc literal x_{i,j} between two customers implies u_i < u_j. This is
//     detected from big-M MTZ constraints `u_i - u_j + M x_{i,j} <= M - d`
//     (with an optional `+ alpha x_{j,i}` term for the Desrochers-Laporte
//     lifted MTZ), or from enforced constraints `x_{i,j} => u_j - u_i >= d`,
//     with d > 0.
//   - For each customer i, the literals of the arcs leaving i (resp. entering
//     i) are all contained in a single exactly_one constraint. The other
//     literals of this exactly_one are arcs to (resp. from) the depot, which
//     is node 0 of the routes constraint, except that a literal appearing in
//     both exactly_one of i is a self-loop on i (i.e. i is optional).
//
// This is sound: in any solution, each customer is either skipped (self-loop)
// or has exactly one outgoing and one incoming selected arc, the MTZ
// precedences forbid any cycle that does not go through the depot, and the
// depot in-degree equals its out-degree (both are equal to the number of
// visited customers minus the number of selected arcs between customers).
//
// To avoid overhead on large MIPs without MTZ structure, we scan only small
// linear constraints (size 2 enforced or size 3-4 unenforced) and peel the
// precedence graph first; large linear/exactly_one constraints are only scanned
// if a non-trivial peeled precedence component exists.
//
// Called both early in Presolve() (before other passes rewrite linear
// `sum == 1` and big-M MTZ constraints, needed for FlatZinc VRP models) and
// inside the presolve loop after TransformClausesToExactlyOne() (needed for
// MIP models whose degree constraints are first converted to exactly_one).
//
// TODO(user): Also support degree constraints written as at_most_one that
// are implied to be exactly_one by a counting argument, as in the
// linearization of an all_different on successor variables.
FeasibilityStatus DetectRoutesConstraints(PresolveContext* context,
                                          SolverLogger* logger,
                                          TimeLimit* time_limit) {
  if (time_limit->LimitReached()) return kOk;
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger time_logger(__FUNCTION__, logger, time_limit);

  // For simplicity, we do nothing if the model already contains a graph
  // constraint, which includes the ones added by a previous call.
  const int num_constraints = context->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto::ConstraintCase type =
        context->Constraint(c).constraint_case();
    if (type == ConstraintProto::kRoutes || type == ConstraintProto::kCircuit) {
      return kOk;
    }
  }

  // Step 1: Collect candidate strict precedences `lit => tail_var < head_var`
  // from small linear constraints (size 2 enforced or size 3-4 unenforced).
  // Scanning these before degree constraints avoids touching large kLinearN
  // constraints on models without MTZ structure.
  std::vector<PrecedenceArc> arcs;
  // Given that `lit` implies `lb <= c * (v - u) <= ub` for some c > 0, adds the
  // implied strict precedence between u and v, if any.
  const auto add_precedence = [&arcs](int u, int v, int lit, int64_t lb,
                                      int64_t ub) {
    if (lb > 0) {
      arcs.push_back({u, v, lit});
    } else if (ub < 0) {
      arcs.push_back({v, u, lit});
    }
  };
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;
    const int64_t lhs = lin.domain(0);
    const int64_t rhs = lin.domain(1);

    // Case 1: `enf => lhs <= c * v - c * u <= rhs`.
    if (ct.enforcement_literal().size() == 1) {
      if (lin.vars_size() != 2 || lin.coeffs(0) + lin.coeffs(1) != 0) {
        continue;
      }
      // By canonicalization, coeffs(0) is positive.
      add_precedence(/*u=*/lin.vars(1), /*v=*/lin.vars(0),
                     ct.enforcement_literal(0), lhs, rhs);
      continue;
    }

    // Case 2: `lhs <= c * v - c * u + sum c_b * b <= rhs` with one or two
    // Boolean terms b.
    if (HasEnforcementLiteral(ct) || lin.vars_size() < 3 ||
        lin.vars_size() > 4) {
      continue;
    }
    int u = -1;
    int v = -1;
    int64_t c_u = 0;
    int64_t c_v = 0;
    std::pair<int, int64_t> bool_terms[2];
    int num_bool_terms = 0;
    bool valid = true;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int var = lin.vars(i);
      const int64_t coeff = lin.coeffs(i);
      if (context->CanBeUsedAsLiteral(var)) {
        if (num_bool_terms == 2) {
          valid = false;
          break;
        }
        bool_terms[num_bool_terms++] = {var, coeff};
      } else if (coeff > 0 && v == -1) {
        v = var;
        c_v = coeff;
      } else if (coeff < 0 && u == -1) {
        u = var;
        c_u = coeff;
      } else {
        valid = false;
        break;
      }
    }
    if (!valid || u == -1 || v == -1 || c_u + c_v != 0 || num_bool_terms == 0) {
      continue;
    }
    for (int i = 0; i < num_bool_terms; ++i) {
      const auto [b, c_b] = bool_terms[i];
      // The other Boolean term, if any, contributes to [other_min, other_max].
      int64_t other_min = 0;
      int64_t other_max = 0;
      if (num_bool_terms == 2) {
        const int64_t c_other = bool_terms[1 - i].second;
        other_min = std::min<int64_t>(0, c_other);
        other_max = std::max<int64_t>(0, c_other);
      }
      for (const bool b_value : {true, false}) {
        const int lit = b_value ? b : NegatedRef(b);
        // lit => lhs - b_term - other_max <= c * (v - u)
        //               <= rhs - b_term - other_min.
        // Infinite bounds are kept infinite, and saturation can only make the
        // finite bounds looser, so the deduction stays valid.
        const int64_t b_term = b_value ? c_b : 0;
        const int64_t lb = lhs == std::numeric_limits<int64_t>::min()
                               ? std::numeric_limits<int64_t>::min()
                               : CapSub(CapSub(lhs, b_term), other_max);
        const int64_t ub = rhs == std::numeric_limits<int64_t>::max()
                               ? std::numeric_limits<int64_t>::max()
                               : CapSub(CapSub(rhs, b_term), other_min);
        add_precedence(u, v, lit, lb, ub);
      }
    }
  }
  gtl::STLSortAndRemoveDuplicates(&arcs);
  if (arcs.empty()) return kOk;

  // Step 2: Pre-peel the precedence graph before scanning degree constraints.
  // If no component with >= 2 variables survives, exit immediately.
  const PeeledComponents pre_peeled = PeelAndFindComponents(arcs);
  absl::flat_hash_set<int> candidate_literals;
  std::vector<PrecedenceArc> surviving_arcs;
  for (int comp = 0; comp < pre_peeled.component_vars.size(); ++comp) {
    if (pre_peeled.component_vars[comp].size() < 2) continue;
    for (const PrecedenceArc& arc : pre_peeled.component_arcs[comp]) {
      candidate_literals.insert(arc.lit);
      surviving_arcs.push_back(arc);
    }
  }
  if (candidate_literals.empty()) return kOk;

  // Step 3: Collect the exactly_one constraints (explicit or linear `sum == 1`)
  // that contain at least one literal in `candidate_literals`. Note that all
  // constraints are canonical, so linear variables are positive and not fixed,
  // and exactly_one literals are not fixed and are on distinct variables.
  std::vector<std::vector<int>> exos;
  absl::flat_hash_map<int, std::vector<int>> literal_to_exos;
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    std::vector<int> literals;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      const auto& proto_lits = ct.exactly_one().literals();
      if (proto_lits.size() < 2 || !absl::c_any_of(proto_lits, [&](int lit) {
            return candidate_literals.contains(lit);
          })) {
        continue;
      }
      literals.assign(proto_lits.begin(), proto_lits.end());
    } else if (ct.constraint_case() == ConstraintProto::kLinear &&
               !HasEnforcementLiteral(ct) && ct.linear().domain_size() == 2 &&
               ct.linear().domain(0) == ct.linear().domain(1)) {
      const LinearConstraintProto& lin = ct.linear();
      if (lin.vars_size() < 2) continue;
      // A term -x is rewritten as (1 - x) - 1.
      bool has_candidate = false;
      int num_negated = 0;
      literals.reserve(lin.vars_size());
      for (int i = 0; i < lin.vars_size(); ++i) {
        const int var = lin.vars(i);
        const int64_t coeff = lin.coeffs(i);
        if (!context->CanBeUsedAsLiteral(var) || std::abs(coeff) != 1) {
          literals.clear();
          break;
        }
        const int lit = coeff == 1 ? var : NegatedRef(var);
        if (candidate_literals.contains(lit)) has_candidate = true;
        literals.push_back(lit);
        if (coeff == -1) ++num_negated;
      }
      if (!has_candidate || lin.domain(0) != 1 - num_negated) literals.clear();
    }
    if (literals.size() < 2) continue;
    DCHECK(LiteralsHaveDistinctVariables(literals));
    absl::c_sort(literals);
    const int exo_index = exos.size();
    for (const int lit : literals) {
      if (candidate_literals.contains(lit)) {
        literal_to_exos[lit].push_back(exo_index);
      }
    }
    exos.push_back(std::move(literals));
  }
  // We need two exactly_one per customer, and at least two customers.
  if (exos.size() < 4) return kOk;

  // Step 4: Filter `surviving_arcs` to literals that appear in an exactly_one
  // and re-peel into final candidate components.
  std::vector<PrecedenceArc> filtered_arcs;
  filtered_arcs.reserve(surviving_arcs.size());
  for (const PrecedenceArc& arc : surviving_arcs) {
    if (literal_to_exos.contains(arc.lit)) filtered_arcs.push_back(arc);
  }
  gtl::STLSortAndRemoveDuplicates(&filtered_arcs);
  PeeledComponents peeled = PeelAndFindComponents(filtered_arcs);

  // Step 5: Try to build one routes constraint per component.
  absl::flat_hash_set<int> used_vars;  // Literal variables of added routes.
  const int num_components = peeled.component_vars.size();
  for (int component = 0; component < num_components; ++component) {
    std::vector<int>& node_vars = peeled.component_vars[component];
    if (node_vars.size() < 2) continue;

    // The customers are the nodes 1 to N of the routes constraint, sorted by
    // variable index for determinism.
    absl::c_sort(node_vars);
    const int num_nodes = node_vars.size() + 1;
    absl::flat_hash_map<int, int> var_to_node;
    for (int i = 0; i < node_vars.size(); ++i) {
      var_to_node[node_vars[i]] = i + 1;
    }

    // Arcs are sorted by (tail_var, head_var, lit), so parallel arcs (which we
    // do not support) are adjacent.
    const std::vector<PrecedenceArc>& internal_arcs =
        peeled.component_arcs[component];
    std::vector<int> all_literals;
    std::vector<std::vector<int>> out_literals(num_nodes);
    std::vector<std::vector<int>> in_literals(num_nodes);
    bool valid = true;
    for (int a = 0; a < internal_arcs.size(); ++a) {
      const PrecedenceArc& arc = internal_arcs[a];
      if (a > 0 && arc.tail_var == internal_arcs[a - 1].tail_var &&
          arc.head_var == internal_arcs[a - 1].head_var) {
        valid = false;
        break;
      }
      all_literals.push_back(arc.lit);
      out_literals[var_to_node[arc.tail_var]].push_back(arc.lit);
      in_literals[var_to_node[arc.head_var]].push_back(arc.lit);
    }
    if (!valid) continue;

    // Returns the index of the unique exactly_one containing all the (sorted)
    // `literals` and no other internal arc literal, or -1 if there is none or
    // more than one. Ignoring the exactly_one with other internal arcs matters
    // when a customer has a single internal arc, whose literal is also in the
    // degree constraint of the other end of this arc.
    absl::flat_hash_set<int> internal_vars;
    for (const PrecedenceArc& arc : internal_arcs) {
      internal_vars.insert(PositiveRef(arc.lit));
    }
    const auto find_unique_exo = [&](absl::Span<const int> literals) {
      const auto it = literal_to_exos.find(literals[0]);
      if (it == literal_to_exos.end()) return -1;
      int result = -1;
      for (const int exo_index : it->second) {
        if (!std::includes(exos[exo_index].begin(), exos[exo_index].end(),
                           literals.begin(), literals.end())) {
          continue;
        }
        const bool has_other_internal_arc =
            absl::c_any_of(exos[exo_index], [&](int lit) {
              return internal_vars.contains(PositiveRef(lit)) &&
                     !std::binary_search(literals.begin(), literals.end(), lit);
            });
        if (has_other_internal_arc) continue;
        if (result != -1) return -1;
        result = exo_index;
      }
      return result;
    };

    // Match each customer with two distinct exactly_one. Their literals that do
    // not correspond to an internal arc are depot arcs, except for a literal
    // that appears in both exactly_one, as in the MIP encoding of an optional
    // customer `sum outgoing = sum incoming = visited`. When such a "skip"
    // literal is true, the customer has no other incoming or outgoing arc,
    // which is modeled by a self-loop in the routes constraint.
    absl::flat_hash_set<int> matched_exos;
    std::vector<std::pair<int, int>> depot_out_arcs;  // (i, lit) for 0 -> i.
    std::vector<std::pair<int, int>> depot_in_arcs;   // (i, lit) for i -> 0.
    std::vector<std::pair<int, int>> self_loops;      // (i, lit) for i -> i.
    for (int node = 1; node < num_nodes && valid; ++node) {
      // Each remaining customer has incoming and outgoing arcs by construction.
      DCHECK(!out_literals[node].empty() && !in_literals[node].empty());
      std::vector<int> out_extras;
      std::vector<int> in_extras;
      for (const bool outgoing : {true, false}) {
        std::vector<int>& literals =
            outgoing ? out_literals[node] : in_literals[node];
        absl::c_sort(literals);
        const int exo_index = find_unique_exo(literals);
        if (exo_index == -1 || !matched_exos.insert(exo_index).second) {
          valid = false;
          break;
        }
        // Both vectors are sorted, so the result is sorted too.
        std::set_difference(
            exos[exo_index].begin(), exos[exo_index].end(), literals.begin(),
            literals.end(),
            std::back_inserter(outgoing ? out_extras : in_extras));
      }
      if (!valid) break;
      std::vector<int> skip_literals;
      absl::c_set_intersection(out_extras, in_extras,
                               std::back_inserter(skip_literals));
      if (skip_literals.size() > 1) {
        valid = false;
        break;
      }
      for (const int lit : skip_literals) {
        self_loops.push_back({node, lit});
        all_literals.push_back(lit);
      }
      for (const int lit : out_extras) {
        if (absl::c_linear_search(skip_literals, lit)) continue;
        depot_in_arcs.push_back({node, lit});
        all_literals.push_back(lit);
      }
      for (const int lit : in_extras) {
        if (absl::c_linear_search(skip_literals, lit)) continue;
        depot_out_arcs.push_back({node, lit});
        all_literals.push_back(lit);
      }
    }
    if (!valid || depot_out_arcs.empty() || depot_in_arcs.empty()) continue;

    // Do not reuse literal variables already claimed by another detected routes
    // constraint. Note that within a single component, a customer's `0 -> i`
    // and `i -> 0` depot arcs can legitimately share a literal (e.g. a
    // single-customer route after presolve merges `x_{0,i} == x_{i,0}`), while
    // internal-vs-depot collisions are already prevented by `find_unique_exo`.
    if (absl::c_any_of(all_literals, [&used_vars](int lit) {
          return used_vars.contains(PositiveRef(lit));
        })) {
      continue;
    }
    for (const int lit : all_literals) used_vars.insert(PositiveRef(lit));

    const std::vector<std::pair<int, int>> collapsed_out =
        CollapseParallelDepotArcs(context, depot_out_arcs);
    const std::vector<std::pair<int, int>> collapsed_in =
        CollapseParallelDepotArcs(context, depot_in_arcs);
    context->AddConstraint([&](ConstraintProto* new_ct) {
      RoutesConstraintProto* routes = new_ct->mutable_routes();
      const auto add_arc = [routes](int tail, int head, int lit) {
        routes->add_tails(tail);
        routes->add_heads(head);
        routes->add_literals(lit);
      };
      for (const PrecedenceArc& arc : internal_arcs) {
        add_arc(var_to_node[arc.tail_var], var_to_node[arc.head_var], arc.lit);
      }
      for (const auto& [node, lit] : collapsed_out) add_arc(0, node, lit);
      for (const auto& [node, lit] : collapsed_in) add_arc(node, 0, lit);
      for (const auto& [node, lit] : self_loops) add_arc(node, node, lit);
    });
    context->UpdateRuleStats("routes: detected from linear and mtz");
  }
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
