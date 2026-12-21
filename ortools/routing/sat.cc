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
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <numeric>
#include <optional>
#include <ostream>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "ortools/base/map_util.h"
#include "ortools/base/types.h"
#include "ortools/constraint_solver/assignment.h"
#include "ortools/constraint_solver/constraint_solver.h"
#include "ortools/routing/parameters.pb.h"
#include "ortools/routing/routing.h"
#include "ortools/routing/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/bitset.h"
#include "ortools/util/optional_boolean.pb.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/time_limit.h"

namespace operations_research::routing {
namespace sat {
namespace {

using operations_research::sat::BoolArgumentProto;
using operations_research::sat::ConstraintProto;
using operations_research::sat::CpModelProto;
using operations_research::sat::CpSolverResponse;
using operations_research::sat::CpSolverStatus;
using operations_research::sat::IntegerVariableProto;
using operations_research::sat::LinearConstraintProto;
using operations_research::sat::Model;
using operations_research::sat::NewSatParameters;
using operations_research::sat::PartialVariableAssignment;
using operations_research::sat::RoutesConstraintProto;
using operations_research::sat::SatParameters;

// As of 07/2019, TSPs and VRPs with homogeneous fleets of vehicles are
// supported.
// TODO(user): Support any type of constraints.
// TODO(user): Make VRPs properly support optional nodes.
bool RoutingModelCanBeSolvedBySat(const routing::Model& model) {
  return model.GetVehicleClassesCount() == 1;
}

// Adds an integer variable to a CpModelProto, returning its index in the proto.
int AddVariable(CpModelProto* cp_model, int64_t lb, int64_t ub) {
  const int index = cp_model->variables_size();
  IntegerVariableProto* const var = cp_model->add_variables();
  var->add_domain(lb);
  var->add_domain(ub);
  return index;
}

// Adds a linear constraint, enforcing
// enforcement_literals -> lower_bound <= sum variable * coeff <= upper_bound.
void AddLinearConstraint(
    CpModelProto* cp_model, int64_t lower_bound, int64_t upper_bound,
    absl::Span<const std::pair<int, double>> variable_coeffs,
    absl::Span<const int> enforcement_literals) {
  CHECK_LE(lower_bound, upper_bound);
  ConstraintProto* ct = cp_model->add_constraints();
  for (const int enforcement_literal : enforcement_literals) {
    ct->add_enforcement_literal(enforcement_literal);
  }
  LinearConstraintProto* arg = ct->mutable_linear();
  arg->add_domain(lower_bound);
  arg->add_domain(upper_bound);
  for (const auto [var, coeff] : variable_coeffs) {
    arg->add_vars(var);
    arg->add_coeffs(coeff);
  }
}

// Adds a linear constraint, enforcing
// lower_bound <= sum variable * coeff <= upper_bound.
void AddLinearConstraint(
    CpModelProto* cp_model, int64_t lower_bound, int64_t upper_bound,
    absl::Span<const std::pair<int, double>> variable_coeffs) {
  AddLinearConstraint(cp_model, lower_bound, upper_bound, variable_coeffs, {});
}

// Returns the unique depot node used in the CP-SAT models (as of 01/2020).
int64_t GetDepotFromModel(const routing::Model& model) {
  return model.Start(0);
}

// Structure to keep track of arcs created.
struct Arc {
  int tail;
  int head;

