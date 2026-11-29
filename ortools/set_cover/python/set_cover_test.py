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

from absl.testing import absltest

from ortools.set_cover.python import set_cover


def create_initial_cover_model():
    model = set_cover.SetCoverModel()
    model.add_empty_subset(1.0)
    model.add_element_to_last_subset(0)
    model.add_empty_subset(1.0)
    model.add_element_to_last_subset(1)
    model.add_element_to_last_subset(2)
    model.add_empty_subset(1.0)
    model.add_element_to_last_subset(1)
    model.add_empty_subset(1.0)
    model.add_element_to_last_subset(2)
    return model


def create_knights_cover_model(num_rows: int, num_cols: int) -> set_cover.SetCoverModel:
    model = set_cover.SetCoverModel()
    knight_row_move = [2, 1, -1, -2, -2, -1, 1, 2]
    knight_col_move = [1, 2, 2, 1, -1, -2, -2, -1]

    for row in range(num_rows):
        for col in range(num_cols):
            model.add_empty_subset(1.0)
            model.add_element_to_last_subset(row * num_cols + col)

            for i in range(8):
                new_row = row + knight_row_move[i]
                new_col = col + knight_col_move[i]
                if 0 <= new_row < num_rows and 0 <= new_col < num_cols:
                    model.add_element_to_last_subset(new_row * num_cols + new_col)

    return model


