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

#include "ortools/util/mp_model_solution_checker.h"

#include <cmath>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/logging.h"

namespace operations_research {

namespace {

using ::google::protobuf::contrib::parse_proto::ParseTextProtoOrDie;
using ::testing::HasSubstr;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;
using ::testing::status::IsOkAndHolds;
using ::testing::status::StatusIs;

TEST(IsSolutionFeasibleAndGetTightObjectiveBoundsTest, EmptyModel) {
  MPModelProto model;
  std::vector<double> solution;
  const sat::MipModelProtoWrapper wrapper(std::move(model));
  EXPECT_THAT(SolutionIsFeasible(wrapper, solution, {}), IsOkAndHolds(true));
  EXPECT_THAT(GetTightObjectiveBounds(wrapper, solution),
              IsOkAndHolds(Pair(0.0, 0.0)));
}

MPModelProto TestModel() {
  // Minimize 2x + 3y + b + 7
  // s.t.
  //  x in [0, 1]
  //  y in [0, 2]
  //  b in {0, 1}
  // 0.5 <= x + 1.5y <= 1.5
  // b = 1 => x <= 0.5
  return ParseTextProtoOrDie(R"pb(
    variable {
      name: "x"
      lower_bound: 0.0
      upper_bound: 1.0
      objective_coefficient: 2.0
    }
    variable {
      name: "y"
      lower_bound: 0.0
      upper_bound: 2.0
      objective_coefficient: 3.0
    }
    variable {
      name: "b"
      lower_bound: 0.0
      upper_bound: 1.0
      is_integer: true
      objective_coefficient: 1.0
    }
    constraint {
      name: "c1"
      var_index: [ 0, 1 ]
      coefficient: [ 1.0, 1.5 ]
      lower_bound: 0.5
      upper_bound: 1.5
    }
    general_constraint {
      indicator_constraint {
        var_index: 2
        var_value: 1
        constraint { name: "c2" var_index: 0 coefficient: 1.0 upper_bound: 0.5 }
      }
    }
    objective_offset: 7.0
  )pb");
}

struct IsSolutionFeasibleTestCase {
  std::string name;
  std::vector<double> sol;
  bool feas;
  std::pair<double, double> obj_bnds;
};

class IsSolutionFeasibleTest
    : public ::testing::TestWithParam<IsSolutionFeasibleTestCase> {};

TEST_P(IsSolutionFeasibleTest, FeasibleSolutionWithIndicatorConstraint) {
  const auto& test_case = GetParam();
  SolverLogger logger;
  logger.EnableLogging(true);
  int num_logs = 0;
  logger.AddInfoLoggingCallback([&](const std::string&) { ++num_logs; });
  const sat::MipModelProtoWrapper wrapper(TestModel());
  EXPECT_THAT(SolutionIsFeasible(wrapper, test_case.sol, {.logger = &logger}),
              IsOkAndHolds(test_case.feas));
  if (test_case.feas) {
    EXPECT_EQ(num_logs, 0);
  } else {
    // Exactly 1 log and 1 summary line.
    EXPECT_EQ(num_logs, 2);
  }
  EXPECT_THAT(
      GetTightObjectiveBounds(wrapper, test_case.sol),
      IsOkAndHolds(Pair(test_case.obj_bnds.first, test_case.obj_bnds.second)));
}

// var: x in [0, 1], y in [0, 2], b in {0, 1}
// obj: 2x + 3y + b + 7
// c1: 0.5 <= x + 1.5y <= 1.5
// c2: b = 1 => x <= 0.5
INSTANTIATE_TEST_SUITE_P(
    IsSolutionFeasibleTests, IsSolutionFeasibleTest,
    testing::ValuesIn<IsSolutionFeasibleTestCase>(
        {{"feasible_solution", {0.5, 0.0, 1.0}, true, {9, 9}},
         {"x_violated_down", {-0.25, 1.0, 0.0}, false, {9.5, 9.5}},
         {"x_violated_up", {1.25, 0.0, 0.0}, false, {9.5, 9.5}},
         {"b_non_integer", {0.5, 0.0, 0.5}, false, {8.5, 8.5}},
         {"c1_violated_up", {0.0, 2.0, 0.0}, false, {13.0, 13.0}},
         {"c1_violated_down", {0.0, 0.0, 0.0}, false, {7.0, 7.0}},
         {"c2_violated", {1.0, 0.0, 1.0}, false, {10.0, 10.0}},
         {"c2_deactivated", {1.0, 0.0, 0.0}, true, {9.0, 9.0}},
         {"inexact_objective",
          {std::nextafter(0.5, 1.0), 0.0, 0.0},
          true,
          {8, std::nextafter(8.0, 9.0)}}}),
    [](const ::testing::TestParamInfo<IsSolutionFeasibleTest::ParamType>&
           info) { return info.param.name; });

TEST(IsSolutionFeasibleTest, ConstraintTolerance) {
  MPModelProto model = ParseTextProtoOrDie(R"pb(
    variable { name: "x" }
    variable { name: "y" }
    variable { name: "z" }
    constraint {
      name: "c1"
      var_index: [ 0, 1, 2 ]
      coefficient: [ 1, 0.5, 1 ]
      upper_bound: 0.0
    }
  )pb");
  const sat::MipModelProtoWrapper wrapper(std::move(model));
  // Usual sum would make the solution feasible.
  const std::vector<double> solution = {1e100, std::nextafter(0.0, 1.0),
                                        -1e100};
  EXPECT_THAT(SolutionIsFeasible(wrapper, solution, {}), IsOkAndHolds(false));
}

TEST(IsSolutionFeasibleTest, NegativeVariableTolerance) {
  MPModelProto model;
  const sat::MipModelProtoWrapper wrapper(std::move(model));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {}, {.variable_tolerance = -0.1}),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("negative")));
}