  friend bool operator==(const Arc& a, const Arc& b) {
    return a.tail == b.tail && a.head == b.head;
  }
  friend bool operator<(const Arc& a, const Arc& b) {
    return a.tail == b.tail ? a.head < b.head : a.tail < b.tail;
  }
  friend std::ostream& operator<<(std::ostream& strm, const Arc& arc) {
    return strm << "{" << arc.tail << ", " << arc.head << "}";
  }
  template <typename H>
  friend H AbslHashValue(H h, const Arc& a) {
    return H::combine(std::move(h), a.tail, a.head);
  }
};

using ArcVarMap =
    absl::btree_map<Arc, int>;  // needs to be stable when iterating

void AddSoftCumulBounds(const Dimension* dimension, int index, int cumul,
                        int64_t cumul_min, int64_t cumul_max,
                        CpModelProto* cp_model) {
  {
    const int64_t soft_ub_coef =
        dimension->GetCumulVarSoftUpperBoundCoefficient(index);
    if (soft_ub_coef != 0) {
      const int64_t soft_ub = dimension->GetCumulVarSoftUpperBound(index);
      const int soft_ub_var =
          AddVariable(cp_model, 0, CapSub(cumul_max, soft_ub));
      // soft_ub_var >= cumul - soft_ub
      AddLinearConstraint(cp_model, kint64min, soft_ub,
                          {{cumul, 1}, {soft_ub_var, -1}});
      cp_model->mutable_objective()->add_vars(soft_ub_var);
      cp_model->mutable_objective()->add_coeffs(soft_ub_coef);
    }
  }
  {
    const int64_t soft_lb_coef =
        dimension->GetCumulVarSoftLowerBoundCoefficient(index);
    if (soft_lb_coef != 0) {
      const int64_t soft_lb = dimension->GetCumulVarSoftLowerBound(index);
      const int soft_lb_var =
          AddVariable(cp_model, 0, CapSub(soft_lb, cumul_min));
      // soft_lb_var >= soft_lb - cumul
      AddLinearConstraint(cp_model, soft_lb, kint64max,
                          {{cumul, 1}, {soft_lb_var, 1}});
      cp_model->mutable_objective()->add_vars(soft_lb_var);
      cp_model->mutable_objective()->add_coeffs(soft_lb_coef);
    }
  }
}

// Adds all dimensions to a CpModelProto. Only adds path cumul constraints and
// cumul bounds.
void AddDimensions(const routing::Model& model, const ArcVarMap& arc_vars,
                   CpModelProto* cp_model) {
  for (const Dimension* dimension : model.GetDimensions()) {
    // Only a single vehicle class.
    const TransitCallback2& transit = dimension->transit_evaluator(0);
    const int num_cumuls = dimension->cumuls().size();
    std::vector<int> cumuls(num_cumuls, -1);
    const int64_t min_start = dimension->cumuls()[model.Start(0)]->Min();
    const int64_t max_end = std::min(dimension->cumuls()[model.End(0)]->Max(),
                                     dimension->vehicle_capacities()[0]);
    for (int i = 0; i < cumuls.size(); ++i) {
      if (model.IsStart(i) || model.IsEnd(i)) continue;
      // Reducing bounds supposing the triangular inequality.
      const int64_t cumul_min = std::max<int64_t>(
          kint64min / num_cumuls,
          std::max(dimension->cumuls()[i]->Min(),
                   CapAdd(transit(model.Start(0), i), min_start)));
      const int64_t cumul_max = std::min<int64_t>(
          kint64max / num_cumuls,
          std::min(dimension->cumuls()[i]->Max(),
                   CapSub(max_end, transit(i, model.End(0)))));
      cumuls[i] = AddVariable(cp_model, cumul_min, cumul_max);
      AddSoftCumulBounds(dimension, i, cumuls[i], cumul_min, cumul_max,
                         cp_model);
    }
    for (const auto arc_var : arc_vars) {
      const int tail = arc_var.first.tail;
      const int head = arc_var.first.head;
      if (tail == head || model.IsStart(tail) || model.IsStart(head)) continue;
      // arc[tail][head] -> cumuls[head] >= cumuls[tail] + transit.
      // This is a relaxation of the model as it does not consider slack max.
      AddLinearConstraint(cp_model, transit(tail, head), kint64max,
                          {{cumuls[head], 1}, {cumuls[tail], -1}},
                          {arc_var.second});
    }
  }
}

std::vector<int> CreateRanks(const routing::Model& model,
                             const ArcVarMap& arc_vars,
                             CpModelProto* cp_model) {
  const int depot = GetDepotFromModel(model);
  const int size = model.Size() + model.vehicles();
  const int rank_size = model.Size() - model.vehicles();
  std::vector<int> ranks(size, -1);
  for (int i = 0; i < size; ++i) {
    if (model.IsStart(i) || model.IsEnd(i)) continue;
    ranks[i] = AddVariable(cp_model, 0, rank_size);
  }
  ranks[depot] = AddVariable(cp_model, 0, 0);
  for (const auto arc_var : arc_vars) {
    const int tail = arc_var.first.tail;
    const int head = arc_var.first.head;
    if (tail == head || head == depot) continue;
    // arc[tail][head] -> ranks[head] == ranks[tail] + 1.
    AddLinearConstraint(cp_model, 1, 1, {{ranks[head], 1}, {ranks[tail], -1}},
                        {arc_var.second});
  }
  return ranks;
}

// Vehicle variables do not actually represent the index of the vehicle
// performing a node, but we ensure that the values of two vehicle variables
// are the same if and only if the corresponding nodes are served by the same
// vehicle.
std::vector<int> CreateVehicleVars(const routing::Model& model,
                                   const ArcVarMap& arc_vars,
                                   CpModelProto* cp_model) {
  const int depot = GetDepotFromModel(model);
  const int size = model.Size() + model.vehicles();
  std::vector<int> vehicles(size, -1);
  for (int i = 0; i < size; ++i) {
    if (model.IsStart(i) || model.IsEnd(i)) continue;
    vehicles[i] = AddVariable(cp_model, 0, size - 1);
  }
  for (const auto arc_var : arc_vars) {
    const int tail = arc_var.first.tail;
    const int head = arc_var.first.head;
    if (tail == head || head == depot) continue;
    if (tail == depot) {
      // arc[depot][head] -> vehicles[head] == head.
      AddLinearConstraint(cp_model, head, head, {{vehicles[head], 1}},
                          {arc_var.second});
      continue;
    }
    // arc[tail][head] -> vehicles[head] == vehicles[tail].
    AddLinearConstraint(cp_model, 0, 0,
                        {{vehicles[head], 1}, {vehicles[tail], -1}},
                        {arc_var.second});
  }
  return vehicles;
}

void AddPickupDeliveryConstraints(const routing::Model& model,
                                  const ArcVarMap& arc_vars,
                                  CpModelProto* cp_model) {
  if (model.GetPickupAndDeliveryPairs().empty()) return;
  const std::vector<int> ranks = CreateRanks(model, arc_vars, cp_model);
  const std::vector<int> vehicles =
      CreateVehicleVars(model, arc_vars, cp_model);
  for (const auto& [pickups, deliveries] : model.GetPickupAndDeliveryPairs()) {
    const int64_t pickup = pickups[0];
    const int64_t delivery = deliveries[0];
    // ranks[pickup] + 1 <= ranks[delivery].
    AddLinearConstraint(cp_model, 1, kint64max,
                        {{ranks[delivery], 1}, {ranks[pickup], -1}});
    // vehicles[pickup] == vehicles[delivery]
    AddLinearConstraint(cp_model, 0, 0,
                        {{vehicles[delivery], 1}, {vehicles[pickup], -1}});
  }
}

// Adds disjunction cardinality constraints and soft min/max penalties to
// `cp_model`. `is_unperformed[node + node_offset]` must hold the Boolean
// variable index that is 1 iff routing `node` is unperformed, or value -1 if
// `node` is forced performed (always 0).
void AddDisjunctionConstraints(const routing::Model& model,
                               absl::Span<const int> is_unperformed,
                               int node_offset, CpModelProto* cp_model) {
  for (DisjunctionIndex index(0); index < model.GetNumberOfDisjunctions();
       ++index) {
    const routing::Model::Disjunction& disj = model.GetDisjunction(index);
    const int64_t num_nodes = disj.indices.size();
    const int64_t max_cardinality = std::min(disj.max_cardinality, num_nodes);
    const int64_t min_cardinality = disj.min_cardinality;
    if (num_nodes == 1 && min_cardinality == 0 && max_cardinality >= 1 &&
        disj.soft_min_cardinality <= 1 && disj.soft_max_penalty == 0) {
      // Fast path for a single optional node: price the self-loop directly
      // without extra intermediate variables and linear constraints.
      if (disj.soft_min_penalty > 0 && disj.soft_min_cardinality == 1) {
        const int64_t node = disj.indices[0];
        const int unperformed_var = is_unperformed[node + node_offset];
        // Note: if unperformed_var[node] < 0, then 'node' is forced performed.
        if (unperformed_var >= 0) {
          cp_model->mutable_objective()->add_vars(unperformed_var);
          cp_model->mutable_objective()->add_coeffs(disj.soft_min_penalty);
        }
      }
      continue;
    }
    // num_performed + SUM(node) is_unperformed[node] = num_nodes.
    const int num_performed =
        AddVariable(cp_model, min_cardinality, max_cardinality);
    std::vector<std::pair<int, double>> var_coeffs;
    var_coeffs.reserve(num_nodes + 1);
    var_coeffs.push_back({num_performed, 1});
    for (const int64_t node : disj.indices) {
      const int unperformed_var = is_unperformed[node + node_offset];
      // Note: if unperformed_var[node] < 0, then 'node' is forced performed.
      if (unperformed_var >= 0) {
        var_coeffs.push_back({unperformed_var, 1});
      }
    }
    AddLinearConstraint(cp_model, num_nodes, num_nodes, var_coeffs);
    // Soft min violation.
    if (disj.soft_min_penalty > 0 &&
        disj.soft_min_cardinality > min_cardinality) {
      const int64_t soft_min_slack =
          disj.soft_min_cardinality - min_cardinality;
      int violation_var = -1;
      if (disj.soft_min_penalty_type == routing::Model::PENALIZE_ONCE) {
        // Big-M formulation for !has_violation -> (soft_min <= num_performed):
        // with M = max(soft_min - num_performed) = soft_min - min_cardinality,
        // soft_min <= num_performed + has_violation * M.
        violation_var = AddVariable(cp_model, 0, 1);
        AddLinearConstraint(
            cp_model, disj.soft_min_cardinality, kint64max,
            {{num_performed, 1}, {violation_var, soft_min_slack}});
      } else {  // PENALIZE_PER_INACTIVE
        // num_performed + violation >= soft_min.
        violation_var = AddVariable(cp_model, 0, soft_min_slack);
        AddLinearConstraint(cp_model, disj.soft_min_cardinality, kint64max,
                            {{num_performed, 1}, {violation_var, 1}});
      }
      cp_model->mutable_objective()->add_vars(violation_var);
      cp_model->mutable_objective()->add_coeffs(disj.soft_min_penalty);
    }
    // Soft max violation.
    if (disj.soft_max_penalty > 0 &&
        disj.soft_max_cardinality < max_cardinality) {
      const int64_t soft_max_slack =
          max_cardinality - disj.soft_max_cardinality;
      int violation_var = -1;
      if (disj.soft_max_penalty_type == routing::Model::PENALIZE_ONCE) {
        // Big-M formulation for !has_violation -> (num_performed <= soft_max):
        // with M = max(num_performed - soft_max) = max_cardinality - soft_max,
        // num_performed <= soft_max + has_violation * M.
        violation_var = AddVariable(cp_model, 0, 1);
        AddLinearConstraint(
            cp_model, kint64min, disj.soft_max_cardinality,
            {{num_performed, 1}, {violation_var, -soft_max_slack}});
      } else {  // PENALIZE_PER_INACTIVE
        // num_performed - violation <= soft_max.
        violation_var = AddVariable(cp_model, 0, soft_max_slack);
        AddLinearConstraint(cp_model, kint64min, disj.soft_max_cardinality,
                            {{num_performed, 1}, {violation_var, -1}});
      }
      cp_model->mutable_objective()->add_vars(violation_var);
      cp_model->mutable_objective()->add_coeffs(disj.soft_max_penalty);
    }
  }
}

// Converts a Model with homogeneous vehicles to a CpModelProto.
// All non-start/end nodes have the same index in both models. Start/end nodes
// map to a single depot index; its value is arbitrarily the index of the start
// node of the first vehicle in the Model.
// The map between CPModelProto arcs and their corresponding arc variable is
// returned, or std::nullopt if the model is detected to be infeasible.
std::optional<ArcVarMap> PopulateHomogeneousModelFromRoutingModel(
    const routing::Model& model, CpModelProto* cp_model) {
  ArcVarMap arc_vars;
  const int num_nodes = model.Nexts().size();
  const int depot = GetDepotFromModel(model);

  // The boolean variable is_unperformed[node] is equal to 1 iff 'node' is
  // unperformed. If 'node' is always performed (or is a start/end node), then
  // is_unperformed[node] is equal to value -1.
  std::vector<int> is_unperformed(num_nodes, -1);
  for (int node = 0; node < num_nodes; ++node) {
    if (model.IsStart(node) || model.IsEnd(node)) continue;
    if (model.ActiveVar(node)->Min() == 1 ||
        !model.NextVar(node)->Contains(node)) {
      continue;
    }
    const int lb = model.ActiveVar(node)->Max() == 0 ? 1 : 0;
    const int var = AddVariable(cp_model, lb, 1);
    is_unperformed[node] = var;
    gtl::InsertOrDie(&arc_vars, {node, node}, var);
  }
  AddDisjunctionConstraints(model, is_unperformed, /*node_offset=*/0, cp_model);

  // Create "arc" variables and set their cost.
  std::vector<bool> has_outgoing_arc(num_nodes);
  std::vector<bool> has_incoming_arc(num_nodes);
  for (int tail = 0; tail < num_nodes; ++tail) {
    const int tail_index = model.IsStart(tail) ? depot : tail;
    std::unique_ptr<IntVarIterator> iter(
        model.NextVar(tail)->MakeDomainIterator(false));
    for (int head : InitAndGetValues(iter.get())) {
      // Vehicle start and end nodes are represented as a single node in the
      // CP-SAT model. We choose the start index of the first vehicle to
      // represent both. We can also skip any head representing a vehicle start
      // as the CP solver will reject those.
      if (model.IsStart(head)) continue;
      // Arcs for unperformed visits have already been created.
      if (tail == head) continue;
      const int head_index = model.IsEnd(head) ? depot : head;
      if (head_index == tail_index && head_index == depot) continue;
      const int64_t cost = model.GetHomogeneousCost(tail, head);
      if (cost == kint64max) continue;
      const Arc arc = {tail_index, head_index};
      if (arc_vars.contains(arc)) continue;
      has_outgoing_arc[tail_index] = true;
      has_incoming_arc[head_index] = true;
      const int index = AddVariable(cp_model, 0, 1);
      gtl::InsertOrDie(&arc_vars, arc, index);
      cp_model->mutable_objective()->add_vars(index);
      cp_model->mutable_objective()->add_coeffs(cost);
    }
  }

  // Limit the number of routes to the maximum number of vehicles, and account
  // for non-zero empty-route costs (from Start to End) in the objective.
  {
    std::vector<std::pair<int, double>> arcs_from_depot;
    std::vector<std::pair<int, double>> arcs_to_depot;
    bool has_mandatory_node = false;
    for (int node = 0; node < num_nodes; ++node) {
      if (model.IsStart(node) || model.IsEnd(node)) continue;
      if (is_unperformed[node] < 0) {
        if (!has_outgoing_arc[node] || !has_incoming_arc[node]) {
          return std::nullopt;
        }
        has_mandatory_node = true;
      }
      if (int* const var = gtl::FindOrNull(arc_vars, {depot, node});
          var != nullptr) {
        arcs_from_depot.push_back({*var, 1});
      }
      if (int* const var = gtl::FindOrNull(arc_vars, {node, depot});
          var != nullptr) {
        arcs_to_depot.push_back({*var, 1});
      }
    }
    if (!has_mandatory_node) {
      for (DisjunctionIndex index(0); index < model.GetNumberOfDisjunctions();
           ++index) {
        if (model.GetDisjunction(index).min_cardinality > 0) {
          has_mandatory_node = true;
          break;
        }
      }
    }
    const int64_t empty_route_cost =
        model.GetHomogeneousCost(model.Start(0), model.End(0));
    int min_active_vehicles = has_mandatory_node ? 1 : 0;
    const int num_vehicles = model.vehicles();
    const int max_active_vehicles = std::min<int>(
        std::min(num_vehicles, model.GetMaximumNumberOfActiveVehicles()),
        std::min(arcs_from_depot.size(), arcs_to_depot.size()));
    if (empty_route_cost == kint64max) {
      min_active_vehicles = num_vehicles;
    } else {
      int forced_active_vehicles = 0;
      for (int v = 0; v < num_vehicles; ++v) {
        if (!model.NextVar(model.Start(v))->Contains(model.End(v))) {
          ++forced_active_vehicles;
        }
      }
      min_active_vehicles =
          std::max(min_active_vehicles, forced_active_vehicles);
    }
    if (min_active_vehicles > max_active_vehicles) {
      return std::nullopt;
    }
    if (empty_route_cost != 0 && empty_route_cost != kint64max) {
      // Add the cost of having empty routes to the objective:
      // Sum(arcs from depot) + num_empty_vehicles = num_vehicles, with
      // min_active_vehicles <= num_vehicles - num_empty_vehicles <=
      // max_active_vehicles.
      const int num_empty_vehicles =
          AddVariable(cp_model, num_vehicles - max_active_vehicles,
                      num_vehicles - min_active_vehicles);
      arcs_from_depot.push_back({num_empty_vehicles, 1});
      AddLinearConstraint(cp_model, num_vehicles, num_vehicles,
                          arcs_from_depot);
      cp_model->mutable_objective()->add_vars(num_empty_vehicles);
      cp_model->mutable_objective()->add_coeffs(empty_route_cost);
    } else if (!arcs_from_depot.empty()) {
      // Vehicles cannot be empty or empty routes have no cost, so we just add
      // a constraint on the number of active vehicles:
      // min_active_vehicles <= Sum(arcs from depot) <= max_active_vehicles.
      AddLinearConstraint(cp_model, min_active_vehicles, max_active_vehicles,
                          arcs_from_depot);
    }
    // RoutesConstraintProto only enforces in(0) == out(0) in the LP relaxation,
    // not as a SAT clique on node 0. When at most one route is allowed, adding
    // the symmetric bound on incoming depot arcs turns into an
    // AtMostOne/ExactlyOne clique that helps probing and SAT propagation, while
    // avoiding a redundant dense linear constraint when
    // max_active_vehicles > 1.
    if (max_active_vehicles <= 1 && !arcs_to_depot.empty()) {
      AddLinearConstraint(cp_model, min_active_vehicles, max_active_vehicles,
                          arcs_to_depot);
    }
  }

  AddPickupDeliveryConstraints(model, arc_vars, cp_model);

  AddDimensions(model, arc_vars, cp_model);

  // Create Routes constraint, ensuring circuits from and to the depot.
  // This one is a bit tricky, because we need to remap the depot to zero.
  // TODO(user): Make Routes constraints support optional nodes.
  if (has_outgoing_arc[depot] || has_incoming_arc[depot]) {
    RoutesConstraintProto* routes_ct =
        cp_model->add_constraints()->mutable_routes();
    for (const auto [arc, arc_index] : arc_vars) {
      const int tail = arc.tail;
      const int head = arc.head;
      routes_ct->add_tails(tail == 0 ? depot : tail == depot ? 0 : tail);
      routes_ct->add_heads(head == 0 ? depot : head == depot ? 0 : head);
      routes_ct->add_literals(arc_index);
    }
  } else {
    // No arc is incident to the depot, so emitting a RoutesConstraintProto
    // would leave node 0 without incident arcs (MODEL_INVALID). All routes must
    // be empty and all non-depot visits unperformed.
    for (const auto [arc, arc_index] : arc_vars) {
      const int value = arc.tail == arc.head ? 1 : 0;
      AddLinearConstraint(cp_model, value, value, {{arc_index, 1}});
    }
  }

  return arc_vars;
}

void ConvertObjectiveToSolution(const CpSolverResponse& response,
                                const routing::Model& model,
                                Assignment* solution) {
  if (response.status() == CpSolverStatus::OPTIMAL ||
      response.status() == CpSolverStatus::FEASIBLE) {
    // Use `inner_objective_lower_bound()` for both OPTIMAL and FEASIBLE:
    // CP-SAT reports OPTIMAL once the scaled gap is within `absolute_gap_limit`
    // (default 1e-4) or `relative_gap_limit`, at which point the primal
    // objective can strictly exceed the proven lower bound (especially with
    // small `log_cost_scaling_factor`). `inner_objective_lower_bound()` is the
    // exact unscaled integer lower bound, avoiding both gap-limit
    // over-reporting and scaling rounding errors.
    solution->AddObjective(model.CostVar());
    solution->SetObjectiveValue(response.inner_objective_lower_bound());
  }
}

// Converts a CpSolverResponse to an Assignment containing next variables.
bool ConvertToSolution(const CpSolverResponse& response,
                       const routing::Model& model, const ArcVarMap& arc_vars,
                       Assignment* solution) {
  solution->Clear();
  if (response.status() != CpSolverStatus::OPTIMAL &&
      response.status() != CpSolverStatus::FEASIBLE) {
    return false;
  }
  const int depot = GetDepotFromModel(model);
  // Assign active routes first to vehicles whose Start->End arc is forbidden,
  // before vehicles that allow empty routes.
  std::vector<int> vehicles(model.vehicles());
  std::iota(vehicles.begin(), vehicles.end(), 0);
  std::stable_partition(vehicles.begin(), vehicles.end(), [&model](int v) {
    return !model.NextVar(model.Start(v))->Contains(model.End(v));
  });
  int vehicle_index = 0;
  for (const auto [arc, arc_index] : arc_vars) {
    if (response.solution(arc_index) != 0) {
      const int tail = arc.tail;
      const int head = arc.head;
      if (head == depot) continue;
      if (tail != depot) {
        solution->Add(model.NextVar(tail))->SetValue(head);
      } else {
        DCHECK_LT(vehicle_index, vehicles.size());
        solution->Add(model.NextVar(model.Start(vehicles[vehicle_index])))
            ->SetValue(head);
        ++vehicle_index;
      }
    }
  }
  // Close open routes.
  for (int v = 0; v < model.vehicles(); ++v) {
    int current = model.Start(v);
    while (!model.IsEnd(current) &&
           solution->Contains(model.NextVar(current))) {
      current = solution->Value(model.NextVar(current));
    }
    if (model.IsEnd(current)) continue;
    solution->Add(model.NextVar(current))->SetValue(model.End(v));
  }
  ConvertObjectiveToSolution(response, model, solution);
  return true;
}

// Adds dimensions to a CpModelProto for heterogeneous fleet. Adds path
// cumul constraints and cumul bounds.
void AddGeneralizedDimensions(
    const routing::Model& model, const ArcVarMap& arc_vars,
    absl::Span<const absl::flat_hash_map<int, int>> vehicle_performs_node,
    absl::Span<const absl::flat_hash_map<int, int>> vehicle_class_performs_arc,
    CpModelProto* cp_model) {
  const int num_cp_nodes = model.Nexts().size() + model.vehicles() + 1;
  for (const Dimension* dimension : model.GetDimensions()) {
    // Initialize cumuls.
    std::vector<int> cumuls(num_cp_nodes, -1);
    for (int cp_node = 1; cp_node < num_cp_nodes; ++cp_node) {
      const int node = cp_node - 1;
      int64_t cumul_min = dimension->cumuls()[node]->Min();
      int64_t cumul_max = std::min(dimension->cumuls()[node]->Max(),
                                   kint64max / (2 * num_cp_nodes));
      if (model.IsStart(node) || model.IsEnd(node)) {
        const int vehicle = model.VehicleIndex(node);
        cumul_max =
            std::min(cumul_max, dimension->vehicle_capacities()[vehicle]);
      }
      cumuls[cp_node] = AddVariable(cp_model, cumul_min, cumul_max);
      AddSoftCumulBounds(dimension, node, cumuls[cp_node], cumul_min, cumul_max,
                         cp_model);
    }

    // Constrain cumuls with vehicle capacities.
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      for (int cp_node = 1; cp_node < num_cp_nodes; cp_node++) {
        if (!vehicle_performs_node[vehicle].contains(cp_node)) continue;
        const int64_t vehicle_capacity =
            dimension->vehicle_capacities()[vehicle];
        AddLinearConstraint(cp_model, kint64min, vehicle_capacity,
                            {{cumuls[cp_node], 1}},
                            {vehicle_performs_node[vehicle].at(cp_node)});
      }
    }

    for (auto vehicle_class = VehicleClassIndex(0);
         vehicle_class < model.GetVehicleClassesCount(); vehicle_class++) {
      std::vector<int> slack(num_cp_nodes, -1);
      const int64_t slack_cost = CapAdd(
          dimension->GetSpanCostCoefficientForVehicleClass(vehicle_class),
          dimension->GetSlackCostCoefficientForVehicleClass(vehicle_class));
      for (const auto [arc, arc_var] : arc_vars) {
        const auto [cp_tail, cp_head] = arc;
        if (cp_tail == cp_head || cp_tail == 0 || cp_head == 0) continue;
        if (!vehicle_class_performs_arc[vehicle_class.value()].contains(
                arc_var)) {
          continue;
        }
        // Create slack variable and add span cost to the objective.
        if (slack[cp_tail] == -1) {
          const int64_t slack_max =
              cp_tail - 1 < dimension->slacks().size()
                  ? dimension->slacks()[cp_tail - 1]->Max()
                  : 0;
          slack[cp_tail] = AddVariable(
              cp_model, 0, std::min(slack_max, kint64max / (2 * num_cp_nodes)));
          if (slack_max > 0 && slack_cost > 0) {
            cp_model->mutable_objective()->add_vars(slack[cp_tail]);
            cp_model->mutable_objective()->add_coeffs(slack_cost);
          }
        }
        const int64_t transit = dimension->class_transit_evaluator(
            vehicle_class)(cp_tail - 1, cp_head - 1);
        // vehicle_class_performs_arc[vehicle][arc_var] = 1 ->
        // cumuls[cp_head] - cumuls[cp_tail] - slack[cp_tail] = transit
        AddLinearConstraint(
            cp_model, transit, transit,
            {{cumuls[cp_head], 1}, {cumuls[cp_tail], -1}, {slack[cp_tail], -1}},
            {vehicle_class_performs_arc[vehicle_class.value()].at(arc_var)});
      }
    }

    // Constrain cumuls with span limits.
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      const int64_t span_limit =
          dimension->vehicle_span_upper_bounds()[vehicle];
      if (span_limit == kint64max) continue;
      int cp_start = model.Start(vehicle) + 1;
      int cp_end = model.End(vehicle) + 1;
      AddLinearConstraint(cp_model, kint64min, span_limit,
                          {{cumuls[cp_end], 1}, {cumuls[cp_start], -1}});
    }

