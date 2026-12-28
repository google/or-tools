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

"""Tests for visualization.py."""

import datetime

from absl.testing import absltest

from ortools.sat.colab import visualization


class ToDateTest(absltest.TestCase):

    def test_less_than_an_hour(self) -> None:
        self.assertEqual(visualization.ToDate(0), "2016-01-01 6:00:00")
        self.assertEqual(visualization.ToDate(125), "2016-01-01 6:02:05")

    def test_one_hour_or_more_is_a_valid_time(self) -> None:
        self.assertEqual(visualization.ToDate(3600), "2016-01-01 7:00:00")
        self.assertEqual(visualization.ToDate(3725), "2016-01-01 7:02:05")
        for v in (3599, 3600, 86399, 200000):
            datetime.datetime.strptime(visualization.ToDate(v), "%Y-%m-%d %H:%M:%S")


if __name__ == "__main__":
    absltest.main()
