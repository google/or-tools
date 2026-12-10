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

#include "ortools/routing/routing.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_set.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "google/protobuf/duration.pb.h"
#include "ortools/constraint_solver/assignment.h"
#include "ortools/constraint_solver/constraint_solver.h"
#include "ortools/constraint_solver/interval.h"
#include "ortools/routing/ils.pb.h"
#include "ortools/routing/index_manager.h"
#include "ortools/routing/parameters.h"
#include "ortools/routing/parameters.pb.h"
#include "ortools/routing/python/doc.h"                // IWYU pragma: keep
#include "ortools/routing/python/index_manager_doc.h"  // IWYU pragma: keep. NOLINT
#include "ortools/routing/python/parameters_doc.h"     // IWYU pragma: keep
#include "ortools/routing/types.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/piecewise_linear_function.h"  // IWYU pragma: keep
#include "ortools/util/sorted_interval_list.h"
#include "pybind11/cast.h"
#include "pybind11/functional.h"
#include "pybind11/gil.h"
#include "pybind11/pybind11.h"
#include "pybind11/stl.h"
#include "pybind11_abseil/absl_casters.h"
#include "pybind11_protobuf/native_proto_caster.h"

namespace py = ::pybind11;

using ::operations_research::Assignment;
using ::operations_research::routing::BoundCost;
using ::operations_research::routing::DefaultRoutingModelParameters;
using ::operations_research::routing::DefaultRoutingSearchParameters;
using ::operations_research::routing::DefaultSecondaryRoutingSearchParameters;
using ::operations_research::routing::Dimension;
using ::operations_research::routing::FindErrorInRoutingSearchParameters;
using ::operations_research::routing::FindErrorsInIteratedLocalSearchParameters;
using ::operations_research::routing::FindErrorsInRoutingSearchParameters;
using ::operations_research::routing::IndexManager;
using ::operations_research::routing::Model;
using ::operations_research::routing::ModelVisitor;
using ::operations_research::routing::NodeIndex;
using ::operations_research::routing::PathsMetadata;
using ::operations_research::routing::RecommendedIteratedLocalSearchParameters;
using ::operations_research::routing::RoutingModelParameters;
using ::operations_research::routing::RoutingSearchParameters;
using ::operations_research::routing::SearchStats;
using ::operations_research::routing::SimpleBoundCosts;
using ::operations_research::routing::SolveModelWithSat;
using ::operations_research::routing::TypeIncompatibilityChecker;
using ::operations_research::routing::TypeRegulationsChecker;
using ::operations_research::routing::TypeRegulationsConstraint;
using ::operations_research::routing::TypeRequirementChecker;

namespace {

void CheckModelClosed(const Model& model, const char* method_name) {
  if (model.CostVar() == nullptr) {
    throw py::value_error(std::string("model must be closed before calling ") +
                          method_name);
  }
}

void CheckVehicleIndex(const Model& model, int vehicle) {
  if (vehicle < 0 || vehicle >= model.vehicles()) {
    throw py::index_error("vehicle index out of range");
  }
}

struct PyNodeNeighborsByCostClass {
  py::object model_owner;
  const Model* model;
  std::unique_ptr<Model::NodeNeighborsByCostClass> owned;
  const Model::NodeNeighborsByCostClass* ptr;
  bool computed;

  const Model::NodeNeighborsByCostClass& get() const { return *ptr; }
};

}  // namespace

