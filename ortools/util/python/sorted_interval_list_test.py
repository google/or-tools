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

import copy

from absl.testing import absltest

from ortools.util.python import sorted_interval_list as sil


class SortedIntervalListTest(absltest.TestCase):

    def testEmptyDomain(self):
        empty_domain = sil.Domain.empty()
        self.assertEqual(0, empty_domain.size())
        self.assertTrue(empty_domain.is_empty())
        self.assertEqual(str(empty_domain), "[]")

    def testCtorAndGetter(self):
        bool_domain = sil.Domain(0, 1)
        self.assertEqual(2, bool_domain.size())
        self.assertEqual(0, bool_domain.min())
        self.assertEqual(1, bool_domain.max())
        self.assertFalse(bool_domain.is_empty())
        self.assertEqual(str(bool_domain), "[0,1]")

    def testFromValues(self):
        domain = sil.Domain.from_values([1, 3, -5, 5])
        self.assertEqual(4, domain.size())
        self.assertEqual(-5, domain.min())
        self.assertEqual(5, domain.max())
        self.assertEqual([-5, -5, 1, 1, 3, 3, 5, 5], domain.flattened_intervals())
        self.assertTrue(domain.contains(1))
        self.assertFalse(domain.contains(0))

    def testFromIntervals(self):
        domain = sil.Domain.from_intervals([[2, 4], [-2, 0]])
        self.assertEqual(6, domain.size())
        self.assertEqual(-2, domain.min())
        self.assertEqual(4, domain.max())
        self.assertEqual([-2, 0, 2, 4], domain.flattened_intervals())

    def testFromFlatIntervals(self):
        domain = sil.Domain.from_flat_intervals([2, 4, -2, 0])
        self.assertEqual(6, domain.size())
        self.assertEqual(-2, domain.min())
        self.assertEqual(4, domain.max())
        self.assertEqual([-2, 0, 2, 4], domain.flattened_intervals())

    def testLeOrGe(self):
        ge_domain = sil.Domain.greater_or_equal(3)
        self.assertEqual(3, ge_domain.min())
        self.assertEqual(9223372036854775807, ge_domain.max())

        le_domain = sil.Domain.lower_or_equal(5)
        self.assertEqual(-9223372036854775808, le_domain.min())
        self.assertEqual(5, le_domain.max())

    def testNegation(self):
        domain = sil.Domain(5, 20)
        self.assertEqual([-20, -5], domain.negation().flattened_intervals())

    def testUnion(self):
        d1 = sil.Domain(0, 5)
        d2 = sil.Domain(10, 15)
        d3 = d1.union_with(d2)
        self.assertEqual([0, 5], d1.flattened_intervals())
        self.assertEqual([10, 15], d2.flattened_intervals())
        self.assertEqual([0, 5, 10, 15], d3.flattened_intervals())

    def testIntersection(self):
        d1 = sil.Domain(0, 10)
        d2 = sil.Domain(5, 15)
        d3 = d1.intersection_with(d2)
        self.assertEqual([0, 10], d1.flattened_intervals())
        self.assertEqual([5, 15], d2.flattened_intervals())
        self.assertEqual([5, 10], d3.flattened_intervals())

    def testAddition(self):
        d1 = sil.Domain(0, 5)
        d2 = sil.Domain(10, 15)
        d3 = d1.addition_with(d2)
        self.assertEqual([0, 5], d1.flattened_intervals())
        self.assertEqual([10, 15], d2.flattened_intervals())
        self.assertEqual([10, 20], d3.flattened_intervals())

    def testContinuousMultiplicationByCoeff(self):
        d1 = sil.Domain(0, 5)
        d2 = d1.continuous_multiplication_by(2)
        self.assertEqual([0, 5], d1.flattened_intervals())
        self.assertEqual([0, 10], d2.flattened_intervals())

    def testContinuousMultiplicationByDomain(self):
        d1 = sil.Domain(0, 5)
        d2 = sil.Domain(1, 2)
        d3 = d1.continuous_multiplication_by(d2)
        self.assertEqual([0, 5], d1.flattened_intervals())
        self.assertEqual([1, 2], d2.flattened_intervals())
        self.assertEqual([0, 10], d3.flattened_intervals())

    def testDivisionBy(self):
        d1 = sil.Domain(0, 10)
        d2 = d1.division_by(2)
        self.assertEqual([0, 10], d1.flattened_intervals())
        self.assertEqual([0, 5], d2.flattened_intervals())

    def testDivisionBySuperset(self):
        d1 = sil.Domain(0, 10)
        d2 = sil.Domain(2, 3)
        d3 = d1.division_by_superset(d2)
        self.assertEqual([0, 10], d1.flattened_intervals())
        self.assertEqual([2, 3], d2.flattened_intervals())
        self.assertEqual([0, 5], d3.flattened_intervals())

    def testComplement(self):
        d1 = sil.Domain(-9223372036854775808, 5)
        d2 = d1.complement()
        self.assertEqual([-9223372036854775808, 5], d1.flattened_intervals())
        self.assertEqual([6, 9223372036854775807], d2.flattened_intervals())

    def testOverlapsWith(self):
        self.assertTrue(sil.Domain(0, 4).overlaps_with(sil.Domain(0, 4)))
        self.assertFalse(sil.Domain(0, 2).overlaps_with(sil.Domain(3, 5)))
        self.assertFalse(
            sil.Domain.from_values([1, 3, 5]).overlaps_with(
                sil.Domain.from_values([0, 2, 4])
            )
        )
        self.assertTrue(
            sil.Domain.from_values([1, 2, 3, 5]).overlaps_with(
                sil.Domain.from_values([0, 2, 4])
            )
        )

    def testPositiveModuloBySuperset(self):
        d1 = sil.Domain(1, 10)
        d2 = sil.Domain(2, 3)
        d3 = d1.positive_modulo_by_superset(d2)
        self.assertEqual([1, 10], d1.flattened_intervals())
        self.assertEqual([2, 3], d2.flattened_intervals())
        self.assertEqual([0, 2], d3.flattened_intervals())

    def testValueAt(self):
        d = sil.Domain.from_flat_intervals([1, 3])
        self.assertEqual(d.value_at_or_after(0), 1)
        self.assertEqual(d.value_at_or_before(4), 3)

    def testValues(self):
        d = sil.Domain.from_flat_intervals([-1, 2, 4, 5])
        self.assertEqual(d.values(), [-1, 0, 1, 2, 4, 5])

    def testEq(self):
        d1 = sil.Domain(0, 5)
        d2 = sil.Domain(0, 5)
        d3 = sil.Domain(0, 6)
        self.assertIsNot(d1, d2)
        self.assertEqual(d1, d2)
        self.assertNotEqual(d1, d3)

    def testStr(self):
        d1 = sil.Domain(0, 5)
        self.assertEqual(str(d1), "[0,5]")
        self.assertEqual(repr(d1), "Domain([0,5])")

    def testCopy(self):
        d1 = sil.Domain(-3, 5)
        d2 = copy.copy(d1)
        self.assertIsNot(d1, d2)
        self.assertEqual(d1.flattened_intervals(), d2.flattened_intervals())

    def testDeepCopy(self):
        d1 = sil.Domain(-3, 5)
        d2 = copy.deepcopy(d1)
        self.assertIsNot(d1, d2)
        self.assertEqual(d1.flattened_intervals(), d2.flattened_intervals())

    def testInvalidIntervalsRaiseValueError(self):
        with self.assertRaises(ValueError):
            sil.Domain.from_intervals([[]])
        with self.assertRaises(ValueError):
            sil.Domain.from_intervals([[1, 2, 3]])
        with self.assertRaises(ValueError):
            sil.Domain.from_flat_intervals([1, 2, 3])
        with self.assertRaises(ValueError):
            sil.Domain.FromIntervals([[]])
        with self.assertRaises(ValueError):
            sil.Domain.FromFlatIntervals([1, 2, 3])


if __name__ == "__main__":
    absltest.main()
