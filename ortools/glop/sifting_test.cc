// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "ortools/glop/sifting.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <random>
#include <string>

#include "absl/strings/match.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/glop/lp_solver.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/lp_utils.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace glop {
namespace {

using ::testing::DoubleNear;

// Builds a random wide LP with mixed bounds, constraint types, and costs.
LinearProgram BuildRandomWideLp(std::mt19937& rng, int num_rows, int num_cols,
                                bool maximize, bool include_nonzero_bounds,
                                bool include_free_and_fixed) {
  LinearProgram lp;
  lp.SetMaximizationProblem(maximize);
  std::uniform_real_distribution<double> coeff_dist(-5.0, 5.0);
  std::uniform_real_distribution<double> cost_dist(-10.0, 10.0);
  std::uniform_real_distribution<double> rhs_dist(1.0, 20.0);
  std::uniform_int_distribution<int> row_dist(0, num_rows - 1);
  std::uniform_int_distribution<int> bound_type_dist(0, 4);

  for (int i = 0; i < num_rows; ++i) {
    const RowIndex row = lp.CreateNewConstraint();
    const double rhs = rhs_dist(rng);
    if (i % 3 == 0) {
      lp.SetConstraintBounds(row, rhs, kInfinity);
    } else if (i % 3 == 1) {
      lp.SetConstraintBounds(row, -kInfinity, rhs);
    } else {
      lp.SetConstraintBounds(row, rhs - 2.0, rhs + 2.0);
    }
  }

  for (int j = 0; j < num_cols; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetObjectiveCoefficient(col, cost_dist(rng));

    if (include_free_and_fixed && j == 0) {
      lp.SetVariableBounds(col, -kInfinity, kInfinity);
    } else if (include_free_and_fixed && j == 1) {
      lp.SetVariableBounds(col, 2.5, 2.5);
    } else if (include_nonzero_bounds) {
      switch (bound_type_dist(rng)) {
        case 0:
          lp.SetVariableBounds(col, 0.0, 10.0);
          break;
        case 1:
          lp.SetVariableBounds(col, 1.5, 8.0);
          break;
        case 2:
          lp.SetVariableBounds(col, -7.0, -1.0);
          break;
        case 3:
          lp.SetVariableBounds(col, -5.0, 0.0);
          break;
        case 4:
          lp.SetVariableBounds(col, 0.0, kInfinity);
          break;
      }
    } else {
      lp.SetVariableBounds(col, 0.0, 10.0);
    }

    // Add 3 sparse non-zero entries per column.
    for (int k = 0; k < 3; ++k) {
      const RowIndex row(row_dist(rng));
      const double coeff = coeff_dist(rng);
      if (std::abs(coeff) > 0.1) {
        lp.SetCoefficient(row, col, coeff);
      }
    }
  }
  lp.CleanUp();
  return lp;
}

TEST(SiftingTest, ShouldUseSiftingChecksDimensionsAndParams) {
  LinearProgram lp;
  for (int i = 0; i < 60; ++i) {
    lp.CreateNewConstraint();
  }
  for (int j = 0; j < 5000; ++j) {
    lp.CreateNewVariable();
  }
  lp.CleanUp();

  GlopParameters params;
  EXPECT_TRUE(ShouldUseSifting(lp, params));

  params.set_use_sifting(GlopParameters::NEVER_DO);
  EXPECT_FALSE(ShouldUseSifting(lp, params));
  params.set_use_sifting(GlopParameters::LET_SOLVER_DECIDE);

  params.set_objective_upper_limit(100.0);
  EXPECT_FALSE(ShouldUseSifting(lp, params));
  params.clear_objective_upper_limit();

  params.set_objective_lower_limit(-100.0);
  EXPECT_FALSE(ShouldUseSifting(lp, params));
  params.clear_objective_lower_limit();

  // Narrower matrix (aspect ratio < 18) should not trigger sifting under
  // LET_SOLVER_DECIDE, but should under ALWAYS_DO.
  LinearProgram narrow_lp;
  for (int i = 0; i < 1000; ++i) {
    narrow_lp.CreateNewConstraint();
  }
  for (int j = 0; j < 5000; ++j) {
    narrow_lp.CreateNewVariable();
  }
  narrow_lp.CleanUp();
  EXPECT_FALSE(ShouldUseSifting(narrow_lp, params));
  params.set_use_sifting(GlopParameters::ALWAYS_DO);
  EXPECT_TRUE(ShouldUseSifting(narrow_lp, params));
  params.set_use_sifting(GlopParameters::LET_SOLVER_DECIDE);

  // Too few rows (< 50) even with >= 5000 columns should not trigger sifting.
  LinearProgram few_rows_lp;
  for (int i = 0; i < 10; ++i) {
    few_rows_lp.CreateNewConstraint();
  }
  for (int j = 0; j < 5000; ++j) {
    few_rows_lp.CreateNewVariable();
  }
  few_rows_lp.CleanUp();
  EXPECT_FALSE(ShouldUseSifting(few_rows_lp, params));

  // Too few columns (< 5000) even with >= 50 rows should not trigger sifting.
  LinearProgram few_cols_lp;
  for (int i = 0; i < 60; ++i) {
    few_cols_lp.CreateNewConstraint();
  }
  for (int j = 0; j < 4000; ++j) {
    few_cols_lp.CreateNewVariable();
  }
  few_cols_lp.CleanUp();
  EXPECT_FALSE(ShouldUseSifting(few_cols_lp, params));

  // Custom tuning thresholds override the defaults.
  params.set_sifting_min_rows(10);
  EXPECT_TRUE(ShouldUseSifting(few_rows_lp, params));
  params.set_sifting_min_columns(4000);
  EXPECT_TRUE(ShouldUseSifting(few_cols_lp, params));
  params.set_sifting_min_col_to_row_ratio(5.0);
  EXPECT_TRUE(ShouldUseSifting(narrow_lp, params));
}

TEST(SiftingTest, InfeasibleInitialWorkingSetResolvedByDualRayPricing) {
  // 2 constraints, 40 variables.
  // The first 35 variables have low cost (picked first) and 0 coeff on row 0,
  // while only variables 35..39 can satisfy row 0 (sum >= 5).
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  const RowIndex r1 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 5.0, kInfinity);
  lp.SetConstraintBounds(r1, 0.0, 10.0);

