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

#ifndef ORTOOLS_SAT_LS_ROUTING_INDEX_H_
#define ORTOOLS_SAT_LS_ROUTING_INDEX_H_

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/ls/functional_dag.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace ls {

inline constexpr int kNoArc = -1;
inline constexpr int kNoRouteLit = std::numeric_limits<int>::min();
inline constexpr int64_t kDimMinInf = std::numeric_limits<int64_t>::min() / 4;
inline constexpr int64_t kDimMaxInf = std::numeric_limits<int64_t>::max() / 4;

// Directed arc in a RouteGraphPrimitive.
struct RouteArc {
  int tail = -1;            // Dense node id in [0, num_nodes).
  int head = -1;            // Dense node id in [0, num_nodes).
  int lit = kNoRouteLit;    // Signed CP-SAT literal activating this arc.
  int64_t cost = 0;         // Objective contribution when arc is active.
  bool fixed_true = false;  // Presolve-fixed TRUE arc.
};

// Constraint-up routing graph extracted directly from a `kRoutes` or `kCircuit`
// constraint in a presolved CpModelProto.
//
// Unifies:
// - Single-depot multi-vehicle `kRoutes` (depot = node 0 by proto contract).
// - Single-tour `kCircuit` (TSP / ATSP / TSPTW / Orienteering / TPP).
// - Multi-vehicle giant-tour `kCircuit` (split at fixed-true wrap-around depot
//   arcs `end_depot[v] -> start_depot[v+1]`).
// - Optional visits via self-arcs `u -> u`.
// - Presolve-fixed mandatory chains and forbidden arcs.
struct RouteGraphPrimitive {
  int constraint_index = -1;
  bool is_routes = false;
  bool is_giant_tour = false;
  bool is_reverse_circuit = false;

  int num_nodes = 0;
  int num_vehicles = 1;
  int single_depot = -1;  // >= 0 iff single shared depot (kRoutes).

  // Per-vehicle start and end dense node IDs (size num_vehicles).
  // For single-depot kRoutes, all vehicles share `single_depot`.
  // For single-tour kCircuit, start_depots[0] == end_depots[0] == anchor node.
  // For giant-tour kCircuit, each vehicle has distinct (start_v, end_v) linked
  // by fixed wrap-around arcs end_v -> start_{(v+1)%V}.
  std::vector<int> start_depots;
  std::vector<int> end_depots;
  std::vector<bool> is_depot;
  std::vector<bool> is_optional;
  std::vector<int> self_arc_index;  // kNoArc if mandatory.
  std::vector<int> self_arc_lit;    // kNoRouteLit if mandatory.

  // Mapping between dense node IDs and original proto node indices.
  std::vector<int> dense_to_proto_node;
  absl::flat_hash_map<int, int> proto_to_dense_node;

  // Fixed-true non-self arcs (dense node -> dense node, -1 if not fixed).
  std::vector<int> fixed_next;
  std::vector<int> fixed_prev;

  // All non-fixed-false arcs in the graph.
  std::vector<RouteArc> arcs;
  std::vector<std::vector<int>> out_arcs;  // Per dense node.
  std::vector<std::vector<int>> in_arcs;   // Per dense node.

  // Dense O(1) arc index lookup when num_nodes <= kDenseMatrixMaxNodes;
  // falls back to hash map for very large graphs.
  static constexpr int kDenseMatrixMaxNodes = 2500;
  std::vector<int> arc_matrix;
  absl::flat_hash_map<int64_t, int> sparse_arc_map;

  // Granular K-nearest customer neighbors per dense node (sorted by ascending
  // arc cost, excluding self and depots).
  std::vector<std::vector<int>> neighbors;

  // O(1) arc lookup from (tail, head). Returns kNoArc if absent/forbidden.
  int FindArc(int tail, int head) const {
    if (tail < 0 || tail >= num_nodes || head < 0 || head >= num_nodes) {
      return kNoArc;
    }
    if (!arc_matrix.empty()) {
      return arc_matrix[tail * num_nodes + head];
    }
    const auto it = sparse_arc_map.find((static_cast<int64_t>(tail) << 32) |
                                        static_cast<uint32_t>(head));
    return it == sparse_arc_map.end() ? kNoArc : it->second;
  }

  int64_t ArcCost(int tail, int head) const {
    const int a = FindArc(tail, head);
    return a == kNoArc ? kDimMaxInf : arcs[a].cost;
  }
};

// Cumulative dimension attached to a RouteGraphPrimitive, extracted from
// arc-enforced linear constraints (`arc => c_v - c_u in [min_d, max_d]` and
// `arc => c_u in [lb, ub]`) and `lin_max` SplitLinks.
//
// Variables are internally normalized to non-decreasing forward flow:
//   y_u = negated_vars ? -c_u : c_u
// so every active arc (u -> v) enforces:
//   y_v - y_u in [arc_min_delta[a], arc_max_delta[a]]
// (or in reverse along the circuit when `is_reverse_flow` is true).
struct ArcDimensionPrimitive {
  enum class Kind {
    kPureCapacity,  // Non-negative demands, constant per-vehicle capacity,
                    // no tight per-node time windows -> O(1) prefix load.
    kTimeWindow,    // Single interval window [e_u, l_u], non-negative transits,
                    // no finite upper delta -> O(1) TimeWarpSummary monoid.
    kGeneralCumul,  // Holey domains, negative transits, or finite max_delta
                    // -> DimensionRIQ / forward-backward propagation.
  };

  Kind kind = Kind::kGeneralCumul;
  int graph_index = 0;
  bool negated_vars = false;
  bool is_reverse_flow = false;
  bool has_holey_domains = false;
  bool has_upper_delta = false;
  bool has_negative_transit = false;

  // CP-SAT variable index per dense node (-1 if fixed/implicit).
  std::vector<int> node_var;
  // Normalized bounds [node_min[u], node_max[u]] and full domain in y-space.
  std::vector<int64_t> node_min;
  std::vector<int64_t> node_max;
  std::vector<Domain> node_domains;

  // Per-arc normalized transitions y_head - y_tail in [min_delta, max_delta]
  // (indexed by arc index in graph.arcs).
  std::vector<int64_t> arc_min_delta;
  std::vector<int64_t> arc_max_delta;

  // Optional per-arc endpoint domain restrictions (`arc => y_tail in [lb, ub]`
  // or `arc => y_head in [lb, ub]`) that are tighter than node_min/node_max.
  struct ArcEndpointBound {
    int arc_index = -1;
    bool on_head = false;  // false = tail, true = head.
    int64_t lb = kDimMinInf;
    int64_t ub = kDimMaxInf;
  };
  std::vector<ArcEndpointBound> arc_endpoint_bounds;
  // Dense O(1) per-arc endpoint bound lookup arrays (populated iff
  // `!arc_endpoint_bounds.empty()`, sized to `graph.arcs.size()`).
  std::vector<int64_t> arc_tail_lb;
  std::vector<int64_t> arc_tail_ub;
  std::vector<int64_t> arc_head_lb;
  std::vector<int64_t> arc_head_ub;

  // Optional 2-arc chain domain restrictions (`(arc1 ∧ arc2) => y[node] in
  // [lb, ub]`) where `arc1 = (i -> j)` and `arc2 = (j -> k)` share a non-depot
  // middle customer `j`, and `node` is `i`, `j`, or `k`. Produced by presolve
  // when a degree-2 customer's dimension variable is substituted by its
  // outgoing arc literal (e.g. Solomon VRPTW).
  struct ArcPairBound {
    int arc1 = -1;
    int arc2 = -1;
    int node = -1;  // Dense node id (tail(arc1), head(arc1), or head(arc2)).
    int64_t lb = kDimMinInf;
    int64_t ub = kDimMaxInf;
  };
  struct ArcPairWindow {
    int64_t tail_lb = kDimMinInf;  // Bound on tail(arc1).
    int64_t tail_ub = kDimMaxInf;
    int64_t mid_lb = kDimMinInf;  // Bound on head(arc1) == tail(arc2).
    int64_t mid_ub = kDimMaxInf;
    int64_t head_lb = kDimMinInf;  // Bound on head(arc2).
    int64_t head_ub = kDimMaxInf;
  };
  std::vector<ArcPairBound> arc_pair_bounds;
  // Fast lookup populated in ClassifyDimensions() iff
  // `!arc_pair_bounds.empty()`. `arc_has_pair_bound[a]` is 1 iff `a` appears as
  // `arc1` in `arc_pair_bounds`.
  std::vector<uint8_t> arc_has_pair_bound;
  absl::flat_hash_map<std::pair<int, int>, ArcPairWindow> arc_pair_bounds_map;

  // Pure-capacity fast fields (valid when kind == kPureCapacity).
  bool is_tail_demand =
      false;  // True iff y[head]-y[tail]>=d[tail], y[u]<=Q-d[u].
  int64_t vehicle_capacity = 0;
  std::vector<int64_t> node_demand;  // Size num_nodes, >= 0, 0 at depots.

  // Time-window fast fields (valid when kind == kTimeWindow).
  int64_t depot_start_min = 0;
  int64_t depot_start_max = 0;
  int64_t depot_end_max = kDimMaxInf;

  // Optional SplitLink auxiliary variables (for FlatZinc `element` + `lin_max`
  // encodings such as `fzn_tsptw` and `fzn_cvrp`):
  //   - `depot_end_var`: return-to-depot arrival/predecessor variable distinct
  //     from a fixed-0 start depot.
  //   - `depot_start_var`: negated-circuit start-depot arrival variable
  //     (when `negated_vars == true`, e.g., predecessor-encoded
  //     `fzn_2025_tsptw`, where `prev_dep[depot] = -z[depot_start]` is
  //     minimized via `-latest`).
  //   - `split_out_var[u]`: outgoing `y[u] + d(u,v)` aux var at node `u`.
  //   - `split_in_var[v]`: incoming `y[u] + d(u,v)` arrival aux var at `v`.
  //   - `split_prev_var[v]`: predecessor `y` aux var at `v`.
  int depot_end_var = -1;
  int depot_start_var = -1;
  std::vector<int> split_out_var;
  std::vector<int> split_in_var;
  std::vector<int> split_prev_var;
  bool is_additive_cost_dim = false;
};

// Arc-determined auxiliary integer variable (`arc_lit => var == value`) tied
// to the outgoing (or incoming) arcs of a single node (e.g. fzn_mario arc
// weights, fzn_cvrp/fzn_tsptw element-encoded transition tables).
struct ArcVarEqPrimitive {
  int var = -1;
  int graph_index = 0;
  int node = -1;
  bool by_head = false;  // false = outgoing arcs of node, true = incoming.
  std::vector<std::pair<int, int64_t>> arc_values;  // (arc_idx, value).
  int64_t default_value = 0;
  bool has_default = false;
  bool complete = false;  // True iff every outgoing/incoming arc maps to a val.
};

// Depot degree constraint: min_vehicles <= #active_routes <= max_vehicles.
struct DepotDegreePrimitive {
  int graph_index = 0;
  int constraint_index = -1;
  int min_vehicles = 0;
  int max_vehicles = std::numeric_limits<int>::max();
};

// Global linear arc budget: constant_offset + sum_a arc_weights[a] * x_a <=
// max_budget (e.g. fzn_mario fuel/time budget).
struct GlobalArcBudgetPrimitive {
  int graph_index = 0;
  int constraint_index = -1;
  int64_t max_budget = 0;
  int64_t constant_offset = 0;
  std::vector<int64_t> arc_weights;  // Size graph.arcs.size().
};

// Pickup & delivery pair extracted from cross-node precedence + same-vehicle
// / opposite-demand structure.
struct PickupDeliveryPrimitive {
  int graph_index = 0;
  int pickup_node = -1;
  int delivery_node = -1;
  int time_dim_index = -1;
  int64_t min_lag = 0;
  int load_dim_index = -1;
};

// Structural decomposition of the CP-SAT objective for routing models.
struct RoutingObjective {
  bool has_objective = false;
  bool is_pure_arc_cost = false;
  int64_t constant_offset = 0;  // Inner objective constant from fixed vars.

  // Linear terms on dimension node variables (e.g. minimizing arrival time at
  // depot / makespan in TSPTW).
  struct DimVarObjTerm {
    int dim_index = -1;
    int node = -1;
    int64_t coeff = 0;  // Coefficient in normalized y-space.
  };
  std::vector<DimVarObjTerm> dim_terms;

  // Objective coefficients on variables NOT folded into arc costs or dim_terms.
  std::vector<int64_t> residual_obj_coeffs;
  int num_residual_obj_vars = 0;
};

// Complete constraint-up routing index built directly from a presolved
// CpModelProto. Classifies every constraint into:
//   - Owned by a routing primitive (RouteGraph, ArcDimension, DepotDegree,
//     GlobalArcBudget, ArcVarEq),
//   - Redundant (2-cycle clauses, duplicate reverse circuits, node degree
//     clauses already implied by routes/circuit),
//   - Derived by FunctionalDag, or
//   - Residual (in R, evaluated incrementally by ResidualEvaluator).
class RoutingIndex {
 public:
  RoutingIndex() = default;

  // Builds the routing index from a presolved CpModelProto.
  // Returns true iff at least one usable RouteGraphPrimitive was detected.
  bool Build(const CpModelProto& model);

  bool is_valid() const { return !graphs_.empty(); }
  bool is_pure() const {
    return is_valid() && num_residual_constraints_ == 0 &&
           objective_.num_residual_obj_vars == 0;
  }

  const CpModelProto& model() const { return *model_; }
  int num_variables() const { return model_ ? model_->variables_size() : 0; }

  const std::vector<RouteGraphPrimitive>& graphs() const { return graphs_; }
  const RouteGraphPrimitive& primary_graph() const { return graphs_[0]; }
  const std::vector<ArcDimensionPrimitive>& dimensions() const {
    return dimensions_;
  }
  const std::vector<ArcVarEqPrimitive>& arc_var_eqs() const {
    return arc_var_eqs_;
  }
  const std::vector<DepotDegreePrimitive>& depot_degrees() const {
    return depot_degrees_;
  }
  const std::vector<GlobalArcBudgetPrimitive>& arc_budgets() const {
    return arc_budgets_;
  }
  const std::vector<PickupDeliveryPrimitive>& pickup_deliveries() const {
    return pickup_deliveries_;
  }
  const RoutingObjective& objective() const { return objective_; }
  // Objective coefficients (normalized y-space) of the cumul variables of
  // dimension `d`, indexed by node (empty if the dimension has none).
  absl::Span<const int64_t> dim_node_obj_coeff(int d) const {
    return dim_node_obj_coeff_[d];
  }
  // Optimal cumul values of dimension `dim_index` along the route `nodes` for
  // the linear objective `node_coeff` (indexed by node), using `ChainTiming`
  // over the nodes that have a cumul variable. Windows are [y_lo, y_hi] per
  // node, or [node_min, node_max] when empty; gaps are the minimum transits
  // (maximum transits are ignored). Fills `y` (indexed by node) and `cost`.
  // If the windows cannot be met, uses earliest times ignoring the upper
  // bounds and returns false.
  // True iff dimension `d` has objective terms that `WriteSolution()` and the
  // filters handle by optimal route timing: no holes, no maximum transits, no
  // SplitLink depot variables (priced separately), no reverse flow, and no
  // coefficient on a variable-less or optional node.
  bool HasOptimallyTimedObjective(int d) const;
  bool OptimalDimensionTimes(int dim_index, absl::Span<const int> nodes,
                             absl::Span<const int64_t> node_coeff,
                             absl::Span<const int64_t> y_lo,
                             absl::Span<const int64_t> y_hi,
                             std::vector<int64_t>* y, int64_t* cost) const;
  const FunctionalDag& functional_dag() const { return functional_dag_; }
  const ResidualEvaluator& residual_evaluator() const {
    return residual_evaluator_;
  }

  const std::vector<bool>& is_residual_constraint() const {
    return is_residual_constraint_;
  }
  int num_residual_constraints() const { return num_residual_constraints_; }
  int num_owned_constraints() const { return num_owned_constraints_; }
  int num_redundant_constraints() const { return num_redundant_constraints_; }

  // Variable domain helpers.
  int64_t VarMin(int var) const { return var_min_[var]; }
  int64_t VarMax(int var) const { return var_max_[var]; }
  bool VarIsFixed(int var) const { return var_min_[var] == var_max_[var]; }
  bool VarIsBool(int var) const {
    return var_min_[var] >= 0 && var_max_[var] <= 1;
  }
  bool LitIsFixedTrue(int lit) const;
  bool LitIsFixedFalse(int lit) const;

  // Lookup: maps signed literal -> (graph_index, arc_index), or (-1, -1).
  std::pair<int, int> LitToArc(int lit) const;

  // Initializes a FlatPathState for `graph_index` with all non-depot nodes
  // unperformed and all vehicle routes empty (start_depot[v] -> end_depot[v]).
  FlatPathState CreateEmptyPathState(int graph_index) const;

  // Materializes a full CP-SAT variable assignment from `state` (for graph 0;
  // multi-graph models can pass all states). Populates all arc literals,
  // computes feasible dimension cumul values, sets ArcVarEq variables, and
  // propagates FunctionalDag. Returns false if any owned/derived variable fails
  // its domain bounds. Variables not determined by the routes keep their value
  // in `base` (e.g. the current incumbent; side variables of joint models), or
  // their lower bound when `base` is empty.
  bool WriteSolution(const FlatPathState& state, std::vector<int64_t>* sol,
                     absl::Span<const int64_t> base = {}) const;

  // Extracts a FlatPathState for `graph_index` from a feasible CP-SAT solution.
  // Returns false if the solution's active arcs do not form valid routes.
  bool ExtractStateFromSolution(int graph_index,
                                const std::vector<int64_t>& sol,
                                FlatPathState* state) const;

  // Returns a compact diagnostic summary string for audit/logging.
  std::string SummaryString() const;

  // True iff some arc literal of graph 0 enforces equalities on side
  // variables (see `ArcEquality`).
  bool has_arc_equalities() const { return has_arc_equalities_; }
  // Propagates those equalities along the consecutive arcs of `nodes` (one
  // route of graph 0, in visiting order) directly into `values`. Sources of
  // oriented equalities that are FunctionalDag-derived (e.g. the end time
  // `e_u = s_u + d_u` feeding `arc(u -> v) => s_v == e_u`) are re-evaluated
  // first, so a whole chain is updated in one forward pass. If `undo` is not
  // null, the previous value of every written variable is appended to it.
  void PropagateArcEqualitiesAlongPath(
      absl::Span<const int> nodes, std::vector<int64_t>* values,
      std::vector<std::pair<int, int64_t>>* undo) const;
  // Updates in `overlay` the arc-group literals whose arcs changed in
  // `overlay` (arc literal variables), reading the others from `committed`.
  void UpdateArcGroupLiterals(absl::Span<const int64_t> committed,
                              absl::flat_hash_map<int, int64_t>* overlay) const;

 private:
  void InitVarDomains();
  void ExtractRouteGraphs();
  void ExtractArcVarEqs();
  void ExtractArcEqualities();
  // Propagates `arc_equalities_` over the active arcs of graph 0 in `sol`.
  void PropagateArcEqualities(std::vector<int64_t>* sol) const;
  void ExtractArcDimensions();
  void ExtractSplitLinkDimensions();
  void ClassifyDimensions();
  void ExtractDepotDegreesAndBudgets();
  void ExtractPickupDeliveries();
  void DecomposeObjective();
  void MarkRedundantConstraints();
  void BuildFunctionalDagAndResidual();
  void BuildNeighborLists();

  // Helpers for literal indexing into dense vector of size 2 * num_vars.
  int LitToSlot(int lit) const {
    return lit >= 0 ? (2 * lit) : (2 * (-lit - 1) + 1);
  }

  const CpModelProto* model_ = nullptr;
  std::vector<int64_t> var_min_;
  std::vector<int64_t> var_max_;
  std::vector<bool> var_is_holey_;

  // Maps LitToSlot(lit) -> (graph_index, arc_index).
  std::vector<std::pair<int, int>> lit_to_arc_;
  // Also tracks ALL (graph_index, arc_index) sharing a literal if multiple
  // graphs exist.
  std::vector<std::vector<std::pair<int, int>>> lit_to_all_arcs_;

  std::vector<RouteGraphPrimitive> graphs_;
  std::vector<ArcDimensionPrimitive> dimensions_;
  std::vector<ArcVarEqPrimitive> arc_var_eqs_;
  std::vector<int> var_to_arc_var_eq_;  // var -> index in arc_var_eqs_ or -1.
  // Equalities enforced by a single arc literal of graph 0 on variables not
  // owned by a routing primitive (e.g. a vehicle label propagated along the
  // route: `arc(u -> v) => x_v == x_u`, `arc(s -> v) => x_v == L`). When the
  // arc is active, `var_to = var_from + delta`, or `var_to = delta` if
  // `var_from` is -1. Indexed by arc.
  //
  // An equality is `oriented` when its value flows forward along the route:
  // `var_from` is a constant, a routing-owned variable, or a variable of the
  // tail node while `var_to` belongs to the head node. A variable belongs to
  // node n when every arc whose equalities mention it is incident to n.
  // For an oriented equality, only the forward direction is kept, so the
  // source may be FunctionalDag-derived. Non-oriented equalities keep both
  // directions and only flow from values assigned during the same pass.
  struct ArcEquality {
    int var_to = -1;
    int var_from = -1;
    int64_t delta = 0;
    bool oriented = false;
  };
  std::vector<std::vector<ArcEquality>> arc_equalities_;
  bool has_arc_equalities_ = false;
  // Arc-group literals `g <=> OR(arcs)` of graph 0, detected from
  // `exactly_one(~g, a_1, ..., a_k)` (e.g. "the predecessor of v is in this
  // set"). Their value follows the routes; equalities they enforce are added
  // to `arc_equalities_` of every arc of the group.
  struct ArcGroup {
    int lit = -1;
    std::vector<int> arcs;
  };
  std::vector<ArcGroup> arc_groups_;
  // arc -> indices in arc_groups_.
  std::vector<std::vector<int>> arc_to_groups_;
  struct ArcDisjunction {
    int helper_lit = kNoRouteLit;  // True iff any arc in `arc_indices` is true.
    int graph_index = 0;
    std::vector<int> arc_indices;
  };
  std::vector<ArcDisjunction> arc_disjunctions_;
  std::vector<DepotDegreePrimitive> depot_degrees_;
  std::vector<GlobalArcBudgetPrimitive> arc_budgets_;
  std::vector<PickupDeliveryPrimitive> pickup_deliveries_;
  RoutingObjective objective_;
  std::vector<std::vector<int64_t>> dim_node_obj_coeff_;

  // Constraint accounting flags (size model_->constraints_size()).
  std::vector<bool> is_owned_constraint_;
  std::vector<bool> is_redundant_constraint_;
  std::vector<bool> is_residual_constraint_;
  int num_owned_constraints_ = 0;
  int num_redundant_constraints_ = 0;
  int num_residual_constraints_ = 0;

  FunctionalDag functional_dag_;
  ResidualEvaluator residual_evaluator_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_ROUTING_INDEX_H_