TEST(IsSolutionFeasibleTest, NegativeIntegerTolerance) {
  MPModelProto model;
  const sat::MipModelProtoWrapper wrapper(std::move(model));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {}, {.integer_tolerance = -0.1}),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("negative")));
}

TEST(IsSolutionFeasibleTest, WrongSolutionSize) {
  const sat::MipModelProtoWrapper wrapper(TestModel());
  EXPECT_THAT(SolutionIsFeasible(wrapper, {1.0, 2.0}, {}),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("size")));
  EXPECT_THAT(GetTightObjectiveBounds(wrapper, {1.0, 2.0}),
              StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("size")));
}

TEST(IsSolutionFeasibleTest, WrongVarIndex) {
  MPModelProto model = ParseTextProtoOrDie(R"pb(
    constraint { var_index: 123 coefficient: 1.0 lower_bound: 0.0 }
  )pb");
  const sat::MipModelProtoWrapper wrapper(std::move(model));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {}, {}),
      StatusIs(absl::StatusCode::kInvalidArgument, HasSubstr("index 123")));
}

TEST(IsSolutionFeasibleTest,
     PerConstraintToleranceAcceptsExactBoundaryAndRejectsOneUlpBeyond) {
  constexpr double kInf = std::numeric_limits<double>::infinity();
  const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
    variables { name: "x" lower_bound: -10.0 upper_bound: 10.0 }
    variables { name: "y" lower_bound: -10.0 upper_bound: 10.0 }
    variables {
      name: "b"
      lower_bound: 0.0
      upper_bound: 1.0
      is_integer: true
      maximum_distance_to_integer: 0.0
    }
    constraints {
      name: "c_linear"
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: 1.0
      upper_bound: 2.0
      tolerance: 0.25
    }
    constraints {
      name: "c_indicator"
      enforcement_vars: [ 2 ]
      enforcement_values: [ 1 ]
      vars: [ 1 ]
      coeffs: [ 1.0 ]
      lower_bound: 1.0
      upper_bound: 2.0
      tolerance: 0.125
    }
  )pb");
  const sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);

  // Points right on `lb - t` and `ub + t` are feasible.
  EXPECT_THAT(SolutionIsFeasible(wrapper, {0.75, 0.875, 1.0}, {}),
              IsOkAndHolds(true));
  EXPECT_THAT(SolutionIsFeasible(wrapper, {2.25, 2.125, 1.0}, {}),
              IsOkAndHolds(true));

  // Points one ULP beyond `lb - t` or `ub + t` are rejected.
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {std::nextafter(0.75, -kInf), 1.5, 1.0}, {}),
      IsOkAndHolds(false));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {std::nextafter(2.25, kInf), 1.5, 1.0}, {}),
      IsOkAndHolds(false));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {1.5, std::nextafter(0.875, -kInf), 1.0}, {}),
      IsOkAndHolds(false));
  EXPECT_THAT(
      SolutionIsFeasible(wrapper, {1.5, std::nextafter(2.125, kInf), 1.0}, {}),
      IsOkAndHolds(false));

  // Deactivating the indicator skips its check.
  EXPECT_THAT(SolutionIsFeasible(wrapper, {1.5, 9.0, 0.0}, {}),
              IsOkAndHolds(true));
}

