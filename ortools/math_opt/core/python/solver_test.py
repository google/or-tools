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

import sys
import threading
from collections.abc import Callable, Sequence
from typing import Optional

from absl.testing import absltest, parameterized
from pybind11_abseil import status

from ortools.math_opt import (callback_pb2, model_parameters_pb2, model_pb2,
                              model_update_pb2, parameters_pb2, result_pb2)
from ortools.math_opt.core.python import solver
from ortools.math_opt.elemental.python import cpp_elemental, enums
from ortools.math_opt.python.elemental import elemental as elemental_lib
from ortools.util.python import pybind_solve_interrupter


def _build_simple_model() -> model_pb2.ModelProto:
    model = model_pb2.ModelProto()
    model.variables.ids.append(0)
    model.variables.lower_bounds.append(1.0)
    model.variables.upper_bounds.append(2.0)
    model.variables.integers.append(False)
    model.variables.names.append("x")
    model.objective.maximize = True
    model.objective.linear_coefficients.ids.append(0)
    model.objective.linear_coefficients.values.append(1.0)
    return model


def _solve_model(
    model: model_pb2.ModelProto,
    *,
    use_solver_class: bool,
    solver_type: parameters_pb2.SolverTypeProto = parameters_pb2.SOLVER_TYPE_GLOP,
    solver_initializer: parameters_pb2.SolverInitializerProto = parameters_pb2.SolverInitializerProto(),
    parameters: parameters_pb2.SolveParametersProto = parameters_pb2.SolveParametersProto(),
    model_parameters: model_parameters_pb2.ModelSolveParametersProto = model_parameters_pb2.ModelSolveParametersProto(),
    message_callback: Optional[Callable[[Sequence[str]], None]] = None,
    callback_registration: callback_pb2.CallbackRegistrationProto = callback_pb2.CallbackRegistrationProto(),
    user_cb: Optional[
        Callable[[callback_pb2.CallbackDataProto], callback_pb2.CallbackResultProto]
    ] = None,
    interrupter: Optional[pybind_solve_interrupter.PySolveInterrupter] = None,
) -> result_pb2.SolveResultProto:
    """Convenience function for both types of solve with parameter defaults."""
    if use_solver_class:
        pybind_solver = solver.new(
            solver_type,
            model,
            solver_initializer,
        )
        return pybind_solver.solve(
            parameters,
            model_parameters,
            message_callback,
            callback_registration,
            user_cb,
            interrupter,
        )
    else:
        return solver.solve(
            model,
            solver_type,
            solver_initializer,
            parameters,
            model_parameters,
            message_callback,
            callback_registration,
            user_cb,
            interrupter,
        )


def _solve_with_solver(
    pybind_solver: solver.Solver,
) -> result_pb2.SolveResultProto:
    """Calls `pybind_solver.solve()` with default parameters."""
    return pybind_solver.solve(
        parameters_pb2.SolveParametersProto(),
        model_parameters_pb2.ModelSolveParametersProto(),
        None,
        callback_pb2.CallbackRegistrationProto(),
        None,
        None,
    )


def _build_simple_elemental() -> elemental_lib.Elemental:
    """Returns a CppElemental equivalent to `_build_simple_model()`."""
    return cpp_elemental.CppElemental.from_model_proto(_build_simple_model())


def _new_solver_from_elemental(
    elemental: elemental_lib.Elemental,
) -> solver.Solver:
    """Calls `solver.new_from_elemental()` with default parameters."""
    return solver.new_from_elemental(
        solver_type=parameters_pb2.SOLVER_TYPE_GLOP,
        elemental=elemental,
        remove_names=False,
        solver_initializer=parameters_pb2.SolverInitializerProto(),
    )


