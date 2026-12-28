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

"""Tests for solve.py."""

from absl.testing import absltest

from ortools.math_opt.python import model, parameters, solve


class IncrementalSolverTest(absltest.TestCase):

    def test_close_removes_update_tracker(self) -> None:
        mod = model.Model()
        x = mod.add_variable(lb=0.0, ub=1.0)
        mod.maximize(x)
        incremental_solver = solve.IncrementalSolver(mod, parameters.SolverType.GLOP)
        tracker = incremental_solver._update_tracker  # pylint: disable=protected-access
        incremental_solver.close()
        # The tracker must already be gone, so removing it again fails.
        with self.assertRaises(ValueError):
            mod.remove_update_tracker(tracker)

    def test_context_manager_removes_update_tracker(self) -> None:
        mod = model.Model()
        x = mod.add_variable(lb=0.0, ub=1.0)
        mod.maximize(x)
        with solve.IncrementalSolver(
            mod, parameters.SolverType.GLOP
        ) as incremental_solver:
            incremental_solver.solve()
            tracker = incremental_solver._update_tracker  # pylint: disable=protected-access
        with self.assertRaises(ValueError):
            mod.remove_update_tracker(tracker)


if __name__ == "__main__":
    absltest.main()