TEST(IsSolutionFeasibleTest,
     NonDyadicPerConstraintToleranceCheckedOverRealsWithoutInwardRounding) {
  constexpr double kInf = std::numeric_limits<double>::infinity();
  constexpr double kTol = 1e-6;
  const sat::MipModelProto exact_proto = ParseTextProtoOrDie(R"pb(
    variables { name: "x0" lower_bound: -10.0 upper_bound: 10.0 }
    variables { name: "x1" lower_bound: -10.0 upper_bound: 10.0 }
    constraints {
      name: "eq_with_tol"
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 1.0
      upper_bound: 1.0
      tolerance: 1e-6
    }
  )pb");
  const sat::MipModelProtoWrapper exact_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(exact_proto);

  // Materializing F_out by rounding `1.0 - 1e-6` up and `1.0 + 1e-6` down to
  // double produces a strictly narrower interval that wrongly rejects points in
  // exact F_out such as `{1.0, -1e-6}` and `{1.0, 1e-6}`.
  const auto [lb_floor, lb_ceil] = SumBounds(1.0, -kTol);
  const auto [ub_floor, ub_ceil] = SumBounds(1.0, kTol);
  ASSERT_LT(lb_floor, lb_ceil);
  ASSERT_LT(ub_floor, ub_ceil);
  sat::MipModelProto inward_rounded_proto = exact_proto;
  inward_rounded_proto.mutable_constraints(0)->set_lower_bound(lb_ceil);
  inward_rounded_proto.mutable_constraints(0)->set_upper_bound(ub_floor);
  inward_rounded_proto.mutable_constraints(0)->set_tolerance(0.0);
  const sat::MipModelProtoWrapper inward_rounded_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(inward_rounded_proto);
  EXPECT_THAT(SolutionIsFeasible(inward_rounded_wrapper, {1.0, -kTol}, {}),
              IsOkAndHolds(false));
  EXPECT_THAT(SolutionIsFeasible(inward_rounded_wrapper, {1.0, kTol}, {}),
              IsOkAndHolds(false));
  EXPECT_THAT(SolutionIsFeasible(inward_rounded_wrapper,
                                 {1.0, -std::nextafter(kTol, 0.0)}, {}),
              IsOkAndHolds(false));
  EXPECT_THAT(SolutionIsFeasible(inward_rounded_wrapper,
                                 {1.0, std::nextafter(kTol, 0.0)}, {}),
              IsOkAndHolds(false));

  // `SolutionIsFeasible` checks over R, accepting exact F_out points and
  // rejecting points one ULP of `kTol` beyond `lb - kTol` or `ub + kTol`.
  EXPECT_THAT(SolutionIsFeasible(exact_wrapper, {1.0, -kTol}, {}),
              IsOkAndHolds(true));
  EXPECT_THAT(
      SolutionIsFeasible(exact_wrapper, {1.0, -std::nextafter(kTol, 0.0)}, {}),
      IsOkAndHolds(true));
  EXPECT_THAT(
      SolutionIsFeasible(exact_wrapper, {1.0, -std::nextafter(kTol, kInf)}, {}),
      IsOkAndHolds(false));
  EXPECT_THAT(SolutionIsFeasible(exact_wrapper, {1.0, kTol}, {}),
              IsOkAndHolds(true));
  EXPECT_THAT(
      SolutionIsFeasible(exact_wrapper, {1.0, std::nextafter(kTol, 0.0)}, {}),
      IsOkAndHolds(true));
  EXPECT_THAT(
      SolutionIsFeasible(exact_wrapper, {1.0, std::nextafter(kTol, kInf)}, {}),
      IsOkAndHolds(false));

  // A tiny `ct.tolerance()` is honored exactly over R.
  const sat::MipModelProto combined_proto = ParseTextProtoOrDie(R"pb(
    variables { name: "x0" lower_bound: -10.0 upper_bound: 10.0 }
    variables { name: "x1" lower_bound: -10.0 upper_bound: 10.0 }
    constraints {
      name: "combined_tol"
      vars: [ 0, 1 ]
      coeffs: [ 1.0, 1.0 ]
      lower_bound: 0.0
      upper_bound: 0.0
      tolerance: 1e-20
    }
  )pb");
  const sat::MipModelProtoWrapper combined_wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(combined_proto);
  EXPECT_THAT(SolutionIsFeasible(combined_wrapper, {-1e-20, 0.0}, {}),
              IsOkAndHolds(true));
  EXPECT_THAT(SolutionIsFeasible(combined_wrapper,
                                 {-std::nextafter(1e-20, kInf), 0.0}, {}),
              IsOkAndHolds(false));
}