    // Set soft span upper bound costs.
    if (dimension->HasSoftSpanUpperBounds()) {
      for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
        const auto [bound, cost] =
            dimension->GetSoftSpanUpperBoundForVehicle(vehicle);
        const int cp_start = model.Start(vehicle) + 1;
        const int cp_end = model.End(vehicle) + 1;
        const int extra =
            AddVariable(cp_model, 0,
                        std::min(dimension->cumuls()[model.End(vehicle)]->Max(),
                                 dimension->vehicle_capacities()[vehicle]));
        // -inf <= cumuls[cp_end] - cumuls[cp_start] - extra <= bound
        AddLinearConstraint(
            cp_model, kint64min, bound,
            {{cumuls[cp_end], 1}, {cumuls[cp_start], -1}, {extra, -1}});
        // Add extra * cost to objective.
        cp_model->mutable_objective()->add_vars(extra);
        cp_model->mutable_objective()->add_coeffs(cost);
      }
    }
  }
}

std::vector<int> CreateGeneralizedRanks(const routing::Model& model,
                                        const ArcVarMap& arc_vars,
                                        absl::Span<const int> is_unperformed,
                                        CpModelProto* cp_model) {
  const int depot = 0;
  const int num_cp_nodes = model.Nexts().size() + model.vehicles() + 1;
  // Maximum length of a single route (excluding the depot & vehicle end nodes).
  const int max_rank = num_cp_nodes - 2 * model.vehicles();
  std::vector<int> ranks(num_cp_nodes, -1);
  ranks[depot] = AddVariable(cp_model, 0, 0);
  for (int cp_node = 1; cp_node < num_cp_nodes; cp_node++) {
    if (model.IsEnd(cp_node - 1)) continue;
    ranks[cp_node] = AddVariable(cp_model, 0, max_rank);
    // For unperformed nodes rank is 0.
    AddLinearConstraint(cp_model, 0, 0, {{ranks[cp_node], 1}},
                        {is_unperformed[cp_node]});
  }
  for (const auto [arc, arc_var] : arc_vars) {
    const auto [cp_tail, cp_head] = arc;
    if (cp_head == 0 || model.IsEnd(cp_head - 1)) continue;
    if (cp_tail == cp_head || cp_head == depot) continue;
    // arc[tail][head] -> ranks[head] == ranks[tail] + 1.
    AddLinearConstraint(cp_model, 1, 1,
                        {{ranks[cp_head], 1}, {ranks[cp_tail], -1}}, {arc_var});
  }
  return ranks;
}