# This test case is mostly a Python port of set_cover_test.cc.
class SetCoverTest(absltest.TestCase):

    def test_save_reload(self):
        model = create_knights_cover_model(10, 10)
        model.sort_elements_in_subsets()
        proto = model.export_model_as_proto()
        reloaded = set_cover.SetCoverModel()
        reloaded.import_model_from_proto(proto)

        self.assertEqual(model.num_subsets, reloaded.num_subsets)
        self.assertEqual(model.num_elements, reloaded.num_elements)
        self.assertEqual(model.subset_costs, reloaded.subset_costs)
        self.assertEqual(model.columns, reloaded.columns)
        if model.row_view_is_valid and reloaded.row_view_is_valid:
            self.assertEqual(model.rows, reloaded.rows)

    def test_save_reload_twice(self):
        model = create_knights_cover_model(3, 3)
        inv = set_cover.SetCoverInvariant(model)

        greedy = set_cover.GreedySolutionOptimizer(inv)
        self.assertTrue(greedy.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )
        greedy_proto = inv.export_solution_as_proto()

        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )
        steepest_proto = inv.export_solution_as_proto()

        inv.import_solution_from_proto(greedy_proto)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )
        reloaded_proto = inv.export_solution_as_proto()
        self.assertEqual(str(steepest_proto), str(reloaded_proto))

    def test_initial_values(self):
        model = create_initial_cover_model()
        self.assertTrue(model.compute_feasibility())

        inv = set_cover.SetCoverInvariant(model)
        trivial = set_cover.TrivialSolutionGenerator(inv)
        self.assertTrue(trivial.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

        greedy = set_cover.GreedySolutionOptimizer(inv)
        self.assertTrue(greedy.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

        self.assertEqual(inv.num_uncovered_elements(), 0)
        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

    def test_infeasible(self):
        model = set_cover.SetCoverModel()
        model.add_empty_subset(1.0)
        model.add_element_to_last_subset(0)
        model.add_empty_subset(1.0)
        model.add_element_to_last_subset(3)
        self.assertFalse(model.compute_feasibility())

    def test_knights_cover_creation(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())

    def test_knights_cover_greedy(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())
        inv = set_cover.SetCoverInvariant(model)

        greedy = set_cover.GreedySolutionOptimizer(inv)
        self.assertTrue(greedy.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

    def test_knights_cover_degree(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())
        inv = set_cover.SetCoverInvariant(model)

        degree = set_cover.ElementDegreeSolutionGenerator(inv)
        self.assertTrue(degree.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

    def test_knights_cover_gls(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())
        inv = set_cover.SetCoverInvariant(model)

        greedy = set_cover.GreedySolutionOptimizer(inv)
        self.assertTrue(greedy.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

        gls = set_cover.GuidedLocalSearch(inv)
        gls.set_max_iterations(500)
        self.assertTrue(gls.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

    def test_knights_cover_random(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())
        inv = set_cover.SetCoverInvariant(model)

        random = set_cover.RandomSolutionGenerator(inv)
        self.assertTrue(random.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

    def test_knights_cover_trivial(self):
        model = create_knights_cover_model(16, 16)
        self.assertTrue(model.compute_feasibility())
        inv = set_cover.SetCoverInvariant(model)

        trivial = set_cover.TrivialSolutionGenerator(inv)
        self.assertTrue(trivial.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

        steepest = set_cover.SteepestSearch(inv)
        steepest.set_max_iterations(500)
        self.assertTrue(steepest.optimize())
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.FREE_AND_UNCOVERED)
        )

    def test_load_solution_from_list(self):
        model = create_initial_cover_model()
        inv = set_cover.SetCoverInvariant(model)
        inv.load_solution([True, True, False, False])
        inv.recompute(set_cover.consistency_level.COST_AND_COVERAGE)
        self.assertEqual(inv.is_selected(), [True, True, False, False])
        self.assertEqual(inv.cost(), 2.0)
        self.assertTrue(
            inv.check_consistency(set_cover.consistency_level.COST_AND_COVERAGE)
        )

    def test_compute_coverage_in_focus(self):
        model = create_initial_cover_model()
        inv = set_cover.SetCoverInvariant(model)
        inv.load_solution([True, True, False, False])
        self.assertEqual(inv.compute_coverage_in_focus([1]), [0, 1, 1])
        self.assertEqual(inv.compute_coverage_in_focus([0, 1]), [1, 1, 1])
        self.assertEqual(inv.compute_coverage_in_focus((0, 1)), [1, 1, 1])
        # Subsets 2 and 3 are not selected, so they cover nothing.
        self.assertEqual(inv.compute_coverage_in_focus([2, 3]), [0, 0, 0])

    def test_optimize_with_focus(self):
        # Without a focus, the cheapest cover is {0, 1}. Restricting the focus to
        # subsets 0, 2 and 3 leaves {0, 2, 3} as the only cover. Passing the
        # focus as a list of subset ids or as a Boolean mask must give the same
        # result; in particular [0, 2, 3] must not be read as a 3-entry mask.
        expected = [True, False, True, True]
        for generator_class in (
            set_cover.TrivialSolutionGenerator,
            set_cover.RandomSolutionGenerator,
            set_cover.GreedySolutionOptimizer,
            set_cover.ElementDegreeSolutionGenerator,
            set_cover.LazyElementDegreeSolutionGenerator,
        ):
            for focus in ([0, 2, 3], (0, 2, 3), [True, False, True, True]):
                with self.subTest(generator=generator_class.__name__, focus=focus):
                    model = create_initial_cover_model()
                    inv = set_cover.SetCoverInvariant(model)
                    generator = generator_class(inv)
                    self.assertTrue(generator.optimize(focus))
                    self.assertEqual(inv.is_selected(), expected)
                    self.assertEqual(inv.cost(), 3.0)
                    self.assertTrue(
                        inv.check_consistency(
                            set_cover.consistency_level.COST_AND_COVERAGE
                        )
                    )

    def test_clear_random_subsets_with_focus(self):
        model = create_initial_cover_model()
        inv = set_cover.SetCoverInvariant(model)
        inv.load_solution([True, True, False, False])
        inv.recompute(set_cover.consistency_level.COST_AND_COVERAGE)
        # Nothing in the focus is selected, so nothing is cleared.
        self.assertEqual(set_cover.clear_random_subsets([2, 3], 1, inv), [])
        self.assertEqual(inv.is_selected(), [True, True, False, False])
        self.assertEqual(set_cover.clear_random_subsets([1], 1, inv), [1])
        self.assertEqual(inv.is_selected(), [True, False, False, False])

    def test_clear_most_covered_elements_with_focus(self):
        model = create_initial_cover_model()
        inv = set_cover.SetCoverInvariant(model)
        # Element 1 is covered by subsets 1 and 2.
        inv.load_solution([True, True, True, False])
        inv.recompute(set_cover.consistency_level.COST_AND_COVERAGE)
        self.assertEqual(set_cover.clear_most_covered_elements([2, 3], 5, inv), [2])
        self.assertEqual(inv.is_selected(), [True, True, False, False])

    # TODO(user): KnightsCoverGreedyAndTabu, KnightsCoverGreedyRandomClear,
    # KnightsCoverElementDegreeRandomClear, KnightsCoverRandomClearMip,
    # KnightsCoverMip


if __name__ == "__main__":
    absltest.main()