PYBIND11_MODULE(routing, m) {
  pybind11_protobuf::ImportNativeProtoCasters();

  pybind11::module::import(
      "ortools.constraint_solver.python.constraint_solver");
  pybind11::module::import("ortools.util.python.sorted_interval_list");
  pybind11::module::import("ortools.util.python.piecewise_linear_function");

  m.def("default_routing_model_parameters", &DefaultRoutingModelParameters,
        DOC(operations_research, routing, DefaultRoutingModelParameters));

  m.def("default_routing_search_parameters", &DefaultRoutingSearchParameters,
        DOC(operations_research, routing, DefaultRoutingSearchParameters));

  m.def("default_secondary_routing_search_parameters",
        &DefaultSecondaryRoutingSearchParameters,
        DOC(operations_research, routing,
            DefaultSecondaryRoutingSearchParameters));

  m.def("recommended_iterated_local_search_parameters",
        &RecommendedIteratedLocalSearchParameters,
        DOC(operations_research, routing,
            RecommendedIteratedLocalSearchParameters));

  m.def("find_error_in_routing_search_parameters",
        &FindErrorInRoutingSearchParameters, py::arg("search_parameters"),
        DOC(operations_research, routing, FindErrorInRoutingSearchParameters));

  m.def("find_errors_in_routing_search_parameters",
        &FindErrorsInRoutingSearchParameters, py::arg("search_parameters"),
        DOC(operations_research, routing, FindErrorsInRoutingSearchParameters));

  m.def("find_errors_in_iterated_local_search_parameters",
        &FindErrorsInIteratedLocalSearchParameters, py::arg("ils"),
        DOC(operations_research, routing,
            FindErrorsInIteratedLocalSearchParameters));

  pybind11::class_<BoundCost>(m, "BoundCost")
      .def(pybind11::init<>())
      .def(pybind11::init<int64_t, int64_t>(), py::arg("bound"),
           py::arg("cost"))
      .def_readwrite("bound", &BoundCost::bound)
      .def_readwrite("cost", &BoundCost::cost);

  pybind11::class_<SimpleBoundCosts>(
      m, "SimpleBoundCosts",
      DOC(operations_research, routing, SimpleBoundCosts))
      .def(
          pybind11::init([](int num_bounds, BoundCost default_bound_cost) {
            if (num_bounds < 0) {
              throw py::value_error("num_bounds must be non-negative");
            }
            return new SimpleBoundCosts(num_bounds, default_bound_cost);
          }),
          py::arg("num_bounds"), py::arg("default_bound_cost"),
          DOC(operations_research, routing, SimpleBoundCosts, SimpleBoundCosts))
      .def(
          "bound_cost",
          [](SimpleBoundCosts& self, int element) {
            if (element < 0 || element >= self.Size()) {
              throw py::index_error("element index out of range");
            }
            return static_cast<const SimpleBoundCosts&>(self).bound_cost(
                element);
          },
          py::arg("element"),
          DOC(operations_research, routing, SimpleBoundCosts, bound_cost))
      .def("size", &SimpleBoundCosts::Size,
           DOC(operations_research, routing, SimpleBoundCosts, Size));

  pybind11::class_<IndexManager>(
      m, "IndexManager", DOC(operations_research, routing, IndexManager))
      .def(pybind11::init([](int num_nodes, int num_vehicles, int depot) {
             return new IndexManager(num_nodes, num_vehicles, NodeIndex(depot));
           }),
           py::arg("num_nodes"), py::arg("num_vehicles"), py::arg("depot"),
           DOC(operations_research, routing, IndexManager, IndexManager))
      .def(pybind11::init([](int num_nodes, int num_vehicles,
                             const std::vector<int>& starts,
                             const std::vector<int>& ends) {
             std::vector<NodeIndex> start_node_indices;
             start_node_indices.reserve(starts.size());
             absl::c_transform(starts, std::back_inserter(start_node_indices),
                               [](int node) { return NodeIndex(node); });

             std::vector<NodeIndex> end_node_indices;
             end_node_indices.reserve(ends.size());
             absl::c_transform(ends, std::back_inserter(end_node_indices),
                               [](int node) { return NodeIndex(node); });

             return new IndexManager(num_nodes, num_vehicles,
                                     start_node_indices, end_node_indices);
           }),
           py::arg("num_nodes"), py::arg("num_vehicles"), py::arg("starts"),
           py::arg("ends"),
           DOC(operations_research, routing, IndexManager, IndexManager, 2))
      .def(pybind11::init(
               [](int num_nodes, int num_vehicles,
                  const std::vector<std::pair<int, int>>& starts_ends) {
                 std::vector<std::pair<NodeIndex, NodeIndex>> pairs;
                 pairs.reserve(starts_ends.size());
                 for (const auto& [start, end] : starts_ends) {
                   pairs.emplace_back(NodeIndex(start), NodeIndex(end));
                 }
                 return new IndexManager(num_nodes, num_vehicles, pairs);
               }),
           py::arg("num_nodes"), py::arg("num_vehicles"),
           py::arg("starts_ends"),
           DOC(operations_research, routing, IndexManager, IndexManager, 3))
      .def("num_nodes", &IndexManager::num_nodes,
           DOC(operations_research, routing, IndexManager, num_nodes))
      .def("num_vehicles", &IndexManager::num_vehicles,
           DOC(operations_research, routing, IndexManager, num_vehicles))
      .def("num_indices", &IndexManager::num_indices,
           DOC(operations_research, routing, IndexManager, num_indices))
      .def(
          "index_to_node",
          [](IndexManager* index_manager, int64_t index) {
            return index_manager->IndexToNode(index).value();
          },
          py::arg("index"),
          DOC(operations_research, routing, IndexManager, IndexToNode))
      .def(
          "node_to_index",
          [](IndexManager* index_manager, int node) {
            return index_manager->NodeToIndex(NodeIndex(node));
          },
          py::arg("node"),
          DOC(operations_research, routing, IndexManager, NodeToIndex))
      .def("get_start_index", &IndexManager::GetStartIndex, py::arg("vehicle"),
           DOC(operations_research, routing, IndexManager, GetStartIndex))
      .def("get_end_index", &IndexManager::GetEndIndex, py::arg("vehicle"),
           DOC(operations_research, routing, IndexManager, GetEndIndex))
      .def("num_unique_depots", &IndexManager::num_unique_depots,
           DOC(operations_research, routing, IndexManager, num_unique_depots))
      .def(
          "get_index_to_node_map",
          [](const IndexManager& manager) {
            const std::vector<NodeIndex> node_indices =
                manager.GetIndexToNodeMap();
            std::vector<int> nodes;
            nodes.reserve(node_indices.size());
            for (const NodeIndex node_index : node_indices) {
              nodes.push_back(node_index.value());
            }
            return nodes;
          },
          DOC(operations_research, routing, IndexManager, GetIndexToNodeMap))
      .def(
          "nodes_to_indices",
          [](const IndexManager& manager, const std::vector<int>& nodes) {
            std::vector<NodeIndex> node_indices;
            node_indices.reserve(nodes.size());
            for (const int node : nodes) {
              node_indices.push_back(NodeIndex(node));
            }
            return manager.NodesToIndices(node_indices);
          },
          py::arg("nodes"),
          DOC(operations_research, routing, IndexManager, NodesToIndices))
      .def(
          "indices_to_nodes",
          [](const IndexManager& manager, const std::vector<int64_t>& indices) {
            std::vector<int> nodes;
            const std::vector<NodeIndex> node_indices =
                manager.IndicesToNodes(absl::MakeConstSpan(indices));
            nodes.reserve(node_indices.size());
            for (const NodeIndex node_index : node_indices) {
              nodes.push_back(node_index.value());
            }
            return nodes;
          },
          py::arg("indices"),
          DOC(operations_research, routing, IndexManager, IndicesToNodes))
      .def_readonly_static("k_unassigned", &IndexManager::kUnassigned);

  pybind11::class_<PathsMetadata>(
      m, "PathsMetadata", DOC(operations_research, routing, PathsMetadata))
      .def(pybind11::init<const IndexManager&>(), py::arg("manager"),
           DOC(operations_research, routing, PathsMetadata, PathsMetadata))
      .def(
          "is_start",
          [](const PathsMetadata& meta, int64_t node) {
            if (node < 0 || node >= static_cast<int64_t>(meta.Paths().size())) {
              throw py::index_error("node index out of range");
            }
            return meta.IsStart(node);
          },
          py::arg("node"),
          DOC(operations_research, routing, PathsMetadata, IsStart))
      .def(
          "is_end",
          [](const PathsMetadata& meta, int64_t node) {
            if (node < 0 || node >= static_cast<int64_t>(meta.Paths().size())) {
              throw py::index_error("node index out of range");
            }
            return meta.IsEnd(node);
          },
          py::arg("node"),
          DOC(operations_research, routing, PathsMetadata, IsEnd))
      .def(
          "get_path",
          [](const PathsMetadata& meta, int64_t start_or_end_node) {
            if (start_or_end_node < 0 ||
                start_or_end_node >=
                    static_cast<int64_t>(meta.Paths().size())) {
              throw py::index_error("node index out of range");
            }
            return meta.GetPath(start_or_end_node);
          },
          py::arg("start_or_end_node"),
          DOC(operations_research, routing, PathsMetadata, GetPath))
      .def("num_paths", &PathsMetadata::NumPaths,
           DOC(operations_research, routing, PathsMetadata, NumPaths))
      .def("paths", &PathsMetadata::Paths,
           DOC(operations_research, routing, PathsMetadata, Paths))
      .def("starts", &PathsMetadata::Starts,
           DOC(operations_research, routing, PathsMetadata, Starts))
      .def(
          "start",
          [](const PathsMetadata& meta, int path) {
            if (path < 0 || path >= meta.NumPaths()) {
              throw py::index_error("path index out of range");
            }
            return meta.Start(path);
          },
          py::arg("path"),
          DOC(operations_research, routing, PathsMetadata, Start))
      .def(
          "end",
          [](const PathsMetadata& meta, int path) {
            if (path < 0 || path >= meta.NumPaths()) {
              throw py::index_error("path index out of range");
            }
            return meta.End(path);
          },
          py::arg("path"),
          DOC(operations_research, routing, PathsMetadata, End))
      .def("ends", &PathsMetadata::Ends,
           DOC(operations_research, routing, PathsMetadata, Ends));

  pybind11::class_<Dimension> dim(m, "Dimension",
                                  DOC(operations_research, routing, Dimension));
  pybind11::enum_<Dimension::BreakIntervalsOrdering>(
      dim, "BreakIntervalsOrdering",
      DOC(operations_research, routing, Dimension, BreakIntervalsOrdering))
      .value("kUnordered", Dimension::BreakIntervalsOrdering::kUnordered,
             DOC(operations_research, routing, Dimension,
                 BreakIntervalsOrdering, kUnordered))
      .value("kOrdered", Dimension::BreakIntervalsOrdering::kOrdered,
             DOC(operations_research, routing, Dimension,
                 BreakIntervalsOrdering, kOrdered))
      .export_values();
  pybind11::class_<Dimension::NodePrecedence> node_precedence(
      dim, "NodePrecedence",
      DOC(operations_research, routing, Dimension, NodePrecedence));
  pybind11::enum_<Dimension::NodePrecedence::PerformedConstraint>(
      node_precedence, "PerformedConstraint",
      DOC(operations_research, routing, Dimension, NodePrecedence,
          PerformedConstraint))
      .value("kFirstAndSecondIndependent",
             Dimension::NodePrecedence::PerformedConstraint::
                 kFirstAndSecondIndependent,
             DOC(operations_research, routing, Dimension, NodePrecedence,
                 PerformedConstraint, kFirstAndSecondIndependent))
      .value(
          "kSecondImpliesFirst",
          Dimension::NodePrecedence::PerformedConstraint::kSecondImpliesFirst,
          DOC(operations_research, routing, Dimension, NodePrecedence,
              PerformedConstraint, kSecondImpliesFirst))
      .value(
          "kFirstImpliesSecond",
          Dimension::NodePrecedence::PerformedConstraint::kFirstImpliesSecond,
          DOC(operations_research, routing, Dimension, NodePrecedence,
              PerformedConstraint, kFirstImpliesSecond))
      .value(
          "kFirstAndSecondEqual",
          Dimension::NodePrecedence::PerformedConstraint::kFirstAndSecondEqual,
          DOC(operations_research, routing, Dimension, NodePrecedence,
              PerformedConstraint, kFirstAndSecondEqual))
      .export_values();
  node_precedence
      .def(pybind11::init([](int64_t first_node, int64_t second_node,
                             int64_t offset,
                             Dimension::NodePrecedence::PerformedConstraint
                                 performed_constraint) {
             return Dimension::NodePrecedence{first_node, second_node, offset,
                                              performed_constraint};
           }),
           py::arg("first_node"), py::arg("second_node"), py::arg("offset"),
           py::arg("performed_constraint") = Dimension::NodePrecedence::
               PerformedConstraint::kFirstAndSecondIndependent)
      .def_readwrite("first_node", &Dimension::NodePrecedence::first_node,
                     DOC(operations_research, routing, Dimension,
                         NodePrecedence, first_node))
      .def_readwrite("second_node", &Dimension::NodePrecedence::second_node,
                     DOC(operations_research, routing, Dimension,
                         NodePrecedence, second_node))
      .def_readwrite(
          "offset", &Dimension::NodePrecedence::offset,
          DOC(operations_research, routing, Dimension, NodePrecedence, offset))
      .def_readwrite("performed_constraint",
                     &Dimension::NodePrecedence::performed_constraint,
                     DOC(operations_research, routing, Dimension,
                         NodePrecedence, performed_constraint));

  dim.def("model", &Dimension::model,
          pybind11::return_value_policy::reference_internal,
          DOC(operations_research, routing, Dimension, model))
      .def("get_transit_value", &Dimension::GetTransitValue,
           py::arg("from_index"), py::arg("to_index"), py::arg("vehicle"),
           DOC(operations_research, routing, Dimension, GetTransitValue))
      .def("cumul_var", &Dimension::CumulVar,
           pybind11::return_value_policy::reference_internal, py::arg("index"),
           DOC(operations_research, routing, Dimension, CumulVar))
      .def("transit_var", &Dimension::TransitVar,
           pybind11::return_value_policy::reference_internal, py::arg("index"),
           DOC(operations_research, routing, Dimension, TransitVar))
      .def(
          "fixed_transit_var",
          [](const Dimension& dimension, int64_t index) {
            if (index < 0 || index >= static_cast<int64_t>(
                                          dimension.fixed_transits().size())) {
              throw py::index_error("index out of range");
            }
            return dimension.FixedTransitVar(index);
          },
          pybind11::return_value_policy::reference_internal, py::arg("index"),
          DOC(operations_research, routing, Dimension, FixedTransitVar))
      .def(
          "variable_transit_var",
          [](const Dimension& dimension, int64_t index) {
            if (dimension.variable_transits().empty()) {
              throw py::value_error("dimension has no variable transits");
            }
            if (index < 0 ||
                index >= static_cast<int64_t>(
                             dimension.variable_transits().size())) {
              throw py::index_error("index out of range");
            }
            return dimension.VariableTransitVar(index);
          },
          pybind11::return_value_policy::reference_internal, py::arg("index"),
          DOC(operations_research, routing, Dimension, VariableTransitVar))
      .def("slack_var", &Dimension::SlackVar,
           pybind11::return_value_policy::reference_internal, py::arg("index"),
           DOC(operations_research, routing, Dimension, SlackVar))
      .def("set_span_upper_bound_for_vehicle",
           &Dimension::SetSpanUpperBoundForVehicle, py::arg("upper_bound"),
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetSpanUpperBoundForVehicle))
      .def("set_span_cost_coefficient_for_vehicle",
           &Dimension::SetSpanCostCoefficientForVehicle, py::arg("coefficient"),
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetSpanCostCoefficientForVehicle))
      .def("set_span_cost_coefficient_for_all_vehicles",
           &Dimension::SetSpanCostCoefficientForAllVehicles,
           py::arg("coefficient"),
           DOC(operations_research, routing, Dimension,
               SetSpanCostCoefficientForAllVehicles))
      .def("set_global_span_cost_coefficient",
           &Dimension::SetGlobalSpanCostCoefficient, py::arg("coefficient"),
           DOC(operations_research, routing, Dimension,
               SetGlobalSpanCostCoefficient))
      .def("set_slack_cost_coefficient_for_vehicle",
           &Dimension::SetSlackCostCoefficientForVehicle,
           py::arg("coefficient"), py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetSlackCostCoefficientForVehicle))
      .def("set_slack_cost_coefficient_for_all_vehicles",
           &Dimension::SetSlackCostCoefficientForAllVehicles,
           py::arg("coefficient"),
           DOC(operations_research, routing, Dimension,
               SetSlackCostCoefficientForAllVehicles))
      .def("set_cumul_var_soft_upper_bound",
           &Dimension::SetCumulVarSoftUpperBound, py::arg("node"),
           py::arg("limit"), py::arg("coefficient"),
           DOC(operations_research, routing, Dimension,
               SetCumulVarSoftUpperBound))
      .def("set_cumul_var_soft_lower_bound",
           &Dimension::SetCumulVarSoftLowerBound, py::arg("node"),
           py::arg("limit"), py::arg("coefficient"),
           DOC(operations_research, routing, Dimension,
               SetCumulVarSoftLowerBound))
      .def("get_transit_value_from_class", &Dimension::GetTransitValueFromClass,
           py::arg("from_index"), py::arg("to_index"), py::arg("vehicle_class"),
           DOC(operations_research, routing, Dimension,
               GetTransitValueFromClass))
      .def("set_cumul_var_range", &Dimension::SetCumulVarRange,
           py::arg("index"), py::arg("min"), py::arg("max"),
           DOC(operations_research, routing, Dimension, SetCumulVarRange))
      .def("get_cumul_var_min", &Dimension::GetCumulVarMin, py::arg("index"),
           DOC(operations_research, routing, Dimension, GetCumulVarMin))
      .def("get_cumul_var_max", &Dimension::GetCumulVarMax, py::arg("index"),
           DOC(operations_research, routing, Dimension, GetCumulVarMax))

      .def("has_cumul_var_soft_upper_bound",
           &Dimension::HasCumulVarSoftUpperBound, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               HasCumulVarSoftUpperBound))
      .def("get_cumul_var_soft_upper_bound",
           &Dimension::GetCumulVarSoftUpperBound, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               GetCumulVarSoftUpperBound))
      .def("get_cumul_var_soft_upper_bound_coefficient",
           &Dimension::GetCumulVarSoftUpperBoundCoefficient, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               GetCumulVarSoftUpperBoundCoefficient))
      .def("has_cumul_var_soft_lower_bound",
           &Dimension::HasCumulVarSoftLowerBound, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               HasCumulVarSoftLowerBound))
      .def("get_cumul_var_soft_lower_bound",
           &Dimension::GetCumulVarSoftLowerBound, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               GetCumulVarSoftLowerBound))
      .def("get_cumul_var_soft_lower_bound_coefficient",
           &Dimension::GetCumulVarSoftLowerBoundCoefficient, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               GetCumulVarSoftLowerBoundCoefficient))
      .def("has_soft_span_upper_bounds", &Dimension::HasSoftSpanUpperBounds,
           DOC(operations_research, routing, Dimension, HasSoftSpanUpperBounds))
      .def("set_soft_span_upper_bound_for_vehicle",
           &Dimension::SetSoftSpanUpperBoundForVehicle, py::arg("bound_cost"),
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetSoftSpanUpperBoundForVehicle))
      .def("get_soft_span_upper_bound_for_vehicle",
           &Dimension::GetSoftSpanUpperBoundForVehicle, py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               GetSoftSpanUpperBoundForVehicle))
      .def("set_quadratic_cost_soft_span_upper_bound_for_vehicle",
           &Dimension::SetQuadraticCostSoftSpanUpperBoundForVehicle,
           py::arg("bound_cost"), py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetQuadraticCostSoftSpanUpperBoundForVehicle))
      .def("has_quadratic_cost_soft_span_upper_bounds",
           &Dimension::HasQuadraticCostSoftSpanUpperBounds,
           DOC(operations_research, routing, Dimension,
               HasQuadraticCostSoftSpanUpperBounds))
      .def("get_quadratic_cost_soft_span_upper_bound_for_vehicle",
           &Dimension::GetQuadraticCostSoftSpanUpperBoundForVehicle,
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               GetQuadraticCostSoftSpanUpperBoundForVehicle))
      .def("set_cumul_var_piecewise_linear_cost",
           &Dimension::SetCumulVarPiecewiseLinearCost, py::arg("index"),
           py::arg("cost"),
           DOC(operations_research, routing, Dimension,
               SetCumulVarPiecewiseLinearCost))
      .def("has_cumul_var_piecewise_linear_cost",
           &Dimension::HasCumulVarPiecewiseLinearCost, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               HasCumulVarPiecewiseLinearCost))
      .def("get_cumul_var_piecewise_linear_cost",
           &Dimension::GetCumulVarPiecewiseLinearCost,
           pybind11::return_value_policy::reference_internal, py::arg("index"),
           DOC(operations_research, routing, Dimension,
               GetCumulVarPiecewiseLinearCost))
      .def("set_break_intervals_ordering_of_vehicle",
           &Dimension::SetBreakIntervalsOrderingOfVehicle, py::arg("vehicle"),
           py::arg("ordering"),
           DOC(operations_research, routing, Dimension,
               SetBreakIntervalsOrderingOfVehicle))
      .def("get_break_intervals_ordering_of_vehicle",
           &Dimension::GetBreakIntervalsOrderingOfVehicle, py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               GetBreakIntervalsOrderingOfVehicle))
      .def("set_break_distance_duration_of_vehicle",
           &Dimension::SetBreakDistanceDurationOfVehicle, py::arg("distance"),
           py::arg("duration"), py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               SetBreakDistanceDurationOfVehicle))
      .def("initialize_breaks", &Dimension::InitializeBreaks,
           DOC(operations_research, routing, Dimension, InitializeBreaks))
      .def("has_break_constraints", &Dimension::HasBreakConstraints,
           DOC(operations_research, routing, Dimension, HasBreakConstraints))
      .def("get_break_intervals_of_vehicle",
           &Dimension::GetBreakIntervalsOfVehicle,
           pybind11::return_value_policy::reference_internal,
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               GetBreakIntervalsOfVehicle))
      .def("get_break_distance_duration_of_vehicle",
           &Dimension::GetBreakDistanceDurationOfVehicle,
           pybind11::return_value_policy::reference_internal,
           py::arg("vehicle"),
           DOC(operations_research, routing, Dimension,
               GetBreakDistanceDurationOfVehicle))
      .def(
          "set_break_intervals_of_vehicle",
          [](Dimension* dimension,
             std::vector<operations_research::IntervalVar*> breaks, int vehicle,
             int pre_travel_evaluator, int post_travel_evaluator) {
            dimension->SetBreakIntervalsOfVehicle(std::move(breaks), vehicle,
                                                  pre_travel_evaluator,
                                                  post_travel_evaluator);
          },
          py::arg("breaks"), py::arg("vehicle"),
          py::arg("pre_travel_evaluator"), py::arg("post_travel_evaluator"),
          DOC(operations_research, routing, Dimension,
              SetBreakIntervalsOfVehicle))
      .def(
          "set_break_intervals_of_vehicle",
          [](Dimension* dimension,
             std::vector<operations_research::IntervalVar*> breaks, int vehicle,
             std::vector<int64_t> node_visit_transits) {
            dimension->SetBreakIntervalsOfVehicle(
                std::move(breaks), vehicle, std::move(node_visit_transits));
          },
          py::arg("breaks"), py::arg("vehicle"), py::arg("node_visit_transits"),
          DOC(operations_research, routing, Dimension,
              SetBreakIntervalsOfVehicle, 2))
      .def(
          "get_pre_travel_evaluator_of_vehicle",
          [](const Dimension& dimension, int vehicle) {
            if (!dimension.HasBreakConstraints()) {
              throw py::value_error("break constraints are not initialized");
            }
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetPreTravelEvaluatorOfVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetPreTravelEvaluatorOfVehicle))
      .def(
          "get_post_travel_evaluator_of_vehicle",
          [](const Dimension& dimension, int vehicle) {
            if (!dimension.HasBreakConstraints()) {
              throw py::value_error("break constraints are not initialized");
            }
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetPostTravelEvaluatorOfVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetPostTravelEvaluatorOfVehicle))
      .def("base_dimension", &Dimension::base_dimension,
           pybind11::return_value_policy::reference_internal,
           DOC(operations_research, routing, Dimension, base_dimension))
      .def(
          "shortest_transition_slack", &Dimension::ShortestTransitionSlack,
          py::arg("node"),
          DOC(operations_research, routing, Dimension, ShortestTransitionSlack))
      .def(
          "index",
          [](const Dimension& dimension) { return dimension.index().value(); },
          DOC(operations_research, routing, Dimension, index))
      .def("name", &Dimension::name,
           DOC(operations_research, routing, Dimension, name))
      .def("set_pickup_to_delivery_limit_function_for_pair",
           &Dimension::SetPickupToDeliveryLimitFunctionForPair,
           py::arg("limit_function"), py::arg("pair_index"),
           DOC(operations_research, routing, Dimension,
               SetPickupToDeliveryLimitFunctionForPair))
      .def("has_pickup_to_delivery_limits",
           &Dimension::HasPickupToDeliveryLimits,
           DOC(operations_research, routing, Dimension,
               HasPickupToDeliveryLimits))
      .def("add_node_precedence",
           py::overload_cast<Dimension::NodePrecedence>(
               &Dimension::AddNodePrecedence),
           py::arg("precedence"),
           DOC(operations_research, routing, Dimension, AddNodePrecedence))
      .def("add_node_precedence",
           py::overload_cast<int64_t, int64_t, int64_t,
                             Dimension::NodePrecedence::PerformedConstraint>(
               &Dimension::AddNodePrecedence),
           py::arg("first_node"), py::arg("second_node"), py::arg("offset"),
           py::arg("performed_constraint") = Dimension::NodePrecedence::
               PerformedConstraint::kFirstAndSecondIndependent,
           DOC(operations_research, routing, Dimension, AddNodePrecedence, 2))
      .def("get_node_precedences", &Dimension::GetNodePrecedences,
           DOC(operations_research, routing, Dimension, GetNodePrecedences))
      .def(
          "get_span_upper_bound_for_vehicle",
          [](const Dimension& dimension, int vehicle) {
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetSpanUpperBoundForVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetSpanUpperBoundForVehicle))
      .def(
          "get_span_cost_coefficient_for_vehicle",
          [](const Dimension& dimension, int vehicle) {
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetSpanCostCoefficientForVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetSpanCostCoefficientForVehicle))
      .def(
          "get_slack_cost_coefficient_for_vehicle",
          [](const Dimension& dimension, int vehicle) {
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetSlackCostCoefficientForVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetSlackCostCoefficientForVehicle))
      .def("global_span_cost_coefficient",
           &Dimension::global_span_cost_coefficient,
           DOC(operations_research, routing, Dimension,
               global_span_cost_coefficient))
      .def("get_global_optimizer_offset", &Dimension::GetGlobalOptimizerOffset,
           DOC(operations_research, routing, Dimension,
               GetGlobalOptimizerOffset))
      .def(
          "get_local_optimizer_offset_for_vehicle",
          [](const Dimension& dimension, int vehicle) {
            CheckVehicleIndex(*dimension.model(), vehicle);
            return dimension.GetLocalOptimizerOffsetForVehicle(vehicle);
          },
          py::arg("vehicle"),
          DOC(operations_research, routing, Dimension,
              GetLocalOptimizerOffsetForVehicle));

  pybind11::class_<SearchStats>(m, "SearchStats",
                                DOC(operations_research, routing, SearchStats))
      .def(pybind11::init<>())
      .def_readonly("num_cp_sat_calls_in_lp_scheduling",
                    &SearchStats::num_cp_sat_calls_in_lp_scheduling)
      .def_readonly("num_cp_sat_cache_hits_in_lp_scheduling",
                    &SearchStats::num_cp_sat_cache_hits_in_lp_scheduling)
      .def_readonly("num_glop_calls_in_lp_scheduling",
                    &SearchStats::num_glop_calls_in_lp_scheduling)
      .def_readonly("num_min_cost_flow_calls",
                    &SearchStats::num_min_cost_flow_calls)
      .def_readonly("num_cp_sat_calls_in_routing",
                    &SearchStats::num_cp_sat_calls_in_routing)
      .def_readonly("num_generalized_cp_sat_calls_in_routing",
                    &SearchStats::num_generalized_cp_sat_calls_in_routing);

  pybind11::class_<Model> rm(m, "Model",
                             DOC(operations_research, routing, Model));
  rm.def_readonly_static("k_no_penalty", &Model::kNoPenalty);
  rm.attr("k_no_disjunction") = Model::kNoDisjunction.value();
  rm.attr("k_no_dimension") = Model::kNoDimension.value();

  pybind11::enum_<Model::TransitEvaluatorSign>(
      rm, "TransitEvaluatorSign",
      DOC(operations_research, routing, Model, TransitEvaluatorSign))
      .value("kTransitEvaluatorSignUnknown",
             Model::TransitEvaluatorSign::kTransitEvaluatorSignUnknown,
             DOC(operations_research, routing, Model, TransitEvaluatorSign,
                 kTransitEvaluatorSignUnknown))
      .value("kTransitEvaluatorSignPositiveOrZero",
             Model::TransitEvaluatorSign::kTransitEvaluatorSignPositiveOrZero,
             DOC(operations_research, routing, Model, TransitEvaluatorSign,
                 kTransitEvaluatorSignPositiveOrZero))
      .value("kTransitEvaluatorSignNegativeOrZero",
             Model::TransitEvaluatorSign::kTransitEvaluatorSignNegativeOrZero,
             DOC(operations_research, routing, Model, TransitEvaluatorSign,
                 kTransitEvaluatorSignNegativeOrZero))
      .export_values();

  pybind11::class_<Model::VehicleTypeContainer> vehicle_type_container(
      rm, "VehicleTypeContainer");
  pybind11::class_<Model::VehicleTypeContainer::VehicleClassEntry>(
      vehicle_type_container, "VehicleClassEntry")
      .def_readonly(
          "vehicle_class",
          &Model::VehicleTypeContainer::VehicleClassEntry::vehicle_class)
      .def_readonly(
          "fixed_cost",
          &Model::VehicleTypeContainer::VehicleClassEntry::fixed_cost);
  vehicle_type_container
      .def("num_types", &Model::VehicleTypeContainer::NumTypes)
      .def(
          "type",
          [](const Model::VehicleTypeContainer& container, int vehicle) {
            if (vehicle < 0 ||
                vehicle >=
                    static_cast<int>(container.type_index_of_vehicle.size())) {
              throw py::index_error("vehicle index out of range");
            }
            return container.Type(vehicle);
          },
          py::arg("vehicle"))
      .def_readonly("type_index_of_vehicle",
                    &Model::VehicleTypeContainer::type_index_of_vehicle)
      .def_readonly(
          "sorted_vehicle_classes_per_type",
          &Model::VehicleTypeContainer::sorted_vehicle_classes_per_type)
      .def_readonly("vehicles_per_vehicle_class",
                    &Model::VehicleTypeContainer::vehicles_per_vehicle_class);

  pybind11::class_<Model::NodeNeighborsParameters>(rm,
                                                   "NodeNeighborsParameters")
      .def(pybind11::init<>())
      .def(pybind11::init(
               [](int num_neighbors, bool add_vehicle_starts_to_neighbors,
                  bool add_vehicle_ends_to_neighbors,
                  bool only_sort_neighbors_for_partial_neighborhoods) {
                 if (num_neighbors < 0) {
                   throw py::value_error("num_neighbors must be non-negative");
                 }
                 return Model::NodeNeighborsParameters{
                     num_neighbors, add_vehicle_starts_to_neighbors,
                     add_vehicle_ends_to_neighbors,
                     only_sort_neighbors_for_partial_neighborhoods};
               }),
           py::arg("num_neighbors"),
           py::arg("add_vehicle_starts_to_neighbors") = true,
           py::arg("add_vehicle_ends_to_neighbors") = false,
           py::arg("only_sort_neighbors_for_partial_neighborhoods") = true)
      .def_readwrite("num_neighbors",
                     &Model::NodeNeighborsParameters::num_neighbors)
      .def_readwrite(
          "add_vehicle_starts_to_neighbors",
          &Model::NodeNeighborsParameters::add_vehicle_starts_to_neighbors)
      .def_readwrite(
          "add_vehicle_ends_to_neighbors",
          &Model::NodeNeighborsParameters::add_vehicle_ends_to_neighbors)
      .def_readwrite("only_sort_neighbors_for_partial_neighborhoods",
                     &Model::NodeNeighborsParameters::
                         only_sort_neighbors_for_partial_neighborhoods);

  pybind11::class_<PyNodeNeighborsByCostClass>(rm, "NodeNeighborsByCostClass")
      .def(pybind11::init([](py::object routing_model) {
             if (!py::isinstance<Model>(routing_model)) {
               throw py::type_error("routing_model must be a Model");
             }
             const Model* model = routing_model.cast<const Model*>();
             auto owned =
                 std::make_unique<Model::NodeNeighborsByCostClass>(model);
             const Model::NodeNeighborsByCostClass* raw = owned.get();
             return PyNodeNeighborsByCostClass{std::move(routing_model), model,
                                               std::move(owned), raw,
                                               /*computed=*/false};
           }),
           py::arg("routing_model"))
      .def(
          "compute_neighbors",
          [](PyNodeNeighborsByCostClass& self,
             const Model::NodeNeighborsParameters& params) {
            if (self.owned == nullptr) {
              throw py::value_error("cannot recompute cached node neighbors");
            }
            CheckModelClosed(*self.model, "compute_neighbors");
            if (params.num_neighbors < 0) {
              throw py::value_error("num_neighbors must be non-negative");
            }
            self.owned->ComputeNeighbors(params);
            self.computed = true;
          },
          py::arg("params"))
      .def(
          "get_incoming_neighbors_of_node_for_cost_class",
          [](const PyNodeNeighborsByCostClass& self, int cost_class,
             int node_index) -> const std::vector<int>& {
            if (!self.computed) {
              throw py::value_error("compute_neighbors must be called first");
            }
            if (cost_class < 0 ||
                cost_class >= self.model->GetCostClassesCount()) {
              throw py::index_error("cost_class index out of range");
            }
            if (node_index < 0 ||
                node_index >= self.model->Size() + self.model->vehicles()) {
              throw py::index_error("node_index out of range");
            }
            return self.get().GetIncomingNeighborsOfNodeForCostClass(
                cost_class, node_index);
          },
          py::arg("cost_class"), py::arg("node_index"))
      .def(
          "get_outgoing_neighbors_of_node_for_cost_class",
          [](const PyNodeNeighborsByCostClass& self, int cost_class,
             int node_index) -> const std::vector<int>& {
            if (!self.computed) {
              throw py::value_error("compute_neighbors must be called first");
            }
            if (cost_class < 0 ||
                cost_class >= self.model->GetCostClassesCount()) {
              throw py::index_error("cost_class index out of range");
            }
            if (node_index < 0 ||
                node_index >= self.model->Size() + self.model->vehicles()) {
              throw py::index_error("node_index out of range");
            }
            return self.get().GetOutgoingNeighborsOfNodeForCostClass(
                cost_class, node_index);
          },
          py::arg("cost_class"), py::arg("node_index"))
      .def(
          "is_neighborhood_arc_for_cost_class",
          [](const PyNodeNeighborsByCostClass& self, int cost_class,
             int64_t from_index, int64_t to_index) {
            if (!self.computed) {
              throw py::value_error("compute_neighbors must be called first");
            }
            if (cost_class < 0 ||
                cost_class >= self.model->GetCostClassesCount()) {
              throw py::index_error("cost_class index out of range");
            }
            const int64_t num_indices =
                self.model->Size() + self.model->vehicles();
            if (from_index < 0 || from_index >= num_indices) {
              throw py::index_error("from_index out of range");
            }
            if (to_index < 0 || to_index >= num_indices) {
              throw py::index_error("to_index out of range");
            }
            if (!self.model->HasVehicleWithCostClassIndex(
                    operations_research::routing::CostClassIndex(cost_class))) {
              return false;
            }
            return self.get().IsNeighborhoodArcForCostClass(
                cost_class, from_index, to_index);
          },
          py::arg("cost_class"), py::arg("from_index"), py::arg("to_index"))
      .def("is_full_neighborhood", [](const PyNodeNeighborsByCostClass& self) {
        return self.get().IsFullNeighborhood();
      });
  rm.def(pybind11::init([](const IndexManager& routing_index_manager) {
           return new Model(routing_index_manager);
         }),
         py::arg("routing_index_manager"),
         DOC(operations_research, routing, Model, Model));
  rm.def(pybind11::init([](const IndexManager& routing_index_manager,
                           const RoutingModelParameters& parameters) {
           return new Model(routing_index_manager, parameters);
         }),
         py::arg("routing_index_manager"), py::arg("parameters"),
         DOC(operations_research, routing, Model, Model));
  rm.def(
      "register_transit_matrix",
      [](Model* routing_model,
         std::vector<std::vector<int64_t>> transit_matrix) {
        return routing_model->RegisterTransitMatrix(std::move(transit_matrix));
      },
      DOC(operations_research, routing, Model, RegisterTransitMatrix));
  rm.def(
      "register_unary_transit_vector",
      [](Model* routing_model, std::vector<int64_t> transit_vector) {
        return routing_model->RegisterUnaryTransitVector(
            std::move(transit_vector));
      },
      DOC(operations_research, routing, Model, RegisterUnaryTransitVector));
  rm.def(
      "register_unary_transit_callback",
      [](Model* routing_model, std::function<int64_t(int64_t)> transit_callback,
         Model::TransitEvaluatorSign sign) {
        return routing_model->RegisterUnaryTransitCallback(
            std::move(transit_callback), sign);
      },
      py::arg("callback"),
      py::arg("sign") = Model::kTransitEvaluatorSignUnknown,
      DOC(operations_research, routing, Model, RegisterUnaryTransitCallback));
  rm.def(
      "register_transit_callback",
      [](Model* routing_model,
         std::function<int64_t(int64_t, int64_t)> transit_callback,
         Model::TransitEvaluatorSign sign) {
        return routing_model->RegisterTransitCallback(
            std::move(transit_callback), sign);
      },
      py::arg("callback"),
      py::arg("sign") = Model::kTransitEvaluatorSignUnknown,
      DOC(operations_research, routing, Model, RegisterTransitCallback));
  rm.def("transit_callback", &Model::TransitCallback, py::arg("callback_index"),
         DOC(operations_research, routing, Model, TransitCallback));
  rm.def("unary_transit_callback_or_null", &Model::UnaryTransitCallbackOrNull,
         py::arg("callback_index"),
         DOC(operations_research, routing, Model, UnaryTransitCallbackOrNull));
  rm.def("set_arc_cost_evaluator_of_all_vehicles",
         &Model::SetArcCostEvaluatorOfAllVehicles,
         py::arg("transit_callback_index"),
         DOC(operations_research, routing, Model,
             SetArcCostEvaluatorOfAllVehicles));
  rm.def(
      "set_arc_cost_evaluator_of_vehicle", &Model::SetArcCostEvaluatorOfVehicle,
      py::arg("evaluator_index"), py::arg("vehicle"),
      DOC(operations_research, routing, Model, SetArcCostEvaluatorOfVehicle));
  rm.def("set_fixed_cost_of_all_vehicles", &Model::SetFixedCostOfAllVehicles,
         py::arg("cost"),
         DOC(operations_research, routing, Model, SetFixedCostOfAllVehicles));
  rm.def("set_fixed_cost_of_vehicle", &Model::SetFixedCostOfVehicle,
         py::arg("cost"), py::arg("vehicle"),
         DOC(operations_research, routing, Model, SetFixedCostOfVehicle));
  rm.def("get_fixed_cost_of_vehicle", &Model::GetFixedCostOfVehicle,
         py::arg("vehicle"),
         DOC(operations_research, routing, Model, GetFixedCostOfVehicle));
  rm.def("set_amortized_cost_factors_of_all_vehicles",
         &Model::SetAmortizedCostFactorsOfAllVehicles,
         py::arg("linear_cost_factor"), py::arg("quadratic_cost_factor"),
         DOC(operations_research, routing, Model,
             SetAmortizedCostFactorsOfAllVehicles));
  rm.def("set_amortized_cost_factors_of_vehicle",
         &Model::SetAmortizedCostFactorsOfVehicle,
         py::arg("linear_cost_factor"), py::arg("quadratic_cost_factor"),
         py::arg("vehicle"),
         DOC(operations_research, routing, Model,
             SetAmortizedCostFactorsOfVehicle));
  rm.def("get_amortized_linear_cost_factors_of_vehicles",
         &Model::GetAmortizedLinearCostFactorOfVehicles,
         DOC(operations_research, routing, Model,
             GetAmortizedLinearCostFactorOfVehicles));
  rm.def("get_amortized_quadratic_cost_factors_of_vehicles",
         &Model::GetAmortizedQuadraticCostFactorOfVehicles,
         DOC(operations_research, routing, Model,
             GetAmortizedQuadraticCostFactorOfVehicles));
  rm.def("add_dimension", &Model::AddDimension, py::arg("evaluator_index"),
         py::arg("slack_max"), py::arg("capacity"),
         py::arg("fix_start_cumul_to_zero"), py::arg("name"),
         py::arg("has_variable_transits") = false,
         DOC(operations_research, routing, Model, AddDimension));
  rm.def("add_dimension_with_vehicle_capacity",
         &Model::AddDimensionWithVehicleCapacity, py::arg("evaluator_index"),
         py::arg("slack_max"), py::arg("vehicle_capacities"),
         py::arg("fix_start_cumul_to_zero"), py::arg("name"),
         py::arg("has_variable_transits") = false,
         DOC(operations_research, routing, Model,
             AddDimensionWithVehicleCapacity));
  rm.def("add_dimension_with_vehicle_transits",
         &Model::AddDimensionWithVehicleTransits, py::arg("evaluator_indices"),
         py::arg("slack_max"), py::arg("capacity"),
         py::arg("fix_start_cumul_to_zero"), py::arg("name"),
         py::arg("has_variable_transits") = false,
         DOC(operations_research, routing, Model,
             AddDimensionWithVehicleTransits));
  rm.def("add_dimension_with_vehicle_transit_and_capacity",
         &Model::AddDimensionWithVehicleTransitAndCapacity,
         py::arg("evaluator_indices"), py::arg("slack_max"),
         py::arg("vehicle_capacities"), py::arg("fix_start_cumul_to_zero"),
         py::arg("name"), py::arg("has_variable_transits") = false,
         DOC(operations_research, routing, Model,
             AddDimensionWithVehicleTransitAndCapacity));
  rm.def("add_constant_dimension", &Model::AddConstantDimension,
         py::arg("value"), py::arg("capacity"),
         py::arg("fix_start_cumul_to_zero"), py::arg("name"),
         DOC(operations_research, routing, Model, AddConstantDimension));
  rm.def(
      "add_constant_dimension_with_slack",
      &Model::AddConstantDimensionWithSlack, py::arg("value"),
      py::arg("capacity"), py::arg("slack_max"),
      py::arg("fix_start_cumul_to_zero"), py::arg("name"),
      py::arg("has_variable_transits") = false,
      DOC(operations_research, routing, Model, AddConstantDimensionWithSlack));
  rm.def("add_vector_dimension", &Model::AddVectorDimension, py::arg("values"),
         py::arg("capacity"), py::arg("fix_start_cumul_to_zero"),
         py::arg("name"),
         DOC(operations_research, routing, Model, AddVectorDimension));
  rm.def("add_matrix_dimension", &Model::AddMatrixDimension, py::arg("values"),
         py::arg("capacity"), py::arg("fix_start_cumul_to_zero"),
         py::arg("name"),
         DOC(operations_research, routing, Model, AddMatrixDimension));
  rm.def("get_all_dimension_names", &Model::GetAllDimensionNames,
         DOC(operations_research, routing, Model, GetAllDimensionNames));
  rm.def("get_dimensions", &Model::GetDimensions,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, GetDimensions));
  rm.def("get_dimensions_with_soft_or_span_costs",
         &Model::GetDimensionsWithSoftOrSpanCosts,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model,
             GetDimensionsWithSoftOrSpanCosts));
  rm.def("get_unary_dimensions", &Model::GetUnaryDimensions,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, GetUnaryDimensions));
  rm.def("get_dimensions_with_global_cumul_optimizers",
         &Model::GetDimensionsWithGlobalCumulOptimizers,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model,
             GetDimensionsWithGlobalCumulOptimizers));
  rm.def("get_dimensions_with_local_cumul_optimizers",
         &Model::GetDimensionsWithLocalCumulOptimizers,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model,
             GetDimensionsWithLocalCumulOptimizers));
  rm.def("has_global_cumul_optimizer", &Model::HasGlobalCumulOptimizer,
         py::arg("dimension"),
         DOC(operations_research, routing, Model, HasGlobalCumulOptimizer));
  rm.def("has_local_cumul_optimizer", &Model::HasLocalCumulOptimizer,
         py::arg("dimension"),
         DOC(operations_research, routing, Model, HasLocalCumulOptimizer));
  rm.def("has_dimension", &Model::HasDimension, py::arg("dimension_name"),
         DOC(operations_research, routing, Model, HasDimension));
  rm.def("get_dimension_or_die", &Model::GetDimensionOrDie,
         pybind11::return_value_policy::reference_internal,
         py::arg("dimension_name"),
         DOC(operations_research, routing, Model, GetDimensionOrDie));
  rm.def("get_mutable_dimension", &Model::GetMutableDimension,
         pybind11::return_value_policy::reference_internal,
         py::arg("dimension_name"),
         DOC(operations_research, routing, Model, GetMutableDimension));
  rm.def(
      "set_primary_constrained_dimension",
      &Model::SetPrimaryConstrainedDimension, py::arg("dimension_name"),
      DOC(operations_research, routing, Model, SetPrimaryConstrainedDimension));
  rm.def(
      "get_primary_constrained_dimension",
      &Model::GetPrimaryConstrainedDimension,
      DOC(operations_research, routing, Model, GetPrimaryConstrainedDimension));
  rm.def("close_model", &Model::CloseModel,
         DOC(operations_research, routing, Model, CloseModel));
  rm.def("close_model_with_parameters", &Model::CloseModelWithParameters,
         py::arg("search_parameters"),
         DOC(operations_research, routing, Model, CloseModelWithParameters));
  rm.def("add_to_assignment", &Model::AddToAssignment, py::arg("var"),
         DOC(operations_research, routing, Model, AddToAssignment));
  rm.def("add_interval_to_assignment", &Model::AddIntervalToAssignment,
         py::arg("interval"),
         DOC(operations_research, routing, Model, AddIntervalToAssignment));
  rm.def("solve", &Model::Solve,
         pybind11::return_value_policy::reference_internal,
         py::arg("assignment") = nullptr,
         DOC(operations_research, routing, Model, Solve));
  rm.def(
      "solve_from_assignment_with_parameters",
      [](py::object self, const Assignment* assignment,
         const RoutingSearchParameters& search_parameters,
         std::optional<py::list> solutions) -> const Assignment* {
        auto* routing_model = self.cast<Model*>();
        if (!solutions.has_value()) {
          return routing_model->SolveFromAssignmentWithParameters(
              assignment, search_parameters, nullptr);
        }
        std::vector<const Assignment*> cpp_solutions;
        const Assignment* best =
            routing_model->SolveFromAssignmentWithParameters(
                assignment, search_parameters, &cpp_solutions);
        for (const Assignment* sol : cpp_solutions) {
          solutions->append(
              py::cast(sol, py::return_value_policy::reference_internal, self));
        }
        return best;
      },
      pybind11::return_value_policy::reference_internal, py::arg("assignment"),
      py::arg("search_parameters"), py::arg("solutions") = std::nullopt,
      DOC(operations_research, routing, Model,
          SolveFromAssignmentWithParameters));
  rm.def(
      "solve_with_parameters",
      [](py::object self, const RoutingSearchParameters& search_parameters,
         std::optional<py::list> solutions) -> const Assignment* {
        auto* routing_model = self.cast<Model*>();
        if (!solutions.has_value()) {
          return routing_model->SolveWithParameters(search_parameters, nullptr);
        }
        std::vector<const Assignment*> cpp_solutions;
        const Assignment* best = routing_model->SolveWithParameters(
            search_parameters, &cpp_solutions);
        for (const Assignment* sol : cpp_solutions) {
          solutions->append(
              py::cast(sol, py::return_value_policy::reference_internal, self));
        }
        return best;
      },
      pybind11::return_value_policy::reference_internal,
      py::arg("search_parameters"), py::arg("solutions") = std::nullopt,
      DOC(operations_research, routing, Model, SolveWithParameters));
  rm.def(
      "fast_solve_from_assignment_with_parameters",
      [](Model* routing_model, const Assignment* assignment,
         const RoutingSearchParameters& search_parameters,
         bool check_solution_in_cp) -> const Assignment* {
        return routing_model->FastSolveFromAssignmentWithParameters(
            assignment, search_parameters, check_solution_in_cp, nullptr);
      },
      pybind11::return_value_policy::reference_internal, py::arg("assignment"),
      py::arg("search_parameters"), py::arg("check_solution_in_cp"),
      DOC(operations_research, routing, Model,
          FastSolveFromAssignmentWithParameters));
  rm.def(
      "solve_from_assignments_with_parameters",
      [](py::object self, const std::vector<const Assignment*>& assignments,
         const RoutingSearchParameters& search_parameters,
         std::optional<py::list> solutions) -> const Assignment* {
        auto* routing_model = self.cast<Model*>();
        if (!solutions.has_value()) {
          return routing_model->SolveFromAssignmentsWithParameters(
              assignments, search_parameters, nullptr);
        }
        std::vector<const Assignment*> cpp_solutions;
        const Assignment* best =
            routing_model->SolveFromAssignmentsWithParameters(
                assignments, search_parameters, &cpp_solutions);
        for (const Assignment* sol : cpp_solutions) {
          solutions->append(
              py::cast(sol, py::return_value_policy::reference_internal, self));
        }
        return best;
      },
      pybind11::return_value_policy::reference_internal, py::arg("assignments"),
      py::arg("search_parameters"), py::arg("solutions") = std::nullopt,
      DOC(operations_research, routing, Model,
          SolveFromAssignmentsWithParameters));
  rm.def(
      "solve_with_iterated_local_search",
      [](Model* model, const RoutingSearchParameters& search_parameters) {
        if (!search_parameters.has_iterated_local_search_parameters()) {
          throw py::value_error(
              "search_parameters must have iterated_local_search_parameters "
              "set");
        }
        const std::vector<std::string> errors =
            FindErrorsInIteratedLocalSearchParameters(
                search_parameters.iterated_local_search_parameters());
        if (!errors.empty()) {
          std::string message = "invalid iterated_local_search_parameters: ";
          for (size_t i = 0; i < errors.size(); ++i) {
            if (i > 0) message += "; ";
            message += errors[i];
          }
          throw py::value_error(message);
        }
        return model->SolveWithIteratedLocalSearch(search_parameters);
      },
      pybind11::return_value_policy::reference_internal,
      py::arg("search_parameters"),
      DOC(operations_research, routing, Model, SolveWithIteratedLocalSearch));
  rm.def(
      "set_assignment_from_other_model_assignment",
      [](Model& model, Assignment& target_assignment, const Model& source_model,
         const Assignment& source_assignment) {
        if (target_assignment.solver() != model.solver()) {
          throw py::value_error(
              "target_assignment does not belong to target model's solver");
        }
        if (source_assignment.solver() != source_model.solver()) {
          throw py::value_error(
              "source_assignment does not belong to source_model's solver");
        }
        if (source_model.Size() != model.Size() ||
            source_model.vehicles() != model.vehicles()) {
          throw py::value_error(
              "source_model must have the same size and number of vehicles as "
              "target model");
        }
        const int size = model.Size();
        for (int i = 0; i < size; ++i) {
          const operations_research::IntVar* next_var = source_model.NextVar(i);
          if (!source_assignment.Contains(next_var) ||
              !source_assignment.Bound(next_var)) {
            throw py::value_error(
                "source_assignment does not bind all next variables");
          }
        }
        if (!model.CostsAreHomogeneousAcrossVehicles()) {
          for (int i = 0; i < size + model.vehicles(); ++i) {
            const operations_research::IntVar* vehicle_var =
                source_model.VehicleVar(i);
            if (!source_assignment.Contains(vehicle_var) ||
                !source_assignment.Bound(vehicle_var)) {
              throw py::value_error(
                  "source_assignment does not bind all vehicle variables");
            }
          }
        }
        model.SetAssignmentFromOtherModelAssignment(
            &target_assignment, &source_model, &source_assignment);
      },
      py::arg("target_assignment"), py::arg("source_model"),
      py::arg("source_assignment"),
      DOC(operations_research, routing, Model,
          SetAssignmentFromOtherModelAssignment));
  rm.def("objective_lower_bound", &Model::objective_lower_bound,
         DOC(operations_research, routing, Model, objective_lower_bound));
  rm.def("enable_deep_serialization", &Model::enable_deep_serialization,
         DOC(operations_research, routing, Model, enable_deep_serialization));
  rm.def("status", &Model::status,
         DOC(operations_research, routing, Model, status));
  rm.def("get_automatic_first_solution_strategy",
         &Model::GetAutomaticFirstSolutionStrategy,
         DOC(operations_research, routing, Model,
             GetAutomaticFirstSolutionStrategy));
  rm.def("nodes", &Model::nodes,
         DOC(operations_research, routing, Model, nodes));
  rm.def("vehicles", &Model::vehicles,
         DOC(operations_research, routing, Model, vehicles));
  rm.def("size", &Model::Size, DOC(operations_research, routing, Model, Size));
  rm.def("start", &Model::Start, py::arg("vehicle"),
         DOC(operations_research, routing, Model, Start));
  rm.def("end", &Model::End, py::arg("vehicle"),
         DOC(operations_research, routing, Model, End));
  rm.def("is_start", &Model::IsStart, py::arg("index"),
         DOC(operations_research, routing, Model, IsStart));
  rm.def("is_end", &Model::IsEnd, py::arg("index"),
         DOC(operations_research, routing, Model, IsEnd));
  rm.def("vehicle_index", &Model::VehicleIndex, py::arg("index"),
         DOC(operations_research, routing, Model, VehicleIndex));
  rm.def("next", &Model::Next, py::arg("assignment"), py::arg("index"),
         DOC(operations_research, routing, Model, Next));
  rm.def("next_var", &Model::NextVar,
         pybind11::return_value_policy::reference_internal, py::arg("index"),
         DOC(operations_research, routing, Model, NextVar));
  rm.def("get_arc_cost_for_vehicle", &Model::GetArcCostForVehicle,
         py::arg("from_index"), py::arg("to_index"), py::arg("vehicle"),
         DOC(operations_research, routing, Model, GetArcCostForVehicle));
  rm.def("costs_are_homogeneous_across_vehicles",
         &Model::CostsAreHomogeneousAcrossVehicles,
         DOC(operations_research, routing, Model,
             CostsAreHomogeneousAcrossVehicles));
  rm.def("get_homogeneous_cost", &Model::GetHomogeneousCost,
         py::arg("from_index"), py::arg("to_index"),
         DOC(operations_research, routing, Model, GetHomogeneousCost));
  rm.def("get_arc_cost_for_first_solution", &Model::GetArcCostForFirstSolution,
         py::arg("from_index"), py::arg("to_index"),
         DOC(operations_research, routing, Model, GetArcCostForFirstSolution));
  rm.def("get_arc_cost_for_class", &Model::GetArcCostForClass,
         py::arg("from_index"), py::arg("to_index"),
         py::arg("cost_class_index"),
         DOC(operations_research, routing, Model, GetArcCostForClass));
  rm.def_property_readonly("solver", &Model::solver,
                           pybind11::return_value_policy::reference_internal,
                           DOC(operations_research, routing, Model, solver));

  pybind11::enum_<Model::PenaltyCostBehavior>(rm, "PenaltyCostBehavior")
      .value("PENALIZE_ONCE", Model::PenaltyCostBehavior::PENALIZE_ONCE)
      .value("PENALIZE_PER_INACTIVE",
             Model::PenaltyCostBehavior::PENALIZE_PER_INACTIVE)
      .export_values();

  pybind11::enum_<Model::PickupAndDeliveryPolicy>(rm, "PickupAndDeliveryPolicy")
      .value("PICKUP_AND_DELIVERY_NO_ORDER",
             Model::PickupAndDeliveryPolicy::PICKUP_AND_DELIVERY_NO_ORDER)
      .value("PICKUP_AND_DELIVERY_LIFO",
             Model::PickupAndDeliveryPolicy::PICKUP_AND_DELIVERY_LIFO)
      .value("PICKUP_AND_DELIVERY_FIFO",
             Model::PickupAndDeliveryPolicy::PICKUP_AND_DELIVERY_FIFO)
      .export_values();

  pybind11::enum_<Model::VisitTypePolicy>(rm, "VisitTypePolicy")
      .value("TYPE_ADDED_TO_VEHICLE",
             Model::VisitTypePolicy::TYPE_ADDED_TO_VEHICLE)
      .value("ADDED_TYPE_REMOVED_FROM_VEHICLE",
             Model::VisitTypePolicy::ADDED_TYPE_REMOVED_FROM_VEHICLE)
      .value("TYPE_ON_VEHICLE_UP_TO_VISIT",
             Model::VisitTypePolicy::TYPE_ON_VEHICLE_UP_TO_VISIT)
      .value("TYPE_SIMULTANEOUSLY_ADDED_AND_REMOVED",
             Model::VisitTypePolicy::TYPE_SIMULTANEOUSLY_ADDED_AND_REMOVED)
      .export_values();

  pybind11::class_<Model::PickupDeliveryPosition>(
      rm, "PickupDeliveryPosition",
      DOC(operations_research, routing, Model, PickupDeliveryPosition))
      .def_readonly("pd_pair_index",
                    &Model::PickupDeliveryPosition::pd_pair_index,
                    DOC(operations_research, routing, Model,
                        PickupDeliveryPosition, pd_pair_index))
      .def_readonly("alternative_index",
                    &Model::PickupDeliveryPosition::alternative_index,
                    DOC(operations_research, routing, Model,
                        PickupDeliveryPosition, alternative_index));

  rm.def(
      "set_allowed_vehicles_for_index",
      [](Model* model, const std::vector<int>& vehicles, int64_t index) {
        model->SetAllowedVehiclesForIndex(vehicles, index);
      },
      py::arg("vehicles"), py::arg("index"),
      DOC(operations_research, routing, Model, SetAllowedVehiclesForIndex));
  rm.def("is_vehicle_allowed_for_index", &Model::IsVehicleAllowedForIndex,
         py::arg("vehicle"), py::arg("index"),
         DOC(operations_research, routing, Model, IsVehicleAllowedForIndex));
  rm.def(
      "add_soft_same_vehicle_constraint", &Model::AddSoftSameVehicleConstraint,
      py::arg("indices"), py::arg("cost"),
      DOC(operations_research, routing, Model, AddSoftSameVehicleConstraint));
  rm.def("get_number_of_soft_same_vehicle_constraints",
         &Model::GetNumberOfSoftSameVehicleConstraints,
         DOC(operations_research, routing, Model,
             GetNumberOfSoftSameVehicleConstraints));
  rm.def(
      "get_soft_same_vehicle_indices",
      [](const Model& model, int index) -> const std::vector<int64_t>& {
        if (index < 0 ||
            index >= model.GetNumberOfSoftSameVehicleConstraints()) {
          throw py::index_error(
              "soft same vehicle constraint index out of range");
        }
        return model.GetSoftSameVehicleIndices(index);
      },
      py::arg("index"),
      DOC(operations_research, routing, Model, GetSoftSameVehicleIndices));
  rm.def(
      "get_soft_same_vehicle_cost",
      [](const Model& model, int index) {
        if (index < 0 ||
            index >= model.GetNumberOfSoftSameVehicleConstraints()) {
          throw py::index_error(
              "soft same vehicle constraint index out of range");
        }
        return model.GetSoftSameVehicleCost(index);
      },
      py::arg("index"),
      DOC(operations_research, routing, Model, GetSoftSameVehicleCost));

  rm.def(
      "add_disjunction",
      [](Model* routing_model, const std::vector<int64_t>& indices,
         int64_t penalty, int64_t max_cardinality,
         Model::PenaltyCostBehavior penalty_cost_behavior) -> int {
        return routing_model
            ->AddDisjunction(indices, penalty, max_cardinality,
                             penalty_cost_behavior)
            .value();
      },
      py::arg("indices"), py::arg("penalty") = Model::kNoPenalty,
      py::arg("max_cardinality") = 1,
      py::arg("penalty_cost_behavior") =
          Model::PenaltyCostBehavior::PENALIZE_ONCE,
      DOC(operations_research, routing, Model, AddDisjunction));
  rm.def(
      "make_disjunction",
      [](Model* routing_model, const std::vector<int64_t>& indices) -> int {
        return routing_model->MakeDisjunction(indices).value();
      },
      py::arg("indices"));
  rm.def(
      "set_disjunction_hard_maximum",
      [](Model* model, int disjunction, int max_cardinality) {
        model->SetDisjunctionHardMaximum(
            operations_research::routing::DisjunctionIndex(disjunction),
            max_cardinality);
      },
      py::arg("disjunction"), py::arg("max_cardinality"));
  rm.def(
      "set_disjunction_hard_minimum",
      [](Model* model, int disjunction, int min_cardinality) {
        model->SetDisjunctionHardMinimum(
            operations_research::routing::DisjunctionIndex(disjunction),
            min_cardinality);
      },
      py::arg("disjunction"), py::arg("min_cardinality"));
  rm.def(
      "set_disjunction_soft_maximum",
      [](Model* model, int disjunction, int soft_max_cardinality,
         int64_t penalty, Model::PenaltyCostBehavior penalty_cost_behavior) {
        model->SetDisjunctionSoftMaximum(
            operations_research::routing::DisjunctionIndex(disjunction),
            soft_max_cardinality, penalty, penalty_cost_behavior);
      },
      py::arg("disjunction"), py::arg("soft_max_cardinality"),
      py::arg("penalty"), py::arg("penalty_cost_behavior"));
  rm.def(
      "set_disjunction_soft_minimum",
      [](Model* model, int disjunction, int soft_min_cardinality,
         int64_t penalty, Model::PenaltyCostBehavior penalty_cost_behavior) {
        model->SetDisjunctionSoftMinimum(
            operations_research::routing::DisjunctionIndex(disjunction),
            soft_min_cardinality, penalty, penalty_cost_behavior);
      },
      py::arg("disjunction"), py::arg("soft_min_cardinality"),
      py::arg("penalty"), py::arg("penalty_cost_behavior"));
  rm.def("add_pickup_and_delivery", &Model::AddPickupAndDelivery,
         py::arg("pickup"), py::arg("delivery"),
         DOC(operations_research, routing, Model, AddPickupAndDelivery));
  rm.def(
      "add_pickup_and_delivery_sets",
      [](Model* model, int pickup_disjunction, int delivery_disjunction) {
        model->AddPickupAndDeliverySets(
            operations_research::routing::DisjunctionIndex(pickup_disjunction),
            operations_research::routing::DisjunctionIndex(
                delivery_disjunction));
      },
      py::arg("pickup_disjunction"), py::arg("delivery_disjunction"),
      DOC(operations_research, routing, Model, AddPickupAndDeliverySets));
  rm.def(
      "get_disjunction_max_cardinality",
      [](const Model* model, int index) {
        return model->GetDisjunctionMaxCardinality(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_min_cardinality",
      [](const Model* model, int index) {
        return model->GetDisjunctionMinCardinality(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_max_cardinality",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMaxCardinality(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_min_cardinality",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMinCardinality(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_max_penalty",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMaxPenalty(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_min_penalty",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMinPenalty(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_penalty",
      [](const Model* model, int index) {
        return model->GetDisjunctionPenalty(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_min_penalty_cost_behavior",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMinPenaltyCostBehavior(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def(
      "get_disjunction_soft_max_penalty_cost_behavior",
      [](const Model* model, int index) {
        return model->GetDisjunctionSoftMaxPenaltyCostBehavior(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"));
  rm.def("get_number_of_disjunctions", &Model::GetNumberOfDisjunctions,
         DOC(operations_research, routing, Model, GetNumberOfDisjunctions));
  rm.def(
      "get_disjunction_indices",
      [](const Model& model, int64_t index) {
        if (index < 0 || index >= model.Size() + model.vehicles()) {
          throw py::index_error("index out of range");
        }
        const absl::Span<const operations_research::routing::DisjunctionIndex>
            disjunctions = model.GetDisjunctionIndices(index);
        std::vector<int> result;
        result.reserve(disjunctions.size());
        for (const auto d : disjunctions) {
          result.push_back(d.value());
        }
        return result;
      },
      py::arg("index"),
      DOC(operations_research, routing, Model, GetDisjunctionIndices));
  rm.def(
      "get_disjunction_node_indices",
      [](const Model& model, int index) {
        if (index < 0 || index >= model.GetNumberOfDisjunctions()) {
          throw py::index_error("disjunction index out of range");
        }
        return model.GetDisjunctionNodeIndices(
            operations_research::routing::DisjunctionIndex(index));
      },
      py::arg("index"),
      DOC(operations_research, routing, Model, GetDisjunctionNodeIndices));
  rm.def("has_hard_disjunctions", &Model::HasHardDisjunctions,
         DOC(operations_research, routing, Model, HasHardDisjunctions));
  rm.def(
      "get_perfect_binary_disjunctions", &Model::GetPerfectBinaryDisjunctions,
      DOC(operations_research, routing, Model, GetPerfectBinaryDisjunctions));
  rm.def("ignore_disjunctions_already_forced_to_zero",
         &Model::IgnoreDisjunctionsAlreadyForcedToZero,
         DOC(operations_research, routing, Model,
             IgnoreDisjunctionsAlreadyForcedToZero));
  rm.def("get_pickup_position", &Model::GetPickupPosition,
         py::arg("node_index"));  // Missing doc.
  rm.def("get_delivery_position", &Model::GetDeliveryPosition,
         py::arg("node_index"));  // Missing doc.
  rm.def("is_pickup", &Model::IsPickup, py::arg("node_index"),
         DOC(operations_research, routing, Model, IsPickup));
  rm.def("is_delivery", &Model::IsDelivery, py::arg("node_index"),
         DOC(operations_research, routing, Model, IsDelivery));
  rm.def("get_first_matching_pickup_delivery_sibling",
         &Model::GetFirstMatchingPickupDeliverySibling, py::arg("node"),
         py::arg("is_match"),
         DOC(operations_research, routing, Model,
             GetFirstMatchingPickupDeliverySibling));
  rm.def("unperformed_penalty", &Model::UnperformedPenalty,
         py::arg("var_index"),
         DOC(operations_research, routing, Model, UnperformedPenalty));
  rm.def("unperformed_penalty_or_value", &Model::UnperformedPenaltyOrValue,
         py::arg("default_value"), py::arg("var_index"),
         DOC(operations_research, routing, Model, UnperformedPenaltyOrValue));
  rm.def("get_depot", &Model::GetDepot,
         DOC(operations_research, routing, Model, GetDepot));
  rm.def("set_maximum_number_of_active_vehicles",
         &Model::SetMaximumNumberOfActiveVehicles,
         py::arg("max_active_vehicles"),
         DOC(operations_research, routing, Model,
             SetMaximumNumberOfActiveVehicles));
  rm.def("get_maximum_number_of_active_vehicles",
         &Model::GetMaximumNumberOfActiveVehicles,
         DOC(operations_research, routing, Model,
             GetMaximumNumberOfActiveVehicles));
  rm.def("set_visit_type", &Model::SetVisitType, py::arg("index"),
         py::arg("type"), py::arg("type_policy"),
         DOC(operations_research, routing, Model, SetVisitType));
  rm.def("get_visit_type", &Model::GetVisitType, py::arg("index"),
         DOC(operations_research, routing, Model, GetVisitType));
  rm.def(
      "get_single_nodes_of_type",
      [](const Model& model, int type) -> const std::vector<int>& {
        CheckModelClosed(model, "get_single_nodes_of_type");
        if (type < 0 || type >= model.GetNumberOfVisitTypes()) {
          throw py::index_error("visit type out of range");
        }
        return model.GetSingleNodesOfType(type);
      },
      py::arg("type"),
      DOC(operations_research, routing, Model, GetSingleNodesOfType));
  rm.def(
      "get_pair_indices_of_type",
      [](const Model& model, int type) -> const std::vector<int>& {
        CheckModelClosed(model, "get_pair_indices_of_type");
        if (type < 0 || type >= model.GetNumberOfVisitTypes()) {
          throw py::index_error("visit type out of range");
        }
        return model.GetPairIndicesOfType(type);
      },
      py::arg("type"),
      DOC(operations_research, routing, Model, GetPairIndicesOfType));
  rm.def("get_visit_type_policy", &Model::GetVisitTypePolicy, py::arg("index"),
         DOC(operations_research, routing, Model, GetVisitTypePolicy));
  rm.def("get_number_of_visit_types", &Model::GetNumberOfVisitTypes,
         DOC(operations_research, routing, Model, GetNumberOfVisitTypes));
  rm.def("add_hard_type_incompatibility", &Model::AddHardTypeIncompatibility,
         py::arg("type1"), py::arg("type2"),
         DOC(operations_research, routing, Model, AddHardTypeIncompatibility));
  rm.def("get_hard_type_incompatibilities_of_type",
         &Model::GetHardTypeIncompatibilitiesOfType, py::arg("type"),
         DOC(operations_research, routing, Model,
             GetHardTypeIncompatibilitiesOfType));
  rm.def(
      "add_temporal_type_incompatibility",
      &Model::AddTemporalTypeIncompatibility, py::arg("type1"),
      py::arg("type2"),
      DOC(operations_research, routing, Model, AddTemporalTypeIncompatibility));
  rm.def("get_temporal_type_incompatibilities_of_type",
         &Model::GetTemporalTypeIncompatibilitiesOfType, py::arg("type"),
         DOC(operations_research, routing, Model,
             GetTemporalTypeIncompatibilitiesOfType));
  rm.def(
      "has_hard_type_incompatibilities", &Model::HasHardTypeIncompatibilities,
      DOC(operations_research, routing, Model, HasHardTypeIncompatibilities));
  rm.def("has_temporal_type_incompatibilities",
         &Model::HasTemporalTypeIncompatibilities,
         DOC(operations_research, routing, Model,
             HasTemporalTypeIncompatibilities));
  rm.def(
      "add_required_type_alternatives_when_adding_type",
      [](Model* model, int dependent_type,
         const absl::flat_hash_set<int>& required_type_alternatives) {
        model->AddRequiredTypeAlternativesWhenAddingType(
            dependent_type, required_type_alternatives);
      },
      py::arg("dependent_type"), py::arg("required_type_alternatives"),
      DOC(operations_research, routing, Model,
          AddRequiredTypeAlternativesWhenAddingType));
  rm.def(
      "add_required_type_alternatives_when_removing_type",
      [](Model* model, int dependent_type,
         const absl::flat_hash_set<int>& required_type_alternatives) {
        model->AddRequiredTypeAlternativesWhenRemovingType(
            dependent_type, required_type_alternatives);
      },
      py::arg("dependent_type"), py::arg("required_type_alternatives"),
      DOC(operations_research, routing, Model,
          AddRequiredTypeAlternativesWhenRemovingType));
  rm.def(
      "add_same_vehicle_required_type_alternatives",
      [](Model* model, int dependent_type,
         const absl::flat_hash_set<int>& required_type_alternatives) {
        model->AddSameVehicleRequiredTypeAlternatives(
            dependent_type, required_type_alternatives);
      },
      py::arg("dependent_type"), py::arg("required_type_alternatives"),
      DOC(operations_research, routing, Model,
          AddSameVehicleRequiredTypeAlternatives));
  rm.def("get_required_type_alternatives_when_adding_type",
         &Model::GetRequiredTypeAlternativesWhenAddingType, py::arg("type"));
  rm.def("get_required_type_alternatives_when_removing_type",
         &Model::GetRequiredTypeAlternativesWhenRemovingType, py::arg("type"));
  rm.def("get_same_vehicle_required_type_alternatives_of_type",
         &Model::GetSameVehicleRequiredTypeAlternativesOfType, py::arg("type"));
  rm.def(
      "has_same_vehicle_type_requirements",
      &Model::HasSameVehicleTypeRequirements,
      DOC(operations_research, routing, Model, HasSameVehicleTypeRequirements));
  rm.def("has_temporal_type_requirements", &Model::HasTemporalTypeRequirements,
         DOC(operations_research, routing, Model, HasTemporalTypeRequirements));
  rm.def("has_type_regulations", &Model::HasTypeRegulations,
         DOC(operations_research, routing, Model, HasTypeRegulations));
  rm.def("set_pickup_and_delivery_policy_of_vehicle",
         &Model::SetPickupAndDeliveryPolicyOfVehicle, py::arg("policy"),
         py::arg("vehicle"),
         DOC(operations_research, routing, Model,
             SetPickupAndDeliveryPolicyOfVehicle));
  rm.def("set_pickup_and_delivery_policy_of_all_vehicles",
         &Model::SetPickupAndDeliveryPolicyOfAllVehicles, py::arg("policy"),
         DOC(operations_research, routing, Model,
             SetPickupAndDeliveryPolicyOfAllVehicles));
  rm.def("get_pickup_and_delivery_policy_of_vehicle",
         &Model::GetPickupAndDeliveryPolicyOfVehicle, py::arg("vehicle"),
         DOC(operations_research, routing, Model,
             GetPickupAndDeliveryPolicyOfVehicle));
  rm.def("get_num_of_singleton_nodes", &Model::GetNumOfSingletonNodes,
         DOC(operations_research, routing, Model, GetNumOfSingletonNodes));
  rm.def(
      "set_path_energy_cost_of_vehicle",
      [](Model* model, const std::string& force, const std::string& distance,
         int64_t cost_per_unit, int vehicle) {
        CheckVehicleIndex(*model, vehicle);
        if (cost_per_unit < 0) {
          throw py::value_error("cost_per_unit must be non-negative");
        }
        model->SetPathEnergyCostOfVehicle(force, distance, cost_per_unit,
                                          vehicle);
      },
      py::arg("force"), py::arg("distance"), py::arg("cost_per_unit"),
      py::arg("vehicle"),
      DOC(operations_research, routing, Model, SetPathEnergyCostOfVehicle));
  rm.def(
      "set_path_energy_costs_of_vehicle",
      [](Model* model, const std::string& force, const std::string& distance,
         int64_t threshold, int64_t cost_per_unit_below_threshold,
         int64_t cost_per_unit_above_threshold, int vehicle) {
        CheckVehicleIndex(*model, vehicle);
        if (threshold < 0 || cost_per_unit_below_threshold < 0 ||
            cost_per_unit_above_threshold < 0) {
          throw py::value_error("energy cost parameters must be non-negative");
        }
        model->SetPathEnergyCostsOfVehicle(
            force, distance, threshold, cost_per_unit_below_threshold,
            cost_per_unit_above_threshold, vehicle);
      },
      py::arg("force"), py::arg("distance"), py::arg("threshold"),
      py::arg("cost_per_unit_below_threshold"),
      py::arg("cost_per_unit_above_threshold"), py::arg("vehicle"),
      DOC(operations_research, routing, Model, SetPathEnergyCostsOfVehicle));

  rm.def("pre_assignment", &Model::PreAssignment,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, PreAssignment));
  rm.def("mutable_pre_assignment", &Model::MutablePreAssignment,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, MutablePreAssignment));
  rm.def("read_assignment", &Model::ReadAssignment, py::arg("file_name"),
         pybind11::return_value_policy::take_ownership, py::keep_alive<0, 1>(),
         DOC(operations_research, routing, Model, ReadAssignment));
  rm.def("write_assignment", &Model::WriteAssignment, py::arg("file_name"),
         DOC(operations_research, routing, Model, WriteAssignment));
  rm.def("restore_assignment", &Model::RestoreAssignment, py::arg("solution"),
         pybind11::return_value_policy::take_ownership, py::keep_alive<0, 1>(),
         DOC(operations_research, routing, Model, RestoreAssignment));
  rm.def("read_assignment_from_routes", &Model::ReadAssignmentFromRoutes,
         py::arg("routes"), py::arg("ignore_inactive_indices"),
         pybind11::return_value_policy::reference, py::keep_alive<0, 1>(),
         DOC(operations_research, routing, Model, ReadAssignmentFromRoutes));
  rm.def("routes_to_assignment", &Model::RoutesToAssignment, py::arg("routes"),
         py::arg("ignore_inactive_indices"), py::arg("close_routes"),
         py::arg("assignment"),
         DOC(operations_research, routing, Model, RoutesToAssignment));
  rm.def(
      "assignment_to_routes",
      [](const Model& model, const Assignment& assignment) {
        std::vector<std::vector<int64_t>> routes;
        model.AssignmentToRoutes(assignment, &routes);
        return routes;
      },
      py::arg("assignment"),
      DOC(operations_research, routing, Model, AssignmentToRoutes));
  rm.def(
      "get_routes_from_assignment",
      [](const Model& model, const Assignment& assignment) {
        CheckModelClosed(model, "get_routes_from_assignment");
        const int num_vehicles = model.vehicles();
        const int model_size = model.Size();
        const int num_indices = model_size + num_vehicles;
        std::vector<std::vector<int64_t>> routes(num_vehicles);
        for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
          std::vector<int64_t>& route = routes[vehicle];
          int64_t index = model.Start(vehicle);
          route.push_back(index);
          int num_visited_indices = 0;
          while (!model.IsEnd(index)) {
            if (index < 0 || index >= model_size) {
              throw py::value_error(
                  "assignment contains out-of-range node index");
            }
            const operations_research::IntVar* const next_var =
                model.NextVar(index);
            if (!assignment.Contains(next_var) || !assignment.Bound(next_var)) {
              throw py::value_error(
                  "assignment does not bind all route next variables");
            }
            index = assignment.Value(next_var);
            if (index < 0 || index >= num_indices) {
              throw py::value_error(
                  "assignment contains out-of-range next node index");
            }
            route.push_back(index);
            if (++num_visited_indices > model_size) {
              throw py::value_error("assignment contains a cycle");
            }
          }
        }
        return routes;
      },
      py::arg("assignment"),
      DOC(operations_research, routing, Model, GetRoutesFromAssignment));
  rm.def("compact_assignment", &Model::CompactAssignment, py::arg("assignment"),
         pybind11::return_value_policy::take_ownership, py::keep_alive<0, 1>(),
         DOC(operations_research, routing, Model, CompactAssignment));
  rm.def("compact_and_check_assignment", &Model::CompactAndCheckAssignment,
         py::arg("assignment"), pybind11::return_value_policy::take_ownership,
         py::keep_alive<0, 1>(),
         DOC(operations_research, routing, Model, CompactAndCheckAssignment));
  rm.def(
      "pack_cumuls_of_optimizer_dimensions_from_assignment",
      [](Model* model, const Assignment* original_assignment,
         absl::Duration duration_limit) {
        CheckModelClosed(*model,
                         "pack_cumuls_of_optimizer_dimensions_from_assignment");
        if (original_assignment != nullptr &&
            original_assignment->solver() != model->solver()) {
          throw py::value_error(
              "original_assignment does not belong to this model's solver");
        }
        return model->PackCumulsOfOptimizerDimensionsFromAssignment(
            original_assignment, duration_limit, nullptr);
      },
      pybind11::return_value_policy::reference_internal, py::keep_alive<0, 2>(),
      py::arg("original_assignment"), py::arg("duration_limit"),
      DOC(operations_research, routing, Model,
          PackCumulsOfOptimizerDimensionsFromAssignment));
  rm.def("compute_lower_bound", &Model::ComputeLowerBound,
         DOC(operations_research, routing, Model, ComputeLowerBound));
  rm.def("is_vehicle_used", &Model::IsVehicleUsed, py::arg("assignment"),
         py::arg("vehicle"),
         DOC(operations_research, routing, Model, IsVehicleUsed));

  // Resource Group
  pybind11::class_<Model::ResourceGroup> resource_group(
      rm, "ResourceGroup",
      DOC(operations_research, routing, Model, ResourceGroup));
  pybind11::class_<Model::ResourceGroup::Attributes>(
      resource_group, "Attributes",
      DOC(operations_research, routing, Model, ResourceGroup, Attributes))
      .def(pybind11::init<>(), DOC(operations_research, routing, Model,
                                   ResourceGroup, Attributes, Attributes))
      .def(pybind11::init<operations_research::Domain,
                          operations_research::Domain, int64_t, int64_t>(),
           py::arg("start_domain"), py::arg("end_domain"),
           py::arg("span_upper_bound") = std::numeric_limits<int64_t>::max(),
           py::arg("fixed_cost") = 0,
           DOC(operations_research, routing, Model, ResourceGroup, Attributes,
               Attributes, 2))
      .def("start_domain", &Model::ResourceGroup::Attributes::start_domain,
           DOC(operations_research, routing, Model, ResourceGroup, Attributes,
               start_domain))
      .def("end_domain", &Model::ResourceGroup::Attributes::end_domain,
           DOC(operations_research, routing, Model, ResourceGroup, Attributes,
               end_domain))
      .def("span_upper_bound",
           &Model::ResourceGroup::Attributes::span_upper_bound,
           DOC(operations_research, routing, Model, ResourceGroup, Attributes,
               span_upper_bound))
      .def("fixed_cost", &Model::ResourceGroup::Attributes::fixed_cost,
           DOC(operations_research, routing, Model, ResourceGroup, Attributes,
               fixed_cost));

  resource_group.def(
      "add_resource", &Model::ResourceGroup::AddResource, py::arg("attributes"),
      py::arg("dimension"),
      DOC(operations_research, routing, Model, ResourceGroup, AddResource));
  resource_group.def("notify_vehicle_requires_a_resource",
                     &Model::ResourceGroup::NotifyVehicleRequiresAResource,
                     py::arg("vehicle"),
                     DOC(operations_research, routing, Model, ResourceGroup,
                         NotifyVehicleRequiresAResource));
  resource_group.def("get_vehicles_requiring_a_resource",
                     &Model::ResourceGroup::GetVehiclesRequiringAResource,
                     DOC(operations_research, routing, Model, ResourceGroup,
                         GetVehiclesRequiringAResource));
  resource_group.def("vehicle_requires_a_resource",
                     &Model::ResourceGroup::VehicleRequiresAResource,
                     py::arg("vehicle"),
                     DOC(operations_research, routing, Model, ResourceGroup,
                         VehicleRequiresAResource));
  resource_group.def("set_allowed_resources_for_vehicle",
                     &Model::ResourceGroup::SetAllowedResourcesForVehicle,
                     py::arg("vehicle"), py::arg("allowed_resource_indices"),
                     DOC(operations_research, routing, Model, ResourceGroup,
                         SetAllowedResourcesForVehicle));
  resource_group.def("clear_allowed_resources_for_vehicle",
                     &Model::ResourceGroup::ClearAllowedResourcesForVehicle,
                     py::arg("vehicle"),
                     DOC(operations_research, routing, Model, ResourceGroup,
                         ClearAllowedResourcesForVehicle));
  resource_group.def("is_resource_allowed_for_vehicle",
                     &Model::ResourceGroup::IsResourceAllowedForVehicle,
                     py::arg("resource"), py::arg("vehicle"),
                     DOC(operations_research, routing, Model, ResourceGroup,
                         IsResourceAllowedForVehicle));
  resource_group.def(
      "size", &Model::ResourceGroup::Size,
      DOC(operations_research, routing, Model, ResourceGroup, Size));
  resource_group.def(
      "index", &Model::ResourceGroup::Index,
      DOC(operations_research, routing, Model, ResourceGroup, Index));

  rm.def("add_resource_group", &Model::AddResourceGroup,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, AddResourceGroup));
  rm.def(
      "get_resource_groups",
      [](const Model& model) {
        std::vector<Model::ResourceGroup*> groups;
        groups.reserve(model.GetResourceGroups().size());
        for (const auto& group : model.GetResourceGroups()) {
          groups.push_back(group.get());
        }
        return groups;
      },
      pybind11::return_value_policy::reference_internal,
      DOC(operations_research, routing, Model, GetResourceGroups));
  rm.def("get_resource_group", &Model::GetResourceGroup,
         pybind11::return_value_policy::reference_internal, py::arg("rg_index"),
         DOC(operations_research, routing, Model, GetResourceGroup));
  rm.def("get_dimension_resource_group_indices",
         &Model::GetDimensionResourceGroupIndices, py::arg("dimension"),
         DOC(operations_research, routing, Model,
             GetDimensionResourceGroupIndices));
  rm.def(
      "get_dimension_resource_group_index",
      &Model::GetDimensionResourceGroupIndex, py::arg("dimension"),
      DOC(operations_research, routing, Model, GetDimensionResourceGroupIndex));

  rm.def(
      "add_route_constraint",
      [](Model* model,
         std::function<std::optional<int64_t>(absl::Span<const int64_t>)>
             route_evaluator,
         bool costs_are_homogeneous_across_vehicles) {
        model->AddRouteConstraint(std::move(route_evaluator),
                                  costs_are_homogeneous_across_vehicles);
      },
      py::arg("route_evaluator"),
      py::arg("costs_are_homogeneous_across_vehicles") = false);

  rm.def("get_route_cost", &Model::GetRouteCost,
         py::arg("route"));  // missing doc. NOLINT

  rm.def(
      "set_vehicle_used_when_empty",
      [](Model* model, bool is_used, int vehicle) {
        if (vehicle < 0 || vehicle >= model->vehicles()) {
          throw py::index_error("vehicle index out of range");
        }
        model->SetVehicleUsedWhenEmpty(is_used, vehicle);
      },
      py::arg("is_used"), py::arg("vehicle"),
      DOC(operations_research, routing, Model, SetVehicleUsedWhenEmpty));
  rm.def(
      "is_vehicle_used_when_empty",
      [](const Model& model, int vehicle) {
        if (vehicle < 0 || vehicle >= model.vehicles()) {
          throw py::index_error("vehicle index out of range");
        }
        return model.IsVehicleUsedWhenEmpty(vehicle);
      },
      py::arg("vehicle"),
      DOC(operations_research, routing, Model, IsVehicleUsedWhenEmpty));

  rm.def("set_first_solution_evaluator", &Model::SetFirstSolutionEvaluator,
         py::arg("evaluator"),
         DOC(operations_research, routing, Model, SetFirstSolutionEvaluator));
  rm.def("set_first_solution_hint", &Model::SetFirstSolutionHint,
         py::arg("hint"));
  rm.def("get_first_solution_hint", &Model::GetFirstSolutionHint,
         pybind11::return_value_policy::reference_internal);

  rm.def("add_search_monitor", &Model::AddSearchMonitor, py::arg("monitor"),
         DOC(operations_research, routing, Model, AddSearchMonitor));
  rm.def("add_at_solution_callback", &Model::AddAtSolutionCallback,
         py::arg("callback"), py::arg("track_unchecked_neighbors") = false,
         DOC(operations_research, routing, Model, AddAtSolutionCallback));
  rm.def("add_enter_search_callback", &Model::AddEnterSearchCallback,
         py::arg("callback"));
  rm.def("add_restore_dimension_values_reset_callback",
         &Model::AddRestoreDimensionValuesResetCallback, py::arg("callback"),
         DOC(operations_research, routing, Model,
             AddRestoreDimensionValuesResetCallback));

  rm.def("add_variable_minimized_by_finalizer",
         &Model::AddVariableMinimizedByFinalizer, py::arg("var"),
         DOC(operations_research, routing, Model,
             AddVariableMinimizedByFinalizer));
  rm.def("add_variable_maximized_by_finalizer",
         &Model::AddVariableMaximizedByFinalizer, py::arg("var"),
         DOC(operations_research, routing, Model,
             AddVariableMaximizedByFinalizer));
  rm.def("add_weighted_variable_minimized_by_finalizer",
         &Model::AddWeightedVariableMinimizedByFinalizer, py::arg("var"),
         py::arg("cost"),
         DOC(operations_research, routing, Model,
             AddWeightedVariableMinimizedByFinalizer));
  rm.def("add_weighted_variable_maximized_by_finalizer",
         &Model::AddWeightedVariableMaximizedByFinalizer, py::arg("var"),
         py::arg("cost"),
         DOC(operations_research, routing, Model,
             AddWeightedVariableMaximizedByFinalizer));
  rm.def(
      "add_variable_target_to_finalizer", &Model::AddVariableTargetToFinalizer,
      py::arg("var"), py::arg("target"),
      DOC(operations_research, routing, Model, AddVariableTargetToFinalizer));
  rm.def("add_weighted_variable_target_to_finalizer",
         &Model::AddWeightedVariableTargetToFinalizer, py::arg("var"),
         py::arg("target"), py::arg("cost"),
         DOC(operations_research, routing, Model,
             AddWeightedVariableTargetToFinalizer));

  rm.def("vehicle_var", &Model::VehicleVar,
         pybind11::return_value_policy::reference_internal, py::arg("index"),
         DOC(operations_research, routing, Model, VehicleVar));
  rm.def("active_var", &Model::ActiveVar,
         pybind11::return_value_policy::reference_internal, py::arg("index"),
         DOC(operations_research, routing, Model, ActiveVar));
  rm.def("cost_var", &Model::CostVar,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, CostVar));
  rm.def("active_vehicle_var", &Model::ActiveVehicleVar,
         pybind11::return_value_policy::reference_internal, py::arg("vehicle"),
         DOC(operations_research, routing, Model, ActiveVehicleVar));
  rm.def("vehicle_route_considered_var", &Model::VehicleRouteConsideredVar,
         pybind11::return_value_policy::reference_internal, py::arg("vehicle"),
         DOC(operations_research, routing, Model, VehicleRouteConsideredVar));
  rm.def("resource_var", &Model::ResourceVar,
         pybind11::return_value_policy::reference_internal, py::arg("vehicle"),
         py::arg("resource_group"),
         DOC(operations_research, routing, Model, ResourceVar));

  rm.def("add_local_search_operator", &Model::AddLocalSearchOperator,
         py::arg("ls_operator"),
         DOC(operations_research, routing, Model, AddLocalSearchOperator),
         py::keep_alive<1, 2>());
  rm.def("add_local_search_filter", &Model::AddLocalSearchFilter,
         py::arg("filter"),
         DOC(operations_research, routing, Model, AddLocalSearchFilter),
         py::keep_alive<1, 2>());
  rm.def(
      "apply_locks",
      [](Model* model, const std::vector<int64_t>& locks) {
        return model->ApplyLocks(locks);
      },
      pybind11::return_value_policy::reference_internal, py::arg("locks"),
      DOC(operations_research, routing, Model, ApplyLocks));
  rm.def("apply_locks_to_all_vehicles", &Model::ApplyLocksToAllVehicles,
         py::arg("locks"), py::arg("close_routes"),
         DOC(operations_research, routing, Model, ApplyLocksToAllVehicles));
  rm.def("get_sub_solver_statistics", &Model::GetSubSolverStatistics);
  rm.def("search_stats", &Model::search_stats,
         pybind11::return_value_policy::reference_internal);
  rm.def(
      "get_cost_class_index_of_vehicle",
      [](const Model& model, int64_t vehicle) {
        return model.GetCostClassIndexOfVehicle(vehicle).value();
      },
      py::arg("vehicle"),
      DOC(operations_research, routing, Model, GetCostClassIndexOfVehicle));
  rm.def(
      "has_vehicle_with_cost_class_index",
      [](const Model& model, int cost_class_index) {
        CheckModelClosed(model, "has_vehicle_with_cost_class_index");
        if (cost_class_index < 0) {
          return false;
        }
        return model.HasVehicleWithCostClassIndex(
            operations_research::routing::CostClassIndex(cost_class_index));
      },
      py::arg("cost_class_index"),
      DOC(operations_research, routing, Model, HasVehicleWithCostClassIndex));
  rm.def(
      "get_vehicle_class_index_of_vehicle",
      [](const Model& model, int64_t vehicle) {
        return model.GetVehicleClassIndexOfVehicle(vehicle).value();
      },
      py::arg("vehicle"),
      DOC(operations_research, routing, Model, GetVehicleClassIndexOfVehicle));
  rm.def(
      "get_vehicle_of_class",
      [](const Model& model, int vehicle_class) {
        return model.GetVehicleOfClass(
            operations_research::routing::VehicleClassIndex(vehicle_class));
      },
      py::arg("vehicle_class"),
      DOC(operations_research, routing, Model, GetVehicleOfClass));
  rm.def("get_vehicle_classes_count", &Model::GetVehicleClassesCount,
         DOC(operations_research, routing, Model, GetVehicleClassesCount));
  rm.def("get_cost_classes_count", &Model::GetCostClassesCount,
         DOC(operations_research, routing, Model, GetCostClassesCount));
  rm.def("get_non_zero_cost_classes_count", &Model::GetNonZeroCostClassesCount,
         DOC(operations_research, routing, Model, GetNonZeroCostClassesCount));
  rm.def(
      "get_same_vehicle_indices_of_index",
      [](const Model& model, int node) {
        CheckModelClosed(model, "get_same_vehicle_indices_of_index");
        if (node < 0 || node >= model.Size()) {
          throw py::index_error("node index out of range");
        }
        return model.GetSameVehicleIndicesOfIndex(node);
      },
      py::arg("node"),
      DOC(operations_research, routing, Model, GetSameVehicleIndicesOfIndex));
  rm.def(
      "add_same_activity_group",
      [](Model* model, const std::vector<int>& nodes) {
        model->AddSameActivityGroup(nodes);
      },
      py::arg("nodes"),
      DOC(operations_research, routing, Model, AddSameActivityGroup));
  rm.def(
      "get_same_activity_indices_of_index",
      [](const Model& model, int node) {
        CheckModelClosed(model, "get_same_activity_indices_of_index");
        if (node < 0 || node >= model.Size()) {
          throw py::index_error("node index out of range");
        }
        return model.GetSameActivityIndicesOfIndex(node);
      },
      py::arg("node"),
      DOC(operations_research, routing, Model, GetSameActivityIndicesOfIndex));
  rm.def(
      "get_same_activity_group_of_index",
      [](const Model& model, int node) {
        CheckModelClosed(model, "get_same_activity_group_of_index");
        if (node < 0 || node >= model.Size()) {
          throw py::index_error("node index out of range");
        }
        return model.GetSameActivityGroupOfIndex(node);
      },
      py::arg("node"),
      DOC(operations_research, routing, Model, GetSameActivityGroupOfIndex));
  rm.def(
      "get_same_activity_groups",
      [](const Model& model) -> const std::vector<int>& {
        CheckModelClosed(model, "get_same_activity_groups");
        return model.GetSameActivityGroups();
      },
      DOC(operations_research, routing, Model, GetSameActivityGroups));
  rm.def(
      "get_same_activity_groups_count",
      [](const Model& model) {
        CheckModelClosed(model, "get_same_activity_groups_count");
        return model.GetSameActivityGroupsCount();
      },
      DOC(operations_research, routing, Model, GetSameActivityGroupsCount));
  rm.def(
      "get_same_activity_indices_of_group",
      [](const Model& model, int group) {
        CheckModelClosed(model, "get_same_activity_indices_of_group");
        if (group < 0 || group >= model.GetSameActivityGroupsCount()) {
          throw py::index_error("group index out of range");
        }
        return model.GetSameActivityIndicesOfGroup(group);
      },
      py::arg("group"),
      DOC(operations_research, routing, Model, GetSameActivityIndicesOfGroup));
  rm.def(
      "get_vehicle_type_container",
      [](const Model& model) -> const Model::VehicleTypeContainer& {
        CheckModelClosed(model, "get_vehicle_type_container");
        return model.GetVehicleTypeContainer();
      },
      pybind11::return_value_policy::reference_internal);
  rm.def(
      "get_or_create_node_neighbors_by_cost_class",
      [](py::object self, const Model::NodeNeighborsParameters& params) {
        auto* model = self.cast<Model*>();
        CheckModelClosed(*model, "get_or_create_node_neighbors_by_cost_class");
        if (params.num_neighbors < 0) {
          throw py::value_error("num_neighbors must be non-negative");
        }
        const Model::NodeNeighborsByCostClass* neighbors =
            model->GetOrCreateNodeNeighborsByCostClass(params);
        return PyNodeNeighborsByCostClass{std::move(self), model,
                                          /*owned=*/nullptr, neighbors,
                                          /*computed=*/true};
      },
      py::arg("params"));
  rm.def(
      "get_or_create_node_neighbors_by_cost_class",
      [](py::object self, double neighbors_ratio, int min_neighbors,
         int max_neighbors, bool add_vehicle_starts_to_neighbors,
         bool add_vehicle_ends_to_neighbors,
         bool only_sort_neighbors_for_partial_neighborhoods) {
        auto* model = self.cast<Model*>();
        CheckModelClosed(*model, "get_or_create_node_neighbors_by_cost_class");
        if (!std::isfinite(neighbors_ratio) || neighbors_ratio < 0.0) {
          throw py::value_error(
              "neighbors_ratio must be finite and non-negative");
        }
        if (min_neighbors < 0 || max_neighbors < 0) {
          throw py::value_error(
              "min_neighbors and max_neighbors must be non-negative");
        }
        if (min_neighbors > max_neighbors) {
          throw py::value_error("min_neighbors must be <= max_neighbors");
        }
        double neighbors_ratio_used = 0.0;
        const Model::NodeNeighborsByCostClass* neighbors =
            model->GetOrCreateNodeNeighborsByCostClass(
                neighbors_ratio, min_neighbors, max_neighbors,
                neighbors_ratio_used, add_vehicle_starts_to_neighbors,
                add_vehicle_ends_to_neighbors,
                only_sort_neighbors_for_partial_neighborhoods);
        return py::make_tuple(
            PyNodeNeighborsByCostClass{std::move(self), model,
                                       /*owned=*/nullptr, neighbors,
                                       /*computed=*/true},
            neighbors_ratio_used);
      },
      py::arg("neighbors_ratio"), py::arg("min_neighbors"),
      py::arg("max_neighbors"),
      py::arg("add_vehicle_starts_to_neighbors") = true,
      py::arg("add_vehicle_ends_to_neighbors") = false,
      py::arg("only_sort_neighbors_for_partial_neighborhoods") = true);
  rm.def("arc_is_more_constrained_than_arc",
         &Model::ArcIsMoreConstrainedThanArc, py::arg("from_index"),
         py::arg("to1"), py::arg("to2"),
         DOC(operations_research, routing, Model, ArcIsMoreConstrainedThanArc));
  rm.def("debug_output_assignment", &Model::DebugOutputAssignment,
         py::arg("solution_assignment"), py::arg("dimension_to_print") = "",
         DOC(operations_research, routing, Model, DebugOutputAssignment));
  rm.def("check_if_assignment_is_feasible", &Model::CheckIfAssignmentIsFeasible,
         py::arg("assignment"), py::arg("call_at_solution_monitors"),
         DOC(operations_research, routing, Model, CheckIfAssignmentIsFeasible));
  rm.def(
      "check_limit",
      [](Model& model, absl::Duration offset) {
        CheckModelClosed(model, "check_limit");
        return model.CheckLimit(offset);
      },
      py::arg("offset") = absl::ZeroDuration(),
      DOC(operations_research, routing, Model, CheckLimit));
  rm.def(
      "remaining_time",
      [](const Model& model) {
        CheckModelClosed(model, "remaining_time");
        return model.RemainingTime();
      },
      DOC(operations_research, routing, Model, RemainingTime));
  rm.def("update_time_limit", &Model::UpdateTimeLimit, py::arg("time_limit"),
         DOC(operations_research, routing, Model, UpdateTimeLimit));
  rm.def("time_buffer", &Model::TimeBuffer,
         DOC(operations_research, routing, Model, TimeBuffer));
  rm.def("cancel_search", &Model::CancelSearch,
         DOC(operations_research, routing, Model, CancelSearch));
  rm.def("get_number_of_decisions_in_first_solution",
         &Model::GetNumberOfDecisionsInFirstSolution,
         py::arg("search_parameters"),
         DOC(operations_research, routing, Model,
             GetNumberOfDecisionsInFirstSolution));
  rm.def("get_number_of_rejects_in_first_solution",
         &Model::GetNumberOfRejectsInFirstSolution,
         py::arg("search_parameters"),
         DOC(operations_research, routing, Model,
             GetNumberOfRejectsInFirstSolution));
  rm.def("is_matching_model", &Model::IsMatchingModel,
         DOC(operations_research, routing, Model, IsMatchingModel));
  rm.def("are_routes_interdependent", &Model::AreRoutesInterdependent,
         py::arg("parameters"),
         DOC(operations_research, routing, Model, AreRoutesInterdependent));
  rm.def(
      "make_guided_slack_finalizer",
      [](Model& model, const Dimension& dimension,
         std::function<int64_t(int64_t)> initializer) {
        if (dimension.model() != &model) {
          throw py::value_error("dimension does not belong to this model");
        }
        if (model.vehicles() == 0) {
          throw py::value_error("model must have at least one vehicle");
        }
        if (!initializer) {
          throw py::type_error("initializer must be callable");
        }
        return model.MakeGuidedSlackFinalizer(&dimension,
                                              std::move(initializer));
      },
      pybind11::return_value_policy::reference_internal, py::arg("dimension"),
      py::arg("initializer"),
      DOC(operations_research, routing, Model, MakeGuidedSlackFinalizer));
  rm.def(
      "make_self_dependent_dimension_finalizer",
      [](Model& model, const Dimension& dimension) {
        if (dimension.model() != &model) {
          throw py::value_error("dimension does not belong to this model");
        }
        if (dimension.base_dimension() != &dimension) {
          throw py::value_error("dimension must be self-dependent");
        }
        if (model.vehicles() == 0) {
          throw py::value_error("model must have at least one vehicle");
        }
        return model.MakeSelfDependentDimensionFinalizer(&dimension);
      },
      pybind11::return_value_policy::reference_internal, py::arg("dimension"),
      DOC(operations_research, routing, Model,
          MakeSelfDependentDimensionFinalizer));
  rm.def("get_paths_metadata", &Model::GetPathsMetadata,
         pybind11::return_value_policy::reference_internal,
         DOC(operations_research, routing, Model, GetPathsMetadata));
  rm.def(
      "get_vehicles_of_same_class",
      [](const Model& model,
         int64_t start_end_index) -> const std::deque<int>& {
        CheckModelClosed(model, "get_vehicles_of_same_class");
        if (start_end_index < 0 ||
            start_end_index >= model.Size() + model.vehicles()) {
          throw py::index_error("start_end_index out of range");
        }
        if (!model.IsStart(start_end_index) && !model.IsEnd(start_end_index)) {
          throw py::value_error(
              "start_end_index must be a vehicle start or end index");
        }
        return model.GetVehiclesOfSameClass(start_end_index);
      },
      py::arg("start_end_index"),
      DOC(operations_research, routing, Model, GetVehiclesOfSameClass));
  rm.def(
      "get_same_vehicle_class_arcs",
      [](const Model& model, int64_t from_index, int64_t to_index) {
        CheckModelClosed(model, "get_same_vehicle_class_arcs");
        const int64_t num_indices = model.Size() + model.vehicles();
        if (from_index < 0 || from_index >= num_indices) {
          throw py::index_error("from_index out of range");
        }
        if (to_index < 0 || to_index >= num_indices) {
          throw py::index_error("to_index out of range");
        }
        return model.GetSameVehicleClassArcs(from_index, to_index);
      },
      py::arg("from_index"), py::arg("to_index"),
      DOC(operations_research, routing, Model, GetSameVehicleClassArcs));

  pybind11::class_<ModelVisitor, operations_research::BaseObject> model_visitor(
      m, "ModelVisitor", DOC(operations_research, routing, ModelVisitor));
  model_visitor.def(pybind11::init<>());
  model_visitor.attr("k_light_element") =
      std::string(ModelVisitor::kLightElement);
  model_visitor.attr("k_light_element2") =
      std::string(ModelVisitor::kLightElement2);
  model_visitor.attr("k_remove_values") =
      std::string(ModelVisitor::kRemoveValues);

  pybind11::class_<TypeRegulationsChecker>(
      m, "TypeRegulationsChecker",
      DOC(operations_research, routing, TypeRegulationsChecker));

  pybind11::class_<TypeIncompatibilityChecker, TypeRegulationsChecker>(
      m, "TypeIncompatibilityChecker",
      DOC(operations_research, routing, TypeIncompatibilityChecker))
      .def(pybind11::init<const Model&, bool>(), py::arg("model"),
           py::arg("check_hard_incompatibilities"), py::keep_alive<1, 2>(),
           DOC(operations_research, routing, TypeIncompatibilityChecker,
               TypeIncompatibilityChecker));

  pybind11::class_<TypeRequirementChecker, TypeRegulationsChecker>(
      m, "TypeRequirementChecker",
      DOC(operations_research, routing, TypeRequirementChecker))
      .def(pybind11::init<const Model&>(), py::arg("model"),
           py::keep_alive<1, 2>());

  pybind11::class_<TypeRegulationsConstraint, operations_research::Constraint>(
      m, "TypeRegulationsConstraint",
      DOC(operations_research, routing, TypeRegulationsConstraint))
      .def(pybind11::init<const Model&>(), py::arg("model"),
           py::keep_alive<1, 2>(),
           DOC(operations_research, routing, TypeRegulationsConstraint,
               TypeRegulationsConstraint))
      .def("post", &TypeRegulationsConstraint::Post,
           DOC(operations_research, routing, TypeRegulationsConstraint, Post))
      .def("initial_propagate", &TypeRegulationsConstraint::InitialPropagate,
           DOC(operations_research, routing, TypeRegulationsConstraint,
               InitialPropagate));

  m.def(
      "solve_model_with_sat",
      [](Model& model, SearchStats* search_stats,
         const RoutingSearchParameters& search_parameters,
         const Assignment* initial_solution, Assignment& solution) {
        CheckModelClosed(model, "solve_model_with_sat");
        if (solution.solver() != model.solver()) {
          throw py::value_error("solution does not belong to model's solver");
        }
        if (initial_solution != nullptr &&
            initial_solution->solver() != model.solver()) {
          throw py::value_error(
              "initial_solution does not belong to model's solver");
        }
        return SolveModelWithSat(&model, search_stats, search_parameters,
                                 initial_solution, &solution);
      },
      py::arg("model"), py::arg("search_stats"), py::arg("search_parameters"),
      py::arg("initial_solution"), py::arg("solution"),
      DOC(operations_research, routing, SolveModelWithSat));
}  // NOLINT(readability/fn_size)