void AddGeneralizedPickupDeliveryConstraints(
    const routing::Model& model, const ArcVarMap& arc_vars,
    absl::Span<const absl::flat_hash_map<int, int>> vehicle_performs_node,
    absl::Span<const int> is_unperformed, CpModelProto* cp_model) {
  if (model.GetPickupAndDeliveryPairs().empty()) return;
  const std::vector<int> ranks =
      CreateGeneralizedRanks(model, arc_vars, is_unperformed, cp_model);
  for (const auto& [pickups, deliveries] : model.GetPickupAndDeliveryPairs()) {
    for (const int delivery : deliveries) {
      const int cp_delivery = delivery + 1;
      for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
        const Arc vehicle_start_delivery_arc = {
            static_cast<int>(model.Start(vehicle) + 1), cp_delivery};
        if (arc_vars.contains(vehicle_start_delivery_arc)) {
          // Forbid vehicle_start -> delivery arc.
          AddLinearConstraint(cp_model, 0, 0,
                              {{arc_vars.at(vehicle_start_delivery_arc), 1}});
        }
      }

      for (const int pickup : pickups) {
        const int cp_pickup = pickup + 1;
        const Arc delivery_pickup_arc = {cp_delivery, cp_pickup};
        if (arc_vars.contains(delivery_pickup_arc)) {
          // Forbid delivery -> pickup arc.
          AddLinearConstraint(cp_model, 0, 0,
                              {{arc_vars.at(delivery_pickup_arc), 1}});
        }

        DCHECK_GE(is_unperformed[cp_delivery], 0);
        DCHECK_GE(is_unperformed[cp_pickup], 0);
        // A negative index i refers to NOT the literal at index -i - 1.
        // -i - 1 ~ NOT i, if value of i in [0, 1] (boolean).
        const int delivery_performed = -is_unperformed[cp_delivery] - 1;
        const int pickup_performed = -is_unperformed[cp_pickup] - 1;
        // The same vehicle performs pickup and delivery.
        for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
          // delivery_performed & pickup_performed ->
          // vehicle_performs_node[vehicle][cp_delivery] -
          // vehicle_performs_node[vehicle][cp_pickup] = 0
          AddLinearConstraint(
              cp_model, 0, 0,
              {{vehicle_performs_node[vehicle].at(cp_delivery), 1},
               {vehicle_performs_node[vehicle].at(cp_pickup), -1}},
              {delivery_performed, pickup_performed});
        }
      }
    }

    std::vector<std::pair<int, double>> ranks_difference;
    // -SUM(pickup)ranks[pickup].
    for (const int pickup : pickups) {
      const int cp_pickup = pickup + 1;
      ranks_difference.push_back({ranks[cp_pickup], -1});
    }
    // SUM(delivery)ranks[delivery].
    for (const int delivery : deliveries) {
      const int cp_delivery = delivery + 1;
      ranks_difference.push_back({ranks[cp_delivery], 1});
    }
    // SUM(delivery)ranks[delivery] - SUM(pickup)ranks[pickup] >= 1
    AddLinearConstraint(cp_model, 1, kint64max, ranks_difference);
  }
}