  for (int j = 0; j < 40; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 2.0);
    if (j < 35) {
      lp.SetObjectiveCoefficient(col, 1.0);
      lp.SetCoefficient(r1, col, 1.0);
    } else {
      lp.SetObjectiveCoefficient(col, 10.0 + (j - 35));
      lp.SetCoefficient(r0, col, 1.0);
      lp.SetCoefficient(r1, col, 1.0);
    }
  }
  lp.CleanUp();

  GlopParameters params;
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->solve_status.problem_status(), ProblemStatus::OPTIMAL);

  LPSolver verifier;
  EXPECT_EQ(verifier.LoadAndVerifySolution(lp, result->solution),
            ProblemStatus::OPTIMAL);
  // Best way to get 5.0 from vars 35..39 (each <= 2.0, costs 10, 11, 12, ...):
  // 2 * 10 + 2 * 11 + 1 * 12 = 54.
  EXPECT_THAT(verifier.GetObjectiveValue(), DoubleNear(54.0, 1e-6));
}

TEST(SiftingTest, TrulyInfeasibleProvedByDualRayPricing) {
  // Constraint: sum_j (-x_j) >= 1 with x_j >= 0 -> infeasible!
  for (const bool maximize : {false, true}) {
    LinearProgram lp;
    lp.SetMaximizationProblem(maximize);
    const RowIndex r0 = lp.CreateNewConstraint();
    lp.SetConstraintBounds(r0, 1.0, kInfinity);
    for (int j = 0; j < 30; ++j) {
      const ColIndex col = lp.CreateNewVariable();
      lp.SetVariableBounds(col, 0.0, 5.0);
      lp.SetObjectiveCoefficient(col, j + 1.0);
      lp.SetCoefficient(r0, col, -1.0);
    }
    lp.CleanUp();

    GlopParameters params;
    TimeLimit time_limit;
    const std::optional<SiftingResult> result =
        SolveWithSifting(lp, params, time_limit, nullptr);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result->solve_status.Is<SolveStatus::PrimalInfeasible>() ||
                result->solve_status.Is<SolveStatus::DualUnbounded>());
    EXPECT_TRUE(result->solution.dual_ray.has_value());

    LPSolver verifier;
    const ProblemStatus verified =
        verifier.LoadAndVerifySolution(lp, result->solution);
    EXPECT_TRUE(verified == ProblemStatus::PRIMAL_INFEASIBLE ||
                verified == ProblemStatus::DUAL_UNBOUNDED);
  }
}

