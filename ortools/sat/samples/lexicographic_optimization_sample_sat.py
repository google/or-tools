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

"""Code sample that optimizes two objectives in lexicographic order."""

# [START program]
from ortools.sat.python import cp_model


def lexicographic_optimization_sample_sat():
    """Maximizes a first objective, then a second one without degrading it."""
    # Creates the model.
    # [START model]
    model = cp_model.CpModel()
    # [END model]

    # Creates the variables.
    # [START variables]
    x = model.new_int_var(0, 10, "x")
    y = model.new_int_var(0, 10, "y")
    z = model.new_int_var(0, 10, "z")
    # [END variables]

    # Creates the constraints.
    # [START constraints]
    model.add(x + y + z <= 15)
    model.add(x - y <= 2)
    # [END constraints]

    # Solves with the first objective.
    # [START first_solve]
    first_objective = x + y + z
    model.maximize(first_objective)
    solver = cp_model.CpSolver()
    status = solver.solve(model)
    if status != cp_model.OPTIMAL:
        print(f"Status = {solver.status_name(status)}")
        return
    first_value = round(solver.objective_value)
    print(f"First objective = {first_value}")
    print(f"  x={solver.value(x)} y={solver.value(y)} z={solver.value(z)}")
    # [END first_solve]

    # Keeps the first objective at its optimal value.
    # [START fix_objective]
    model.add(first_objective == first_value)
    # [END fix_objective]

    # The first solution is feasible for the new model: uses it as a hint.
    # [START hint]
    model.clear_hints()
    for var in [x, y, z]:
        model.add_hint(var, solver.value(var))
    # [END hint]

    # Solves with the second objective. It replaces the first one.
    # [START second_solve]
    model.maximize(2 * x + z)
    status = solver.solve(model)
    if status != cp_model.OPTIMAL:
        print(f"Status = {solver.status_name(status)}")
        return
    print(f"Second objective = {round(solver.objective_value)}")
    print(f"  x={solver.value(x)} y={solver.value(y)} z={solver.value(z)}")
    # [END second_solve]


lexicographic_optimization_sample_sat()
# [END program]