// Converts a routing::Model to CpModelProto for models with multiple
// vehicles. The node 0 is depot. All nodes in CpModel have index increased
// by 1 in comparison to the routing::Model. Each start node has only 1
// incoming arc (from depot), each end node has only 1 outgoing arc (to
// depot). The mapping from CPModelProto arcs to their corresponding arc
// variable is returned, or std::nullopt if `stop_search()` becomes true.
std::optional<ArcVarMap> PopulateGeneralizedRouteModelFromRoutingModel(
    const routing::Model& model, const std::function<bool()>& stop_search,
    CpModelProto* cp_model) {
  ArcVarMap arc_vars;
  const int depot = 0;
  const int num_nodes = model.Nexts().size();
  const int num_cp_nodes = num_nodes + model.vehicles() + 1;
  // vehicle_performs_node[vehicle][node] equals to 1 if the vehicle performs
  // the node, and 0 otherwise.
  std::vector<absl::flat_hash_map<int, int>> vehicle_performs_node(
      model.vehicles());
  // Connect vehicles start and end nodes to depot.
  for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
    const int cp_start = model.Start(vehicle) + 1;
    const Arc start_arc = {depot, cp_start};
    const int start_arc_var = AddVariable(cp_model, 1, 1);
    DCHECK(!arc_vars.contains(start_arc));
    arc_vars.insert({start_arc, start_arc_var});

    const int cp_end = model.End(vehicle) + 1;
    const Arc end_arc = {cp_end, depot};
    const int end_arc_var = AddVariable(cp_model, 1, 1);
    DCHECK(!arc_vars.contains(end_arc));
    arc_vars.insert({end_arc, end_arc_var});

    vehicle_performs_node[vehicle][cp_start] = start_arc_var;
    vehicle_performs_node[vehicle][cp_end] = end_arc_var;
  }

  // is_unperformed[cp_node] variable is 1 iff visit is unperformed.
  std::vector<int> is_unperformed(num_cp_nodes, -1);
  for (int node = 0; node < num_nodes; node++) {
    const int cp_node = node + 1;
    // Start nodes and forced-active nodes are always performed.
    if (model.IsStart(node) || model.ActiveVar(node)->Min() == 1 ||
        !model.NextVar(node)->Contains(node)) {
      is_unperformed[cp_node] = AddVariable(cp_model, 0, 0);
    } else {
      const Arc arc = {cp_node, cp_node};
      DCHECK(!arc_vars.contains(arc));
      const int lb = model.ActiveVar(node)->Max() == 0 ? 1 : 0;
      is_unperformed[cp_node] = AddVariable(cp_model, lb, 1);
      arc_vars.insert({arc, is_unperformed[cp_node]});
    }
  }
  AddDisjunctionConstraints(model, is_unperformed, /*node_offset=*/1, cp_model);
  // Create "arc" variables.
  std::vector<std::pair<int, double>> first_to_end_arcs;
  for (int tail = 0; tail < num_nodes; ++tail) {
    const int cp_tail = tail + 1;
    std::unique_ptr<IntVarIterator> iter(
        model.NextVar(tail)->MakeDomainIterator(false));
    for (int head : InitAndGetValues(iter.get())) {
      const int cp_head = head + 1;
      if (model.IsStart(head)) continue;
      // Arcs for unperformed visits have already been created.
      if (tail == head) continue;
      // Direct arcs from start to end nodes should exist only if they are
      // for the same vehicle.
      if (model.IsStart(tail) && model.IsEnd(head) &&
          model.VehicleIndex(tail) != model.VehicleIndex(head)) {
        continue;
      }

      bool feasible = false;
      for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
        if (model.GetArcCostForVehicle(tail, head, vehicle) != kint64max) {
          feasible = true;
          break;
        }
      }
      if (!feasible) continue;

      const Arc arc = {cp_tail, cp_head};
      DCHECK(!arc_vars.contains(arc));
      const int arc_var = AddVariable(cp_model, 0, 1);
      arc_vars.insert({arc, arc_var});
      if (model.IsStart(tail) && model.IsEnd(head)) {
        first_to_end_arcs.push_back({arc_var, 1});
      }
    }
  }
  if (stop_search()) return std::nullopt;
  // Limit the number of routes to the maximum number of vehicles.
  {
    AddLinearConstraint(
        cp_model,
        std::max(model.vehicles() - model.GetMaximumNumberOfActiveVehicles(),
                 0),
        model.vehicles(), first_to_end_arcs);
  }

  // Set literals for vehicle performing node.
  for (int cp_node = 1; cp_node < num_cp_nodes; cp_node++) {
    const int routing_index = cp_node - 1;
    // For starts and ends nodes vehicle_performs_node variables already set.
    if (model.IsStart(routing_index) || model.IsEnd(routing_index)) continue;
    // Each node should be performed by 1 vehicle, or be unperformed.
    // SUM(vehicle)(vehicle_performs_node[vehicle][cp_node]) + loop(cp_node) = 1
    std::vector<std::pair<int, double>> var_coeffs;
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      vehicle_performs_node[vehicle][cp_node] =
          model.VehicleVar(routing_index)->Contains(vehicle)
              ? AddVariable(cp_model, 0, 1)
              : AddVariable(cp_model, 0, 0);
      var_coeffs.push_back({vehicle_performs_node[vehicle][cp_node], 1});
    }
    var_coeffs.push_back({is_unperformed[cp_node], 1});
    AddLinearConstraint(cp_model, 1, 1, var_coeffs);
  }
  const int num_vehicle_classes = model.GetVehicleClassesCount();
  // vehicle_class_performs_node[vehicle_class][node] equals to 1 if the
  // vehicle of vehicle_class performs the node, and 0 otherwise.
  std::vector<absl::flat_hash_map<int, int>> vehicle_class_performs_node(
      num_vehicle_classes);
  for (int cp_node = 1; cp_node < num_cp_nodes; cp_node++) {
    const int node = cp_node - 1;
    for (int vehicle_class = 0; vehicle_class < num_vehicle_classes;
         vehicle_class++) {
      if (model.IsStart(node) || model.IsEnd(node)) {
        const int vehicle = model.VehicleIndex(node);
        vehicle_class_performs_node[vehicle_class][cp_node] =
            vehicle_class ==
                    model.GetVehicleClassIndexOfVehicle(vehicle).value()
                ? AddVariable(cp_model, 1, 1)
                : AddVariable(cp_model, 0, 0);
        continue;
      }
      vehicle_class_performs_node[vehicle_class][cp_node] =
          AddVariable(cp_model, 0, 1);
      std::vector<std::pair<int, double>> var_coeffs;
      for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
        if (model.GetVehicleClassIndexOfVehicle(vehicle).value() ==
            vehicle_class) {
          var_coeffs.push_back({vehicle_performs_node[vehicle][cp_node], 1});
          // vehicle_performs_node -> vehicle_class_performs_node
          AddLinearConstraint(
              cp_model, 1, 1,
              {{vehicle_class_performs_node[vehicle_class][cp_node], 1}},
              {vehicle_performs_node[vehicle][cp_node]});
        }
      }
      // vehicle_class_performs_node -> exactly one vehicle from this class
      // performs node.
      AddLinearConstraint(
          cp_model, 1, 1, var_coeffs,
          {vehicle_class_performs_node[vehicle_class][cp_node]});
    }
  }
  // vehicle_class_performs_arc[vehicle_class][arc_var] equals to 1 if the
  // vehicle of vehicle_class performs the arc, and 0 otherwise.
  std::vector<absl::flat_hash_map<int, int>> vehicle_class_performs_arc(
      num_vehicle_classes);
  // Set "arc" costs.
  // Check the time limit periodically rather than on every arc to keep overhead
  // negligible while still aborting promptly on large models.
  int num_arcs = 0;
  for (const auto [arc, arc_var] : arc_vars) {
    if ((++num_arcs % 2048) == 0 && stop_search()) return std::nullopt;
    const auto [cp_tail, cp_head] = arc;
    if (cp_tail == depot || cp_head == depot) continue;
    const int tail = cp_tail - 1;
    const int head = cp_head - 1;
    // Costs for unperformed arcs have already been set.
    if (tail == head) continue;
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      // The arc can't be performed by the vehicle when vehicle can't perform
      // arc nodes.
      if (!vehicle_performs_node[vehicle].contains(cp_tail) ||
          !vehicle_performs_node[vehicle].contains(cp_head)) {
        continue;
      }
      int64_t cost = model.GetArcCostForVehicle(tail, head, vehicle);
      // Arcs with int64_t's max cost are infeasible.
      if (cost == kint64max) continue;
      const int vehicle_class =
          model.GetVehicleClassIndexOfVehicle(vehicle).value();
      if (!vehicle_class_performs_arc[vehicle_class].contains(arc_var)) {
        vehicle_class_performs_arc[vehicle_class][arc_var] =
            AddVariable(cp_model, 0, 1);
        // Create constraints to set vehicle_class_performs_arc.
        // vehicle_class_performs_arc ->
        // vehicle_class_performs_tail & vehicle_class_performs_head &
        // arc_is_performed
        ConstraintProto* ct = cp_model->add_constraints();
        ct->add_enforcement_literal(
            vehicle_class_performs_arc[vehicle_class][arc_var]);
        BoolArgumentProto* bool_and = ct->mutable_bool_and();
        bool_and->add_literals(
            vehicle_class_performs_node[vehicle_class][cp_tail]);
        bool_and->add_literals(
            vehicle_class_performs_node[vehicle_class][cp_head]);
        bool_and->add_literals(arc_var);
        // Don't add arcs with zero cost to the objective.
        if (cost != 0) {
          cp_model->mutable_objective()->add_vars(
              vehicle_class_performs_arc[vehicle_class][arc_var]);
          cp_model->mutable_objective()->add_coeffs(cost);
        }
      }
      // (arc_is_performed & vehicle_performs_tail) ->
      // (vehicle_class_performs_arc & vehicle_performs_head)
      ConstraintProto* ct_arc_tail = cp_model->add_constraints();
      ct_arc_tail->add_enforcement_literal(arc_var);
      ct_arc_tail->add_enforcement_literal(
          vehicle_performs_node[vehicle][cp_tail]);
      ct_arc_tail->mutable_bool_and()->add_literals(
          vehicle_class_performs_arc[vehicle_class][arc_var]);
      ct_arc_tail->mutable_bool_and()->add_literals(
          vehicle_performs_node[vehicle][cp_head]);
      // (arc_is_performed & vehicle_performs_head) ->
      // (vehicle_class_performs_arc & vehicle_performs_tail)
      ConstraintProto* ct_arc_head = cp_model->add_constraints();
      ct_arc_head->add_enforcement_literal(arc_var);
      ct_arc_head->add_enforcement_literal(
          vehicle_performs_node[vehicle][cp_head]);
      ct_arc_head->mutable_bool_and()->add_literals(
          vehicle_class_performs_arc[vehicle_class][arc_var]);
      ct_arc_head->mutable_bool_and()->add_literals(
          vehicle_performs_node[vehicle][cp_tail]);
    }
  }

  AddGeneralizedPickupDeliveryConstraints(
      model, arc_vars, vehicle_performs_node, is_unperformed, cp_model);
  if (stop_search()) return std::nullopt;

  AddGeneralizedDimensions(model, arc_vars, vehicle_performs_node,
                           vehicle_class_performs_arc, cp_model);

  // Create Routes constraint, ensuring circuits from and to the depot.
  RoutesConstraintProto* routes_ct =
      cp_model->add_constraints()->mutable_routes();
  for (const auto [arc, arc_var] : arc_vars) {
    const int tail = arc.tail;
    const int head = arc.head;
    routes_ct->add_tails(tail);
    routes_ct->add_heads(head);
    routes_ct->add_literals(arc_var);
  }

  //  Add demands and capacities to improve the LP relaxation and cuts. These
  //  are based on the first "unary" dimension in the model if it exists.
  //  TODO(user): We might want to try to get demand lower bounds from
  //  non-unary dimensions if no unary exist.
  const Dimension* primary_dimension = nullptr;
  for (const Dimension* dimension : model.GetDimensions()) {
    bool is_unary = true;
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      if (dimension->GetUnaryTransitEvaluator(vehicle) == nullptr) {
        is_unary = false;
        break;
      }
    }
    if (is_unary) {
      primary_dimension = dimension;
      break;
    }
  }
  if (primary_dimension != nullptr) {
    for (int cp_node = 0; cp_node < num_cp_nodes; ++cp_node) {
      int64_t min_transit = kint64max;
      if (cp_node != 0 && !model.IsEnd(cp_node - 1)) {
        for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
          const TransitCallback1& transit =
              primary_dimension->GetUnaryTransitEvaluator(vehicle);
          min_transit = std::min(min_transit, transit(cp_node - 1));
        }
      } else {
        min_transit = 0;
      }
      routes_ct->add_demands(min_transit);
    }
    DCHECK_EQ(routes_ct->demands_size(), num_cp_nodes);
    int64_t max_capacity = kint64min;
    for (int vehicle = 0; vehicle < model.vehicles(); vehicle++) {
      max_capacity = std::max(max_capacity,
                              primary_dimension->vehicle_capacities()[vehicle]);
    }
    routes_ct->set_capacity(max_capacity);
  }
  return arc_vars;
}