TEST(SiftingTest, UnboundedProblemReturnsValidPrimalRay) {
  for (const bool maximize : {false, true}) {
    LinearProgram lp;
    lp.SetMaximizationProblem(maximize);
    const RowIndex r0 = lp.CreateNewConstraint();
    lp.SetConstraintBounds(r0, -kInfinity, 10.0);
    for (int j = 0; j < 30; ++j) {
      const ColIndex col = lp.CreateNewVariable();
      lp.SetVariableBounds(col, 0.0, kInfinity);
      lp.SetObjectiveCoefficient(col, maximize ? (j + 1.0) : -(j + 1.0));
      lp.SetCoefficient(r0, col, -1.0);
    }
    lp.CleanUp();

    GlopParameters params;
    params.set_use_dual_simplex(false);
    TimeLimit time_limit;
    const std::optional<SiftingResult> result =
        SolveWithSifting(lp, params, time_limit, nullptr);
    ASSERT_TRUE(result.has_value());
    EXPECT_TRUE(result->solve_status.Is<SolveStatus::PrimalUnbounded>() ||
                result->solve_status.Is<SolveStatus::DualInfeasible>());
    ASSERT_TRUE(result->solution.primal_ray.has_value());
    EXPECT_EQ(result->solution.primal_ray->size(), lp.num_variables());
  }
}

TEST(SiftingTest, EndToEndLargeWideLpThroughLpSolver) {
  std::mt19937 rng(42);
  const LinearProgram lp = BuildRandomWideLp(
      rng, /*num_rows=*/60, /*num_cols=*/5500, /*maximize=*/false,
      /*include_nonzero_bounds=*/false, /*include_free_and_fixed=*/false);

  GlopParameters ref_params;
  ref_params.set_use_sifting(GlopParameters::NEVER_DO);
  LPSolver ref_solver;
  ref_solver.SetParameters(ref_params);
  const SolveStatus ref_status = ref_solver.Solve(lp);
  ASSERT_EQ(ref_status.problem_status(), ProblemStatus::OPTIMAL);

  GlopParameters sift_params;
  sift_params.set_use_sifting(GlopParameters::LET_SOLVER_DECIDE);
  sift_params.set_log_search_progress(true);
  sift_params.set_log_to_stdout(false);
  LPSolver sift_solver;
  sift_solver.SetParameters(sift_params);
  bool saw_sifting_log = false;
  sift_solver.GetSolverLogger().AddInfoLoggingCallback(
      [&saw_sifting_log](const std::string& message) {
        if (absl::StrContains(message, "Sifting finished")) {
          saw_sifting_log = true;
        }
      });
  const SolveStatus sift_status = sift_solver.Solve(lp);
  ASSERT_EQ(sift_status.problem_status(), ProblemStatus::OPTIMAL);
  EXPECT_TRUE(saw_sifting_log);
  EXPECT_THAT(sift_solver.GetObjectiveValue(),
              DoubleNear(ref_solver.GetObjectiveValue(), 1e-6));
  EXPECT_GT(sift_solver.DeterministicTime(), 0.0);

  sift_solver.Clear();
  EXPECT_EQ(sift_solver.DeterministicTime(), 0.0);
}