class PybindSolverTest(parameterized.TestCase):

    def tearDown(self):
        super().tearDown()
        self.assertEqual(solver.debug_num_solver(), 0)

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_valid_solve(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        result = _solve_model(model, use_solver_class=use_solver_class)
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_OPTIMAL
        )
        self.assertTrue(result.solutions)
        self.assertAlmostEqual(result.solutions[0].primal_solution.objective_value, 2.0)

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_valid_solve_elemental(self, use_solver_class: bool) -> None:
        elemental = _build_simple_elemental()
        if use_solver_class:
            result = _solve_with_solver(_new_solver_from_elemental(elemental))
        else:
            result = solver.solve_elemental(
                elemental=elemental,
                remove_names=False,
                solver_type=parameters_pb2.SOLVER_TYPE_GLOP,
                solver_initializer=parameters_pb2.SolverInitializerProto(),
                parameters=parameters_pb2.SolveParametersProto(),
                model_parameters=model_parameters_pb2.ModelSolveParametersProto(),
                message_callback=None,
                callback_registration=callback_pb2.CallbackRegistrationProto(),
                user_cb=None,
                interrupter=None,
            )
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_OPTIMAL
        )
        self.assertAlmostEqual(result.termination.objective_bounds.primal_bound, 2.0)

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_invalid_input_throws_error(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        # Add invalid variable id to cause MathOpt model validation error.
        model.objective.linear_coefficients.ids.append(7)
        model.objective.linear_coefficients.values.append(2.0)
        if sys.platform in ("darwin", "win32"):
            with self.assertRaisesRegex(RuntimeError, "id 7 not found"):
                _solve_model(model, use_solver_class=use_solver_class)
        else:
            with self.assertRaisesRegex(status.StatusNotOk, "id 7 not found"):
                _solve_model(model, use_solver_class=use_solver_class)

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_solve_interrupter_interrupts_solve(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        interrupter = pybind_solve_interrupter.PySolveInterrupter()
        interrupter.interrupt()
        result = _solve_model(
            model, use_solver_class=use_solver_class, interrupter=interrupter
        )
        self.assertEqual(
            result.termination.reason,
            result_pb2.TERMINATION_REASON_NO_SOLUTION_FOUND,
        )
        self.assertEqual(result.termination.limit, result_pb2.LIMIT_INTERRUPTED)

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_message_callback_is_invoked(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        messages = []
        # Message callback extends `messages` with solver output.
        _solve_model(
            model,
            use_solver_class=use_solver_class,
            parameters=parameters_pb2.SolveParametersProto(
                enable_output=True, threads=1
            ),
            message_callback=messages.extend,
        )
        self.assertIn("status:", "\n".join(messages))

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_user_callback_is_invoked(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        solution_values = []
        mutex = threading.Lock()

        # Callback stores solution values found during solve in `solution_values`.
        def collect_solution_values_user_callback(
            cb_data: callback_pb2.CallbackDataProto,
        ) -> callback_pb2.CallbackResultProto:
            with mutex:
                assert cb_data.event == callback_pb2.CALLBACK_EVENT_MIP_SOLUTION
                solution_values.extend(cb_data.primal_solution_vector.values)
                return callback_pb2.CallbackResultProto()

        # This implicitly tests that the GIL is released, since the solve below can
        # deadlock otherwise.
        result = _solve_model(
            model,
            use_solver_class=use_solver_class,
            solver_type=parameters_pb2.SOLVER_TYPE_CP_SAT,
            callback_registration=callback_pb2.CallbackRegistrationProto(
                request_registration=[callback_pb2.CALLBACK_EVENT_MIP_SOLUTION]
            ),
            user_cb=collect_solution_values_user_callback,
        )
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_OPTIMAL
        )
        # `solution_values` should at least contain the optimal value 2.0.
        self.assertContainsSubset(solution_values, [2.0])

    @parameterized.named_parameters(
        dict(testcase_name="without_solver", use_solver_class=False),
        dict(testcase_name="with_solver", use_solver_class=True),
    )
    def test_solution_hint_is_used(self, use_solver_class: bool) -> None:
        model = _build_simple_model()
        solution_hint = model_parameters_pb2.SolutionHintProto()
        solution_hint.variable_values.ids.append(0)
        solution_hint.variable_values.values.append(1.0)
        # Limit the solver so that it does not find a solution other than provided.
        result = _solve_model(
            model,
            use_solver_class=use_solver_class,
            solver_type=parameters_pb2.SOLVER_TYPE_GSCIP,
            parameters=parameters_pb2.SolveParametersProto(
                node_limit=0,
                heuristics=parameters_pb2.EMPHASIS_OFF,
                presolve=parameters_pb2.EMPHASIS_OFF,
            ),
            model_parameters=model_parameters_pb2.ModelSolveParametersProto(
                solution_hints=[solution_hint]
            ),
        )
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_FEASIBLE
        )
        self.assertTrue(result.solutions)
        self.assertAlmostEqual(result.solutions[0].primal_solution.objective_value, 1.0)

    def test_debug_num_solver(self) -> None:
        self.assertEqual(solver.debug_num_solver(), 0)
        pybind_solver = solver.new(
            parameters_pb2.SOLVER_TYPE_GLOP,
            model_pb2.ModelProto(),
            parameters_pb2.SolverInitializerProto(),
        )
        self.assertEqual(solver.debug_num_solver(), 1)
        del pybind_solver
        self.assertEqual(solver.debug_num_solver(), 0)

    @parameterized.named_parameters(
        dict(testcase_name="proto", use_elemental=False),
        dict(testcase_name="elemental", use_elemental=True),
    )
    def test_incremental_solver_update(self, use_elemental: bool) -> None:
        # Both branches create a solver for the simple model, and a function that
        # raises the upper bound of the variable to 2.5 in the solver.
        if use_elemental:
            elemental = _build_simple_elemental()
            diff_id = elemental.add_diff()
            incremental_solver = _new_solver_from_elemental(elemental)

            def update_solver() -> bool:
                elemental.set_attr(enums.DoubleAttr1.VARIABLE_UPPER_BOUND, (0,), 2.5)
                return incremental_solver.update_from_elemental(
                    elemental=elemental, diff_id=diff_id, remove_names=False
                )

        else:
            incremental_solver = solver.new(
                parameters_pb2.SOLVER_TYPE_GLOP,
                _build_simple_model(),
                parameters_pb2.SolverInitializerProto(),
            )

            def update_solver() -> bool:
                update = model_update_pb2.ModelUpdateProto()
                update.variable_updates.upper_bounds.ids.append(0)
                update.variable_updates.upper_bounds.values.append(2.5)
                return incremental_solver.update(update)

        result = _solve_with_solver(incremental_solver)
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_OPTIMAL
        )
        self.assertAlmostEqual(result.termination.objective_bounds.primal_bound, 2.0)
        self.assertTrue(update_solver())
        result = _solve_with_solver(incremental_solver)
        self.assertEqual(
            result.termination.reason, result_pb2.TERMINATION_REASON_OPTIMAL
        )
        self.assertAlmostEqual(result.termination.objective_bounds.primal_bound, 2.5)

    def test_update_from_elemental_does_not_advance_diff(self) -> None:
        elemental = _build_simple_elemental()
        diff_id = elemental.add_diff()
        incremental_solver = _new_solver_from_elemental(elemental)

        # No changes: this is a no-op that returns True.
        self.assertTrue(
            incremental_solver.update_from_elemental(
                elemental=elemental, diff_id=diff_id, remove_names=False
            )
        )

        elemental.set_attr(enums.DoubleAttr1.VARIABLE_UPPER_BOUND, (0,), 2.5)
        self.assertTrue(
            incremental_solver.update_from_elemental(
                elemental=elemental, diff_id=diff_id, remove_names=False
            )
        )
        # The caller is responsible for advancing the diff.
        self.assertIsNotNone(elemental.export_model_update(diff_id))

    def test_update_from_elemental_invalid_diff(self) -> None:
        elemental = _build_simple_elemental()
        incremental_solver = _new_solver_from_elemental(elemental)
        with self.assertRaisesRegex(status.StatusNotOk, "no diff with id: 17"):
            incremental_solver.update_from_elemental(
                elemental=elemental, diff_id=17, remove_names=False
            )

    def test_compute_infeasible_subsystem_elemental_unsupported(self) -> None:
        elemental = _build_simple_elemental()
        # GLOP does not support computing infeasible subsystems; this checks that
        # the call reaches the solver.
        with self.assertRaisesRegex(status.StatusNotOk, "GLOP"):
            solver.compute_infeasible_subsystem_elemental(
                elemental=elemental,
                remove_names=False,
                solver_type=parameters_pb2.SOLVER_TYPE_GLOP,
                solver_initializer=parameters_pb2.SolverInitializerProto(),
                parameters=parameters_pb2.SolveParametersProto(),
                message_callback=None,
                interrupter=None,
            )


if __name__ == "__main__":
    # Use absltest.main() rather than absltest.main(): the latter exits with
    # os._exit(), which loses the C++ coverage data of the solver extension, so
    # the lines of solver.cc covered only by this test are reported as uncovered.
    absltest.main()