// Converts a CpSolverResponse to an Assignment containing next variables.
bool ConvertGeneralizedResponseToSolution(const CpSolverResponse& response,
                                          const routing::Model& model,
                                          const ArcVarMap& arc_vars,
                                          Assignment* solution) {
  solution->Clear();
  if (response.status() != CpSolverStatus::OPTIMAL &&
      response.status() != CpSolverStatus::FEASIBLE) {
    return false;
  }
  const int depot = 0;
  for (const auto [arc, arc_var] : arc_vars) {
    if (response.solution(arc_var) == 0) continue;
    const auto [tail, head] = arc;
    if (head == depot || tail == depot) continue;
    solution->Add(model.NextVar(tail - 1))->SetValue(head - 1);
  }
  ConvertObjectiveToSolution(response, model, solution);
  return true;
}

// Uses CP solution as hint for CP-SAT.
void AddSolutionAsHintToGeneralizedModel(const Assignment* solution,
                                         const routing::Model& model,
                                         const ArcVarMap& arc_vars,
                                         CpModelProto* cp_model) {
  if (solution == nullptr) return;
  PartialVariableAssignment* const hint = cp_model->mutable_solution_hint();
  hint->Clear();
  const int num_nodes = model.Nexts().size();
  for (int tail = 0; tail < num_nodes; ++tail) {
    const int cp_tail = tail + 1;
    const int cp_head = solution->Value(model.NextVar(tail)) + 1;
    const int* const arc_var = gtl::FindOrNull(arc_vars, {cp_tail, cp_head});
    // Arcs with a cost of max int64_t are not added to the model (considered as
    // infeasible). In some rare cases CP solutions might contain such arcs in
    // which case they are skipped here and a partial solution is used as a
    // hint.
    if (arc_var == nullptr) continue;
    hint->add_vars(*arc_var);
    hint->add_values(1);
  }
}