TEST(SiftingTest, EvictionAndNonZeroBoundsWorkAcrossManyRounds) {
  std::mt19937 rng(777);
  // Small num_rows (4) with many columns (400) and mixed non-zero bounds forces
  // multiple sifting rounds and triggers column eviction (TryEvictAndRebuild).
  // Exercise both positive and negative objective scaling factors (the latter
  // occurs after ToMinimizationPreprocessor on maximization LPs).
  for (const double obj_scale : {1.0, -2.5}) {
    LinearProgram lp = BuildRandomWideLp(
        rng, /*num_rows=*/4, /*num_cols=*/400, /*maximize=*/false,
        /*include_nonzero_bounds=*/true, /*include_free_and_fixed=*/true);
    lp.SetObjectiveScalingFactor(obj_scale);

    GlopParameters params;
    params.set_use_preprocessing(false);
    params.set_use_sifting(GlopParameters::NEVER_DO);
    LPSolver ref_solver;
    ref_solver.SetParameters(params);
    const SolveStatus ref_status = ref_solver.Solve(lp);

    params.set_use_sifting(GlopParameters::ALWAYS_DO);

    TimeLimit time_limit;
    const std::optional<SiftingResult> result =
        SolveWithSifting(lp, params, time_limit, nullptr);
    ASSERT_TRUE(result.has_value()) << "obj_scale=" << obj_scale;

    LPSolver verifier;
    verifier.SetParameters(params);
    const ProblemStatus verified_status =
        verifier.LoadAndVerifySolution(lp, result->solution);
    if (ref_status.Is<SolveStatus::Optimal>()) {
      EXPECT_EQ(verified_status, ProblemStatus::OPTIMAL)
          << "obj_scale=" << obj_scale;
      EXPECT_THAT(verifier.GetObjectiveValue(),
                  DoubleNear(ref_solver.GetObjectiveValue(), 1e-5))
          << "obj_scale=" << obj_scale;
    } else {
      EXPECT_EQ(verified_status, ref_status.problem_status())
          << "obj_scale=" << obj_scale;
    }
  }
}

TEST(SiftingTest, ZeroIterationLimitStopsImmediately) {
  std::mt19937 rng(99);
  const LinearProgram lp = BuildRandomWideLp(
      rng, /*num_rows=*/10, /*num_cols=*/200, /*maximize=*/false,
      /*include_nonzero_bounds=*/false, /*include_free_and_fixed=*/false);

  GlopParameters params;
  params.set_max_number_of_iterations(0);
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->num_iterations, 0);
  EXPECT_TRUE(result->solve_status.Is<SolveStatus::Init>());
}

TEST(SiftingTest, IterationLimitRespected) {
  std::mt19937 rng(99);
  const LinearProgram lp = BuildRandomWideLp(
      rng, /*num_rows=*/15, /*num_cols=*/300, /*maximize=*/false,
      /*include_nonzero_bounds=*/false, /*include_free_and_fixed=*/false);

  GlopParameters params;
  params.set_max_number_of_iterations(3);
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_LE(result->num_iterations, 3);
  EXPECT_TRUE(result->solve_status.Is<SolveStatus::Init>() ||
              result->solve_status.Is<SolveStatus::PrimalFeasible>() ||
              result->solve_status.Is<SolveStatus::Optimal>());
}

TEST(SiftingTest, InitialSelectionPicksLowestScoreNotLowestIndex) {
  // 2 constraints, 40 variables (all with 2 nonzeros so none are singletons).
  // Low-index columns 0..35 are expensive (cost 100); high-index columns
  // 36..39 are cheap (cost 1). With sifting_max_rounds = 1, sifting only
  // succeeds if SelectTopK selects by score rather than column index.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  const RowIndex r1 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 1.0, kInfinity);
  lp.SetConstraintBounds(r1, 0.0, 10.0);
  for (int j = 0; j < 40; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 1.0);
    lp.SetObjectiveCoefficient(col, j >= 36 ? 1.0 : 100.0);
    lp.SetCoefficient(r0, col, 1.0);
    lp.SetCoefficient(r1, col, 1.0);
  }
  lp.CleanUp();

  GlopParameters params;
  params.set_sifting_max_rounds(1);
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->solve_status.Is<SolveStatus::Optimal>());
}

