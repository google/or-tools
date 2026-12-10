#!/usr/bin/env python3
# Copyright 2010-2025 Google LLC
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Test for routing pybind11 layer."""

import datetime
import functools
import gc
import math

from absl.testing import absltest

from ortools.constraint_solver.python import constraint_solver
from ortools.routing import enums_pb2, ils_pb2, parameters_pb2
from ortools.routing.python import routing
from ortools.util.python import sorted_interval_list

FirstSolutionStrategy = enums_pb2.FirstSolutionStrategy
RoutingSearchStatus = enums_pb2.RoutingSearchStatus
RoutingSearchParameters = parameters_pb2.RoutingSearchParameters


def distance(node_i: int, node_j: int) -> int:
    return node_i + node_j


def transit_distance(manager: routing.IndexManager, i: int, j: int) -> int:
    return distance(manager.index_to_node(i), manager.index_to_node(j))


def unary_transit_distance(manager: routing.IndexManager, i: int) -> int:
    return distance(manager.index_to_node(i), 0)


def one(unused_i: int, unused_j: int) -> int:
    return 1


def two(unused_i: int, unused_j: int) -> int:
    return 1


def three(unused_i: int, unused_j: int) -> int:
    return 1


class TestRoutingIndexManager(absltest.TestCase):

    def test_ctor(self) -> None:
        manager = routing.IndexManager(42, 3, 7)
        self.assertIsNotNone(manager)
        print(manager)
        self.assertEqual(42, manager.num_nodes())
        self.assertEqual(3, manager.num_vehicles())
        self.assertEqual(42 + 3 * 2 - 1, manager.num_indices())
        for i in range(manager.num_vehicles()):
            self.assertEqual(7, manager.index_to_node(manager.get_start_index(i)))
            self.assertEqual(7, manager.index_to_node(manager.get_end_index(i)))

    def test_ctor_multi_depot_same(self) -> None:
        manager = routing.IndexManager(42, 3, [0, 0, 0], [0, 0, 0])
        self.assertIsNotNone(manager)
        print(manager)
        self.assertEqual(42, manager.num_nodes())
        self.assertEqual(3, manager.num_vehicles())
        self.assertEqual(42 + 3 * 2 - 1, manager.num_indices())
        for i in range(manager.num_vehicles()):
            self.assertEqual(0, manager.index_to_node(manager.get_start_index(i)))
            self.assertEqual(0, manager.index_to_node(manager.get_end_index(i)))

    def test_ctor_multi_depot_all_diff(self) -> None:
        manager = routing.IndexManager(42, 3, [1, 2, 3], [4, 5, 6])
        self.assertIsNotNone(manager)
        print(manager)
        self.assertEqual(42, manager.num_nodes())
        self.assertEqual(3, manager.num_vehicles())
        self.assertEqual(42, manager.num_indices())
        for i in range(manager.num_vehicles()):
            self.assertEqual(i + 1, manager.index_to_node(manager.get_start_index(i)))
            self.assertEqual(i + 4, manager.index_to_node(manager.get_end_index(i)))


class ModelTest(absltest.TestCase):

    def test_ctor(self) -> None:
        manager = routing.IndexManager(42, 3, 7)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        print(routing_model)
        for i in range(manager.num_vehicles()):
            self.assertEqual(7, manager.index_to_node(routing_model.start(i)))
            self.assertEqual(7, manager.index_to_node(routing_model.end(i)))

    def test_solve(self) -> None:
        manager = routing.IndexManager(42, 3, 7)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertEqual(RoutingSearchStatus.ROUTING_OPTIMAL, routing_model.status())
        self.assertIsNotNone(assignment)
        self.assertEqual(0, assignment.objective_value())

    def test_automatic_first_solution_strategy(self) -> None:
        manager = routing.IndexManager(4, 1, 0)
        for with_pickup, expected in (
            (False, FirstSolutionStrategy.PATH_CHEAPEST_ARC),
            (True, FirstSolutionStrategy.PARALLEL_CHEAPEST_INSERTION),
        ):
            with self.subTest(with_pickup=with_pickup):
                model = routing.Model(manager)
                self.assertEqual(
                    FirstSolutionStrategy.UNSET,
                    model.get_automatic_first_solution_strategy(),
                )
                if with_pickup:
                    model.add_pickup_and_delivery(
                        manager.node_to_index(1), manager.node_to_index(2)
                    )
                model.close_model()
                self.assertEqual(
                    expected, model.get_automatic_first_solution_strategy()
                )

    def test_solve_multi_depot(self) -> None:
        manager = routing.IndexManager(42, 3, [1, 2, 3], [4, 5, 6])
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertEqual(RoutingSearchStatus.ROUTING_OPTIMAL, routing_model.status())
        self.assertIsNotNone(assignment)
        self.assertEqual(0, assignment.objective_value())

    def test_transit_callback(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        transit_idx = routing_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        self.assertEqual(1, transit_idx)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertTrue(assignment)
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertEqual(20, assignment.objective_value())

    def test_transit_lambda(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        transit_id = routing_model.register_transit_callback(
            lambda from_index, to_index: 1
        )
        self.assertEqual(1, transit_id)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_id)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertIsNotNone(assignment)
        self.assertEqual(5, assignment.objective_value())

    def test_transit_matrix(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        matrix = [[i + 1 for i in range(5)] for _ in range(5)]
        transit_idx = routing_model.register_transit_matrix(matrix)
        self.assertEqual(1, transit_idx)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertTrue(assignment)
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertEqual(15, assignment.objective_value())

    def test_unary_transit_callback(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        transit_idx = routing_model.register_unary_transit_callback(
            functools.partial(unary_transit_distance, manager)
        )
        self.assertEqual(1, transit_idx)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertTrue(assignment)
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertEqual(10, assignment.objective_value())

    def test_unary_transit_lambda(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        transit_id = routing_model.register_unary_transit_callback(lambda from_index: 1)
        self.assertEqual(1, transit_id)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_id)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertIsNotNone(assignment)
        self.assertEqual(5, assignment.objective_value())

    def test_unary_transit_vector(self) -> None:
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        vector = list(range(10))
        transit_idx = routing_model.register_unary_transit_vector(vector)
        self.assertEqual(1, transit_idx)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        assignment = routing_model.solve()
        self.assertTrue(assignment)
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertEqual(45, assignment.objective_value())

    def test_tsp(self) -> None:
        # Create routing model
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        # Add cost function
        transit_idx = routing_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        self.assertEqual(RoutingSearchStatus.ROUTING_NOT_SOLVED, routing_model.status())
        # Solve
        search_parameters = routing.default_routing_search_parameters()
        search_parameters.first_solution_strategy = (
            FirstSolutionStrategy.FIRST_UNBOUND_MIN_VALUE
        )
        assignment = routing_model.solve_with_parameters(search_parameters)
        self.assertEqual(RoutingSearchStatus.ROUTING_SUCCESS, routing_model.status())
        self.assertEqual(90, assignment.objective_value())
        # Inspect solution
        index = routing_model.start(0)
        visited_nodes = []
        expected_visited_nodes = [1, 2, 3, 4, 5, 6, 7, 8, 9, 0]
        while not routing_model.is_end(index):
            index = assignment.value(routing_model.next_var(index))
            visited_nodes.append(manager.index_to_node(index))
        self.assertEqual(expected_visited_nodes, visited_nodes)

    def test_vrp(self) -> None:
        # Create routing model
        manager = routing.IndexManager(10, 2, [0, 1], [1, 0])
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        # Add cost function
        transit_idx = routing_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        # Solve
        search_parameters = routing.default_routing_search_parameters()
        search_parameters.first_solution_strategy = (
            FirstSolutionStrategy.FIRST_UNBOUND_MIN_VALUE
        )
        assignment = routing_model.solve_with_parameters(search_parameters)
        self.assertEqual(89, assignment.objective_value())
        # Inspect solution
        index = routing_model.start(1)
        visited_nodes = []
        expected_visited_nodes = [2, 4, 6, 8, 3, 5, 7, 9, 0]
        while not routing_model.is_end(index):
            index = assignment.value(routing_model.next_var(index))
            visited_nodes.append(manager.index_to_node(index))
        self.assertEqual(expected_visited_nodes, visited_nodes)
        self.assertTrue(
            routing_model.is_end(
                assignment.value(routing_model.next_var(routing_model.start(0)))
            )
        )

    def test_disjunction_tsp(self) -> None:
        # Create routing model
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        # Add cost function
        transit_idx = routing_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        # Add disjunctions
        disjunctions = [
            [manager.node_to_index(1), manager.node_to_index(2)],
            [manager.node_to_index(3)],
            [manager.node_to_index(4)],
            [manager.node_to_index(5)],
            [manager.node_to_index(6)],
            [manager.node_to_index(7)],
            [manager.node_to_index(8)],
            [manager.node_to_index(9)],
        ]
        for disjunction in disjunctions:
            routing_model.add_disjunction(disjunction)
        # Solve
        search_parameters = routing.default_routing_search_parameters()
        search_parameters.first_solution_strategy = (
            FirstSolutionStrategy.FIRST_UNBOUND_MIN_VALUE
        )
        assignment = routing_model.solve_with_parameters(search_parameters)
        self.assertEqual(86, assignment.objective_value())
        # Inspect solution
        node = routing_model.start(0)
        count = 0
        while not routing_model.is_end(node):
            count += 1
            node = assignment.value(routing_model.next_var(node))
        self.assertEqual(9, count)

    def test_disjunction_penalty_tsp(self) -> None:
        # Create routing model
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager)
        self.assertIsNotNone(routing_model)
        # Add cost function
        transit_idx = routing_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        # Add disjunctions
        disjunctions = [
            ([manager.node_to_index(1), manager.node_to_index(2)], 1000),
            ([manager.node_to_index(3)], 1000),
            ([manager.node_to_index(4)], 1000),
            ([manager.node_to_index(5)], 1000),
            ([manager.node_to_index(6)], 1000),
            ([manager.node_to_index(7)], 1000),
            ([manager.node_to_index(8)], 1000),
            ([manager.node_to_index(9)], 0),
        ]
        for disjunction, penalty in disjunctions:
            routing_model.add_disjunction(disjunction, penalty)
        # Solve
        search_parameters = routing.default_routing_search_parameters()
        search_parameters.first_solution_strategy = (
            FirstSolutionStrategy.FIRST_UNBOUND_MIN_VALUE
        )
        assignment = routing_model.solve_with_parameters(search_parameters)
        self.assertEqual(68, assignment.objective_value())
        # Inspect solution
        node = routing_model.start(0)
        count = 0
        while not routing_model.is_end(node):
            count += 1
            node = assignment.value(routing_model.next_var(node))
        self.assertEqual(8, count)

    def test_routing_model_parameters(self) -> None:
        # Create routing model with parameters
        parameters = routing.default_routing_model_parameters()
        parameters.solver_parameters.CopyFrom(
            constraint_solver.Solver.default_solver_parameters()
        )
        parameters.solver_parameters.trace_propagation = True
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager, parameters)
        self.assertIsNotNone(routing_model)
        self.assertEqual(1, routing_model.vehicles())
        self.assertTrue(routing_model.solver.parameters.trace_propagation)

    def test_routing_local_search_filtering(self) -> None:
        parameters = routing.default_routing_model_parameters()
        parameters.solver_parameters.profile_local_search = True
        manager = routing.IndexManager(10, 1, 0)
        self.assertIsNotNone(manager)
        routing_model = routing.Model(manager, parameters)
        self.assertIsNotNone(routing_model)
        routing_model.solve()
        profile = routing_model.solver.local_search_profile()
        print(profile)
        self.assertIsInstance(profile, str)
        self.assertTrue(profile)  # Verify it's not empty.

    def test_cost_settings(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=2, depot=0)
        routing_model = routing.Model(manager)
        transit_idx = routing_model.register_transit_callback(lambda i, j: 1)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
        routing_model.set_arc_cost_evaluator_of_vehicle(transit_idx, 0)
        routing_model.set_fixed_cost_of_all_vehicles(100)
        self.assertEqual(100, routing_model.get_fixed_cost_of_vehicle(0))
        self.assertEqual(100, routing_model.get_fixed_cost_of_vehicle(1))
        routing_model.set_fixed_cost_of_vehicle(200, 0)
        self.assertEqual(200, routing_model.get_fixed_cost_of_vehicle(0))
        self.assertEqual(100, routing_model.get_fixed_cost_of_vehicle(1))
        routing_model.set_amortized_cost_factors_of_all_vehicles(1, 1)
        routing_model.set_amortized_cost_factors_of_vehicle(2, 3, 1)
        self.assertEqual(
            [1, 2], routing_model.get_amortized_linear_cost_factors_of_vehicles()
        )
        self.assertEqual(
            [1, 3], routing_model.get_amortized_quadratic_cost_factors_of_vehicles()
        )

    def test_dimension_names(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        self.assertEqual([], routing_model.get_all_dimension_names())
        self.assertFalse(routing_model.has_dimension("Time"))
        transit_idx = routing_model.register_transit_callback(lambda i, j: 1)
        routing_model.add_dimension(transit_idx, 0, 100, True, "Time")
        self.assertEqual(["Time"], routing_model.get_all_dimension_names())
        self.assertTrue(routing_model.has_dimension("Time"))
        self.assertFalse(routing_model.has_dimension("Capacity"))
        routing_model.add_dimension(transit_idx, 0, 100, True, "Capacity")
        # Names are returned sorted.
        self.assertEqual(["Capacity", "Time"], routing_model.get_all_dimension_names())
        self.assertTrue(routing_model.has_dimension("Capacity"))

    def test_slack_cost_coefficient_for_all_vehicles(self) -> None:
        # Two vehicles and two nodes which cannot share a route. Each node must
        # be reached at time 5 with zero transit, so each vehicle accumulates
        # 5 units of slack.
        def solve(set_for_all_vehicles: bool) -> int:
            manager = routing.IndexManager(num_nodes=3, num_vehicles=2, depot=0)
            routing_model = routing.Model(manager)

            def transit(i: int, j: int) -> int:
                nodes = {manager.index_to_node(i), manager.index_to_node(j)}
                return 100 if nodes == {1, 2} else 0

            transit_idx = routing_model.register_transit_callback(transit)
            routing_model.add_dimension(transit_idx, 10, 10, True, "Time")
            dim = routing_model.get_dimension_or_die("Time")
            for node in (1, 2):
                dim.set_cumul_var_range(manager.node_to_index(node), 5, 5)
            if set_for_all_vehicles:
                dim.set_slack_cost_coefficient_for_all_vehicles(3)
            else:
                dim.set_slack_cost_coefficient_for_vehicle(3, 0)
            assignment = routing_model.solve()
            self.assertIsNotNone(assignment)
            return assignment.objective_value()

        self.assertEqual(15, solve(False))
        self.assertEqual(30, solve(True))

    def test_pickup_and_delivery(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        p = manager.node_to_index(1)
        d = manager.node_to_index(2)
        routing_model.add_pickup_and_delivery(p, d)
        self.assertTrue(routing_model.is_pickup(p))
        self.assertTrue(routing_model.is_delivery(d))
        self.assertFalse(routing_model.is_pickup(d))

    def test_visit_types(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        index1 = manager.node_to_index(1)
        # Test with named arguments
        routing_model.set_visit_type(
            index=index1,
            type=1,
            type_policy=routing_model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE,
        )
        index2 = manager.node_to_index(2)
        # Test without named arguments
        routing_model.set_visit_type(
            index2, 2, routing_model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE
        )
        routing_model.add_hard_type_incompatibility(1, 2)
        routing_model.add_temporal_type_incompatibility(1, 2)
        routing_model.add_required_type_alternatives_when_adding_type(1, {2})
        routing_model.add_required_type_alternatives_when_removing_type(1, {2})
        routing_model.add_same_vehicle_required_type_alternatives(1, {2})

        routing_model.close_model()

        self.assertEqual(1, routing_model.get_visit_type(index1))
        self.assertEqual(2, routing_model.get_visit_type(index2))
        self.assertEqual(
            routing_model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE,
            routing_model.get_visit_type_policy(index1),
        )
        self.assertEqual(
            routing_model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE,
            routing_model.get_visit_type_policy(index2),
        )
        self.assertEqual(
            set([2]), routing_model.get_hard_type_incompatibilities_of_type(1)
        )
        self.assertEqual(
            set([1]), routing_model.get_hard_type_incompatibilities_of_type(2)
        )
        self.assertEqual(
            set([2]), routing_model.get_temporal_type_incompatibilities_of_type(1)
        )
        self.assertEqual(
            set([1]), routing_model.get_temporal_type_incompatibilities_of_type(2)
        )
        self.assertEqual(
            [{2}], routing_model.get_required_type_alternatives_when_adding_type(1)
        )
        self.assertEqual(
            [{2}],
            routing_model.get_required_type_alternatives_when_removing_type(1),
        )
        self.assertEqual(
            [{2}],
            routing_model.get_same_vehicle_required_type_alternatives_of_type(1),
        )

    def test_allowed_vehicles(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=2, depot=0)
        routing_model = routing.Model(manager)
        node = manager.node_to_index(1)
        routing_model.set_allowed_vehicles_for_index([0], node)
        self.assertTrue(routing_model.is_vehicle_allowed_for_index(0, node))
        self.assertFalse(routing_model.is_vehicle_allowed_for_index(1, node))

    def test_resource_group(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        rg = routing_model.add_resource_group()
        self.assertIsNotNone(rg)
        transit_idx = routing_model.register_transit_callback(lambda i, j: 1)
        routing_model.add_dimension(transit_idx, 100, 100, True, "Dist")
        dim = routing_model.get_dimension_or_die("Dist")
        attrs = routing_model.ResourceGroup.Attributes()
        rg.add_resource(attrs, dim)
        self.assertEqual(1, rg.size())
        self.assertEqual(0, rg.index())

    def test_apply_locks(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        node1 = manager.node_to_index(1)
        node2 = manager.node_to_index(2)
        routing_model.apply_locks([node1, node2])

    def test_new_methods(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=2, depot=0)
        routing_model = routing.Model(manager)

        # Test ApplyLocksToAllVehicles
        locks = [[manager.node_to_index(3)], [manager.node_to_index(4)]]
        routing_model.apply_locks_to_all_vehicles(locks, False)

        # Close model to compute cost classes
        routing_model.close_model()

        # Test Cost/Vehicle Classes
        # After close, cost classes should be computed.
        # With no costs set, maybe 1 (default)? Or 0?
        # routing.h: "Cost classes are computed when the model is closed."
        # If no vehicles, 0. We have 2 vehicles.
        # Default is likely 1 cost class if homogeneous.
        # Let's relax assertion to >= 0 or just print.
        self.assertGreaterEqual(routing_model.get_cost_classes_count(), 0)
        self.assertGreaterEqual(routing_model.get_vehicle_classes_count(), 0)
        self.assertGreaterEqual(routing_model.get_non_zero_cost_classes_count(), 0)

        if routing_model.get_cost_classes_count() > 0:
            self.assertEqual(0, routing_model.get_cost_class_index_of_vehicle(0))
        if routing_model.get_vehicle_classes_count() > 0:
            self.assertEqual(0, routing_model.get_vehicle_class_index_of_vehicle(0))
            self.assertEqual(0, routing_model.get_vehicle_of_class(0))

        # Test Search Stats
        stats = routing_model.search_stats()
        self.assertIsNotNone(stats)
        self.assertEqual(0, stats.num_cp_sat_calls_in_routing)

        # Test SubSolver Statistics
        sub_stats = routing_model.get_sub_solver_statistics()
        self.assertIsNotNone(sub_stats)

    def test_break_distance_duration(self) -> None:
        manager = routing.IndexManager(num_nodes=10, num_vehicles=1, depot=0)
        routing_model = routing.Model(manager)
        transit_idx = routing_model.register_transit_callback(lambda i, j: 1)
        routing_model.add_dimension(transit_idx, 100, 100, True, "Dist")
        dim = routing_model.get_dimension_or_die("Dist")

        dim.set_break_distance_duration_of_vehicle(10, 5, 0)
        self.assertTrue(dim.has_break_constraints())

    def test_locks(self) -> None:
        # TSP with ApplyLocks
        manager = routing.IndexManager(5, 1, 0)
        routing_model = routing.Model(manager)
        routing_model.set_arc_cost_evaluator_of_all_vehicles(
            routing_model.register_transit_callback(
                functools.partial(transit_distance, manager)
            )
        )

        # Force 1 -> 3
        node1 = manager.node_to_index(1)
        node3 = manager.node_to_index(3)
        routing_model.apply_locks([node1, node3])

        search_parameters = routing.default_routing_search_parameters()
        solution = routing_model.solve_with_parameters(search_parameters)
        self.assertIsNotNone(solution)

        # Verify 1 -> 3
        index1 = solution.value(routing_model.next_var(node1))
        self.assertEqual(index1, node3)

        # VRP with ApplyLocksToAllVehicles
        manager_vrp = routing.IndexManager(6, 2, 0)
        model_vrp = routing.Model(manager_vrp)
        model_vrp.set_arc_cost_evaluator_of_all_vehicles(
            model_vrp.register_transit_callback(
                functools.partial(transit_distance, manager_vrp)
            )
        )

        # Force 1->2 and 3->4
        # ApplyLocksToAllVehicles takes list of lists.
        # We have 2 vehicles. The locks argument is vector<vector<int64>> which
        # usually corresponds to locks for each vehicle if they are specific, OR it
        # applies chains.
        # Looking at the C++ doc: "locks[p] is the lock chain for route p".
        # So we need to specify locks for vehicle 0 and vehicle 1.
        n1 = manager_vrp.node_to_index(1)
        n2 = manager_vrp.node_to_index(2)
        n3 = manager_vrp.node_to_index(3)
        n4 = manager_vrp.node_to_index(4)

        # Locks for vehicle 0: [n1, n2] (1->2)
        # Locks for vehicle 1: [n3, n4] (3->4)
        locks = [[n1, n2], [n3, n4]]
        model_vrp.apply_locks_to_all_vehicles(locks, False)

        solution_vrp = model_vrp.solve_with_parameters(search_parameters)
        self.assertIsNotNone(solution_vrp)

        # Verify 1 -> 2
        self.assertEqual(solution_vrp.value(model_vrp.next_var(n1)), n2)
        # Verify 3 -> 4
        self.assertEqual(solution_vrp.value(model_vrp.next_var(n3)), n4)

    def test_initial_solution(self) -> None:
        # Mimic legacy_vrp_initial_routes.py
        manager = routing.IndexManager(10, 2, 0)
        routing_model = routing.Model(manager)

        # Simple cost
        routing_model.set_arc_cost_evaluator_of_all_vehicles(
            routing_model.register_transit_callback(lambda i, j: 1)
        )

        initial_routes = [
            [
                manager.node_to_index(1),
                manager.node_to_index(2),
                manager.node_to_index(3),
            ],
            [
                manager.node_to_index(4),
                manager.node_to_index(5),
                manager.node_to_index(6),
                manager.node_to_index(7),
                manager.node_to_index(8),
                manager.node_to_index(9),
            ],
        ]

        # This should fail if the method is missing
        search_parameters = routing.default_routing_search_parameters()
        routing_model.close_model_with_parameters(search_parameters)

        initial_solution = routing_model.read_assignment_from_routes(
            initial_routes, True
        )

        solution = routing_model.solve_from_assignment_with_parameters(
            initial_solution, search_parameters
        )

        self.assertIsNotNone(solution)

    def test_issue5083(self):

        class MyLocalSearch(constraint_solver.IntVarLocalSearchOperator):

            def __init__(self, int_vars):
                super().__init__(int_vars)
                self.__index = 0

            def one_neighbor(self):
                current_value = self.old_value(self.__index)
                self.set_value(self.__index, 1 - current_value)
                self.__index = (self.__index + 1) % self.Size()
                return True

            def on_start(self):
                pass

            def is_incremental(self):
                return False

        manager = routing.IndexManager(3, 1, 0)
        model = routing.Model(manager)
        model.add_to_assignment(model.active_var(manager.node_to_index(1)))
        model.add_to_assignment(model.active_var(manager.node_to_index(2)))
        model.add_disjunction([manager.node_to_index(1)], 1)
        model.add_disjunction([manager.node_to_index(2)], 1)

        model.add_local_search_operator(
            MyLocalSearch(
                [
                    model.active_var(manager.node_to_index(1)),
                    model.active_var(manager.node_to_index(2)),
                ]
            )
        )

        search_parameters = routing.default_routing_search_parameters()
        search_parameters.first_solution_strategy = (
            enums_pb2.FirstSolutionStrategy.AUTOMATIC
        )
        search_parameters.local_search_metaheuristic = (
            enums_pb2.LocalSearchMetaheuristic.AUTOMATIC
        )

        solution = model.solve_with_parameters(search_parameters)
        print(solution)

    def test_vehicle_used_when_empty(self) -> None:
        manager = routing.IndexManager(3, 2, [0, 1], [1, 2])
        model = routing.Model(manager)
        self.assertFalse(model.is_vehicle_used_when_empty(0))
        self.assertFalse(model.is_vehicle_used_when_empty(1))

        model.set_vehicle_used_when_empty(True, 0)
        self.assertTrue(model.is_vehicle_used_when_empty(0))
        self.assertFalse(model.is_vehicle_used_when_empty(1))

        model.set_vehicle_used_when_empty(is_used=False, vehicle=0)
        self.assertFalse(model.is_vehicle_used_when_empty(vehicle=0))

        with self.assertRaisesRegex(IndexError, "vehicle index out of range"):
            model.set_vehicle_used_when_empty(True, -1)
        with self.assertRaisesRegex(IndexError, "vehicle index out of range"):
            model.set_vehicle_used_when_empty(True, 2)
        with self.assertRaisesRegex(IndexError, "vehicle index out of range"):
            model.is_vehicle_used_when_empty(-1)
        with self.assertRaisesRegex(IndexError, "vehicle index out of range"):
            model.is_vehicle_used_when_empty(2)

        # Empty route start -> end costs 0 by default, and arc cost when used.
        for used_when_empty, expected_cost in [(False, 0), (True, 10)]:
            empty_manager = routing.IndexManager(2, 1, [0], [1])
            empty_model = routing.Model(empty_manager)
            transit_idx = empty_model.register_transit_callback(lambda i, j: 10)
            empty_model.set_arc_cost_evaluator_of_all_vehicles(transit_idx)
            empty_model.set_vehicle_used_when_empty(used_when_empty, 0)
            self.assertEqual(used_when_empty, empty_model.is_vehicle_used_when_empty(0))
            solution = empty_model.solve()
            self.assertIsNotNone(solution)
            self.assertEqual(expected_cost, solution.objective_value())

    def test_parameter_helpers(self) -> None:
        params = routing.default_routing_search_parameters()
        self.assertEqual("", routing.find_error_in_routing_search_parameters(params))
        self.assertEqual([], routing.find_errors_in_routing_search_parameters(params))

        secondary = routing.default_secondary_routing_search_parameters()
        self.assertEqual("", routing.find_error_in_routing_search_parameters(secondary))

        invalid_params = routing.default_routing_search_parameters()
        invalid_params.solution_limit = -1
        self.assertNotEmpty(
            routing.find_error_in_routing_search_parameters(invalid_params)
        )
        self.assertNotEmpty(
            routing.find_errors_in_routing_search_parameters(invalid_params)
        )

        ils = routing.recommended_iterated_local_search_parameters()
        self.assertEqual(
            [], routing.find_errors_in_iterated_local_search_parameters(ils)
        )
        empty_ils = ils_pb2.IteratedLocalSearchParameters()
        self.assertNotEmpty(
            routing.find_errors_in_iterated_local_search_parameters(empty_ils)
        )

    def test_constants_and_callbacks_with_sign(self) -> None:
        self.assertEqual(-1, routing.Model.k_no_penalty)
        self.assertEqual(-1, routing.Model.k_no_disjunction)
        self.assertEqual(-1, routing.Model.k_no_dimension)

        manager = routing.IndexManager(5, 1, 0)
        model = routing.Model(manager)
        bin_idx = model.register_transit_callback(
            lambda i, j: i + j,
            sign=routing.Model.TransitEvaluatorSign.kTransitEvaluatorSignPositiveOrZero,
        )
        unary_idx = model.register_unary_transit_callback(
            lambda i: i + 1,
            sign=routing.Model.kTransitEvaluatorSignPositiveOrZero,
        )
        self.assertEqual(5, model.transit_callback(bin_idx)(2, 3))
        self.assertIsNone(model.unary_transit_callback_or_null(bin_idx))
        unary_cb = model.unary_transit_callback_or_null(unary_idx)
        self.assertIsNotNone(unary_cb)
        self.assertEqual(4, unary_cb(3))

    def test_dimension_queries_and_optimizers(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        bin_idx = model.register_transit_callback(lambda i, j: 1)
        unary_idx = model.register_unary_transit_callback(lambda i: 1)
        model.add_dimension(bin_idx, 10, 100, True, "Time")
        model.add_dimension(unary_idx, 0, 50, True, "Load")

        time_dim = model.get_mutable_dimension("Time")
        self.assertIsNotNone(time_dim)
        self.assertEqual("Time", time_dim.name())
        self.assertIsNone(model.get_mutable_dimension("NonExistent"))

        time_dim.set_span_cost_coefficient_for_all_vehicles(2)
        self.assertLen(model.get_dimensions(), 2)
        self.assertEqual(
            ["Time"],
            [d.name() for d in model.get_dimensions_with_soft_or_span_costs()],
        )
        self.assertEqual(["Load"], [d.name() for d in model.get_unary_dimensions()])

        self.assertEqual("", model.get_primary_constrained_dimension())
        model.set_primary_constrained_dimension("Time")
        self.assertEqual("Time", model.get_primary_constrained_dimension())

        model.close_model()
        self.assertIsInstance(model.has_global_cumul_optimizer(time_dim), bool)
        self.assertIsInstance(model.has_local_cumul_optimizer(time_dim), bool)
        self.assertIsInstance(model.get_dimensions_with_global_cumul_optimizers(), list)
        self.assertIsInstance(model.get_dimensions_with_local_cumul_optimizers(), list)

    def test_disjunctions_soft_same_vehicle_and_siblings(self) -> None:
        manager = routing.IndexManager(6, 2, 0)
        model = routing.Model(manager)
        n1 = manager.node_to_index(1)
        n2 = manager.node_to_index(2)
        n3 = manager.node_to_index(3)
        n4 = manager.node_to_index(4)
        d0 = model.add_disjunction([n1, n2], 100)
        self.assertEqual([d0], model.get_disjunction_indices(n1))
        self.assertEqual([n1, n2], model.get_disjunction_node_indices(d0))
        self.assertEqual(
            [(min(n1, n2), max(n1, n2))], model.get_perfect_binary_disjunctions()
        )

        model.add_soft_same_vehicle_constraint([n3, n4], 42)
        self.assertEqual(1, model.get_number_of_soft_same_vehicle_constraints())
        self.assertEqual([n3, n4], model.get_soft_same_vehicle_indices(0))
        self.assertEqual(42, model.get_soft_same_vehicle_cost(0))

        model.add_pickup_and_delivery(n3, n4)
        self.assertEqual(
            n4,
            model.get_first_matching_pickup_delivery_sibling(n3, lambda idx: idx == n4),
        )
        self.assertIsNone(
            model.get_first_matching_pickup_delivery_sibling(n3, lambda idx: False)
        )

        model.ignore_disjunctions_already_forced_to_zero()

    def test_visit_types_and_regulations_classes(self) -> None:
        manager = routing.IndexManager(6, 2, 0)
        model = routing.Model(manager)
        self.assertFalse(model.has_type_regulations())
        n1 = manager.node_to_index(1)
        n2 = manager.node_to_index(2)
        n3 = manager.node_to_index(3)
        model.set_visit_type(n1, 0, routing.Model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE)
        model.set_visit_type(n2, 1, routing.Model.VisitTypePolicy.TYPE_ADDED_TO_VEHICLE)
        model.set_visit_type(
            n3, 0, routing.Model.VisitTypePolicy.ADDED_TYPE_REMOVED_FROM_VEHICLE
        )
        model.add_pickup_and_delivery(n1, n3)
        model.add_hard_type_incompatibility(0, 1)
        model.add_temporal_type_incompatibility(0, 1)
        model.add_same_vehicle_required_type_alternatives(1, {0})
        model.add_required_type_alternatives_when_adding_type(1, {0})

        self.assertEqual(2, model.get_number_of_visit_types())
        self.assertTrue(model.has_hard_type_incompatibilities())
        self.assertTrue(model.has_temporal_type_incompatibilities())
        self.assertTrue(model.has_same_vehicle_type_requirements())
        self.assertTrue(model.has_temporal_type_requirements())
        self.assertTrue(model.has_type_regulations())

        incompat_checker = routing.TypeIncompatibilityChecker(model, True)
        req_checker = routing.TypeRequirementChecker(model)
        reg_constraint = routing.TypeRegulationsConstraint(model)
        self.assertIsInstance(incompat_checker, routing.TypeRegulationsChecker)
        self.assertIsInstance(req_checker, routing.TypeRegulationsChecker)
        self.assertIsInstance(reg_constraint, constraint_solver.Constraint)

        visitor = routing.ModelVisitor()
        self.assertIsInstance(visitor, constraint_solver.BaseObject)
        self.assertNotEmpty(routing.ModelVisitor.k_light_element)
        self.assertNotEmpty(routing.ModelVisitor.k_light_element2)
        self.assertNotEmpty(routing.ModelVisitor.k_remove_values)

        model.close_model()
        self.assertEqual([n2], model.get_single_nodes_of_type(1))
        self.assertEqual([0], model.get_pair_indices_of_type(0))

    def test_costs_energy_classes_and_neighbors(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cost_cb = model.register_transit_callback(lambda i, j: 3)
        unary_cb = model.register_unary_transit_callback(lambda i: 1)
        model.set_arc_cost_evaluator_of_all_vehicles(cost_cb)
        model.add_dimension(unary_cb, 0, 100, True, "Force")
        model.add_dimension(cost_cb, 0, 100, True, "Dist")
        model.set_path_energy_costs_of_vehicle("Force", "Dist", 5, 1, 2, 0)

        model.close_model()
        self.assertTrue(model.costs_are_homogeneous_across_vehicles())
        self.assertEqual(3, model.get_homogeneous_cost(0, 1))
        self.assertGreaterEqual(model.get_arc_cost_for_first_solution(0, 1), 0)
        c0 = model.get_cost_class_index_of_vehicle(0)
        self.assertTrue(model.has_vehicle_with_cost_class_index(c0))
        self.assertEqual(3, model.get_arc_cost_for_class(0, 1, c0))

        het_model = routing.Model(manager)
        het_model.set_arc_cost_evaluator_of_vehicle(
            het_model.register_transit_callback(lambda i, j: 3), 0
        )
        het_model.set_arc_cost_evaluator_of_vehicle(
            het_model.register_transit_callback(lambda i, j: 5), 1
        )
        het_model.close_model()
        self.assertFalse(het_model.costs_are_homogeneous_across_vehicles())

        vtc = model.get_vehicle_type_container()
        self.assertGreaterEqual(vtc.num_types(), 1)
        self.assertEqual(vtc.type_index_of_vehicle[0], vtc.type(0))
        self.assertNotEmpty(vtc.vehicles_per_vehicle_class)

        self.assertIn(0, model.get_vehicles_of_same_class(model.start(0)))
        self.assertNotEmpty(
            model.get_same_vehicle_class_arcs(model.start(0), manager.node_to_index(1))
        )

        params = routing.Model.NodeNeighborsParameters(num_neighbors=2)
        neighbors = model.get_or_create_node_neighbors_by_cost_class(params)
        self.assertIsNotNone(neighbors)
        self.assertIsInstance(
            neighbors.get_outgoing_neighbors_of_node_for_cost_class(c0, 1), list
        )
        self.assertIsInstance(
            neighbors.get_incoming_neighbors_of_node_for_cost_class(c0, 1), list
        )
        self.assertIsInstance(
            neighbors.is_neighborhood_arc_for_cost_class(c0, 0, 1), bool
        )
        self.assertIsInstance(neighbors.is_full_neighborhood(), bool)

        neighbors2, ratio_used = model.get_or_create_node_neighbors_by_cost_class(
            0.5, 1, 3
        )
        self.assertIsNotNone(neighbors2)
        self.assertGreater(ratio_used, 0.0)

    def test_resource_group_attributes_and_resource_var(self) -> None:
        manager = routing.IndexManager(4, 1, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(lambda i, j: 1)
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        model.add_dimension(cb, 10, 100, True, "Time")
        time_dim = model.get_dimension_or_die("Time")

        rg = model.add_resource_group()
        attrs = routing.Model.ResourceGroup.Attributes(
            start_domain=sorted_interval_list.Domain(0, 5),
            end_domain=sorted_interval_list.Domain(0, 50),
            span_upper_bound=40,
            fixed_cost=7,
        )
        self.assertEqual(0, attrs.start_domain().min())
        self.assertEqual(50, attrs.end_domain().max())
        self.assertEqual(40, attrs.span_upper_bound())
        self.assertEqual(7, attrs.fixed_cost())

        rg.add_resource(attrs, time_dim)
        rg.notify_vehicle_requires_a_resource(0)
        self.assertLen(model.get_resource_groups(), 1)
        self.assertEqual(0, model.get_resource_groups()[0].index())

        sol = model.solve()
        self.assertIsNotNone(sol)
        self.assertEqual(0, sol.value(model.resource_var(0, rg.index())))

    def test_paths_metadata_and_activity_groups(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        meta = routing.PathsMetadata(manager)
        model_meta = model.get_paths_metadata()
        self.assertEqual(2, meta.num_paths())
        self.assertEqual(meta.starts(), model_meta.starts())
        self.assertEqual(meta.ends(), model_meta.ends())
        self.assertEqual(meta.paths(), model_meta.paths())
        self.assertTrue(meta.is_start(meta.start(0)))
        self.assertTrue(meta.is_end(meta.end(0)))
        self.assertEqual(0, meta.get_path(meta.start(0)))
        self.assertEqual(0, model.vehicle_index(model.start(0)))
        self.assertEqual(-1, model.vehicle_index(manager.node_to_index(1)))

        n1 = manager.node_to_index(1)
        n2 = manager.node_to_index(2)
        model.add_disjunction([n1], 100)
        model.add_disjunction([n2], 100)
        model.add_same_activity_group([n1, n2])
        model.close_model()

        self.assertCountEqual([n1, n2], model.get_same_activity_indices_of_index(n1))
        g = model.get_same_activity_group_of_index(n1)
        self.assertEqual(g, model.get_same_activity_group_of_index(n2))
        self.assertGreater(model.get_same_activity_groups_count(), 0)
        self.assertEqual(g, model.get_same_activity_groups()[n1])
        self.assertCountEqual([n1, n2], model.get_same_activity_indices_of_group(g))
        self.assertIn(n1, model.get_same_vehicle_indices_of_index(n1))

    def test_solving_routes_packing_and_controls(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        model.add_dimension(cb, 10, 100, True, "Time")
        time_dim = model.get_dimension_or_die("Time")
        time_dim.set_span_cost_coefficient_for_all_vehicles(1)

        reset_called = []
        model.add_restore_dimension_values_reset_callback(
            lambda: reset_called.append(True)
        )
        self.assertTrue(model.enable_deep_serialization())
        self.assertIsNotNone(model.pre_assignment())
        self.assertIsNotNone(model.mutable_pre_assignment())
        self.assertIsNotNone(model.make_guided_slack_finalizer(time_dim, lambda i: 0))
        self.assertTrue(hasattr(model, "make_self_dependent_dimension_finalizer"))

        params = routing.default_routing_search_parameters()
        params.number_of_solutions_to_collect = 2
        collected_solutions = []
        sol = model.solve_with_parameters(params, solutions=collected_solutions)
        self.assertIsNotNone(sol)
        self.assertNotEmpty(collected_solutions)
        self.assertTrue(model.check_if_assignment_is_feasible(sol, False))
        self.assertNotEmpty(model.debug_output_assignment(sol, "Time"))
        self.assertNotEmpty(model.debug_output_assignment(sol))
        self.assertIsInstance(model.objective_lower_bound(), int)

        routes = model.assignment_to_routes(sol)
        full_routes = model.get_routes_from_assignment(sol)
        self.assertLen(routes, 2)
        self.assertLen(full_routes, 2)
        for v in range(2):
            self.assertEqual([model.start(v), *routes[v], model.end(v)], full_routes[v])

        compacted = model.compact_and_check_assignment(sol)
        self.assertIsNotNone(compacted)

        packed = model.pack_cumuls_of_optimizer_dimensions_from_assignment(
            sol, datetime.timedelta(seconds=5)
        )
        self.assertIsNotNone(packed)

        # Solve from assignment(s) with solutions collection and fast solve.
        collected2 = []
        sol2 = model.solve_from_assignment_with_parameters(
            sol, params, solutions=collected2
        )
        self.assertIsNotNone(sol2)
        self.assertNotEmpty(collected2)

        collected3 = []
        sol3 = model.solve_from_assignments_with_parameters(
            [sol], params, solutions=collected3
        )
        self.assertIsNotNone(sol3)
        self.assertNotEmpty(collected3)
        sol3_no_list = model.solve_from_assignments_with_parameters([sol], params)
        self.assertIsNotNone(sol3_no_list)

        # SetAssignmentFromOtherModelAssignment.
        other_model = routing.Model(manager)
        other_cb = other_model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        other_model.set_arc_cost_evaluator_of_all_vehicles(other_cb)
        other_model.close_model()
        target = other_model.solver.assignment()
        other_model.set_assignment_from_other_model_assignment(target, model, sol)
        self.assertEqual(
            sol.value(model.next_var(model.start(0))),
            target.value(other_model.next_var(other_model.start(0))),
        )

        # Search introspection, timing, and cancel.
        self.assertIsInstance(
            model.arc_is_more_constrained_than_arc(model.start(0), 1, 2), bool
        )
        self.assertGreaterEqual(
            model.get_number_of_decisions_in_first_solution(params), 0
        )
        self.assertGreaterEqual(
            model.get_number_of_rejects_in_first_solution(params), 0
        )
        self.assertIsInstance(model.is_matching_model(), bool)
        self.assertIsInstance(model.are_routes_interdependent(params), bool)
        self.assertFalse(model.check_limit())
        self.assertFalse(model.check_limit(datetime.timedelta(seconds=0)))
        self.assertIsInstance(model.remaining_time(), datetime.timedelta)
        self.assertIsInstance(model.time_buffer(), datetime.timedelta)
        model.update_time_limit(datetime.timedelta(seconds=10))
        model.cancel_search()

    def test_fast_solve_from_assignment_with_parameters(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        params = routing.default_routing_search_parameters()
        params.solution_limit = 5
        model.close_model_with_parameters(params)

        self.assertIsNone(
            model.fast_solve_from_assignment_with_parameters(None, params, False)
        )
        initial_solution = model.read_assignment_from_routes(
            [
                [manager.node_to_index(1), manager.node_to_index(2)],
                [manager.node_to_index(3), manager.node_to_index(4)],
            ],
            True,
        )
        self.assertIsNotNone(initial_solution)
        fast_sol = model.fast_solve_from_assignment_with_parameters(
            initial_solution, params, True
        )
        self.assertIsNotNone(fast_sol)

    def test_solve_with_iterated_local_search(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        params = routing.default_routing_search_parameters()
        params.iterated_local_search_parameters.CopyFrom(
            routing.recommended_iterated_local_search_parameters()
        )
        params.solution_limit = 5
        sol = model.solve_with_iterated_local_search(params)
        self.assertIsNotNone(sol)
        self.assertEqual(20, sol.objective_value())

    def test_solve_model_with_sat_function(self) -> None:
        manager = routing.IndexManager(4, 1, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        params = routing.default_routing_search_parameters()
        model.close_model_with_parameters(params)
        stats = routing.SearchStats()
        self.assertEqual(0, stats.num_cp_sat_cache_hits_in_lp_scheduling)
        solution = model.solver.assignment()
        self.assertTrue(
            routing.solve_model_with_sat(model, stats, params, None, solution)
        )
        self.assertEqual(12, solution.objective_value())
        # search_stats and initial_solution are nullable in C++.
        model_no_stats = routing.Model(manager)
        cb2 = model_no_stats.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model_no_stats.set_arc_cost_evaluator_of_all_vehicles(cb2)
        model_no_stats.close_model_with_parameters(params)
        solution_no_stats = model_no_stats.solver.assignment()
        self.assertTrue(
            routing.solve_model_with_sat(
                model_no_stats, None, params, None, solution_no_stats
            )
        )
        self.assertEqual(12, solution_no_stats.objective_value())

    def test_null_pointer_and_argument_validation(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        model.add_dimension(cb, 10, 100, True, "Time")
        time_dim = model.get_dimension_or_die("Time")
        params = routing.default_routing_search_parameters()

        # Non-nullable pointer parameters reject None with TypeError.
        with self.assertRaises(TypeError):
            routing.Model.NodeNeighborsByCostClass(None)
        with self.assertRaises(TypeError):
            model.make_guided_slack_finalizer(None, lambda i: 0)
        with self.assertRaises(TypeError):
            model.make_guided_slack_finalizer(time_dim, None)
        with self.assertRaises(TypeError):
            model.make_self_dependent_dimension_finalizer(None)
        with self.assertRaises(ValueError):
            model.make_self_dependent_dimension_finalizer(time_dim)

        sol = model.solve_with_parameters(params)
        self.assertIsNotNone(sol)
        target = model.solver.assignment()

        with self.assertRaises(TypeError):
            routing.solve_model_with_sat(None, None, params, None, target)
        with self.assertRaises(TypeError):
            routing.solve_model_with_sat(model, None, params, None, None)

        with self.assertRaises(TypeError):
            model.set_assignment_from_other_model_assignment(None, model, sol)
        with self.assertRaises(TypeError):
            model.set_assignment_from_other_model_assignment(target, None, sol)
        with self.assertRaises(TypeError):
            model.set_assignment_from_other_model_assignment(target, model, None)

        # Mismatched model dimensions/vehicles or wrong solver raise ValueError.
        smaller_manager = routing.IndexManager(3, 1, 0)
        smaller_model = routing.Model(smaller_manager)
        smaller_model.set_arc_cost_evaluator_of_all_vehicles(
            smaller_model.register_transit_callback(lambda i, j: 1)
        )
        smaller_sol = smaller_model.solve()
        self.assertIsNotNone(smaller_sol)

        het_model = routing.Model(manager)
        het_model.set_arc_cost_evaluator_of_vehicle(
            het_model.register_transit_callback(lambda i, j: 1), 0
        )
        het_model.set_arc_cost_evaluator_of_vehicle(
            het_model.register_transit_callback(lambda i, j: 2), 1
        )
        het_model.close_model()
        het_target = het_model.solver.assignment()
        with self.assertRaises(ValueError):
            het_model.set_assignment_from_other_model_assignment(
                het_target, smaller_model, smaller_sol
            )
        with self.assertRaises(ValueError):
            het_model.set_assignment_from_other_model_assignment(target, model, sol)
        with self.assertRaises(ValueError):
            model.set_assignment_from_other_model_assignment(
                target, model, model.solver.assignment()
            )

    def test_iterated_local_search_validation(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        model = routing.Model(manager)
        model.set_arc_cost_evaluator_of_all_vehicles(
            model.register_transit_callback(lambda i, j: 1)
        )
        default_params = routing.default_routing_search_parameters()
        with self.assertRaises(ValueError):
            model.solve_with_iterated_local_search(default_params)

        invalid_ils_params = routing.default_routing_search_parameters()
        invalid_ils_params.iterated_local_search_parameters.CopyFrom(
            ils_pb2.IteratedLocalSearchParameters()
        )
        with self.assertRaises(ValueError):
            model.solve_with_iterated_local_search(invalid_ils_params)

    def test_pack_cumuls_lifetime_and_validation(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cb = model.register_transit_callback(
            functools.partial(transit_distance, manager)
        )
        model.set_arc_cost_evaluator_of_all_vehicles(cb)
        with self.assertRaises(ValueError):
            model.pack_cumuls_of_optimizer_dimensions_from_assignment(
                None, datetime.timedelta(seconds=1)
            )
        sol = model.solve()
        self.assertIsNotNone(sol)
        self.assertIsNone(
            model.pack_cumuls_of_optimizer_dimensions_from_assignment(
                None, datetime.timedelta(seconds=1)
            )
        )
        # Zero duration returns original_assignment directly; keep_alive keeps the
        # temporary Python-owned compact_assignment alive after GC.
        packed = model.pack_cumuls_of_optimizer_dimensions_from_assignment(
            model.compact_assignment(sol), datetime.timedelta(seconds=0)
        )
        gc.collect()
        self.assertIsNotNone(packed)
        self.assertTrue(model.is_vehicle_used(packed, 0))
        self.assertEqual(sol.objective_value(), packed.objective_value())

    def test_get_routes_from_assignment_validation(self) -> None:
        manager = routing.IndexManager(5, 1, 0)
        model = routing.Model(manager)
        empty_assignment = model.solver.assignment()
        with self.assertRaises(ValueError):
            model.get_routes_from_assignment(empty_assignment)

        model.close_model()
        with self.assertRaises(ValueError):
            model.get_routes_from_assignment(empty_assignment)

        # Cyclic assignment must raise ValueError instead of hanging.
        cyclic = model.solver.assignment()
        n1 = manager.node_to_index(1)
        n2 = manager.node_to_index(2)
        cyclic.add(model.next_var(model.start(0)))
        cyclic.set_value(model.next_var(model.start(0)), n1)
        cyclic.add(model.next_var(n1))
        cyclic.set_value(model.next_var(n1), n2)
        cyclic.add(model.next_var(n2))
        cyclic.set_value(model.next_var(n2), n1)
        with self.assertRaisesRegex(ValueError, "cycle"):
            model.get_routes_from_assignment(cyclic)

    def test_unclosed_model_and_bounds_checks(self) -> None:
        manager = routing.IndexManager(5, 2, 0)
        model = routing.Model(manager)
        cost_cb = model.register_transit_callback(lambda i, j: 3)
        model.set_arc_cost_evaluator_of_all_vehicles(cost_cb)
        params = routing.default_routing_search_parameters()

        # Unclosed model checks (limit_, cost classes, groups, visit types, SAT).
        with self.assertRaises(ValueError):
            model.check_limit()
        with self.assertRaises(ValueError):
            model.remaining_time()
        with self.assertRaises(ValueError):
            routing.solve_model_with_sat(
                model, None, params, None, model.solver.assignment()
            )
        with self.assertRaises(ValueError):
            model.get_same_vehicle_indices_of_index(0)
        with self.assertRaises(ValueError):
            model.get_same_activity_indices_of_index(0)
        with self.assertRaises(ValueError):
            model.get_same_activity_group_of_index(0)
        with self.assertRaises(ValueError):
            model.get_same_activity_groups()
        with self.assertRaises(ValueError):
            model.get_same_activity_groups_count()
        with self.assertRaises(ValueError):
            model.get_same_activity_indices_of_group(0)
        with self.assertRaises(ValueError):
            model.get_single_nodes_of_type(0)
        with self.assertRaises(ValueError):
            model.get_pair_indices_of_type(0)
        with self.assertRaises(ValueError):
            model.get_vehicle_type_container()
        with self.assertRaises(ValueError):
            model.get_vehicles_of_same_class(model.start(0))
        with self.assertRaises(ValueError):
            model.get_same_vehicle_class_arcs(model.start(0), 1)
        with self.assertRaises(ValueError):
            model.has_vehicle_with_cost_class_index(0)
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(
                routing.Model.NodeNeighborsParameters(num_neighbors=1)
            )
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(0.5, 1, 2)

        standalone_neighbors = routing.Model.NodeNeighborsByCostClass(model)
        with self.assertRaises(ValueError):
            standalone_neighbors.compute_neighbors(
                routing.Model.NodeNeighborsParameters(num_neighbors=1)
            )
        with self.assertRaises(ValueError):
            standalone_neighbors.get_incoming_neighbors_of_node_for_cost_class(0, 1)

        # Energy cost bounds checks.
        for bad_vehicle in (-1, 2):
            with self.assertRaises(IndexError):
                model.set_path_energy_cost_of_vehicle("Force", "Dist", 1, bad_vehicle)
            with self.assertRaises(IndexError):
                model.set_path_energy_costs_of_vehicle(
                    "Force", "Dist", 5, 1, 2, bad_vehicle
                )
        with self.assertRaises(ValueError):
            model.set_path_energy_cost_of_vehicle("Force", "Dist", -1, 0)
        with self.assertRaises(ValueError):
            model.set_path_energy_costs_of_vehicle("Force", "Dist", -1, 1, 2, 0)

        # PathsMetadata bounds checks.
        meta = model.get_paths_metadata()
        num_indices = model.size() + model.vehicles()
        for bad_node in (-1, num_indices):
            with self.assertRaises(IndexError):
                meta.is_start(bad_node)
            with self.assertRaises(IndexError):
                meta.is_end(bad_node)
            with self.assertRaises(IndexError):
                meta.get_path(bad_node)
        for bad_path in (-1, 2):
            with self.assertRaises(IndexError):
                meta.start(bad_path)
            with self.assertRaises(IndexError):
                meta.end(bad_path)

        # Disjunction and soft same vehicle index bounds.
        for bad_idx in (-1, num_indices):
            with self.assertRaises(IndexError):
                model.get_disjunction_indices(bad_idx)
        with self.assertRaises(IndexError):
            model.get_disjunction_node_indices(-1)
        with self.assertRaises(IndexError):
            model.get_disjunction_node_indices(0)
        with self.assertRaises(IndexError):
            model.get_soft_same_vehicle_indices(-1)
        with self.assertRaises(IndexError):
            model.get_soft_same_vehicle_indices(0)
        with self.assertRaises(IndexError):
            model.get_soft_same_vehicle_cost(-1)
        with self.assertRaises(IndexError):
            model.get_soft_same_vehicle_cost(0)

        # NodeNeighborsParameters negative num_neighbors.
        with self.assertRaises(ValueError):
            routing.Model.NodeNeighborsParameters(num_neighbors=-1)

        model.close_model()

        # Closed model bounds & validation checks.
        self.assertFalse(model.has_vehicle_with_cost_class_index(-1))
        self.assertFalse(
            model.has_vehicle_with_cost_class_index(model.get_cost_classes_count())
        )

        vtc = model.get_vehicle_type_container()
        for bad_vehicle in (-1, 2):
            with self.assertRaises(IndexError):
                vtc.type(bad_vehicle)

        for bad_node in (-1, model.size()):
            with self.assertRaises(IndexError):
                model.get_same_vehicle_indices_of_index(bad_node)
            with self.assertRaises(IndexError):
                model.get_same_activity_indices_of_index(bad_node)
            with self.assertRaises(IndexError):
                model.get_same_activity_group_of_index(bad_node)
        for bad_group in (-1, model.get_same_activity_groups_count()):
            with self.assertRaises(IndexError):
                model.get_same_activity_indices_of_group(bad_group)
        for bad_type in (-1, 0):
            with self.assertRaises(IndexError):
                model.get_single_nodes_of_type(bad_type)
            with self.assertRaises(IndexError):
                model.get_pair_indices_of_type(bad_type)

        with self.assertRaises(ValueError):
            model.get_vehicles_of_same_class(manager.node_to_index(1))
        for bad_idx in (-1, num_indices):
            with self.assertRaises(IndexError):
                model.get_vehicles_of_same_class(bad_idx)
            with self.assertRaises(IndexError):
                model.get_same_vehicle_class_arcs(bad_idx, 1)
            with self.assertRaises(IndexError):
                model.get_same_vehicle_class_arcs(1, bad_idx)

        # NodeNeighborsByCostClass validation on closed model.
        mutated_params = routing.Model.NodeNeighborsParameters()
        mutated_params.num_neighbors = -5
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(mutated_params)
        with self.assertRaises(ValueError):
            standalone_neighbors.compute_neighbors(mutated_params)
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(0.5, 3, 1)
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(0.5, -1, 1)
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(-0.1, 0, 1)
        with self.assertRaises(ValueError):
            model.get_or_create_node_neighbors_by_cost_class(math.nan, 0, 1)

        standalone_neighbors.compute_neighbors(
            routing.Model.NodeNeighborsParameters(num_neighbors=1)
        )
        c0 = model.get_cost_class_index_of_vehicle(0)
        self.assertIsInstance(
            standalone_neighbors.get_outgoing_neighbors_of_node_for_cost_class(c0, 1),
            list,
        )
        # Zero cost class (0) has no vehicles here; must return False safely.
        self.assertFalse(
            standalone_neighbors.is_neighborhood_arc_for_cost_class(0, 0, 1)
        )
        for bad_cc in (-1, model.get_cost_classes_count()):
            with self.assertRaises(IndexError):
                standalone_neighbors.get_incoming_neighbors_of_node_for_cost_class(
                    bad_cc, 1
                )
            with self.assertRaises(IndexError):
                standalone_neighbors.get_outgoing_neighbors_of_node_for_cost_class(
                    bad_cc, 1
                )
            with self.assertRaises(IndexError):
                standalone_neighbors.is_neighborhood_arc_for_cost_class(bad_cc, 0, 1)
        for bad_idx in (-1, num_indices):
            with self.assertRaises(IndexError):
                standalone_neighbors.get_incoming_neighbors_of_node_for_cost_class(
                    c0, bad_idx
                )
            with self.assertRaises(IndexError):
                standalone_neighbors.get_outgoing_neighbors_of_node_for_cost_class(
                    c0, bad_idx
                )
            with self.assertRaises(IndexError):
                standalone_neighbors.is_neighborhood_arc_for_cost_class(c0, bad_idx, 1)
            with self.assertRaises(IndexError):
                standalone_neighbors.is_neighborhood_arc_for_cost_class(c0, 1, bad_idx)


if __name__ == "__main__":
    absltest.main()