void AddSolutionAsHintToModel(const Assignment* solution,
                              const routing::Model& model,
                              const ArcVarMap& arc_vars,
                              CpModelProto* cp_model) {
  if (solution == nullptr) return;
  PartialVariableAssignment* const hint = cp_model->mutable_solution_hint();
  hint->Clear();
  const int depot = GetDepotFromModel(model);
  const int num_nodes = model.Nexts().size();
  for (int tail = 0; tail < num_nodes; ++tail) {
    const int tail_index = model.IsStart(tail) ? depot : tail;
    const int head = solution->Value(model.NextVar(tail));
    const int head_index = model.IsEnd(head) ? depot : head;
    if (tail_index == depot && head_index == depot) continue;
    const int* const var_index =
        gtl::FindOrNull(arc_vars, {tail_index, head_index});
    // Arcs with a cost of kint64max are not added to the model (considered as
    // infeasible). In some rare cases CP solutions might contain such arcs in
    // which case they are skipped here and a partial solution is used as a
    // hint.
    if (var_index == nullptr) continue;
    hint->add_vars(*var_index);
    hint->add_values(1);
  }
}

// Configures a CP-SAT solver and solves the given (routing) model using it.
// Returns the response of the search.
CpSolverResponse SolveRoutingModel(
    const CpModelProto& cp_model, absl::Duration remaining_time,
    routing::Model* routing_model,
    const RoutingSearchParameters& search_parameters,
    const std::function<void(const CpSolverResponse& response)>& observer) {
  // Copying to set remaining time.
  SatParameters sat_parameters = search_parameters.sat_parameters();
  const bool limited_by_routing_time =
      !sat_parameters.has_max_time_in_seconds() ||
      absl::Seconds(sat_parameters.max_time_in_seconds()) > remaining_time;
  if (limited_by_routing_time) {
    sat_parameters.set_max_time_in_seconds(
        absl::ToDoubleSeconds(remaining_time));
  }
  Model model;
  model.Add(NewSatParameters(sat_parameters));
  TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
  time_limit->RegisterExternalBooleanAsLimit(
      routing_model->GetMutableCPSatInterrupt());
  if (observer != nullptr) {
    model.Add(NewFeasibleSolutionObserver(observer));
  }
  // TODO(user): Add an option to dump the CP-SAT model or check if the
  // cp_model_dump_file flag in cp_model_solver.cc is good enough.
  const CpSolverResponse response = SolveCpModel(cp_model, &model);
  if (response.status() == CpSolverStatus::UNKNOWN && limited_by_routing_time &&
      time_limit->GetTimeLeft() == 0.0 &&
      time_limit->CurrentState() == TimeLimit::State::kTime) {
    // CP-SAT receives a slacked time limit (before the full routing limit
    // elapses); expire the routing limit so UpdateStatusOnFailure() reports
    // ROUTING_FAIL_TIMEOUT instead of ROUTING_FAIL.
    routing_model->UpdateTimeLimit(absl::ZeroDuration());
  }
  return response;
}

