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

"""Tests for remote_http_solve.py that do not need network access."""

import json
from unittest import mock

from absl.testing import absltest

from ortools.math_opt.python import mathopt
from ortools.math_opt.python.ipc import remote_http_solve


def _response(status_code: int, content: bytes) -> mock.MagicMock:
    response = mock.MagicMock()
    response.ok = status_code < 400
    response.status_code = status_code
    response.content = content
    response.text = content.decode()
    return response


class RemoteHttpSolveTest(absltest.TestCase):

    def _solve_with_response(self, response: mock.MagicMock) -> None:
        model = mathopt.Model()
        x = model.add_variable(lb=0.0, ub=1.0)
        model.maximize(x)
        with mock.patch.object(remote_http_solve.requests, "Session") as session:
            session.return_value.post.return_value = response
            remote_http_solve.remote_http_solve(
                model, mathopt.SolverType.GLOP, api_key="key"
            )

    def test_json_error_body(self) -> None:
        body = json.dumps({"error": {"code": 400, "message": "bad model"}})
        with self.assertRaisesRegex(
            remote_http_solve.OptimizationServiceError, "status code 400: bad model"
        ):
            self._solve_with_response(_response(400, body.encode()))

    def test_non_json_error_body(self) -> None:
        # E.g. a proxy or load balancer answering with an HTML page.
        with self.assertRaisesRegex(
            remote_http_solve.OptimizationServiceError, "status code 502"
        ):
            self._solve_with_response(
                _response(502, b"<html><body>502 Bad Gateway</body></html>")
            )

    def test_session_without_deadline(self) -> None:
        session = remote_http_solve.create_optimization_service_session("key", None)
        self.assertEqual(session.headers["X-Goog-Api-Key"], "key")
        self.assertNotIn("X-Server-Timeout", session.headers)
        self.assertNotIn("Keep-Alive", session.headers)

    def test_session_with_deadline(self) -> None:
        session = remote_http_solve.create_optimization_service_session("key", 10.0)
        self.assertEqual(session.headers["Keep-Alive"], "timeout=10.0, max=1")
        self.assertAlmostEqual(float(session.headers["X-Server-Timeout"]), 9.5)


if __name__ == "__main__":
    absltest.main()
