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

"""knapsack_solver unittest file."""

from absl.testing import absltest

from ortools.algorithms.python import knapsack_solver


class PyWrapAlgorithmsKnapsackSolverTest(absltest.TestCase):

    def RealSolve(self, profits, weights, capacities, solver_type, use_reduction):
        solver = knapsack_solver.KnapsackSolver(solver_type, "solver")
        solver.set_use_reduction(use_reduction)
        solver.init(profits, weights, capacities)
        profit = solver.solve()

        return profit

    def SolveKnapsackProblemUsingSpecificSolver(
        self, profits, weights, capacities, solver_type
    ):
        result_when_reduction = self.RealSolve(
            profits, weights, capacities, solver_type, True
        )
        result_when_no_reduction = self.RealSolve(
            profits, weights, capacities, solver_type, False
        )

        if result_when_reduction == result_when_no_reduction:
            return result_when_reduction
        else:
            return self._invalid_solution

    def SolveKnapsackProblem(self, profits, weights, capacities):
        self._invalid_solution = -1
        max_number_of_items_for_brute_force = 15
        max_number_of_items_for_divide_and_conquer = 32
        max_number_of_items_for_64_items_solver = 64
        number_of_items = len(profits)
        # This test is ran as size = 'small. To be fast enough, the dynamic
        # programming solver should be limited to instances with capacities smaller
        # than 10^6.
        max_capacity_for_dynamic_programming_solver = 1000000
        generic_profit = self.SolveKnapsackProblemUsingSpecificSolver(
            profits,
            weights,
            capacities,
            knapsack_solver.SolverType.KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER,
        )

        if generic_profit == self._invalid_solution:
            return self._invalid_solution

        # Disabled due to ASAN raising a runtime error:
        # outside the range of representable values of type 'int'
        #    cbc_profit = self.SolveKnapsackProblemUsingSpecificSolver(
        #        profits,
        #        weights,
        #        capacities,
        #        knapsack_solver.SolverType.
        #        KNAPSACK_MULTIDIMENSION_CBC_MIP_SOLVER)
        #    if cbc_profit != generic_profit:
        #      return self._invalid_solution

        try:
            scip_profit = self.SolveKnapsackProblemUsingSpecificSolver(
                profits,
                weights,
                capacities,
                knapsack_solver.SolverType.KNAPSACK_MULTIDIMENSION_SCIP_MIP_SOLVER,
            )
            if scip_profit != generic_profit:
                return self._invalid_solution
        except AttributeError:
            print("SCIP support not compiled in")

        if len(weights) > 1:
            return generic_profit

        if number_of_items <= max_number_of_items_for_brute_force:
            brute_force_profit = self.SolveKnapsackProblemUsingSpecificSolver(
                profits,
                weights,
                capacities,
                knapsack_solver.SolverType.KNAPSACK_BRUTE_FORCE_SOLVER,
            )
            if brute_force_profit != generic_profit:
                return self._invalid_solution

        if number_of_items <= max_number_of_items_for_64_items_solver:
            items64_profit = self.SolveKnapsackProblemUsingSpecificSolver(
                profits,
                weights,
                capacities,
                knapsack_solver.SolverType.KNAPSACK_64ITEMS_SOLVER,
            )
            if items64_profit != generic_profit:
                return self._invalid_solution

        if capacities[0] <= max_capacity_for_dynamic_programming_solver:
            dynamic_programming_profit = self.SolveKnapsackProblemUsingSpecificSolver(
                profits,
                weights,
                capacities,
                knapsack_solver.SolverType.KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER,
            )
            if dynamic_programming_profit != generic_profit:
                return self._invalid_solution

        if number_of_items <= max_number_of_items_for_divide_and_conquer:
            divide_and_conquer_profit = self.SolveKnapsackProblemUsingSpecificSolver(
                profits,
                weights,
                capacities,
                knapsack_solver.SolverType.KNAPSACK_DIVIDE_AND_CONQUER_SOLVER,
            )
            if divide_and_conquer_profit != generic_profit:
                return self._invalid_solution

        return generic_profit

    def testSolveOneDimension(self):
        profits = [1, 2, 3, 4, 5, 6, 7, 8, 9]
        weights = [[1, 2, 3, 4, 5, 6, 7, 8, 9]]
        capacities = [34]
        optimal_profit = 34
        profit = self.SolveKnapsackProblem(profits, weights, capacities)
        self.assertEqual(optimal_profit, profit)

    def testSolveTwoDimensions(self):
        profits = [1, 2, 3, 4, 5, 6, 7, 8, 9]
        weights = [[1, 2, 3, 4, 5, 6, 7, 8, 9], [1, 1, 1, 1, 1, 1, 1, 1, 1]]
        capacities = [34, 4]
        optimal_profit = 30
        profit = self.SolveKnapsackProblem(profits, weights, capacities)
        self.assertEqual(optimal_profit, profit)

    def testSolveBigOneDimension(self):
        profits = [
            360,
            83,
            59,
            130,
            431,
            67,
            230,
            52,
            93,
            125,
            670,
            892,
            600,
            38,
            48,
            147,
            78,
            256,
            63,
            17,
            120,
            164,
            432,
            35,
            92,
            110,
            22,
            42,
            50,
            323,
            514,
            28,
            87,
            73,
            78,
            15,
            26,
            78,
            210,
            36,
            85,
            189,
            274,
            43,
            33,
            10,
            19,
            389,
            276,
            312,
        ]
        weights = [
            [
                7,
                0,
                30,
                22,
                80,
                94,
                11,
                81,
                70,
                64,
                59,
                18,
                0,
                36,
                3,
                8,
                15,
                42,
                9,
                0,
                42,
                47,
                52,
                32,
                26,
                48,
                55,
                6,
                29,
                84,
                2,
                4,
                18,
                56,
                7,
                29,
                93,
                44,
                71,
                3,
                86,
                66,
                31,
                65,
                0,
                79,
                20,
                65,
                52,
                13,
            ]
        ]
        capacities = [850]
        optimal_profit = 7534
        profit = self.SolveKnapsackProblem(profits, weights, capacities)
        self.assertEqual(optimal_profit, profit)

    def testInvalidInputsRaiseExceptions(self):
        solver = knapsack_solver.KnapsackSolver(
            knapsack_solver.SolverType.KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER,
            "solver",
        )
        with self.assertRaises(ValueError):
            solver.solve()
        with self.assertRaises(IndexError):
            solver.best_solution_contains(10**6)
        with self.assertRaises(ValueError):
            solver.init([1, 2], [[1]], [5])
        with self.assertRaises(ValueError):
            solver.init([1], [[1], [1]], [5])
        with self.assertRaises(ValueError):
            solver.init([1], [[1]], [-1])
        with self.assertRaises(ValueError):
            solver.init([1], [[-1]], [5])

        dp = knapsack_solver.KnapsackSolver(
            knapsack_solver.SolverType.KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER,
            "dp",
        )
        with self.assertRaises(ValueError):
            dp.init([1], [[1]], [-1])
        with self.assertRaises(ValueError):
            dp.init([1], [[1], [1]], [5, 5])

        bf = knapsack_solver.KnapsackSolver(
            knapsack_solver.SolverType.KNAPSACK_BRUTE_FORCE_SOLVER,
            "bf",
        )
        with self.assertRaises(ValueError):
            bf.init([1] * 31, [[1] * 31], [10])

        s64 = knapsack_solver.KnapsackSolver(
            knapsack_solver.SolverType.KNAPSACK_64ITEMS_SOLVER,
            "s64",
        )
        with self.assertRaises(ValueError):
            s64.init([1] * 65, [[1] * 65], [10])

        solver.init([10, 20], [[1, 2]], [2])
        with self.assertRaises(ValueError):
            solver.best_solution_contains(0)
        self.assertEqual(solver.solve(), 20)
        self.assertFalse(solver.best_solution_contains(0))
        self.assertTrue(solver.best_solution_contains(1))
        with self.assertRaises(IndexError):
            solver.best_solution_contains(-1)
        with self.assertRaises(IndexError):
            solver.best_solution_contains(2)
        with self.assertRaises(IndexError):
            solver.best_solution_contains(10**6)

        with self.assertRaises(ValueError):
            solver.init([-1, -6], [[1, 3]], [2])
        with self.assertRaises(ValueError):
            solver.init([1 << 53, 1], [[1, 0]], [0])
        with self.assertRaises(ValueError):
            solver.init([10], [], [])
        with self.assertRaises(ValueError):
            s64.init([1, 2, 3], [[1 << 62, 1 << 61, 1 << 61]], [1 << 62])
        with self.assertRaises(ValueError):
            dp.init([1], [[1]], [10**9])
        with self.assertRaises(ValueError):
            solver.set_time_limit(-1.0)
        with self.assertRaises(ValueError):
            solver.set_time_limit(float("nan"))

        solver.init([1 << 51, 1 << 51], [[1, 1 << 60]], [1 << 59])
        self.assertEqual(solver.solve(), 1 << 51)

        solver.set_use_reduction(True)
        solver.init(
            [
                2748779069442,
                2814749767106560,
                2817498546176003,
                2817498546176003,
                1,
            ],
            [[
                1125899906843443,
                1152921504606847103,
                1155173304420533989,
                1155173304420533989,
                1155173304420533989,
            ]],
            [1155173304420533989],
        )
        self.assertEqual(solver.solve(), 2817498546176003)

        s64.set_use_reduction(False)
        s64.init([100, 2, 1], [[1, 98, 49]], [50])
        self.assertEqual(s64.solve(), 101)
        self.assertTrue(s64.best_solution_contains(0))
        self.assertFalse(s64.best_solution_contains(1))
        self.assertTrue(s64.best_solution_contains(2))

        s64.set_use_reduction(False)
        s64.init([], [[]], [10])
        self.assertEqual(s64.solve(), 0)
        self.assertTrue(s64.is_solution_optimal())

        solver.set_use_reduction(False)
        solver.init([10, 20], [[1, 2]], [2])
        self.assertEqual(solver.solve(), 20)
        solver.set_use_reduction(True)
        self.assertFalse(solver.best_solution_contains(0))
        self.assertTrue(solver.best_solution_contains(1))


if __name__ == "__main__":
    absltest.main()
