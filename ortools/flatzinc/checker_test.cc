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

#include "ortools/flatzinc/checker.h"

#include <cstdint>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/flatzinc/model.h"
#include "ortools/util/logging.h"

namespace operations_research::fz {
namespace {

// Checks ortools_arg_max_int(x, z, 1, multiplier) with x = {3, 5, 1}.
bool CheckArgMax(const Argument& z, int64_t multiplier,
                 absl::flat_hash_map<Variable*, int64_t> z_values,
                 Model& model) {
  absl::flat_hash_map<Variable*, int64_t> values = std::move(z_values);
  std::vector<Variable*> x;
  for (const int64_t value : {3, 5, 1}) {
    x.push_back(model.AddVariable("x", Domain::Interval(0, 5), false));
    values[x.back()] = value;
  }
  model.AddConstraint("ortools_arg_max_int",
                      {Argument::VarRefArray(x), z, Argument::IntegerValue(1),
                       Argument::IntegerValue(multiplier)});
  SolverLogger logger;
  return CheckSolution(
      model, [&values](Variable* var) { return values.at(var); },
      [](Variable*) { return std::vector<int64_t>(); }, &logger);
}

TEST(CheckerTest, ArgMaxWithVariableIndex) {
  for (const int64_t index : {1, 2, 3}) {
    Model model("ArgMaxWithVariableIndex");
    Variable* z = model.AddVariable("z", Domain::Interval(1, 3), false);
    EXPECT_EQ(CheckArgMax(Argument::VarRef(z), 1, {{z, index}}, model),
              index == 2);
  }
}

TEST(CheckerTest, ArgMaxWithConstantIndex) {
  for (const int64_t index : {1, 2, 3}) {
    Model max_model("ArgMaxWithConstantIndex");
    EXPECT_EQ(CheckArgMax(Argument::IntegerValue(index), 1, {}, max_model),
              index == 2);
    Model min_model("ArgMinWithConstantIndex");
    EXPECT_EQ(CheckArgMax(Argument::IntegerValue(index), -1, {}, min_model),
              index == 3);
  }
}

}  // namespace
}  // namespace operations_research::fz