TEST(SiftingTest, PrimalInfeasibleOnSubsequentRoundPopulatesDualRay) {
  // 2 constraints, 20 variables:
  // Columns 0..18 have 0 coeff on row 0 (picked first on pass 0).
  // Column 19 has coeff 1 on row 0 with ub=0.5 < rhs=1.0.
  // Pass 0 (dual) gets DUAL_UNBOUNDED and adds column 19; Pass 1 (primal) gets
  // PRIMAL_INFEASIBLE with zero remaining violating columns and must populate
  // `dual_ray`.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  const RowIndex r1 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 1.0, kInfinity);
  lp.SetConstraintBounds(r1, 0.0, 10.0);
  for (int j = 0; j < 19; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 1.0);
    lp.SetObjectiveCoefficient(col, 1.0);
    lp.SetCoefficient(r1, col, 1.0);
  }
  const ColIndex c19 = lp.CreateNewVariable();
  lp.SetVariableBounds(c19, 0.0, 0.5);
  lp.SetObjectiveCoefficient(c19, 100.0);
  lp.SetCoefficient(r0, c19, 1.0);
  lp.SetCoefficient(r1, c19, 1.0);
  lp.CleanUp();

  GlopParameters params;
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->solve_status.Is<SolveStatus::PrimalInfeasible>());
  ASSERT_TRUE(result->solution.dual_ray.has_value());
  EXPECT_GT(InfinityNorm(*result->solution.dual_ray), 0.0);
}

TEST(SiftingTest, EvictionPreventsWorkingSetOverflow) {
  // 2 rows, 16 cols -> target_initial_size = 4, eviction_trigger_size = 12,
  // eviction_target_size = 6, max_working_set_size = 12, max_cols_to_add = 1.
  // Columns 0..3 enter the initial working set (with r1 weight 1000 so their
  // cost / ||A_j||_2 is smallest). Columns 0..3 have r0 coeff 10 and cost
  // 1000 + 10*j, so x_0 is basic (y_0 = 100) while x_1..x_3 stay
  // AT_LOWER_BOUND with strictly positive reduced cost (10, 20, 30). Columns
  // 4..13 each have r0 coeff 1, ub = 1, and cost 50 - j (< 100), so one enters
  // per round until |W| + 1 = 13 > eviction_trigger_size = max_working_set_size
  // (12). Sifting succeeds iff TryEvictAndRebuild evicts x_1..x_3 using the
  // correct reduced-cost slack sign for AT_LOWER_BOUND variables.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  const RowIndex r1 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 10.0, kInfinity);
  lp.SetConstraintBounds(r1, -kInfinity, 1e6);
  for (int j = 0; j < 4; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 1.0);
    lp.SetCoefficient(r0, col, 10.0);
    lp.SetCoefficient(r1, col, 1000.0);
    lp.SetObjectiveCoefficient(col, 1000.0 + 10.0 * j);
  }
  for (int j = 4; j < 16; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 1.0);
    lp.SetCoefficient(r0, col, 1.0);
    lp.SetCoefficient(r1, col, 1.0);
    lp.SetObjectiveCoefficient(col, 50.0 - j);
  }
  lp.CleanUp();

  GlopParameters params;
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  EXPECT_TRUE(result->solve_status.Is<SolveStatus::Optimal>());
}

TEST(SiftingTest, ShiftedCollapsedRangedConstraintDoesNotReturnAbnormal) {
  // A ranged constraint [0.0, 1e-10] shifted by a variable at lower bound 1e8
  // collapses in double precision to [-1e8, -1e8] in the sub-LP, causing
  // sub_simplex to report ConstraintStatus::FIXED_VALUE. ExpandSolution must
  // map it back to AT_LOWER_BOUND / AT_UPPER_BOUND so LPSolver does not reject
  // the solution as ABNORMAL.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 0.0, 1e-10);
  const ColIndex c_shift = lp.CreateNewVariable();
  lp.SetVariableBounds(c_shift, 1e8, 1e8 + 10.0);
  lp.SetObjectiveCoefficient(c_shift, 1.0);
  lp.SetCoefficient(r0, c_shift, 1.0);
  for (int j = 0; j < 10; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, -2e8, 0.0);
    lp.SetObjectiveCoefficient(col, -(1.0 + j));
    lp.SetCoefficient(r0, col, 1.0);
  }
  lp.CleanUp();

  GlopParameters params;
  params.set_use_preprocessing(false);
  params.set_use_sifting(GlopParameters::ALWAYS_DO);
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->solve_status.Is<SolveStatus::Optimal>());
  EXPECT_NE(result->solution.constraint_statuses[r0],
            ConstraintStatus::FIXED_VALUE);

  LPSolver verifier;
  verifier.SetParameters(params);
  const ProblemStatus verified =
      verifier.LoadAndVerifySolution(lp, result->solution);
  EXPECT_NE(verified, ProblemStatus::ABNORMAL);
}

