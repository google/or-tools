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

#include "ortools/flatzinc/cp_model_fz_solver.h"

#include "gtest/gtest.h"
#include "ortools/flatzinc/model.h"
#include "ortools/flatzinc/parser.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/model.h"
#include "ortools/util/logging.h"

namespace operations_research::sat {
namespace {

TEST(CpModelFzSolverTest, OptionalCumulativeWithVariableCapacity) {
  fz::Model model("VariableCapacity");
  ASSERT_TRUE(fz::ParseFlatzincString(R"(
    var 0..10: start;
    var 0..10: capacity;
    constraint ortools_cumulative_opt([true], [start], [2], [3], capacity);
    solve minimize capacity;
  )", &model));

  Model sat_model;
  SolverLogger logger;
  const CpSolverResponse response =
      SolveFzWithCpModelProto(model, {}, {}, &sat_model, &logger);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 3);
}

}  // namespace
}  // namespace operations_research::sat