TEST(IsSolutionFeasibleTest,
     ViolationMessagesReportExactActivityWithoutConstraintTolerance) {
  // With `x = 5` and `tolerance = 1`:
  // - `lb_only` violates `x >= 7` by 2 (`5 + 1 < 7`).
  // - `ub_only` violates `x <= 3` by 2 (`5 - 1 > 3`).
  // - `both` violates both sides; its upper bound check must still use the
  //   exact activity minus the tolerance (`5 - 1 > 3`) after the lower bound
  //   violation was reported.
  // Every message must report the exact activity `[5, 5]` (without the
  // tolerance) and the exact violation amount.
  const sat::MipModelProto proto = ParseTextProtoOrDie(R"pb(
    variables { name: "x" lower_bound: -10.0 upper_bound: 10.0 }
    constraints {
      name: "lb_only"
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: 7.0
      upper_bound: 100.0
      tolerance: 1.0
    }
    constraints {
      name: "ub_only"
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: -100.0
      upper_bound: 3.0
      tolerance: 1.0
    }
    constraints {
      name: "both"
      vars: [ 0 ]
      coeffs: [ 1.0 ]
      lower_bound: 7.0
      upper_bound: 3.0
      tolerance: 1.0
    }
  )pb");
  const sat::MipModelProtoWrapper wrapper =
      sat::MipModelProtoWrapper::FromMipModelProto(proto);
  SolverLogger logger;
  logger.EnableLogging(true);
  std::vector<std::string> logs;
  logger.AddInfoLoggingCallback(
      [&](const std::string& message) { logs.push_back(message); });

  EXPECT_THAT(SolutionIsFeasible(wrapper, {5.0}, {.logger = &logger}),
              IsOkAndHolds(false));
  EXPECT_THAT(
      logs,
      UnorderedElementsAre(
          HasSubstr("'lb_only' >= 7 violated by 2 (> 1) exact activity in "
                    "[5, 5]"),
          HasSubstr("'ub_only' <= 3 violated by 2 (> 1) exact activity in "
                    "[5, 5]"),
          HasSubstr("'both' >= 7 violated by 2 (> 1) exact activity in [5, 5]"),
          HasSubstr("'both' <= 3 violated by 2 (> 1) exact activity in "
                    "[5, 5]"),
          HasSubstr("solution has 4 violations with max error 2")));
}

}  // namespace

}  // namespace operations_research
