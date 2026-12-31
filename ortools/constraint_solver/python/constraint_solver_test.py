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

"""Test for constraint_solver pybind11 layer.

These are transated from ../local_search_test.cc
"""

import datetime
import sys

from absl.testing import absltest

from ortools.constraint_solver.python import constraint_solver as cp
from ortools.util.python import piecewise_linear_function as pwl


class ConstraintSolverTest(absltest.TestCase):

    def test_create_solver(self):
        print("test_create_solver")
        solver = cp.Solver("test_create_solver")
        print(solver)

    def test_create_int_var(self):
        print("test_create_int_var")
        solver = cp.Solver("test_create_int_var")
        x = solver.new_int_var(0, 10, "x")
        self.assertEqual(str(x), "x(0..10)")
        self.assertEqual(x.min(), 0)
        self.assertEqual(x.max(), 10)
        self.assertEqual(x.name, "x")

        y = solver.new_int_var([0, 2, 4])
        self.assertEqual(y.min(), 0)
        self.assertEqual(y.max(), 4)
        self.assertEmpty(y.name)
        y.name = "y"
        self.assertEqual(y.name, "y")

    def test_create_int_expr(self):
        print("test_create_int_expr")
        solver = cp.Solver("test_create_int_expr")
        x = solver.new_int_var(0, 10, "x")
        y = solver.new_int_var(0, 10, "y")

        x_plus_3 = x + 3
        self.assertEqual(str(x_plus_3), "(x(0..10) + 3)")
        print(x_plus_3)
        self.assertEqual(x_plus_3.min(), 3)
        self.assertEqual(x_plus_3.max(), 13)

        self.assertEqual(str(x * 5), "(x(0..10) * 5)")
        self.assertEqual(str(x + y), "(x(0..10) + y(0..10))")
        self.assertEqual(str(2 + x), "(x(0..10) + 2)")
        self.assertEqual(str(7 * x), "(x(0..10) * 7)")
        self.assertEqual(str(x * y), "(x(0..10) * y(0..10))")
        self.assertEqual(str(x + 2 * y + 5), "((x(0..10) + (y(0..10) * 2)) + 5)")

    def test_fail_outside_solve(self):
        print("test_fail_outside_solve")
        solver = cp.Solver("test_fail_outside_solve")
        x = solver.new_int_var(0, 10, "x")
        try:
            x.set_min(20)
        except ValueError:
            print("  fail caught")

    def test_rabbits_pheasants(self):
        print("test_rabbits_pheasants")
        solver = cp.Solver("test_rabbits_pheasants")
        rabbits = solver.new_int_var(0, 20, "rabbits")
        pheasants = solver.new_int_var(0, 20, "pheasants")
        solver.add(rabbits + pheasants == 20)
        solver.add(4 * rabbits + 2 * pheasants == 56)
        solver.accept(solver.print_model_visitor())

    def _solve_and_check(self, solver, variables, check_single_solution_callback):
        db = solver.phase(
            variables,
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.new_search(db)
        solution_count = 0
        while solver.next_solution():
            solution_count += 1
            check_single_solution_callback()
        solver.end_search()
        return solution_count

    def test_add_abs_equality(self):
        solver = cp.Solver("test_add_abs_equality")
        x = solver.new_int_var(-5, 5, "x")
        abs_x = solver.new_int_var(0, 5, "abs_x")
        solver.add_abs_equality(x, abs_x)

        def check_single_solution():
            self.assertEqual(abs(x.value()), abs_x.value())

        count = self._solve_and_check(solver, [x, abs_x], check_single_solution)
        self.assertEqual(count, 11)

    def test_add_all_different(self):
        solver = cp.Solver("test_add_all_different")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        solver.add_all_different(variables)

        def check_single_solution():
            values = [var.value() for var in variables]
            self.assertLen(set(values), 3)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 6)

    def test_add_all_different_except(self):
        solver = cp.Solver("test_add_all_different_except")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        # 0 is the escape value, so duplicated 0s are allowed.
        solver.add_all_different_except(variables, 0)

        def check_single_solution():
            values = [var.value() for var in variables]
            non_zeros = [val for val in values if val != 0]
            self.assertLen(set(non_zeros), len(non_zeros))

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 13)

    def test_add_between_ct(self):
        solver = cp.Solver("test_add_between_ct")
        x = solver.new_int_var(0, 10, "x")
        solver.add_between_ct(x, 2, 4)

        def check_single_solution():
            self.assertBetween(x.value(), 2, 4)

        count = self._solve_and_check(solver, [x], check_single_solution)
        self.assertEqual(count, 3)  # 2, 3, 4

    def test_add_circuit(self):
        solver = cp.Solver("test_add_circuit")
        # 3 nodes 0, 1, 2. Circuit must visit all.
        # x[i] is the successor of i.
        x = [solver.new_int_var(0, 2, f"x{i}") for i in range(3)]
        solver.add_circuit(x)

        def check_single_solution():
            # Rudimentary check: all different and no sub-cycles (implicitly checked
            # by circuit)
            values = [var.value() for var in x]
            self.assertLen(set(values), 3)
            # Check cycle length
            curr = 0
            visited = 0
            for _ in range(3):
                curr = values[curr]
                visited += 1
            self.assertEqual(curr, 0)  # Should return to start
            self.assertEqual(visited, 3)

        count = self._solve_and_check(solver, x, check_single_solution)
        self.assertEqual(count, 2)  # 0->1->2->0, 0->2->1->0

    def test_add_count(self):
        solver = cp.Solver("test_add_count")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        # Count occurrences of value 1.
        count_var = solver.new_int_var(0, 3, "count")
        solver.add_count(variables, 1, count_var)

        def check_single_solution():
            values = [var.value() for var in variables]
            self.assertEqual(values.count(1), count_var.value())

        count = self._solve_and_check(
            solver, variables + [count_var], check_single_solution
        )
        self.assertEqual(count, 27)

    def test_add_cover(self):
        solver = cp.Solver("test_add_cover")
        s1 = solver.new_int_var(0, 5, "s1")
        s2 = solver.new_int_var(0, 5, "s2")
        t1 = solver.new_fixed_duration_interval_var(s1, 2, "t1")
        t2 = solver.new_fixed_duration_interval_var(s2, 3, "t2")
        # target is the convex hull of t1 and t2.
        # As t1 and t2 are not optional, target is also non optional.
        target = solver.new_interval_var(
            start_min=0,
            start_max=5,
            duration_min=0,
            duration_max=10,
            end_min=0,
            end_max=10,
            optional=False,
            name="target",
        )
        solver.add_cover([t1, t2], target)

        def check_single_solution():
            self.assertEqual(target.start_min(), min(s1.value(), s2.value()))
            self.assertEqual(target.end_max(), max(s1.value() + 2, s2.value() + 3))

        count = self._solve_and_check(solver, [s1, s2], check_single_solution)
        self.assertEqual(count, 36)  # 6 * 6

    def test_add_cumulative(self):
        solver = cp.Solver("test_add_cumulative")
        # Just verify it doesn't crash on invocation, hard to verify semantics
        # deeply in small unit test without intervals.
        # But we can try a simple case.
        s0 = solver.new_int_var(0, 2, "s0")
        s1 = solver.new_int_var(0, 2, "s1")
        durations = [2, 2]
        demands = [1, 1]
        capacity = 1
        intervals = [
            solver.new_fixed_duration_interval_var(s0, durations[0], "i0"),
            solver.new_fixed_duration_interval_var(s1, durations[1], "i1"),
        ]

        solver.add_cumulative(intervals, demands, capacity, "cumul")

        # Since capacity is 1 and demands are 1, they cannot overlap.

        def check_single_solution():
            # Intervals are [s0, s0+2) and [s1, s1+2)
            # They must not overlap.
            self.assertTrue(
                s0.value() + 2 <= s1.value() or s1.value() + 2 <= s0.value()
            )

        count = self._solve_and_check(solver, [s0, s1], check_single_solution)
        self.assertEqual(count, 2)

    def test_add_deviation(self):
        solver = cp.Solver("test_add_deviation")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        deviation = solver.new_int_var(0, 10, "dev")
        # deviation = sum |variables[i] - mean| where mean is implied.
        # Actually MakeDeviation(variables, deviation, total_sum)
        # deviation = sum |n * variables[i] - total_sum|
        total_sum = 3  # if mean is 1.
        solver.add_deviation(variables, deviation, total_sum)

        def check_single_solution():
            vals = [var.value() for var in variables]
            calc_dev = sum(abs(3 * val - total_sum) for val in vals)
            self.assertGreaterEqual(deviation.value(), calc_dev)

        count = self._solve_and_check(
            solver, variables + [deviation], check_single_solution
        )
        self.assertEqual(count, 41)

    def test_add_disjunctive_constraint(self):
        solver = cp.Solver("test_add_disjunctive")
        s0 = solver.new_int_var(0, 10, "s0")
        s1 = solver.new_int_var(0, 10, "s1")
        intervals = [
            solver.new_fixed_duration_interval_var(s0, 2, "i0"),
            solver.new_fixed_duration_interval_var(s1, 2, "i1"),
        ]

        solver.add_disjunctive_constraint(intervals, "disjunctive")

        def check_single_solution():
            self.assertTrue(
                s0.value() + 2 <= s1.value() or s1.value() + 2 <= s0.value()
            )

        count = self._solve_and_check(solver, [s0, s1], check_single_solution)
        self.assertEqual(count, 90)

    def test_add_distribute(self):
        solver = cp.Solver("test_add_distribute")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        # Count how many times 0, 1, 2 appear.
        cards = [solver.new_int_var(0, 3, f"c{i}") for i in range(3)]
        solver.add_distribute(variables, cards)

        def check_single_solution():
            vals = [var.value() for var in variables]
            for i in range(3):
                self.assertEqual(vals.count(i), cards[i].value())

        count = self._solve_and_check(solver, variables + cards, check_single_solution)
        self.assertEqual(count, 27)

    def test_add_element_equality(self):
        solver = cp.Solver("test_add_element")
        values = [10, 20, 30]
        index = solver.new_int_var(0, 2, "index")
        target = solver.new_int_var(0, 100, "target")
        solver.add_element_equality(values, index, target)

        def check_single_solution():
            self.assertEqual(values[index.value()], target.value())

        count = self._solve_and_check(solver, [index, target], check_single_solution)
        self.assertEqual(count, 3)

    def test_add_false_constraint(self):
        solver = cp.Solver("test_add_false")
        solver.add_false_constraint()
        count = self._solve_and_check(solver, [], lambda: None)
        self.assertEqual(count, 0)

    def test_add_index_of_constraint(self):
        solver = cp.Solver("test_add_index_of")
        variables = [solver.new_int_var(0, 10, f"v{i}") for i in range(5)]
        index = solver.new_int_var(0, 4, "index")
        target = 5
        # variables[index] == target
        solver.add_index_of_constraint(variables, index, target)

        def check_single_solution():
            self.assertEqual(variables[index.value()].value(), target)

        count = self._solve_and_check(
            solver, variables + [index], check_single_solution
        )
        self.assertEqual(count, 50000)

    def test_add_inverse_permutation(self):
        solver = cp.Solver("test_add_inverse_permutation")
        left = [solver.new_int_var(0, 2, f"l{i}") for i in range(3)]
        right = [solver.new_int_var(0, 2, f"r{i}") for i in range(3)]
        solver.add_inverse_permutation_constraint(left, right)

        def check_single_solution():
            l_vals = [var.value() for var in left]
            r_vals = [var.value() for var in right]
            for i in range(3):
                self.assertEqual(r_vals[l_vals[i]], i)

        count = self._solve_and_check(solver, left + right, check_single_solution)
        self.assertEqual(count, 6)  # 3!

    def test_add_is_between_ct(self):
        solver = cp.Solver("test_add_is_between_ct")
        x = solver.new_int_var(0, 5, "x")
        b = solver.new_int_var(0, 1, "b")
        solver.add_is_between_ct(x, 2, 4, b)

        def check_single_solution():
            self.assertEqual(2 <= x.value() <= 4, bool(b.value()))

        count = self._solve_and_check(solver, [x, b], check_single_solution)
        self.assertEqual(count, 6)

    def test_add_is_equal_ct(self):
        solver = cp.Solver("test_add_is_equal_ct")
        x = solver.new_int_var(0, 2, "x")
        y = solver.new_int_var(0, 2, "y")
        b = solver.new_int_var(0, 1, "b")
        solver.add_is_equal_ct(x, y, b)

        def check_single_solution():
            self.assertEqual(x.value() == y.value(), bool(b.value()))

        count = self._solve_and_check(solver, [x, y, b], check_single_solution)
        self.assertEqual(count, 9)

    def test_add_lexical_less(self):
        solver = cp.Solver("test_add_lexical_less")
        x_vars = [solver.new_int_var(0, 1, f"x{i}") for i in range(2)]
        y_vars = [solver.new_int_var(0, 1, f"y{i}") for i in range(2)]
        solver.add_lexical_less(x_vars, y_vars)

        def check_single_solution():
            vx = [var.value() for var in x_vars]
            vy = [var.value() for var in y_vars]
            self.assertLess(vx, vy)

        count = self._solve_and_check(solver, x_vars + y_vars, check_single_solution)
        self.assertEqual(count, 6)

    def test_add_max_equality(self):
        solver = cp.Solver("test_add_max_equality")
        variables = [solver.new_int_var(0, 5, f"v{i}") for i in range(3)]
        m = solver.new_int_var(0, 5, "max")
        solver.add_max_equality(variables, m)

        def check_single_solution():
            self.assertEqual(max(var.value() for var in variables), m.value())

        count = self._solve_and_check(solver, variables + [m], check_single_solution)
        self.assertEqual(count, 216)

    def test_add_member_ct(self):
        solver = cp.Solver("test_add_member_ct")
        x = solver.new_int_var(0, 10, "x")
        values = [1, 3, 5]
        solver.add_member_ct(x, values)

        def check_single_solution():
            self.assertIn(x.value(), values)

        count = self._solve_and_check(solver, [x], check_single_solution)
        self.assertEqual(count, 3)

    def test_add_min_equality(self):
        solver = cp.Solver("test_add_min_equality")
        variables = [solver.new_int_var(0, 5, f"v{i}") for i in range(3)]
        m = solver.new_int_var(0, 5, "min")
        solver.add_min_equality(variables, m)

        def check_single_solution():
            self.assertEqual(min(var.value() for var in variables), m.value())

        count = self._solve_and_check(solver, variables + [m], check_single_solution)
        self.assertEqual(count, 216)

    def test_add_null_intersect(self):
        solver = cp.Solver("test_add_null_intersect")
        x_vars = [solver.new_int_var(0, 2, f"x{i}") for i in range(2)]
        y_vars = [solver.new_int_var(0, 2, f"y{i}") for i in range(2)]
        solver.add_null_intersect(x_vars, y_vars)

        def check_single_solution():
            vx = set(var.value() for var in x_vars)
            vy = set(var.value() for var in y_vars)
            self.assertTrue(vx.isdisjoint(vy))

        count = self._solve_and_check(solver, x_vars + y_vars, check_single_solution)
        self.assertEqual(count, 18)

    def test_add_pack(self):
        solver = cp.Solver("test_add_pack")
        # 4 items, 2 bins.
        # variables[i] is the bin index for item i.
        variables = [solver.new_int_var(0, 1, f"v{i}") for i in range(4)]
        solver.add_pack(variables, 2)
        # This is mainly creating the Pack object constraint.
        # Just checking it solves.
        count = self._solve_and_check(solver, variables, lambda: None)
        self.assertEqual(count, 16)

    def test_add_weighted_sum_equality(self):
        solver = cp.Solver("test_add_weighted_sum_equality")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        coeffs = [1, 2, 3]
        # 1*x + 2*y + 3*z = 5
        solver.add_weighted_sum_equality(variables, coeffs, 5)

        def check_single_solution():
            self.assertEqual(sum(variables[i].value() * coeffs[i] for i in range(3)), 5)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 3)

    def test_add_sorting_constraint(self):
        solver = cp.Solver("test_sorting")
        variables = [solver.new_int_var(0, 3, f"v{i}") for i in range(3)]
        sorted_vars = [solver.new_int_var(0, 3, f"s{i}") for i in range(3)]
        solver.add_sorting_constraint(variables, sorted_vars)

        def check_single_solution():
            vv = [var.value() for var in variables]
            ss = [var.value() for var in sorted_vars]
            self.assertEqual(sorted(vv), ss)

        count = self._solve_and_check(
            solver, variables + sorted_vars, check_single_solution
        )
        self.assertEqual(count, 64)

    def test_add_sum_equality(self):
        solver = cp.Solver("test_sum_eq")
        variables = [solver.new_int_var(0, 5, f"v{i}") for i in range(3)]
        solver.add_sum_equality(variables, 10)

        def check_single_solution():
            self.assertEqual(sum(var.value() for var in variables), 10)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 21)

    def test_add_true_constraint(self):
        solver = cp.Solver("test_true")
        solver.add_true_constraint()
        count = self._solve_and_check(solver, [], lambda: None)
        self.assertEqual(count, 1)

    def test_add_is_different_ct(self):
        solver = cp.Solver("test_is_diff")
        x = solver.new_int_var(0, 1, "x")
        y = solver.new_int_var(0, 1, "y")
        b = solver.new_int_var(0, 1, "b")
        solver.add_is_different_ct(x, y, b)

        def check_single_solution():
            self.assertEqual(x.value() != y.value(), bool(b.value()))

        count = self._solve_and_check(solver, [x, y, b], check_single_solution)
        self.assertEqual(count, 4)

    def test_add_sum_greater_or_equal(self):
        solver = cp.Solver("test_sum_ge")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        solver.add_sum_greater_or_equal(variables, 5)

        def check_single_solution():
            self.assertGreaterEqual(sum(var.value() for var in variables), 5)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 4)

    def test_add_weighted_sum_greater_or_equal(self):
        solver = cp.Solver("test_scal_ge")
        v0 = solver.new_int_var(0, 2, "v0")
        v1 = solver.new_int_var(0, 2, "v1")
        variables = [v0, v1]
        coeffs = [2, 3]
        solver.add_weighted_sum_greater_or_equal(variables, coeffs, 8)

        def check_single_solution():
            val = v0.value() * 2 + v1.value() * 3
            self.assertGreaterEqual(val, 8)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 2)

    def test_add_temporal_disjunction(self):
        solver = cp.Solver("test_temporal")
        # t1 before t2 or t2 before t1.
        s1 = solver.new_int_var(0, 10, "s1")
        s2 = solver.new_int_var(0, 10, "s2")
        t1 = solver.new_fixed_duration_interval_var(s1, 2, "t1")
        t2 = solver.new_fixed_duration_interval_var(s2, 2, "t2")
        solver.add_temporal_disjunction(t1, t2)

        def check_single_solution():
            # s1+2 <= s2 or s2+2 <= s1
            self.assertTrue(
                s1.value() + 2 <= s2.value() or s2.value() + 2 <= s1.value()
            )

        count = self._solve_and_check(solver, [s1, s2], check_single_solution)
        self.assertEqual(count, 90)

    def test_add_non_overlapping_boxes_constraint(self):
        solver = cp.Solver("test_boxes")
        # 2 boxes.
        x_vars = [solver.new_int_var(0, 5, f"x{i}") for i in range(2)]
        y_vars = [solver.new_int_var(0, 5, f"y{i}") for i in range(2)]
        dx = [2, 2]
        dy = [2, 2]
        solver.add_non_overlapping_boxes_constraint(x_vars, y_vars, dx, dy)

        def check_single_solution():
            x0, x1 = x_vars[0].value(), x_vars[1].value()
            y0, y1 = y_vars[0].value(), y_vars[1].value()
            # Check non overlap
            # left of, right of, above, below
            overlap = not (x0 + 2 <= x1 or x1 + 2 <= x0 or y0 + 2 <= y1 or y1 + 2 <= y0)
            self.assertFalse(overlap)

        count = self._solve_and_check(solver, x_vars + y_vars, check_single_solution)
        self.assertEqual(count, 1040)

    def test_add_lexical_less_or_equal(self):
        solver = cp.Solver("test_lex_le")
        x_vars = [solver.new_int_var(0, 1, f"x{i}") for i in range(2)]
        y_vars = [solver.new_int_var(0, 1, f"y{i}") for i in range(2)]
        solver.add_lexical_less_or_equal(x_vars, y_vars)

        def check_single_solution():
            vx = [var.value() for var in x_vars]
            vy = [var.value() for var in y_vars]
            self.assertLessEqual(vx, vy)

        count = self._solve_and_check(solver, x_vars + y_vars, check_single_solution)
        self.assertEqual(count, 10)

    def test_add_null_intersect_except(self):
        solver = cp.Solver("test_null_exc")
        x = [solver.new_int_var(0, 2, f"x{i}") for i in range(2)]
        y = [solver.new_int_var(0, 2, f"y{i}") for i in range(2)]
        # Intersect is null except for value 0.
        solver.add_null_intersect_except(x, y, 0)

        def check_single_solution():
            vx = set(var.value() for var in x)
            vy = set(var.value() for var in y)
            intersection = vx.intersection(vy)
            intersection.discard(0)
            self.assertEmpty(intersection)

        count = self._solve_and_check(solver, x + y, check_single_solution)
        self.assertEqual(count, 35)

    def test_add_not_member_ct(self):
        solver = cp.Solver("test_not_member")
        x = solver.new_int_var(0, 5, "x")
        solver.add_not_member_ct(x, [1, 3])

        def check_single_solution():
            self.assertNotIn(x.value(), [1, 3])

        count = self._solve_and_check(solver, [x], check_single_solution)
        self.assertEqual(count, 4)

    def test_add_is_member_ct(self):
        solver = cp.Solver("test_is_member")
        x = solver.new_int_var(0, 5, "x")
        b = solver.new_int_var(0, 1, "b")
        solver.add_is_member_ct(x, [1, 3], b)

        def check_single_solution():
            self.assertEqual(x.value() in [1, 3], bool(b.value()))

        count = self._solve_and_check(solver, [x, b], check_single_solution)
        self.assertEqual(count, 6)

    def test_add_sub_circuit(self):
        solver = cp.Solver("test_sub_circuit")
        x = [solver.new_int_var(0, 2, f"x{i}") for i in range(3)]
        solver.add_sub_circuit(x)

        # SubCircuit allows partial circuits (if x[i] == i, it's not in the
        # circuit). But if in circuit, must form a single circuit.

        def check_single_solution():
            # Check that nodes participating (x[i] != i) form a single cycle.
            values = [var.value() for var in x]
            self.assertLen(set(values), 3)

            in_cycle = [i for i, val in enumerate(values) if val != i]
            if not in_cycle:
                return

            start_node = in_cycle[0]
            curr = start_node
            visited = []
            for _ in range(len(in_cycle)):
                curr = values[curr]
                visited.append(curr)
            self.assertEqual(curr, start_node)
            self.assertCountEqual(visited, in_cycle)

        count = self._solve_and_check(solver, x, check_single_solution)
        self.assertEqual(count, 6)

    def test_add_sum_less_or_equal(self):
        solver = cp.Solver("test_sum_le")
        variables = [solver.new_int_var(0, 2, f"v{i}") for i in range(3)]
        solver.add_sum_less_or_equal(variables, 2)

        def check_single_solution():
            self.assertLessEqual(sum(var.value() for var in variables), 2)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 10)

    def test_add_weighted_sum_less_or_equal(self):
        solver = cp.Solver("test_scal_le")
        v0 = solver.new_int_var(0, 2, "v0")
        v1 = solver.new_int_var(0, 2, "v1")
        variables = [v0, v1]
        coeffs = [2, 3]
        solver.add_weighted_sum_less_or_equal(variables, coeffs, 4)

        def check_single_solution():
            val = v0.value() * 2 + v1.value() * 3
            self.assertLessEqual(val, 4)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 4)

    def test_add_path_cumul(self):
        solver = cp.Solver("test_add_path_cumul")
        # 3 nodes.
        nexts = [solver.new_int_var(0, 3, f"n{i}") for i in range(3)]
        active = [solver.new_int_var(1, 1, f"a{i}") for i in range(3)]
        cumuls = [solver.new_int_var(0, 10, f"c{i}") for i in range(4)]
        transits = [solver.new_int_var(1, 1, f"t{i}") for i in range(3)]

        solver.add_path_cumul(nexts, active, cumuls, transits)
        solver.add_circuit(nexts + [solver.new_int_var(0, 0, "back to depot")])
        solver.add(cumuls[0] == 0)

        def check_single_solution():
            n_vals = [var.value() for var in nexts]
            c_vals = [var.value() for var in cumuls]
            cumul = 0
            current = 0
            while True:
                current = n_vals[current]
                if current == 3:
                    break
                cumul += 1
                self.assertEqual(c_vals[current], cumul)

        count = self._solve_and_check(solver, nexts + cumuls, check_single_solution)
        self.assertEqual(count, 2)

    def test_add_interval_var_relation_unary(self):
        solver = cp.Solver("test_unary_interval_relation")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        # t ends after 7. End(t) = s + 5 >= 7 => s >= 2.
        solver.add_interval_var_relation(t, cp.UnaryIntervalRelation.ENDS_AFTER, 7)

        def check_single_solution():
            self.assertGreaterEqual(t.end_min(), 7)

        count = self._solve_and_check(solver, [s], check_single_solution)
        self.assertEqual(count, 9)

    def test_add_interval_var_relation_binary(self):
        solver = cp.Solver("test_binary_interval_relation")
        s1 = solver.new_int_var(0, 10, "s1")
        t1 = solver.new_fixed_duration_interval_var(s1, 5, "t1")
        s2 = solver.new_int_var(0, 10, "s2")
        t2 = solver.new_fixed_duration_interval_var(s2, 5, "t2")
        # t1 starts after t2 end. s1 >= s2 + 5.
        solver.add_interval_var_relation(
            t1, cp.BinaryIntervalRelation.STARTS_AFTER_END, t2
        )

        def check_single_solution():
            self.assertGreaterEqual(s1.value(), s2.value() + 5)

        count = self._solve_and_check(solver, [s1, s2], check_single_solution)
        self.assertEqual(count, 21)

    def test_add_interval_var_relation_binary_delay(self):
        solver = cp.Solver("test_binary_interval_relation_delay")
        s1 = solver.new_int_var(0, 10, "s1")
        t1 = solver.new_fixed_duration_interval_var(s1, 5, "t1")
        s2 = solver.new_int_var(0, 10, "s2")
        t2 = solver.new_fixed_duration_interval_var(s2, 5, "t2")
        # t1 starts after t2 end with delay 2. s1 >= s2 + 5 + 2.
        solver.add_interval_var_relation(
            t1, cp.BinaryIntervalRelation.STARTS_AFTER_END, t2, 2
        )

        def check_single_solution():
            self.assertGreaterEqual(s1.value(), s2.value() + 7)

        count = self._solve_and_check(solver, [s1, s2], check_single_solution)
        self.assertEqual(count, 10)

    def test_int_expr_comparisons(self):
        solver = cp.Solver("test_int_expr_comparisons")
        x = solver.new_int_var(0, 10, "x")
        y = solver.new_int_var(0, 10, "y")

        # x != y
        solver.add(x != y)
        # x >= 3
        solver.add(x >= 3)
        # y <= 8
        solver.add(y <= 8)
        # x > y
        solver.add(x > y)
        # y < 5
        solver.add(y < 5)

        def check_single_solution():
            vx = x.value()
            vy = y.value()
            self.assertNotEqual(vx, vy)
            self.assertGreaterEqual(vx, 3)
            self.assertLessEqual(vy, 8)
            self.assertGreater(vx, vy)
            self.assertLess(vy, 5)

        count = self._solve_and_check(solver, [x, y], check_single_solution)
        self.assertEqual(count, 37)

    def test_int_expr_arithmetic(self):
        solver = cp.Solver("test_int_expr_arithmetic")
        x = solver.new_int_var(1, 10, "x")
        y = solver.new_int_var(1, 10, "y")

        # x - 5 == 2 => x=7
        solver.add((x - 5) == 2)
        # 10 - y == 3 => y=7
        solver.add((10 - y) == 3)

        # (x + y) // 2 == 7
        # (7 + 7) // 2 = 7
        solver.add(((x + y) // 2) == 7)

        # x % 3 == 1 (7 % 3 = 1)
        solver.add((x % 3) == 1)

        # -x + 10 == 3 (-7 + 10 = 3)
        solver.add((-x + 10) == 3)

        # abs(x - 10) == 3 (abs(7-10) = 3)
        solver.add(abs(x - 10) == 3)

        # x.square() == 49
        solver.add(x.square() == 49)

        def check_single_solution():
            self.assertEqual(x.value(), 7)
            self.assertEqual(y.value(), 7)

        count = self._solve_and_check(solver, [x, y], check_single_solution)
        self.assertEqual(count, 1)

    def test_convex_piecewise_expr(self):
        print("test_convex_piecewise_expr")
        solver = cp.Solver("test_convex_piecewise_expr")
        x = solver.new_int_var(-10, 10, "x")
        # early_cost=2, early_date=5, late_date=8, late_cost=3
        # if x <= 5: cost = (5 - x) * 2
        # if 5 < x < 8: cost = 0
        # if x >= 8: cost = (x - 8) * 3
        expr = solver.convex_piecewise_expr(x, 2, 5, 8, 3)

        def check_solution():
            x_val = x.value()
            expr_val = expr.min()
            self.assertEqual(expr_val, expr.max())  # Expr is bound.
            if x_val <= 5:
                self.assertEqual((5 - x_val) * 2, expr_val)
            elif x_val >= 8:
                self.assertEqual((x_val - 8) * 3, expr_val)
            else:
                self.assertEqual(expr_val, 0)

        count = self._solve_and_check(solver, [x], check_solution)
        self.assertEqual(count, 21)

    def test_semi_continuous_expr(self):
        print("test_semi_continuous_expr")
        solver = cp.Solver("test_semi_continuous_expr")
        x = solver.new_int_var(-10, 10, "x")
        # fixed_charge=5, step=2
        # if x <= 0: 0
        # if x > 0: 5 + x * 2
        expr = solver.semi_continuous_expr(x, 5, 2)

        def check_solution():
            x_val = x.value()
            expr_val = expr.min()
            self.assertEqual(expr_val, expr.max())  # Expr is bound.
            if x_val <= 0:
                self.assertEqual(expr_val, 0)
            else:
                self.assertEqual(expr_val, 5 + x_val * 2)

        count = self._solve_and_check(solver, [x], check_solution)
        self.assertEqual(count, 21)

    def test_piecewise_linear_expr(self):
        print("test_piecewise_linear_expr")
        solver = cp.Solver("test_piecewise_linear_expr")
        x = solver.new_int_var(0, 10, "x")
        # Create a simple function: (0, 0) -> (5, 10) -> (10, 5)
        points_x = [0, 5]
        points_y = [0, 10]
        slopes = [2, -1]  # Slope 2 between 0 and 5, Slope -1 after 5
        other_points_x = [5, 10]
        f = pwl.PiecewiseLinearFunction(points_x, points_y, slopes, other_points_x)
        expr = solver.piecewise_linear_expr(x, f)

        def check_solution():
            x_val = x.value()
            expr_val = expr.min()
            self.assertEqual(expr_val, expr.max())  # Expr is bound.
            if x_val <= 5:
                self.assertEqual(expr_val, x_val * 2)
            else:
                self.assertEqual(expr_val, 10 + (x_val - 5) * -1)

        count = self._solve_and_check(solver, [x], check_solution)
        self.assertEqual(count, 11)

    def test_solution_collector(self):
        solver = cp.Solver("test_solution_collector")
        x = solver.new_int_var(0, 10, "x")
        y = solver.new_int_var(0, 10, "y")
        solver.add(x + y == 10)

        collector = solver.all_solution_collector()
        collector.add([x, y])
        collector.add(x + 1)

        db = solver.phase(
            [x, y],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.solve(db, [collector])

        self.assertEqual(collector.solution_count, 11)
        self.assertTrue(collector.has_solution())
        self.assertIsNotNone(collector.last_solution_or_null())
        for i in range(collector.solution_count):
            self.assertEqual(collector.value(i, x) + collector.value(i, y), 10)
            self.assertEqual(collector.value(i, x + 1), collector.value(i, x) + 1)
            self.assertGreaterEqual(collector.wall_time_ms(i), 0)
            self.assertGreaterEqual(collector.branches(i), 0)
            self.assertGreaterEqual(collector.failures(i), 0)
            sol = collector.solution(i)
            self.assertEqual(sol.value(x) + sol.value(y), 10)
        self.assertEqual(
            collector.last_solution_or_null().value(x),
            collector.value(collector.solution_count - 1, x),
        )

    def test_solution_collector_no_solution(self):
        solver = cp.Solver("test_solution_collector_no_solution")
        x = solver.new_int_var(0, 5, "x")
        solver.add(x > 10)

        collector = solver.all_solution_collector()
        collector.add(x)

        db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.solve(db, [collector])

        self.assertEqual(collector.solution_count, 0)
        self.assertFalse(collector.has_solution())
        self.assertIsNone(collector.last_solution_or_null())

    def test_solution_collector_with_assignment(self):
        solver = cp.Solver("test_solution_collector_with_assignment")
        x = solver.new_int_var(0, 5, "x")
        assignment = cp.Assignment(solver)
        assignment.add(x)

        collector = solver.first_solution_collector(assignment)
        db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MAX_VALUE,
        )
        solver.solve(db, [collector])

        self.assertEqual(collector.solution_count, 1)
        self.assertEqual(collector.value(0, x), 5)

    def test_best_value_solution_collector(self):
        solver = cp.Solver("test_best_value_solution_collector")
        x = solver.new_int_var(0, 10, "x")
        y = solver.new_int_var(0, 10, "y")
        solver.add(x + y == 10)

        # Maximize x
        collector = solver.best_value_solution_collector(True)
        collector.add([x, y])
        collector.add_objective(x)

        db = solver.phase(
            [x, y],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.solve(db, [collector])

        self.assertEqual(collector.solution_count, 1)
        self.assertEqual(collector.value(0, x), 10)
        self.assertEqual(collector.value(0, y), 0)
        self.assertEqual(collector.objective_value(0), 10)
        self.assertEqual(collector.objective_value_from_index(0, 0), 10)

    def test_n_best_and_lexicographic_solution_collectors(self):
        solver = cp.Solver("test_n_best_and_lexicographic_solution_collectors")
        x = solver.new_int_var(0, 2, "x")
        y = solver.new_int_var(0, 2, "y")

        n_best = solver.n_best_value_solution_collector(2, True)
        n_best.add([x, y])
        n_best.add_objective(x)

        lex_best = solver.best_lexicographic_value_solution_collector([True, False])
        lex_best.add([x, y])
        lex_best.add_objectives([x, y])

        n_lex_best = solver.n_best_lexicographic_value_solution_collector(
            2, [True, True]
        )
        n_lex_best.add([x, y])
        n_lex_best.add_objectives([x, y])

        db = solver.phase(
            [x, y],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.solve(db, [n_best, lex_best, n_lex_best])

        self.assertEqual(n_best.solution_count, 2)
        self.assertEqual(n_best.objective_value(0), 2)
        self.assertEqual(n_best.objective_value(1), 2)

        # Maximize x (=2), Minimize y (=0)
        self.assertEqual(lex_best.solution_count, 1)
        self.assertEqual(lex_best.value(0, x), 2)
        self.assertEqual(lex_best.value(0, y), 0)
        self.assertEqual(lex_best.objective_value_from_index(0, 0), 2)
        self.assertEqual(lex_best.objective_value_from_index(0, 1), 0)

        # Top 2 maximizing (x, y): (2, 2) and (2, 1)
        self.assertEqual(n_lex_best.solution_count, 2)
        best_pairs = {
            (n_lex_best.value(i, x), n_lex_best.value(i, y)) for i in range(2)
        }
        self.assertEqual(best_pairs, {(2, 2), (2, 1)})

    def test_solution_collector_intervals_and_sequences(self):
        solver = cp.Solver("test_solution_collector_intervals_and_sequences")
        t0 = solver.new_fixed_duration_interval_var(0, 0, 3, False, "t0")
        t1 = solver.new_fixed_duration_interval_var(3, 3, 2, False, "t1")
        t_opt = solver.new_fixed_duration_interval_var(0, 5, 2, True, "t_opt")
        t_opt.set_performed(False)

        disj = solver.add_disjunctive_constraint([t0, t1, t_opt], "disj")
        seq = disj.make_sequence_var()

        collector = solver.first_solution_collector()
        collector.add(t0)
        collector.add([t1, t_opt])
        collector.add(seq)
        collector.add([seq])

        db_seq = solver.phase([seq], cp.SequenceStrategy.SEQUENCE_DEFAULT)
        db_int = solver.phase([t0, t1, t_opt], cp.IntervalStrategy.INTERVAL_DEFAULT)
        solver.solve(solver.compose([db_seq, db_int]), [collector])

        self.assertEqual(collector.solution_count, 1)
        self.assertEqual(collector.start_value(0, t0), 0)
        self.assertEqual(collector.duration_value(0, t0), 3)
        self.assertEqual(collector.end_value(0, t0), 3)
        self.assertEqual(collector.performed_value(0, t0), 1)

        self.assertEqual(collector.start_value(0, t1), 3)
        self.assertEqual(collector.duration_value(0, t1), 2)
        self.assertEqual(collector.end_value(0, t1), 5)
        self.assertEqual(collector.performed_value(0, t1), 1)

        self.assertEqual(collector.performed_value(0, t_opt), 0)

        self.assertEqual(collector.forward_sequence(0, seq), [0, 1])
        self.assertEqual(collector.backward_sequence(0, seq), [])
        self.assertEqual(collector.unperformed(0, seq), [2])

    def test_first_last_solution_collector(self):
        solver = cp.Solver("test_first_last_solution_collector")
        x = solver.new_int_var(0, 10, "x")
        solver.add(x >= 5)

        first_collector = solver.first_solution_collector()
        first_collector.add(x)
        last_collector = solver.last_solution_collector()
        last_collector.add(x)

        db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        solver.solve(db, [first_collector, last_collector])

        self.assertEqual(first_collector.value(0, x), 5)
        self.assertEqual(last_collector.value(0, x), 10)

    def test_optimize_var(self):
        solver = cp.Solver("test_optimize_var")
        x = solver.new_int_var(0, 10, "x")
        obj = solver.maximize(x, 1)

        db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )

        collector = solver.last_solution_collector()
        collector.add(x)

        solver.solve(db, [obj, collector])
        self.assertEqual(collector.value(0, x), 10)

    def test_phase_interval(self):
        solver = cp.Solver("test_phase_interval")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        db = solver.phase([t], cp.IntervalStrategy.INTERVAL_DEFAULT)
        solver.solve(db)

    def test_phase_sequence(self):
        solver = cp.Solver("test_phase_sequence")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        d = solver.add_disjunctive_constraint([t], "d")
        seq = d.make_sequence_var()
        db = solver.phase([seq], cp.SequenceStrategy.SEQUENCE_DEFAULT)
        solver.solve(db)

    def test_add_transition_constraint(self):
        solver = cp.Solver("test_transition")
        # Simple automaton: 0 -(1)-> 1 -(2)-> 2.
        # vars: v0, v1. v0=1, v1=2.
        v0 = solver.new_int_var(0, 5, "v0")
        v1 = solver.new_int_var(0, 5, "v1")
        variables = [v0, v1]
        # Transitions: (state, label, next_state)
        transitions = [
            [0, 1, 1],
            [1, 2, 2],
        ]
        initial_state = 0
        final_states = [2]
        solver.add_transition_constraint(
            variables, transitions, initial_state, final_states
        )

        def check_single_solution():
            self.assertEqual(v0.value(), 1)
            self.assertEqual(v1.value(), 2)

        count = self._solve_and_check(solver, variables, check_single_solution)
        self.assertEqual(count, 1)

    def test_new_fixed_interval(self):
        solver = cp.Solver("test_fixed_interval")
        t = solver.new_fixed_interval(2, 5, "t")
        self.assertEqual(t.start_min(), 2)
        self.assertEqual(t.duration_min(), 5)
        self.assertEqual(t.end_min(), 7)

    def test_new_mirror_interval(self):
        solver = cp.Solver("test_mirror_interval")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        m = solver.new_mirror_interval(t)
        self.assertIsNotNone(m)

    def test_new_interval_relaxed_min(self):
        solver = cp.Solver("test_relaxed_min")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        r = solver.new_interval_relaxed_min(t)
        self.assertIsNotNone(r)

    def test_new_interval_relaxed_max(self):
        solver = cp.Solver("test_relaxed_max")
        s = solver.new_int_var(0, 10, "s")
        t = solver.new_fixed_duration_interval_var(s, 5, "t")
        r = solver.new_interval_relaxed_max(t)
        self.assertIsNotNone(r)

    def test_solve_once(self):
        solver = cp.Solver("test_solve_once")
        x = solver.new_int_var(0, 5, "x")
        db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        once_db = solver.solve_once(db)
        solver.new_search(once_db)
        solutions = []
        while solver.next_solution():
            solutions.append(x.value())
        solver.end_search()
        self.assertEqual(solutions, [0])

        # Verify monitors passed to solve_once bound failures in an infeasible tree.
        y = solver.new_int_var(0, 5, "y")
        z = solver.new_int_var(0, 5, "z")
        solver.add(y + z == 20)
        infeasible_db = solver.phase(
            [y, z],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        fail_limit = solver.limit(
            datetime.timedelta(days=365), sys.maxsize, 3, sys.maxsize
        )
        limited_once_db = solver.solve_once(infeasible_db, [fail_limit])
        self.assertFalse(solver.solve(limited_once_db))
        self.assertLessEqual(solver.num_failures, 5)

    def test_custom_limit(self):
        solver = cp.Solver("test_custom_limit")
        x = [solver.new_int_var(0, 5, f"x{i}") for i in range(6)]
        solver.add_all_different(x)
        db = solver.phase(
            x,
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        checks = 0

        def crossed():
            nonlocal checks
            checks += 1
            return checks > 5

        limit = solver.custom_limit(crossed)
        collector = solver.all_solution_collector()
        collector.add(x)
        solver.solve(db, [limit, collector])
        self.assertTrue(limit.crossed())
        self.assertEqual(checks, 6)
        self.assertLess(collector.solution_count, 720)
        with self.assertRaises(TypeError):
            solver.custom_limit(None)


class IntVarLocalSearchOperatorTest(absltest.TestCase):

    def test_subclass_int_var_local_search_operator(self):
        class MoveOneVar(cp.IntVarLocalSearchOperator):

            def __init__(self, int_vars):
                super().__init__(int_vars)
                self.__index = 0
                self.__up = False

            def one_neighbor(self):
                current_value = self.old_value(self.__index)
                if self.__up:
                    self.set_value(self.__index, current_value + 1)
                    self.__index = (self.__index + 1) % self.size()
                else:
                    self.set_value(self.__index, current_value - 1)
                self.__up = not self.__up
                return True

            def on_start(self):
                pass

        solver = cp.Solver("test_subclass")
        x = solver.new_int_var(0, 10, "x")
        y = solver.new_int_var(0, 10, "y")
        move_one_var = MoveOneVar([x, y])
        self.assertIsNotNone(move_one_var)


class LocalSearchOperatorTest(absltest.TestCase):

    def test_subclass_local_search_operator(self):
        class CustomLSOperator(cp.LocalSearchOperator):

            def next_neighbor(self, unused_delta, unused_deltadelta):
                return False

            def start(self, assignment):
                pass

        solver = cp.Solver("test_subclass_ls")
        x = solver.new_int_var(0, 10, "x")
        op = CustomLSOperator()
        self.assertIsNotNone(op)

        inner_db = solver.phase(
            [x],
            cp.IntVarStrategy.CHOOSE_FIRST_UNBOUND,
            cp.IntValueStrategy.ASSIGN_MIN_VALUE,
        )
        sum_var = solver.new_int_var(0, 10, "sum")
        ls_params = solver.local_search_phase_parameters(sum_var, op, inner_db)
        ls = solver.local_search_phase([x], inner_db, ls_params)
        solver.solve(ls)


if __name__ == "__main__":
    absltest.main()