TEST(SiftingTest, DualRayPricingHandlesDisparateRayMagnitudes) {
  // 4 constraints, 20 variables (every nonzero coefficient is >= 1e-4 so
  // RevisedSimplex pivots cleanly without numerical issues):
  //   r0: x_0 + x_19 >= 1e5
  //   r1: -1e-4 * x_0 + x_1 >= 0.0
  //   r2: -1e-4 * x_1 >= 0.0
  //   r3: sum x_j <= 1e6
  // Without x_19, pass 0 (containing x_0 and x_1) is infeasible with Farkas
  // dual ray proportional to (1e-8, 1e-4, 1.0, 0), so ||r||_inf = 1.0 while
  // |r_0| = 1e-8 < dual_feas_tol (1e-7). Excluded column x_19 has O(1) coeff
  // 1.0 on r0 (and 1.0 on r3 so it is not a singleton), making the full LP
  // feasible and OPTIMAL at x_19 = 1e5, x_0 = x_1 = 0. A global
  // `dual_feas_tol * ||r||_inf` tolerance would suppress x_19 and falsely
  // report PRIMAL_INFEASIBLE.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  const RowIndex r1 = lp.CreateNewConstraint();
  const RowIndex r2 = lp.CreateNewConstraint();
  const RowIndex r3 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 100.0, kInfinity);
  lp.SetConstraintBounds(r1, 0.0, kInfinity);
  lp.SetConstraintBounds(r2, 0.0, kInfinity);
  lp.SetConstraintBounds(r3, -kInfinity, 1000.0);

  const ColIndex c0 = lp.CreateNewVariable();
  lp.SetVariableBounds(c0, 0.0, 1000.0);
  lp.SetObjectiveCoefficient(c0, 0.0);
  lp.SetCoefficient(r0, c0, 1.0);
  lp.SetCoefficient(r1, c0, -1e-4);
  lp.SetCoefficient(r3, c0, 1.0);

  const ColIndex c1 = lp.CreateNewVariable();
  lp.SetVariableBounds(c1, 0.0, 1000.0);
  lp.SetObjectiveCoefficient(c1, 0.0);
  lp.SetCoefficient(r1, c1, 1.0);
  lp.SetCoefficient(r2, c1, -1e-4);
  lp.SetCoefficient(r3, c1, 1.0);

  for (int j = 2; j < 19; ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, 0.0, 1.0);
    lp.SetObjectiveCoefficient(col, 1.0);
    lp.SetCoefficient(r3, col, 1.0);
  }

  const ColIndex c19 = lp.CreateNewVariable();
  lp.SetVariableBounds(c19, 0.0, 1000.0);
  lp.SetObjectiveCoefficient(c19, 10.0);
  lp.SetCoefficient(r0, c19, 1.0);
  lp.SetCoefficient(r3, c19, 1.0);
  lp.CleanUp();

  GlopParameters params;
  params.set_use_preprocessing(false);
  params.set_use_sifting(GlopParameters::ALWAYS_DO);

  // SolveWithSifting must NOT falsely certify infeasibility (it either solves
  // to OPTIMAL or falls back cleanly via std::nullopt if the sub-LP is
  // numerically IMPRECISE).
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  if (result.has_value()) {
    EXPECT_TRUE(result->solve_status.Is<SolveStatus::Optimal>());
  }

  // End-to-end through LPSolver must return OPTIMAL (never false infeasible).
  LPSolver solver;
  solver.SetParameters(params);
  const SolveStatus status = solver.Solve(lp);
  ASSERT_TRUE(status.Is<SolveStatus::Optimal>());
  EXPECT_THAT(solver.GetObjectiveValue(), DoubleNear(1000.0, 1e-4));
}

