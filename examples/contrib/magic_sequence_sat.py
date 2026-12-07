# Copyright 2018 Gergo Rozner
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http:#www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""Solve the magic sequence problem with the CP-SAT solver."""

from ortools.sat.python import cp_model


def main():
    """Magic sequence problem."""
    n = 20
    values = range(n)

    model = cp_model.CpModel()

    x = [model.new_int_var(0, n, "x%i" % i) for i in values]

    for k in values:
        tmp_array = []
        for i in values:
            tmp_var = model.new_bool_var("")
            model.add(x[i] == k).only_enforce_if(tmp_var)
            model.add(x[i] != k).only_enforce_if(~tmp_var)
            tmp_array.append(tmp_var)
        model.add(sum(tmp_array) == x[k])

    # Redundant constraint.
    model.add(sum(x) == n)

    solver = cp_model.CpSolver()
    # No solution printer, this problem has only 1 solution.
    solver.parameters.log_search_progress = True
    solver.solve(model)
    print(solver.response_stats())
    for k in values:
        print("x[%i] = %i " % (k, solver.value(x[k])), end="")
    print()


if __name__ == "__main__":
    main()
