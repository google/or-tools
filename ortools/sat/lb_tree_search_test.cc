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

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_test_utils.h"
#include "ortools/sat/sat_parameters.pb.h"

namespace operations_research {
namespace sat {
namespace {

// This just checks that the code compiles and runs.
TEST(LbTreeSearch, BooleanLinearOptimizationProblem) {
  const CpModelProto model_proto = RandomLinearProblem(30, 30);
  SatParameters params;
  params.set_optimize_with_lb_tree_search(true);
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model_proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(LbTreeSearch, SaveLpBasisMatchesDefaultOptimum) {
  const CpModelProto model_proto = RandomLinearProblem(25, 25);
  SatParameters ref_params;
  ref_params.set_num_workers(1);
  const CpSolverResponse ref = SolveWithParameters(model_proto, ref_params);
  ASSERT_EQ(ref.status(), CpSolverStatus::OPTIMAL);

  for (const bool save_basis : {false, true}) {
    SatParameters params;
    params.set_num_workers(1);
    params.add_subsolvers("lb_tree_search");
    params.set_save_lp_basis_in_lb_tree_search(save_basis);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_DOUBLE_EQ(response.objective_value(), ref.objective_value());
  }
}

TEST(LbTreeSearch, PortfolioStopDuringDiveDoesNotCrash) {
  const CpModelProto model_proto = RandomLinearProblem(60, 60);
  for (int seed = 0; seed < 5; ++seed) {
    SatParameters params;
    params.set_num_workers(4);
    params.set_random_seed(seed);
    params.set_max_deterministic_time(0.02);
    const CpSolverResponse response = SolveWithParameters(model_proto, params);
    EXPECT_NE(response.status(), CpSolverStatus::MODEL_INVALID);
  }
}

TEST(LbTreeSearch, MultiDiveAndResolutionMatchDefaultOptimum) {
  const CpModelProto model_proto = RandomLinearProblem(20, 20);
  SatParameters ref_params;
  ref_params.set_num_workers(1);
  const CpSolverResponse ref = SolveWithParameters(model_proto, ref_params);
  ASSERT_EQ(ref.status(), CpSolverStatus::OPTIMAL);

  for (const int num_dives : {1, 2, 5}) {
    for (const bool use_resolution : {false, true}) {
      SatParameters params;
      params.set_num_workers(1);
      params.add_subsolvers("lb_tree_search");
      params.set_lb_tree_search_num_dives(num_dives);
      params.set_lb_tree_search_use_resolution(use_resolution);
      const CpSolverResponse response =
          SolveWithParameters(model_proto, params);
      EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      EXPECT_DOUBLE_EQ(response.objective_value(), ref.objective_value());
    }
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
