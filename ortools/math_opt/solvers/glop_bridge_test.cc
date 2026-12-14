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

// GlopBridge is primarily tested indirectly glop_solver_test, which runs the
// solver independent suites. The tests here are just a minimal smoke test.

#include "ortools/math_opt/solvers/glop_bridge.h"

#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/model_update.pb.h"
#include "ortools/math_opt/result.pb.h"
#include "ortools/math_opt/sparse_containers.pb.h"

namespace operations_research::math_opt {
namespace {

using ::testing::DoubleNear;
using ::testing::ElementsAre;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::SizeIs;
using ::testing::status::StatusIs;

constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr double kTol = 1.0e-6;

// Non-zero ids, to test the id <-> index mapping.
constexpr int64_t kX = 3;
constexpr int64_t kC = 5;

// Returns the LP:
//   max  x
//   s.t. c: 2 * x <= 1
//        x in [0, 1]
// The optimal solution is x = 0.5, with dual value 0.5 for c.
LpModel TinyLp() {
  LpModel lp;
  lp.maximize = true;
  lp.variables.ids = {kX};
  lp.variables.lower_bounds = {0.0};
  lp.variables.upper_bounds = {1.0};
  lp.objective_linear_coefficients.ids = {kX};
  lp.objective_linear_coefficients.values = {1.0};
  lp.linear_constraints.ids = {kC};
  lp.linear_constraints.lower_bounds = {-kInf};
  lp.linear_constraints.upper_bounds = {1.0};
  lp.linear_constraint_matrix.row_ids = {kC};
  lp.linear_constraint_matrix.column_ids = {kX};
  lp.linear_constraint_matrix.coefficients = {2.0};
  return lp;
}

std::vector<std::pair<int64_t, double>> ToPairs(
    const SparseDoubleVectorProto& vector) {
  std::vector<std::pair<int64_t, double>> result;
  for (int i = 0; i < vector.ids_size(); ++i) {
    result.emplace_back(vector.ids(i), vector.values(i));
  }
  return result;
}

TEST(ValidateGlopParametersTest, Invalid) {
  glop::GlopParameters parameters;
  parameters.set_max_time_in_seconds(-1.0);
  EXPECT_THAT(ValidateGlopParameters(parameters),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("GlopParameters")));
}

TEST(GlopBridgeTest, Solve) {
  GlopBridge bridge(TinyLp().View());
  ASSERT_OK_AND_ASSIGN(const SolveResultProto result,
                       bridge.Solve(/*parameters=*/{}, /*model_parameters=*/{},
                                    /*message_cb=*/nullptr,
                                    /*interrupter=*/nullptr));
  EXPECT_EQ(result.termination().reason(), TERMINATION_REASON_OPTIMAL);
  ASSERT_THAT(result.solutions(), SizeIs(1));
  EXPECT_THAT(ToPairs(result.solutions(0).primal_solution().variable_values()),
              ElementsAre(Pair(kX, DoubleNear(0.5, kTol))));
  EXPECT_THAT(ToPairs(result.solutions(0).dual_solution().dual_values()),
              ElementsAre(Pair(kC, DoubleNear(0.5, kTol))));
}

// GlopSolver validates the parameters before calling GlopBridge::Solve(), so
// this is not covered by glop_solver_test.
TEST(GlopBridgeTest, SolveWithInvalidParameters) {
  GlopBridge bridge(TinyLp().View());
  glop::GlopParameters parameters;
  parameters.set_max_time_in_seconds(-1.0);
  EXPECT_THAT(bridge.Solve(parameters, /*model_parameters=*/{},
                           /*message_cb=*/nullptr, /*interrupter=*/nullptr),
              StatusIs(absl::StatusCode::kInvalidArgument,
                       HasSubstr("GlopParameters")));
}

TEST(GlopBridgeTest, Update) {
  GlopBridge bridge(TinyLp().View());

  // Set x <= 0.25, the optimal solution becomes x = 0.25.
  ModelUpdateProto update;
  update.mutable_variable_updates()->mutable_upper_bounds()->add_ids(kX);
  update.mutable_variable_updates()->mutable_upper_bounds()->add_values(0.25);
  bridge.Update(update);

  ASSERT_OK_AND_ASSIGN(const SolveResultProto result,
                       bridge.Solve(/*parameters=*/{}, /*model_parameters=*/{},
                                    /*message_cb=*/nullptr,
                                    /*interrupter=*/nullptr));
  EXPECT_EQ(result.termination().reason(), TERMINATION_REASON_OPTIMAL);
  ASSERT_THAT(result.solutions(), SizeIs(1));
  EXPECT_THAT(ToPairs(result.solutions(0).primal_solution().variable_values()),
              ElementsAre(Pair(kX, DoubleNear(0.25, kTol))));
}

}  // namespace
}  // namespace operations_research::math_opt
