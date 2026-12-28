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

"""Tests for proto_converter.py."""

from absl.testing import absltest, parameterized
from google.protobuf import text_format

from ortools.math_opt import rpc_pb2
from ortools.math_opt.python.ipc import proto_converter


class ConvertRequestTest(parameterized.TestCase):

    def test_plain_request_is_converted(self) -> None:
        request = rpc_pb2.SolveRequest()
        request.parameters.threads = 2
        external_request = proto_converter.convert_request(request)
        self.assertEqual(external_request.parameters.threads, 2)

    @parameterized.parameters(
        ("gscip", "num_solutions: 2"),
        ("gurobi", 'parameters { name: "Threads" value: "2" }'),
        ("glop", "use_dual_simplex: true"),
        ("cp_sat", "num_workers: 2"),
        ("osqp", "rho: 0.5"),
        ("glpk", "compute_unbound_rays_if_possible: true"),
        ("highs", 'int_options { key: "threads" value: 2 }'),
        ("pdlp", "num_threads: 2"),
        ("xpress", 'parameters { name: "THREADS" value: "2" }'),
    )
    def test_solver_specific_parameters_are_rejected(
        self, field: str, value: str
    ) -> None:
        # The external API does not carry these fields: they must be rejected
        # rather than silently dropped from the request.
        request = rpc_pb2.SolveRequest()
        text_format.Parse(f"{field} {{ {value} }}", request.parameters)
        with self.assertRaisesRegex(ValueError, f"SolveParameters.{field}"):
            proto_converter.convert_request(request)


if __name__ == "__main__":
    absltest.main()