TEST(SiftingTest, CancellingLargeShiftsPreserveSmallShiftPrecision) {
  // Three fixed variables with shifts +1e20, +1.0, -1e20 on row 0 (rhs = 2.0):
  // Plain double accumulation loses the +1.0 shift (leaving shifted rhs = 2.0
  // instead of 1.0), whereas Neumaier summation preserves it exactly.
  LinearProgram lp;
  const RowIndex r0 = lp.CreateNewConstraint();
  lp.SetConstraintBounds(r0, 2.0, 2.0);

  auto add_fixed = [&](double val) {
    const ColIndex c = lp.CreateNewVariable();
    lp.SetVariableBounds(c, val, val);
    lp.SetCoefficient(r0, c, 1.0);
  };
  add_fixed(1e20);
  add_fixed(1.0);
  add_fixed(-1e20);

  for (int j = 0; j < 10; ++j) {
    const ColIndex c = lp.CreateNewVariable();
    lp.SetVariableBounds(c, 0.0, 10.0);
    lp.SetObjectiveCoefficient(c, 1.0 + j);
    lp.SetCoefficient(r0, c, 1.0);
  }
  lp.CleanUp();

  GlopParameters params;
  params.set_use_preprocessing(false);
  params.set_use_sifting(GlopParameters::ALWAYS_DO);
  TimeLimit time_limit;
  const std::optional<SiftingResult> result =
      SolveWithSifting(lp, params, time_limit, nullptr);
  ASSERT_TRUE(result.has_value());
  ASSERT_TRUE(result->solve_status.Is<SolveStatus::Optimal>());
  // Remaining demand after exact shift sum (1e20 + 1 - 1e20 = 1) is 2 - 1 = 1,
  // satisfied by the cheapest free variable (cost 1.0) at x = 1.0.
  EXPECT_THAT(result->solution.primal_values[ColIndex(3)],
              DoubleNear(1.0, 1e-6));
}

TEST(SiftingTest, RandomDifferentialTests) {
  std::mt19937 rng(12345);
  for (int trial = 0; trial < 40; ++trial) {
    const bool maximize = (trial % 2 == 1);
    const bool use_dual = ((trial / 2) % 2 == 0);
    const bool nonzero_bounds = ((trial / 4) % 2 == 1);
    const bool free_and_fixed = ((trial / 8) % 2 == 1);
    const LinearProgram lp =
        BuildRandomWideLp(rng, /*num_rows=*/8, /*num_cols=*/120, maximize,
                          nonzero_bounds, free_and_fixed);

    GlopParameters params;
    params.set_use_dual_simplex(use_dual);
    params.set_use_preprocessing(false);
    params.set_use_sifting(GlopParameters::NEVER_DO);

    LPSolver ref_solver;
    ref_solver.SetParameters(params);
    const SolveStatus ref_status = ref_solver.Solve(lp);

    params.set_use_sifting(GlopParameters::ALWAYS_DO);

    TimeLimit time_limit;
    const std::optional<SiftingResult> sift_result =
        SolveWithSifting(lp, params, time_limit, nullptr);
    ASSERT_TRUE(sift_result.has_value()) << "trial=" << trial;

    LPSolver verifier;
    verifier.SetParameters(params);
    const ProblemStatus verified_status =
        verifier.LoadAndVerifySolution(lp, sift_result->solution);

    if (ref_status.Is<SolveStatus::Optimal>()) {
      EXPECT_EQ(verified_status, ProblemStatus::OPTIMAL) << "trial=" << trial;
      EXPECT_THAT(
          verifier.GetObjectiveValue(),
          DoubleNear(
              ref_solver.GetObjectiveValue(),
              1e-5 * std::max(1.0, std::abs(ref_solver.GetObjectiveValue()))))
          << "trial=" << trial;
    } else if (ref_status.Is<SolveStatus::PrimalInfeasible>() ||
               ref_status.Is<SolveStatus::DualUnbounded>()) {
      EXPECT_TRUE(verified_status == ProblemStatus::PRIMAL_INFEASIBLE ||
                  verified_status == ProblemStatus::DUAL_UNBOUNDED)
          << "trial=" << trial << " got " << verified_status;
    } else if (ref_status.Is<SolveStatus::PrimalUnbounded>() ||
               ref_status.Is<SolveStatus::DualInfeasible>()) {
      EXPECT_TRUE(verified_status == ProblemStatus::PRIMAL_UNBOUNDED ||
                  verified_status == ProblemStatus::DUAL_INFEASIBLE)
          << "trial=" << trial << " got " << verified_status;
    }
  }
}

}  // namespace
}  // namespace glop
}  // namespace operations_research