// Check if all the nodes are present in arcs. Otherwise, CP-SAT solver may
// fail.
bool IsFeasibleArcVarMap(const ArcVarMap& arc_vars, int max_node_index) {
  Bitset64<> present_in_arcs(max_node_index + 1);
  for (const auto [arc, _] : arc_vars) {
    present_in_arcs.Set(arc.head);
    present_in_arcs.Set(arc.tail);
  }
  for (int i = 0; i <= max_node_index; i++) {
    if (!present_in_arcs[i]) return false;
  }
  return true;
}

}  // namespace
}  // namespace sat

// Solves a Model using the CP-SAT solver. Returns false if no solution
// was found.
bool SolveModelWithSat(routing::Model* model, SearchStats* search_stats,
                       const RoutingSearchParameters& search_parameters,
                       const Assignment* initial_solution,
                       Assignment* solution) {
  sat::CpModelProto cp_model;
  cp_model.mutable_objective()->set_scaling_factor(
      search_parameters.log_cost_scaling_factor());
  cp_model.mutable_objective()->set_offset(search_parameters.log_cost_offset());
  const std::function<void(const sat::CpSolverResponse& response)>
      null_observer;
  std::atomic<bool>* const interrupt = model->GetMutableCPSatInterrupt();
  const auto stop_search = [model, interrupt]() {
    if (interrupt->load(std::memory_order_relaxed)) return true;
    if (model->CheckLimit(model->TimeBuffer())) {
      // Stopped due to the time buffer (possibly before the full limit
      // elapsed), not external cancellation; expire the limit so
      // UpdateStatusOnFailure() reports ROUTING_FAIL_TIMEOUT in the routing
      // model.
      model->UpdateTimeLimit(absl::ZeroDuration());
      return true;
    }
    return false;
  };
  if (search_parameters.use_generalized_cp_sat() == BOOL_TRUE ||
      !sat::RoutingModelCanBeSolvedBySat(*model)) {
    const std::optional<sat::ArcVarMap> generalized_arc_vars =
        sat::PopulateGeneralizedRouteModelFromRoutingModel(*model, stop_search,
                                                           &cp_model);
    if (!generalized_arc_vars.has_value()) return false;
    const sat::ArcVarMap& arc_vars = *generalized_arc_vars;
    const int max_node_index = model->Nexts().size() + model->vehicles();
    if (!sat::IsFeasibleArcVarMap(arc_vars, max_node_index)) return false;
    sat::AddSolutionAsHintToGeneralizedModel(initial_solution, *model, arc_vars,
                                             &cp_model);
    if (stop_search()) return false;
    // Adding a bit of slack to the time limit for the CP-SAT solver.
    const absl::Duration remaining_time =
        std::max(absl::ZeroDuration(), model->RemainingTime() * 0.95);
    const absl::Time deadline = model->solver()->Now() + remaining_time;
    const std::function<void(const sat::CpSolverResponse& response)> observer =
        search_parameters.report_intermediate_cp_sat_solutions() ?
        [model, &arc_vars, solution, deadline]
        (const sat::CpSolverResponse& response) {
          // TODO(user): Check that performance is acceptable.
          sat::ConvertGeneralizedResponseToSolution(
              response, *model, arc_vars, solution);
          const absl::Duration remaining_time =
              deadline - model->solver()->Now();
          if (remaining_time < absl::ZeroDuration()) return;
          model->UpdateTimeLimit(remaining_time);
          model->CheckIfAssignmentIsFeasible(
              *solution,
              /*call_at_solution_monitors=*/true);
        } : null_observer;
    if (search_stats) search_stats->num_generalized_cp_sat_calls_in_routing++;
    return sat::ConvertGeneralizedResponseToSolution(
        sat::SolveRoutingModel(cp_model, remaining_time, model,
                               search_parameters, observer),
        *model, arc_vars, solution);
  }
  DCHECK(sat::RoutingModelCanBeSolvedBySat(*model));
  const std::optional<sat::ArcVarMap> homogeneous_arc_vars =
      sat::PopulateHomogeneousModelFromRoutingModel(*model, &cp_model);
  if (!homogeneous_arc_vars.has_value()) return false;
  const sat::ArcVarMap& arc_vars = *homogeneous_arc_vars;
  sat::AddSolutionAsHintToModel(initial_solution, *model, arc_vars, &cp_model);
  if (stop_search()) return false;
  // Adding a bit of slack to the time limit for the CP-SAT solver.
  const absl::Duration remaining_time =
      std::max(absl::ZeroDuration(), model->RemainingTime() * 0.95);
  const absl::Time deadline = model->solver()->Now() + remaining_time;
  const std::function<void(const sat::CpSolverResponse& response)> observer =
      search_parameters.report_intermediate_cp_sat_solutions() ?
      [model, &arc_vars, solution, deadline]
      (const sat::CpSolverResponse& response) {
        // TODO(user): Check that performance is acceptable.
        sat::ConvertToSolution(response, *model, arc_vars, solution);
        const absl::Duration remaining_time = deadline - model->solver()->Now();
        if (remaining_time < absl::ZeroDuration()) return;
        model->UpdateTimeLimit(remaining_time);

        model->CheckIfAssignmentIsFeasible(*solution,
                                           /*call_at_solution_monitors=*/true);
      } : null_observer;
  if (search_stats) search_stats->num_cp_sat_calls_in_routing++;
  return sat::ConvertToSolution(
      sat::SolveRoutingModel(cp_model, remaining_time, model, search_parameters,
                             observer),
      *model, arc_vars, solution);
}

}  // namespace operations_research::routing
