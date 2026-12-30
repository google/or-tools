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

#include "ortools/sat/presolve/cp_model_expand.h"

#include <cstdint>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/container_logging.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/solution_crush.pb.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::google::protobuf::contrib::parse_proto::ParseTextOrDie;
using ::google::protobuf::contrib::parse_proto::ParseTextProtoOrDie;

CpSolverResponse SolveAndCheck(
    const CpModelProto& initial_model, absl::string_view extra_parameters = "",
    absl::btree_set<std::vector<int>>* solutions = nullptr) {
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_log_search_progress(true);
  if (!extra_parameters.empty()) {
    params.MergeFrom(ParseTextOrDie<SatParameters>(extra_parameters));
  }
  auto observer = [&](const CpSolverResponse& response) {
    VLOG(1) << response;
    EXPECT_TRUE(SolutionIsFeasible(
        initial_model, std::vector<int64_t>(response.solution().begin(),
                                            response.solution().end())));
    if (solutions != nullptr) {
      std::vector<int> solution;
      for (int var = 0; var < initial_model.variables_size(); ++var) {
        solution.push_back(response.solution(var));
      }
      solutions->insert(solution);
    }
  };
  Model model;
  model.Add(NewSatParameters(params));
  model.Add(NewFeasibleSolutionObserver(observer));
  return SolveCpModel(initial_model, &model);
}

TEST(ReservoirExpandTest, NoOptionalAndInitiallyFeasible) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # x
    variables { domain: [ 0, 2 ] }  # y
    variables { domain: [ 0, 2 ] }  # z
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 2 }
        min_level: 0
        max_level: 4
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(27, solutions.size());
}

TEST(ReservoirExpandTest, SimpleSemaphore) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        max_level: 2
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        active_literals: [ 2, 2 ]
        level_changes { offset: -1 }
        level_changes { offset: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(187, solutions.size());
}

TEST(ReservoirExpandTest, SimpleSemaphoreWithEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      reservoir {
        max_level: 2
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        active_literals: [ 2, 2 ]
        level_changes { offset: -1 }
        level_changes { offset: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(187 + 11 * 11 * 2, solutions.size());
}

TEST(ReservoirExpandTest, GizaReport) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        level_changes: { offset: 10 }
        level_changes: { offset: 1 }
        level_changes: { offset: -1 }
        min_level: 0
        max_level: 10
      }
    }
    constraints {
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(OPTIMAL, response.status());
}

TEST(ReservoirExpandTest, GizaReportReverse) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        level_changes: { offset: 10 }
        level_changes: { offset: 1 }
        level_changes: { offset: -1 }
        min_level: 0
        max_level: 10
      }
    }
    constraints {
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(OPTIMAL, response.status());
}

TEST(ReservoirExpandTest, RepeatedTimesWithDifferentActivationVariables) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: -10 }
        active_literals: [ 2, 2, 3 ]
        min_level: 0
        max_level: 2
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  // First two time variables should be unconstrained giving us 3x3 solutions.
  EXPECT_EQ(9, solutions.size());
}

TEST(ReservoirExpandTest, NoOptionalAndInitiallyFeasibleWithConsumption) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # x
    variables { domain: [ 0, 2 ] }  # y
    variables { domain: [ 0, 2 ] }  # z
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        level_changes: { offset: -1 }
        level_changes: { offset: -1 }
        level_changes: { offset: 2 }
        min_level: 0
        max_level: 2
      }
    }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(2, solutions.size());
}

TEST(ReservoirExpandTest, NoOptionalAndInitiallyFeasibleAndOverloaded) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # x
    variables { domain: [ 0, 2 ] }  # y
    variables { domain: [ 0, 2 ] }  # z
    constraints {
      reservoir {
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 2 }
        min_level: 0
        max_level: 2
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(INFEASIBLE, response.status());
  EXPECT_EQ(0, solutions.size());
}

TEST(ReservoirExpandTest, OneUnschedulableOptionalAndInitiallyFeasible) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }  # true
    variables { domain: [ 0, 2 ] }  # x
    variables { domain: [ 0, 1 ] }  # presence_y
    variables { domain: [ 0, 2 ] }  # y
    constraints {
      reservoir {
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: 2 }
        active_literals: [ 0, 2 ]
        min_level: 0
        max_level: 2
      }
    }
    constraints {
      enforcement_literal: -3
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(3, solutions.size());
}

TEST(ReservoirExpandTest, OptionalWithConsumption) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # presence_x
    variables { domain: [ 0, 1 ] }  # x
    variables { domain: [ 0, 1 ] }  # presence_y
    variables { domain: [ 0, 1 ] }  # y
    constraints {
      reservoir {
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        level_changes: { offset: 1 }
        level_changes: { offset: -1 }
        active_literals: [ 0, 2 ]
        min_level: 0
        max_level: 2
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: -3
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(6, solutions.size());
}

TEST(ReservoirExpandTest, FalseActive) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }    # x12
    variables { domain: [ 0, 0 ] }    # start
    variables { domain: [ 2, 2 ] }    # fill_time_2
    variables { domain: [ 12, 12 ] }  # empty_time_8
    variables { domain: [ 1, 1 ] }
    constraints {
      reservoir {
        max_level: 20
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        level_changes: { offset: 10 }
        level_changes: { offset: 5 }
        level_changes: { offset: -3 }
        active_literals: [ 4, 1, 0 ]
      }
    }
  )pb");
  const CpSolverResponse response = Solve(initial_model);
  EXPECT_EQ(OPTIMAL, response.status());
}

TEST(ReservoirExpandTest, VariableDemandNearOverflow) {
  // With c = kint64max / 6, the demand c * x0 + c passes
  // PossibleIntegerOverflow() (c + 2c <= kint64max / 2), but the enforced
  // constraint new_var - (c * x0 + c) == 0 of the expansion would not
  // (2c + 2c > kint64max / 2). The max level is less than 2c so that the
  // reservoir is not trivially satisfied.
  const CpModelProto model_positive = ParseTestProto(R"pb(
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 2500000000000000000
        time_exprs { offset: 0 }
        active_literals: 1
        level_changes {
          vars: 0
          coeffs: 1537228672809129301
          offset: 1537228672809129301
        }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model_positive), "");
  EXPECT_EQ(
      SolveWithParameters(model_positive, "cp_model_presolve:true").status(),
      CpSolverStatus::OPTIMAL);
  EXPECT_EQ(
      SolveWithParameters(model_positive, "cp_model_presolve:false").status(),
      CpSolverStatus::OPTIMAL);

  const CpModelProto model_negative = ParseTestProto(R"pb(
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -2500000000000000000
        max_level: 0
        time_exprs { offset: 0 }
        active_literals: 1
        level_changes {
          vars: 0
          coeffs: 1537228672809129301
          offset: -1537228672809129301
        }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model_negative), "");
  EXPECT_EQ(
      SolveWithParameters(model_negative, "cp_model_presolve:true").status(),
      CpSolverStatus::OPTIMAL);
  EXPECT_EQ(
      SolveWithParameters(model_negative, "cp_model_presolve:false").status(),
      CpSolverStatus::OPTIMAL);

  // With c = kint64max / 8, the enforced constraint of the expansion passes
  // PossibleIntegerOverflow() (2c + 2c <= kint64max / 2). The max level is
  // again less than 2c.
  const CpModelProto model_within_limit = ParseTestProto(R"pb(
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 2000000000000000000
        time_exprs { offset: 0 }
        active_literals: 1
        level_changes {
          vars: 0
          coeffs: 1152921504606846975
          offset: 1152921504606846975
        }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model_within_limit), "");
  EXPECT_EQ(SolveWithParameters(model_within_limit, "cp_model_presolve:false")
                .status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, CombinedSumOverflowTrueActiveVarDemands) {
  const CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 2500000000000000000
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        active_literals: [ 2, 2 ]
        level_changes {
          vars: 0
          coeffs: 1500000000000000000
          offset: -1500000000000000000
        }
        level_changes {
          vars: 3
          coeffs: 1500000000000000000
          offset: -1500000000000000000
        }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_EQ(SolveWithParameters(model, "cp_model_presolve:false").status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, CombinedSumOverflowPositiveFixedDemand) {
  const CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 3000000000000000000
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        active_literals: [ 2, 1 ]
        level_changes {
          vars: 0
          coeffs: 1500000000000000000
          offset: -1500000000000000000
        }
        level_changes { offset: 2000000000000000000 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_EQ(SolveWithParameters(model, "cp_model_presolve:false").status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, CombinedSumOverflowNegatedFixedDemand) {
  const CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ -2, -1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ -2, -1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 2500000000000000000
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        time_exprs { offset: 2 }
        active_literals: [ 2, 2, -2 ]
        level_changes {
          vars: 0
          coeffs: 1000000000000000000
          offset: 2000000000000000000
        }
        level_changes {
          vars: 3
          coeffs: 1000000000000000000
          offset: 2000000000000000000
        }
        level_changes { offset: 1000000000000000000 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_EQ(SolveWithParameters(model, "cp_model_presolve:false").status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, CombinedSumOverflowOptionalVarDemand) {
  const CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 2000000000000000000 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 3000000000000000000
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        active_literals: [ 2, 1 ]
        level_changes {
          vars: 0
          coeffs: 1500000000000000000
          offset: -1500000000000000000
        }
        level_changes { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_EQ(SolveWithParameters(model, "cp_model_presolve:false").status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, CombinedSumOverflowDomainOffsetShift) {
  const CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    constraints {
      reservoir {
        min_level: -9000000000000000000
        max_level: 2000000000000000000
        time_exprs { offset: 0 }
        active_literals: [ 1 ]
        level_changes { vars: 0 coeffs: 1 offset: 2000000000000000000 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_EQ(SolveWithParameters(model, "cp_model_presolve:false").status(),
            CpSolverStatus::OPTIMAL);
}

TEST(ReservoirExpandTest, EncodeCumulativeAsReservoirKeepsVariableDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { offset: 0 }
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      interval {
        start { offset: 0 }
        end { offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 1 }
        intervals: [ 0, 1 ]
        demands { vars: 0 coeffs: 1 }
        demands { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response = SolveAndCheck(
      initial_model,
      "cp_model_presolve:false, encode_cumulative_as_reservoir:true, "
      "expand_reservoir_using_circuit:false",
      &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  const absl::btree_set<std::vector<int>> expected{{0, 0}, {0, 1}, {1, 0}};
  EXPECT_EQ(solutions, expected);
}

TEST(ReservoirExpandTest, ExpandReservoirUsingCircuitPreservesSolutionHint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        max_level: 2
        time_exprs { offset: 1 }
        time_exprs { offset: 1 }
        time_exprs { offset: 1 }
        time_exprs { offset: 2 }
        time_exprs { offset: 3 }
        level_changes: { offset: -1 }
        level_changes: { offset: -1 }
        level_changes: { offset: 2 }
        level_changes: { offset: -2 }
        level_changes: { offset: 1 }
        active_literals: [ 0, 0, 0, 1, 0 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 0 ]
    }
  )pb");

  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response = SolveAndCheck(
      initial_model, "expand_reservoir_using_circuit:true", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
}

TEST(ReservoirExpandTest, ExpandReservoirUsingCircuitWithEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      reservoir {
        max_level: 1
        time_exprs { offset: 1 }
        time_exprs { offset: 1 }
        time_exprs { offset: 2 }
        time_exprs { offset: 3 }
        level_changes: { offset: -1 }
        level_changes: { offset: 1 }
        level_changes: { offset: -2 }
        level_changes: { offset: 1 }
        active_literals: [ 0, 0, 1, 0 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 1, 0, 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response = SolveAndCheck(
      initial_model, "expand_reservoir_using_circuit:true", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(2 + 2 * 2, solutions.size());
}

TEST(ReservoirExpandTest,
     ExpandReservoirUsingCircuitWithoutActiveLiteralsAndWithHint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 1
        time_exprs { offset: 0 }
        time_exprs { vars: 0 coeffs: 1 }
        level_changes { offset: 1 }
        level_changes { offset: -1 }
      }
    }
    solution_hint {
      vars: [ 0 ]
      values: [ 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response = SolveAndCheck(
      initial_model,
      "expand_reservoir_using_circuit:true cp_model_presolve:false",
      &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(solutions.size(), 2);
}

TEST(ReservoirExpandTest, ExpandReservoirUsingSumWithEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      reservoir {
        max_level: 2
        time_exprs { offset: 1 }
        time_exprs { offset: 1 }
        time_exprs { offset: 2 }
        time_exprs { offset: 2 }
        level_changes: { offset: 1 }
        level_changes: { offset: 2 }
        level_changes: { offset: 1 }
        level_changes: { offset: 2 }
        active_literals: [ 0, -1, 1, -2 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  // There is a single solution when the constraint is enforced. Otherwise
  // all the variable values are possible.
  EXPECT_EQ(1 + 2 * 2, solutions.size());
}

TEST(ReservoirExpandTest, NegatedActiveLiteralsPreserveHint) {
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      constraints {
        reservoir {
          min_level: -1
          max_level: 1
          time_exprs { offset: 0 }
          time_exprs { offset: 1 }
          level_changes { offset: 1 }
          level_changes { offset: -2 }
          active_literals: [ -1, -1 ]
        }
      }
      solution_hint { vars: 0 values: 0 }
    )pb");
    const CpSolverResponse response =
        SolveAndCheck(initial_model, "cp_model_presolve:false");
    EXPECT_EQ(OPTIMAL, response.status());
  }
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }  # x
      variables { domain: [ 0, 1 ] }  # y
      constraints {
        reservoir {
          min_level: -4
          max_level: 4
          time_exprs { offset: 0 }
          time_exprs { offset: 0 }
          time_exprs { offset: 4 }
          time_exprs { offset: 0 }
          level_changes { offset: -3 }
          level_changes { offset: -1 }
          level_changes { offset: 2 }
          level_changes { offset: -2 }
          active_literals: [ 0, 1, 0, -1 ]
        }
      }
      objective {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
      }
      solution_hint {
        vars: [ 0, 1 ]
        values: [ 0, 1 ]
      }
    )pb");
    Model model;
    SatParameters params;
    params.set_num_workers(1);
    params.set_debug_crash_if_presolve_breaks_hint(true);
    model.Add(NewSatParameters(params));
    const CpSolverResponse response = SolveCpModel(initial_model, &model);
    EXPECT_EQ(OPTIMAL, response.status());
  }
}

TEST(IntModExpandTest, FzTest) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 50, 60 ] }  # x
    variables { domain: [ 1, 5 ] }    # y
    variables { domain: [ 5, 5 ] }    # mod
    constraints {
      int_mod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(8, solutions.size());
}

TEST(IntModExpandTest, FzTestVariableMod) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 50, 60 ] }  # x
    variables { domain: [ 1, 5 ] }    # y
    variables { domain: [ 4, 5 ] }    # mod
    constraints {
      int_mod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  absl::btree_set<std::vector<int>> expected{
      {50, 2, 4}, {51, 1, 5}, {51, 3, 4}, {52, 2, 5}, {53, 1, 4}, {53, 3, 5},
      {54, 2, 4}, {54, 4, 5}, {55, 3, 4}, {56, 1, 5}, {57, 1, 4}, {57, 2, 5},
      {58, 2, 4}, {58, 3, 5}, {59, 3, 4}, {59, 4, 5}};
  EXPECT_EQ(found_solutions, expected);
  EXPECT_EQ(16, found_solutions.size());
}

TEST(IntModExpandTest, Issue2420) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 65535 ] }  # b
    variables { domain: [ 192, 192 ] }
    variables { domain: [ 127, 137 ] }  # x
    constraints {
      int_mod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());
  absl::btree_set<std::vector<int>> expected{
      {55, 192, 137}, {56, 192, 136}, {57, 192, 135}, {58, 192, 134},
      {59, 192, 133}, {60, 192, 132}, {61, 192, 131}, {62, 192, 130},
      {63, 192, 129}, {64, 192, 128}, {65, 192, 127}};
  EXPECT_EQ(found_solutions, expected);
  EXPECT_EQ(11, found_solutions.size());
}

TEST(IntModExpandTest, VariableMod) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 3, 10 ] }
    variables { domain: [ 1, 4 ] }
    constraints {
      int_mod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());
  absl::btree_set<std::vector<int>> expected{
      {0, 3, 1}, {0, 3, 3},  {0, 4, 1}, {0, 4, 2},  {0, 4, 4},  {0, 5, 1},
      {0, 6, 1}, {0, 6, 2},  {0, 6, 3}, {0, 7, 1},  {0, 8, 1},  {0, 8, 2},
      {0, 8, 4}, {0, 9, 1},  {0, 9, 3}, {0, 10, 1}, {0, 10, 2}, {1, 3, 2},
      {1, 4, 3}, {1, 5, 2},  {1, 5, 4}, {1, 7, 2},  {1, 7, 3},  {1, 9, 2},
      {1, 9, 4}, {1, 10, 3}, {2, 5, 3}, {2, 6, 4},  {2, 8, 3},  {2, 10, 4},
      {3, 3, 4}, {3, 7, 4}};
  EXPECT_EQ(found_solutions, expected);
  EXPECT_EQ(32, found_solutions.size());
}

TEST(IntModExpansionTest, ExpandIntModPreservesSolutionHint) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 30 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      int_mod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 5, 26, 7 ]
    }
  )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(IntProdExpandTest, EnforcementLiterals) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }       # b
    variables { domain: [ -100, 100 ] }  # x
    variables { domain: [ -100, 100 ] }  # y
    variables { domain: [ -100, 100 ] }  # z
    constraints {
      enforcement_literal: 0
      int_prod {
        target { offset: 27 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }       # b
    variables { domain: [ -100, 100 ] }  # x
    variables { domain: [ -100, 100 ] }  # y
    variables { domain: [ -100, 100 ] }  # z
    variables { domain: [ -10000, 10000 ] }
    constraints {}
    constraints {
      enforcement_literal: 0
      int_prod {
        target { vars: 4 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: 0
      int_prod {
        target { offset: 27 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
      }
    })pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(IntProdExpandTest, LeftCase) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -50, -40, 10, 20 ] }  # x
    variables { domain: [ 0, 1 ] }              # y
    variables { domain: [ -100, 100 ] }         # p
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(44, solutions.size());
}

TEST(IntProdExpandTest, RightCase) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -50, -40, 10, 20 ] }  # x
    variables { domain: [ 0, 1 ] }              # y
    variables { domain: [ -100, 100 ] }         # p
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(44, solutions.size());
}

TEST(IntProdExpandTest, LeftAcrossZero) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -6, 6 ] }    # x
    variables { domain: [ 2, 4 ] }     # y
    variables { domain: [ -30, 30 ] }  # p
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  absl::btree_set<std::vector<int>> expected{
      {-6, 2, -12}, {-6, 3, -18}, {-6, 4, -24}, {-5, 2, -10}, {-5, 3, -15},
      {-5, 4, -20}, {-4, 2, -8},  {-4, 3, -12}, {-4, 4, -16}, {-3, 2, -6},
      {-3, 3, -9},  {-3, 4, -12}, {-2, 2, -4},  {-2, 3, -6},  {-2, 4, -8},
      {-1, 2, -2},  {-1, 3, -3},  {-1, 4, -4},  {0, 2, 0},    {0, 3, 0},
      {0, 4, 0},    {1, 2, 2},    {1, 3, 3},    {1, 4, 4},    {2, 2, 4},
      {2, 3, 6},    {2, 4, 8},    {3, 2, 6},    {3, 3, 9},    {3, 4, 12},
      {4, 2, 8},    {4, 3, 12},   {4, 4, 16},   {5, 2, 10},   {5, 3, 15},
      {5, 4, 20},   {6, 2, 12},   {6, 3, 18},   {6, 4, 24},
  };
  EXPECT_EQ(solutions.size(), 13 * 3);
  EXPECT_EQ(solutions, expected);
}

TEST(IntProdExpandTest, TestLargerArity) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -6, 6 ] }    # x
    variables { domain: [ 2, 4 ] }     # y
    variables { domain: [ 1, 2 ] }     # z
    variables { domain: [ -30, 30 ] }  # p
    constraints {
      int_prod {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  const Domain dx = ReadDomainFromProto(initial_model.variables(0));
  const Domain dy = ReadDomainFromProto(initial_model.variables(1));
  const Domain dz = ReadDomainFromProto(initial_model.variables(2));
  const Domain dp = ReadDomainFromProto(initial_model.variables(3));

  absl::btree_set<std::vector<int>> expected;
  for (const int vx : dx.Values()) {
    for (const int vy : dy.Values()) {
      for (const int vz : dz.Values()) {
        if (dp.Contains(vx * vy * vz)) {
          expected.insert(std::vector<int>{vx, vy, vz, vx * vy * vz});
        }
      }
    }
  }

  EXPECT_EQ(solutions, expected);
}

TEST(IntProdExpandTest, TestLargerAffineProd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -6, 6 ] }    # x
    variables { domain: [ 2, 4 ] }     # y
    variables { domain: [ 1, 2 ] }     # z
    variables { domain: [ -30, 30 ] }  # p
    constraints {
      int_prod {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 offset: 2 }
        exprs { vars: 0 coeffs: 3 offset: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 2 offset: -1 }
        exprs { vars: 1 coeffs: 3 }
        exprs { vars: 2 coeffs: 1 offset: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  const Domain dx = ReadDomainFromProto(initial_model.variables(0));
  const Domain dy = ReadDomainFromProto(initial_model.variables(1));
  const Domain dz = ReadDomainFromProto(initial_model.variables(2));
  const Domain dp = ReadDomainFromProto(initial_model.variables(3));

  absl::btree_set<std::vector<int>> expected;
  for (const int vx : dx.Values()) {
    for (const int vy : dy.Values()) {
      for (const int vz : dz.Values()) {
        const int p = (vx + 2) * (2 * vx + 1) * vy * (2 * vy - 1) * (3 * vy) *
                      (2 * vz + 1);
        if (dp.Contains(p)) {
          expected.insert(std::vector<int>{vx, vy, vz, p});
        }
      }
    }
  }

  EXPECT_EQ(solutions, expected);
}

TEST(IntProdExpansionTest, ExpandNonBinaryIntProdPreservesSolutionHint) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 500 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4 ]
      values: [ 360, 3, 4, 5, 6 ]
    }
  )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(ElementExpandTest, InfeasibleFixedIndex) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 4, 4 ] }
    variables { domain: [ 0, 7 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 4 }
        exprs { offset: 2 }
        exprs { offset: 3 }
        exprs { offset: 2 }
      }
    }
  )pb");

  EXPECT_EQ(SolveAndCheck(initial_model, "cp_model_presolve:false").status(),
            CpSolverStatus::INFEASIBLE);
}

TEST(ElementExpandTest, FixedIndex) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 0, 7 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 4 }
        exprs { offset: 2 }
        exprs { offset: 3 }
        exprs { offset: 2 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{2, 3}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, InfeasibleFixedIndexWithEnforcementLiteral) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 4, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 4 }
        exprs { offset: 2 }
        exprs { offset: 3 }
        exprs { offset: 2 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected;
  for (int index = 4; index <= 5; ++index) {
    for (int target = 0; target <= 7; ++target) {
      expected.insert({index, target, 0});
    }
  }
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, FixedIndexWithEnforcementLiteral) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 4 }
        exprs { offset: 2 }
        exprs { offset: 3 }
        exprs { offset: 2 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{3, 2, 1}};
  for (int index = 3; index <= 5; ++index) {
    for (int target = 0; target <= 7; ++target) {
      expected.insert({index, target, 0});
    }
  }
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, SharedVariable) {
  // 2i+1 = {3, 5, 4, 2}[i-1]
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 7 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 offset: -1 }
        linear_target { vars: 0 coeffs: 2 offset: 1 }
        exprs { offset: 3 }
        exprs { offset: 5 }
        exprs { offset: 4 }
        exprs { offset: 2 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{1}, {2}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, SharedVariableWithEnforcementLiteral) {
  // 2i+1 = {3, 5, 4, 2}[i-1]
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      element {
        linear_index { vars: 0 coeffs: 1 offset: -1 }
        linear_target { vars: 0 coeffs: 2 offset: 1 }
        exprs { offset: 3 }
        exprs { offset: 5 }
        exprs { offset: 4 }
        exprs { offset: 2 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{0, 0}, {1, 0}, {2, 0}, {3, 0},
                                             {4, 0}, {5, 0}, {6, 0}, {7, 0},
                                             {1, 1}, {2, 1}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, ConstantArray) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -1, 5 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 3, 3 ] }
    variables { domain: [ 4, 4 ] }
    variables { domain: [ 5, 5 ] }
    variables { domain: [ 0, 7 ] }
    constraints {
      element {
        index: 0,
        vars: [ 1, 2, 3, 4, 1 ],
        target: 5
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{
      {0, 1, 3, 4, 5, 1}, {1, 1, 3, 4, 5, 3}, {2, 1, 3, 4, 5, 4},
      {3, 1, 3, 4, 5, 5}, {4, 1, 3, 4, 5, 1},
  };
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest, ConstantArrayWithEnforcementLiteral) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -1, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 1 }
        exprs { offset: 3 }
        exprs { offset: 4 }
        exprs { offset: 5 }
        exprs { offset: 1 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{
      {0, 1, 1}, {1, 3, 1}, {2, 4, 1}, {3, 5, 1}, {4, 1, 1}};
  for (int index = -1; index <= 5; ++index) {
    for (int target = 0; target <= 7; ++target) {
      expected.insert({index, target, 0});
    }
  }
  EXPECT_EQ(found_solutions, expected);
}

TEST(ElementExpandTest,
     EnforcedVariableElementWithLargeIndexDomainAndUnusedTarget) {
  // Regression test for enforced element with a huge index domain and a unique
  // removable target variable. The index domain is such that max(0, UB) -
  // min(0, LB) <= kint64max / 2.
  const CpModelProto fuzzer_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables {
      domain: [
        -2148831703394303963,
        2147483649,
        2462198892542177682,
        2462198892542177682
      ]
    }
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 50 ] }
    constraints {
      enforcement_literal: [ 3, 0 ]
      element {
        index: 1
        target: 2
        vars: [ 4, 4, 4, 4, 4, 4 ]
      }
    }
    constraints {
      reservoir {
        min_level: -1267215284737095731
        max_level: 2
        time_exprs { offset: 1 }
        active_literals: -1
        level_changes { vars: 3 coeffs: 1 offset: -876796315928551468 }
      }
    }
    floating_point_objective {
      vars: [ 2, 1 ]
      coeffs: [ 0.49723353194748354, 1 ]
      offset: -0.47945893537471951
    }
  )pb");

  const CpSolverResponse fuzzer_response =
      SolveAndCheck(fuzzer_model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  EXPECT_EQ(fuzzer_response.status(), CpSolverStatus::OPTIMAL);

  CpModelProto model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -1000000000000, 10 ] }
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 50 ] }
    constraints {
      enforcement_literal: 0
      element {
        index: 1
        target: 2
        vars: [ 3, 3, 3, 3, 3, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 3 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 10 ]
      }
    }
    objective {
      vars: [ 1 ]
      coeffs: [ -1 ]
    }
  )pb");

  const CpSolverResponse unenforced_opt =
      SolveAndCheck(model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  ASSERT_EQ(unenforced_opt.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(unenforced_opt.solution(0), 0);
  EXPECT_EQ(unenforced_opt.solution(1), 10);

  *model.mutable_objective() = ParseTextProtoOrDie(R"pb(
    vars: [ 0, 1 ]
    coeffs: [ -100, -1 ]
  )pb");
  const CpSolverResponse enforced_opt =
      SolveAndCheck(model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  ASSERT_EQ(enforced_opt.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(enforced_opt.solution(0), 1);
  EXPECT_EQ(enforced_opt.solution(1), 5);
  EXPECT_GE(enforced_opt.solution(3), 0);
  EXPECT_LE(enforced_opt.solution(3), 1);
  EXPECT_EQ(enforced_opt.solution(2), enforced_opt.solution(3));
}

TEST(ElementExpandTest, EnforcedVariableElementWithUnusedIndex) {
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ -1000000000000, 10 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 3, 4 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 4
      element {
        index: 0
        vars: [ 1, 2 ]
        target: 3
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 6 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4 ]
      values: [ -5, 1, 3, 0, 0 ]
    }
    objective {
      vars: [ 4 ]
      coeffs: [ -1 ]
    }
  )pb");

  const CpSolverResponse response =
      SolveAndCheck(initial_model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(4), 1);
  EXPECT_EQ(response.solution(0), 0);
  EXPECT_EQ(response.solution(1), 1);
  EXPECT_EQ(response.solution(3), 1);
}

TEST(ElementExpandTest, UnenforcedVariableElementWithUnusedIndex) {
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 1, 5 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 4, 5 ] }
    variables { domain: [ 7, 8 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 offset: -2 }
        linear_target { vars: 4 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4 ]
      values: [ 3, 1, 5, 7, 5 ]
    }
    objective {
      vars: [ 4 ]
      coeffs: [ -1 ]
    }
  )pb");

  const CpSolverResponse response =
      SolveAndCheck(initial_model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 4);
  EXPECT_EQ(response.solution(3), 8);
  EXPECT_EQ(response.solution(4), 8);

  CpModelProto shared_index_model = initial_model;
  shared_index_model.clear_solution_hint();
  shared_index_model.clear_objective();
  ConstraintProto* const index_lb = shared_index_model.add_constraints();
  index_lb->mutable_linear()->add_vars(0);
  index_lb->mutable_linear()->add_coeffs(1);
  index_lb->mutable_linear()->add_domain(3);
  index_lb->mutable_linear()->add_domain(5);
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse enum_response =
      SolveAndCheck(shared_index_model, "", &found_solutions);
  EXPECT_EQ(enum_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(found_solutions.size(), 16);
}

TEST(ElementExpandTest, EnforcedVariableElementWithTargetAsEnforcementLiteral) {
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 0
      element {
        index: 1
        target: 0
        vars: [ 2, 3 ]
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(found_solutions.size(), 24);

  const CpSolverResponse presolve_response =
      SolveAndCheck(initial_model,
                    "enumerate_all_solutions:false "
                    "keep_all_feasible_solutions_in_presolve:false");
  EXPECT_EQ(presolve_response.status(), CpSolverStatus::OPTIMAL);
}

TEST(AutomatonExpandTest, NonogramRule) {
  // Accept sequences with 3 '1', then 2 '1', then 1 '1', separated by at least
  // one '0'.
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      automaton {
        starting_state: 1,
        final_states: [ 9 ],
        transition_tail: [ 1, 1, 2, 3, 4, 5, 5, 6, 7, 8, 8, 9 ],
        transition_head: [ 1, 2, 3, 4, 5, 5, 6, 7, 8, 8, 9, 9 ],
        transition_label: [ 0, 1, 1, 1, 0, 0, 1, 1, 0, 0, 1, 0 ],
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ],
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
      values: [ 0, 0, 1, 1, 1, 0, 1, 1, 0, 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{
      {0, 0, 1, 1, 1, 0, 1, 1, 0, 1}, {0, 1, 1, 1, 0, 0, 1, 1, 0, 1},
      {0, 1, 1, 1, 0, 1, 1, 0, 0, 1}, {0, 1, 1, 1, 0, 1, 1, 0, 1, 0},
      {1, 1, 1, 0, 0, 0, 1, 1, 0, 1}, {1, 1, 1, 0, 0, 1, 1, 0, 0, 1},
      {1, 1, 1, 0, 0, 1, 1, 0, 1, 0}, {1, 1, 1, 0, 1, 1, 0, 0, 0, 1},
      {1, 1, 1, 0, 1, 1, 0, 0, 1, 0}, {1, 1, 1, 0, 1, 1, 0, 1, 0, 0}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, Bug1753_1) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # 0
    variables { domain: [ 0, 2 ] }  # 1
    variables { domain: [ 0, 2 ] }  # 2
    constraints {
      automaton {
        starting_state: 1
        final_states: [ 1, 2 ]
        transition_tail: [ 1, 2 ]
        transition_head: [ 2, 1 ]
        transition_label: [ 1, 2 ]
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{1, 2, 1}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, Bug1753WithEnforcementLiteral_1) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # 0
    variables { domain: [ 0, 2 ] }  # 1
    variables { domain: [ 0, 2 ] }  # 2
    variables { domain: [ 0, 1 ] }  # 3
    constraints {
      enforcement_literal: 3
      automaton {
        starting_state: 1
        final_states: [ 1, 2 ]
        transition_tail: [ 1, 2 ]
        transition_head: [ 2, 1 ]
        transition_label: [ 1, 2 ]
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{1, 2, 1, 1}};
  for (int i = 0; i <= 2; ++i) {
    for (int j = 0; j <= 2; ++j) {
      for (int k = 0; k <= 2; ++k) {
        expected.insert({i, j, k, 0});
      }
    }
  }
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, Bug1753_2) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # 0
    variables { domain: [ 0, 2 ] }  # 1
    variables { domain: [ 0, 2 ] }  # 2
    constraints {
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      automaton {
        starting_state: 1
        final_states: [ 1, 2 ]
        transition_tail: [ 1, 0, 1, 2, 0, 2 ]
        transition_head: [ 2, 2, 1, 1, 1, 2 ]
        transition_label: [ 1, 1, 0, 2, 2, 0 ]
        vars: [ 0, 1, 2 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 0, 0, 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{0, 0, 1}, {1, 2, 1}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, Bug1753WithEnforcementLiteral_2) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }  # 0
    variables { domain: [ 0, 2 ] }  # 1
    variables { domain: [ 0, 2 ] }  # 2
    variables { domain: [ 0, 1 ] }  # 3
    constraints {
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: 3
      automaton {
        starting_state: 1
        final_states: [ 1, 2 ]
        transition_tail: [ 1, 0, 1, 2, 0, 2 ]
        transition_head: [ 2, 2, 1, 1, 1, 2 ]
        transition_label: [ 1, 1, 0, 2, 2, 0 ]
        vars: [ 0, 1, 2 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 0, 0, 1, 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{{0, 0, 1, 1}, {1, 2, 1, 1}};
  for (int i = 0; i <= 2; ++i) {
    for (int j = 0; j <= 2; ++j) {
      expected.insert({i, j, 1, 0});
    }
  }
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, EverythingZero) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      automaton {
        starting_state: 1,
        final_states: [ 1 ],
        transition_tail: 1,
        transition_head: 1,
        transition_label: 0,
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { vars: 5 coeffs: 1 }
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    constraints {}
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(AutomatonExpandTest, EverythingZeroWithEnforcementLiteral) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      automaton {
        starting_state: 1,
        final_states: [ 1 ],
        transition_tail: 1,
        transition_head: 1,
        transition_label: 0,
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints {}
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(AutomatonExpandTest, RepeatedVariableWithLightEncoding) {
  // Regression test for https://github.com/google/or-tools/issues/5970.
  // The automaton reads x four times; no value of x is accepted, so b must be
  // false.
  const CpModelProto enforced_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -3, -2, 1, 1, 4, 4, 6, 6 ] }
    constraints {
      enforcement_literal: 0
      automaton {
        starting_state: 4
        final_states: [ 0 ]
        transition_tail: [ 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 3, 3, 4, 4, 4, 4 ]
        transition_label: [
          -3,
          4,
          6,
          -3,
          1,
          4,
          6,
          -3,
          4,
          6,
          -2,
          6,
          -3,
          -2,
          4,
          6
        ]
        transition_head: [ 0, 2, 1, 4, 0, 4, 1, 4, 0, 2, 1, 4, 1, 0, 3, 4 ]
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    objective { vars: 0 coeffs: -1 }
  )pb");

  for (const absl::string_view params :
       {"num_workers: 1", "num_workers: 1 cp_model_presolve: false"}) {
    SCOPED_TRACE(params);
    Model model;
    model.Add(NewSatParameters(params));
    const CpSolverResponse response = SolveCpModel(enforced_model, &model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.solution(0), 0);
  }

  CpModelProto unenforced_model = enforced_model;
  unenforced_model.mutable_constraints(0)->clear_enforcement_literal();
  unenforced_model.clear_objective();
  Model model;
  model.Add(NewSatParameters("num_workers: 1 cp_model_presolve: false"));
  const CpSolverResponse response = SolveCpModel(unenforced_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(AutomatonExpandTest, EnumerateAllSolutionsNoDuplicates) {
  // Five days, a day off (0) or one of three shifts (1..3), at most three
  // working days in a row. Uses light encoding in ExpandAutomaton().
  CpModelProto proto;
  for (int i = 0; i < 5; ++i) {
    auto* var = proto.add_variables();
    var->add_domain(0);
    var->add_domain(3);
  }
  auto* automaton = proto.add_constraints()->mutable_automaton();
  automaton->set_starting_state(0);
  for (int s = 0; s < 4; ++s) automaton->add_final_states(s);
  for (int k = 0; k < 4; ++k) {
    automaton->add_transition_tail(k);
    automaton->add_transition_label(0);
    automaton->add_transition_head(0);
  }
  for (int k = 0; k < 3; ++k) {
    for (int shift = 1; shift <= 3; ++shift) {
      automaton->add_transition_tail(k);
      automaton->add_transition_label(shift);
      automaton->add_transition_head(k + 1);
    }
  }
  for (int i = 0; i < 5; ++i) {
    auto* expr = automaton->add_exprs();
    expr->add_vars(i);
    expr->add_coeffs(1);
  }

  Model model;
  model.Add(NewSatParameters("num_workers: 1 enumerate_all_solutions: true"));
  int total_reported = 0;
  absl::btree_set<std::vector<int64_t>> unique_solutions;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& r) {
    ++total_reported;
    unique_solutions.emplace(r.solution().begin(), r.solution().end());
  }));
  const CpSolverResponse response = SolveCpModel(proto, &model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(unique_solutions.size(), 619);
  EXPECT_EQ(total_reported, 619);
}

TEST(AutomatonExpandTest, EnforcedAutomatonEnumerateAllSolutionsNoDuplicates) {
  // Three days, a day off (0) or one of three shifts (1..3), at most two
  // working days in a row, enforced by boolean b.
  CpModelProto proto;
  auto* b_var = proto.add_variables();
  b_var->add_domain(0);
  b_var->add_domain(1);
  for (int i = 0; i < 3; ++i) {
    auto* var = proto.add_variables();
    var->add_domain(0);
    var->add_domain(3);
  }
  auto* ct = proto.add_constraints();
  ct->add_enforcement_literal(0);
  auto* automaton = ct->mutable_automaton();
  automaton->set_starting_state(0);
  for (int s = 0; s < 3; ++s) automaton->add_final_states(s);
  for (int k = 0; k < 3; ++k) {
    automaton->add_transition_tail(k);
    automaton->add_transition_label(0);
    automaton->add_transition_head(0);
  }
  for (int k = 0; k < 2; ++k) {
    for (int shift = 1; shift <= 3; ++shift) {
      automaton->add_transition_tail(k);
      automaton->add_transition_label(shift);
      automaton->add_transition_head(k + 1);
    }
  }
  for (int i = 0; i < 3; ++i) {
    auto* expr = automaton->add_exprs();
    expr->add_vars(i + 1);
    expr->add_coeffs(1);
  }

  Model model;
  model.Add(NewSatParameters("num_workers: 1 enumerate_all_solutions: true"));
  int total_reported = 0;
  absl::btree_set<std::vector<int64_t>> unique_solutions;
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& r) {
    ++total_reported;
    unique_solutions.emplace(r.solution().begin(), r.solution().end());
  }));
  const CpSolverResponse response = SolveCpModel(proto, &model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  // b = 0: 4^3 = 64 solutions; b = 1: 4^3 - 3^3 = 37 solutions. Total = 101.
  EXPECT_EQ(unique_solutions.size(), 101);
  EXPECT_EQ(total_reported, 101);
}

TEST(AutomatonExpandTest, EnforcedAutomatonPreservesHintWhenUnenforced) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 0
      automaton {
        starting_state: 0
        final_states: [ 0 ]
        transition_tail: [ 0, 0 ]
        transition_head: [ 0, 0 ]
        transition_label: [ 0, 1 ]
        exprs { vars: 1 coeffs: 1 }
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 0, 2 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());
  EXPECT_EQ(solutions.size(), 5);
}

TEST(AutomatonExpandTest, LoopingAutomatonMultipleFinalStates) {
  // These tuples accept "0*(12)+0*".
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      automaton {
        starting_state: 1,
        final_states: [ 3, 4 ],
        transition_tail: [ 1, 1, 2, 3, 3, 4 ],
        transition_head: [ 1, 2, 3, 2, 4, 4 ],
        transition_label: [ 0, 1, 2, 1, 0, 0 ],
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ],
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
      values: [ 1, 2, 1, 2, 1, 2, 1, 2, 1, 2 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());
  absl::btree_set<std::vector<int>> expected{
      {0, 0, 0, 0, 0, 0, 0, 0, 1, 2}, {0, 0, 0, 0, 0, 0, 0, 1, 2, 0},
      {0, 0, 0, 0, 0, 0, 1, 2, 0, 0}, {0, 0, 0, 0, 0, 0, 1, 2, 1, 2},
      {0, 0, 0, 0, 0, 1, 2, 0, 0, 0}, {0, 0, 0, 0, 0, 1, 2, 1, 2, 0},
      {0, 0, 0, 0, 1, 2, 0, 0, 0, 0}, {0, 0, 0, 0, 1, 2, 1, 2, 0, 0},
      {0, 0, 0, 0, 1, 2, 1, 2, 1, 2}, {0, 0, 0, 1, 2, 0, 0, 0, 0, 0},
      {0, 0, 0, 1, 2, 1, 2, 0, 0, 0}, {0, 0, 0, 1, 2, 1, 2, 1, 2, 0},
      {0, 0, 1, 2, 0, 0, 0, 0, 0, 0}, {0, 0, 1, 2, 1, 2, 0, 0, 0, 0},
      {0, 0, 1, 2, 1, 2, 1, 2, 0, 0}, {0, 0, 1, 2, 1, 2, 1, 2, 1, 2},
      {0, 1, 2, 0, 0, 0, 0, 0, 0, 0}, {0, 1, 2, 1, 2, 0, 0, 0, 0, 0},
      {0, 1, 2, 1, 2, 1, 2, 0, 0, 0}, {0, 1, 2, 1, 2, 1, 2, 1, 2, 0},
      {1, 2, 0, 0, 0, 0, 0, 0, 0, 0}, {1, 2, 1, 2, 0, 0, 0, 0, 0, 0},
      {1, 2, 1, 2, 1, 2, 0, 0, 0, 0}, {1, 2, 1, 2, 1, 2, 1, 2, 0, 0},
      {1, 2, 1, 2, 1, 2, 1, 2, 1, 2}};
  EXPECT_EQ(found_solutions, expected);
  EXPECT_EQ(25, found_solutions.size());
}

TEST(AutomatonExpandTest, LoopingAutomatonMultipleFinalStatesNegatedVariables) {
  // This automaton accepts "0*(12)+0*".
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ -2, 0 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      automaton {
        starting_state: 1,
        final_states: [ 3, 4 ],
        transition_tail: [ 1, 1, 2, 3, 3, 4 ],
        transition_head: [ 1, 2, 3, 2, 4, 4 ],
        transition_label: [ 0, 1, 2, 1, 0, 0 ],
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: -1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { vars: 5 coeffs: 1 }
        exprs { vars: 6 coeffs: 1 }
        exprs { vars: 7 coeffs: 1 }
        exprs { vars: 8 coeffs: 1 }
        exprs { vars: 9 coeffs: 1 }
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
      values: [ 1, -2, 1, 2, 1, 2, 1, 2, 1, 2 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);
  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());

  absl::btree_set<std::vector<int>> expected{
      {0, 0, 0, 0, 0, 0, 0, 0, 1, 2},  {0, 0, 0, 0, 0, 0, 0, 1, 2, 0},
      {0, 0, 0, 0, 0, 0, 1, 2, 0, 0},  {0, 0, 0, 0, 0, 0, 1, 2, 1, 2},
      {0, 0, 0, 0, 0, 1, 2, 0, 0, 0},  {0, 0, 0, 0, 0, 1, 2, 1, 2, 0},
      {0, 0, 0, 0, 1, 2, 0, 0, 0, 0},  {0, 0, 0, 0, 1, 2, 1, 2, 0, 0},
      {0, 0, 0, 0, 1, 2, 1, 2, 1, 2},  {0, 0, 0, 1, 2, 0, 0, 0, 0, 0},
      {0, 0, 0, 1, 2, 1, 2, 0, 0, 0},  {0, 0, 0, 1, 2, 1, 2, 1, 2, 0},
      {0, 0, 1, 2, 0, 0, 0, 0, 0, 0},  {0, 0, 1, 2, 1, 2, 0, 0, 0, 0},
      {0, 0, 1, 2, 1, 2, 1, 2, 0, 0},  {0, 0, 1, 2, 1, 2, 1, 2, 1, 2},
      {0, -1, 2, 0, 0, 0, 0, 0, 0, 0}, {0, -1, 2, 1, 2, 0, 0, 0, 0, 0},
      {0, -1, 2, 1, 2, 1, 2, 0, 0, 0}, {0, -1, 2, 1, 2, 1, 2, 1, 2, 0},
      {1, -2, 0, 0, 0, 0, 0, 0, 0, 0}, {1, -2, 1, 2, 0, 0, 0, 0, 0, 0},
      {1, -2, 1, 2, 1, 2, 0, 0, 0, 0}, {1, -2, 1, 2, 1, 2, 1, 2, 0, 0},
      {1, -2, 1, 2, 1, 2, 1, 2, 1, 2}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(AutomatonExpandTest, AnotherAutomaton) {
  // This accepts everything that does not contain 4 consecutive 1s or 4
  // consecutive 2s.
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      automaton {
        starting_state: 1,
        final_states: [ 1, 2, 3, 4, 5, 6, 7 ],
        transition_tail: [ 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7 ],
        transition_head: [ 2, 5, 3, 5, 4, 5, 0, 5, 2, 6, 2, 7, 2, 0 ],
        transition_label: [ 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2, 1, 2 ],
        vars: [ 0, 1, 2, 3, 4, 5, 6 ],
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4, 5, 6 ]
      values: [ 1, 1, 1, 2, 2, 2, 1 ]
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &found_solutions);

  EXPECT_EQ(CpSolverStatus::OPTIMAL, response.status());

  // Out of the 2**7 tuples, the one that contains 4 consecutive 1 are:
  // - 1111??? (8)
  // - 21111?? (4)
  // - ?21111? (4)
  // - ??21111 (4)
  EXPECT_EQ(128 - 2 * 20, found_solutions.size());
}

TEST(ExpandTableTest, EnumerationAndEncoding) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 0, 1 ]
      }
    }
    constraints {
      table {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        values: [ 4, 0 ]
      }
    }
    constraints {
      table {
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 1, 4 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  // There should be just one solution [0, 4, 1, 0], but the solver used to
  // report more because of extra "free" variable used in the encoding.
  EXPECT_EQ(count, 1);
}

TEST(ExpandTableTest, EnumerationAndEncodingTwoVars) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }  # X1
    variables { domain: [ 0, 4 ] }  # X3
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 0, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 7);
}

TEST(ExpandTableTest, EnumerationAndEncodingFullPrefix) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [
          0, 0, 0, 0, 1, 1, 0, 2, 2, 1, 0, 1, 1, 1,
          2, 1, 2, 0, 2, 0, 2, 2, 1, 0, 2, 2, 1
        ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 9);
}

TEST(ExpandTableTest, EnumerationAndEncodingPartialPrefix) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [
          0, 0, 0, 0, 2, 2, 1, 0, 1, 1, 1, 2, 1, 2, 0, 2, 0, 2, 2, 1, 0
        ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 7);
}

TEST(ExpandTableTest, EnumerationAndEncodingInvalidTuples) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [
          0, 0, 4, 0, 2, 2, 1, 0, 1, 1, 1, 2, 1, 2, 0, 2, 0, 2, 2, 1, 4
        ]
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  // There should be exactly one solution per valid tuple.
  EXPECT_EQ(count, 5);
}

TEST(ExpandTableTest, EnumerationAndEncodingOneTupleWithAny) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 1, 0, 2, 1, 1, 2, 1, 2, 2 ]
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 3);
}

TEST(ExpandTableTest, EnumerationAndEncodingPrefixWithLargeNegatedPart) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 0, 0, 0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5 ]
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 6);
}

TEST(ExpandTableTest, EnforcedPositiveTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3 ]
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 1, 2, 3, 2, 2, 2, 3, 2, 1 ]
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 30);
}

TEST(ExpandTableTest, EnforcedPositiveEmptyTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3 ]
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: []
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 27);
}

TEST(ExpandTableTest, DualEnforcedPositiveTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3, 4 ]
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 1, 2, 3, 2, 2, 2, 3, 2, 1 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("enumerate_all_solutions:true"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 84);
}

TEST(ExpandTableTest, EnforcedNegativeTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3 ]
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 1, 2, 3, 2, 2, 2, 3, 2, 1 ]
        negated: true
      }
    }
  )pb");

  Model model;
  model.Add(
      NewSatParameters("enumerate_all_solutions:true,cp_model_presolve:false"));
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << gtl::LogContainer(response.solution());
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

  EXPECT_EQ(count, 51);
}

// Regression tests for https://github.com/google/or-tools/issues/5948:
// When presolve turns a table into a negated table and a later presolve pass
// shrinks a variable's domain, ExpandNegativeTable() must filter out-of-domain
// tuples before CompressTuples() so stale tuples cannot merge into
// kTableAnyValue.
CpModelProto BuildNegativeTableShrunkDomainModel(int num_items, int num_slots,
                                                 bool minimize_x) {
  CpModelProto model;
  auto add_var = [&model](int64_t lb, int64_t ub) {
    const int idx = model.variables_size();
    IntegerVariableProto* var = model.add_variables();
    var->add_domain(lb);
    var->add_domain(ub);
    return idx;
  };
  std::vector<std::vector<std::vector<int>>> z(
      num_items, std::vector<std::vector<int>>(num_slots, std::vector<int>(2)));
  for (int i = 0; i < num_items; ++i) {
    ConstraintProto* exo = model.add_constraints();
    for (int s = 0; s < num_slots; ++s) {
      for (int k = 0; k < 2; ++k) {
        z[i][s][k] = add_var(0, 1);
        exo->mutable_exactly_one()->add_literals(z[i][s][k]);
      }
    }
  }
  for (int s = 0; s < num_slots; ++s) {
    ConstraintProto* amo = model.add_constraints();
    const int x = add_var(0, 1);
    const int y = add_var(0, 3);
    LinearConstraintProto* lin_x = model.add_constraints()->mutable_linear();
    lin_x->add_domain(0);
    lin_x->add_domain(0);
    lin_x->add_vars(x);
    lin_x->add_coeffs(-1);
    LinearConstraintProto* lin_y = model.add_constraints()->mutable_linear();
    lin_y->add_domain(0);
    lin_y->add_domain(0);
    lin_y->add_vars(y);
    lin_y->add_coeffs(-1);
    for (int i = 0; i < num_items; ++i) {
      amo->mutable_at_most_one()->add_literals(z[i][s][0]);
      amo->mutable_at_most_one()->add_literals(z[i][s][1]);
      lin_x->add_vars(z[i][s][0]);
      lin_x->add_coeffs(1);
      lin_y->add_vars(z[i][s][1]);
      lin_y->add_coeffs(1);
    }
    TableConstraintProto* table = model.add_constraints()->mutable_table();
    table->add_vars(x);
    table->add_vars(y);
    for (const int64_t v : {0, 0, 0, 1, 1, 0, 1, 1, 1, 2, 1, 3}) {
      table->add_values(v);
    }
    if (minimize_x) {
      model.mutable_objective()->add_vars(x);
      model.mutable_objective()->add_coeffs(1);
    }
  }
  return model;
}

TEST(ExpandTableTest, NegativeTableWithShrunkDomainFeasibility) {
  const CpSolverResponse response =
      Solve(BuildNegativeTableShrunkDomainModel(/*num_items=*/3,
                                                /*num_slots=*/4,
                                                /*minimize_x=*/false));
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(ExpandTableTest, NegativeTableWithShrunkDomainMinimization) {
  const CpSolverResponse response =
      Solve(BuildNegativeTableShrunkDomainModel(/*num_items=*/3,
                                                /*num_slots=*/3,
                                                /*minimize_x=*/true));
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 0);
}

TEST(ExpandTableTest, UnsatTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 5, 9 ] }
    constraints {
      table {
        vars: [ 0, 1 ]
        values: [ 3, 3 ]
      }
    }
  )pb");

  Model model;
  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(ExpandTableTest, UnsatNegatedTable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        values: [ 0, 1 ]
        negated: true
      }
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(ExpandTableTest, TableWithUniqueCostVariable) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }    # x0
    variables { domain: [ 0, 2 ] }    # x1
    variables { domain: [ 0, 100 ] }  # u0
    variables { domain: [ 0, 100 ] }  # c01
    constraints {
      # Unary cost table: u0 = cost(x0)
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 0, 10, 1, 5, 2, 20 ]
      }
    }
    constraints {
      # Pairwise cost table: c01 = cost(x0, x1)
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        values: [
          0,  0, 30, 0,  1, 15, 0,  2, 40, 1,  0, 25, 1, 1,
          50, 1, 2,  10, 2, 0,  12, 2, 1,  18, 2, 2,  35
        ]
      }
    }
    objective {
      vars: [ 2, 3 ]
      coeffs: [ 1, 1 ]
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 15);
  EXPECT_EQ(response.solution(0), 1);   // x0
  EXPECT_EQ(response.solution(1), 2);   // x1
  EXPECT_EQ(response.solution(2), 5);   // u0
  EXPECT_EQ(response.solution(3), 10);  // c01
}

TEST(ExpandTableTest,
     TableWithUniqueCostVariableAndConstrainingObjectiveDomain) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }    # x
    variables { domain: [ 0, 2 ] }    # y
    variables { domain: [ 10, 20 ] }  # c1
    variables { domain: [ 10, 20 ] }  # c2
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 0, 10, 0, 20, 2, 10, 2, 15 ]
      }
    }
    constraints {
      table {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        values: [ 0, 10, 0, 15, 2, 10, 2, 12 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 2 ]
      }
    }
    objective {
      vars: [ 2, 3 ]
      coeffs: [ 1, 1 ]
      domain: [ 30, 35 ]
    }
  )pb");

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 30);
}

TEST(ExpandTableTest, FixedCol0WithCostTableAnyCompression) {
  // x0 is fixed to 0, while x1..x3 vary in [0, 2] with a cost variable c.
  // Tuples (0, *, 1, 2, 10), (0, 2, *, 1, 10), (0, 1, 2, *, 10) forbid
  // (0, 0, 0, 0), so objective 0 must NOT be accepted.
  CpModelProto model_proto;
  model_proto.add_variables()->add_domain(0);
  model_proto.mutable_variables(0)->add_domain(0);
  for (int i = 0; i < 3; ++i) {
    auto* v = model_proto.add_variables();
    v->add_domain(0);
    v->add_domain(2);
  }
  auto* cost_var = model_proto.add_variables();
  cost_var->add_domain(0);
  cost_var->add_domain(100);

  auto* table = model_proto.add_constraints()->mutable_table();
  for (int i = 0; i < 5; ++i) {
    auto* expr = table->add_exprs();
    expr->add_vars(i);
    expr->add_coeffs(1);
  }
  for (int a = 0; a <= 2; ++a) {
    for (int t : {1, 2}) {
      // (0, a, 1, 2, 10)
      table->add_values(0);
      table->add_values(a);
      table->add_values(1);
      table->add_values(2);
      table->add_values(t * 10);
    }
    // (0, 2, a, 1, 10)
    table->add_values(0);
    table->add_values(2);
    table->add_values(a);
    table->add_values(1);
    table->add_values(10);
    // (0, 1, 2, a, 10)
    table->add_values(0);
    table->add_values(1);
    table->add_values(2);
    table->add_values(a);
    table->add_values(10);
  }
  model_proto.mutable_objective()->add_vars(4);
  model_proto.mutable_objective()->add_coeffs(1);

  const CpSolverResponse response = Solve(model_proto);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 10);
}

TEST(ExpandAllDiffTest, Permutation) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");

  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "cp_model_presolve:false", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{
      {0, 2, 1}, {2, 0, 1}, {1, 2, 0}, {2, 1, 0}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(ExpandAllDiffTest, GoldenTestWithEnforcementLiteral) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: -1
      all_diff {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 offset: 1 }
        exprs { vars: 3 coeffs: -1 offset: 3 }
      }
    })pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints {}
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -1, 0 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {}
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(ExpandAllDiffTest, KeepsAndDoesNotExpandWhenOnlyBoundsAreUsed) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_at_most_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      has_at_most_one = true;
    }
  }
  EXPECT_TRUE(has_all_diff);
  EXPECT_FALSE(has_at_most_one);
}

TEST(ExpandAllDiffTest, ExpandsWhenTableAndLinear3AreUsed) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 1, 1, 2, 2, 3, 3, 0 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  int num_exactly_one = 0;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      ++num_exactly_one;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_GE(num_exactly_one, 1);
}

TEST(ExpandAllDiffTest, ExpandsWithConstantArrayElementTargetAndLinear) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      element {
        linear_index { vars: 3 coeffs: 1 }
        linear_target { vars: 0 coeffs: 1 }
        exprs { offset: 0 }
        exprs { offset: 1 }
        exprs { offset: 2 }
      }
    }
    constraints {
      element {
        linear_index { vars: 4 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 1 }
        exprs { offset: 2 }
        exprs { offset: 3 }
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  int num_exactly_one = 0;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      ++num_exactly_one;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_GE(num_exactly_one, 1);
}

TEST(ExpandAllDiffTest, DoesNotExpandUnencodedNearPermutationWithLinear2) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 3, 3 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  int num_exactly_one = 0;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      ++num_exactly_one;
    }
  }
  EXPECT_TRUE(has_all_diff);
  EXPECT_EQ(num_exactly_one, 0);
}

TEST(ExpandAllDiffTest, NearPermutationAddsSlacksAndLinearCardinality) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 1, 1, 2, 2, 3, 3, 4, 4, 0 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 0, 2, 4 ]
    }
  )pb");
  SolutionCrushProto crush_proto;
  Model model;
  PresolveContext context(&model, &initial_model, nullptr, &crush_proto);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.LoadAndClampSolutionHint();
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  int num_exactly_one = 0;
  bool has_slack_sum = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      ++num_exactly_one;
    } else if (ct.constraint_case() == ConstraintProto::kLinear &&
               ct.linear().vars_size() == 5 && ct.linear().domain_size() == 2 &&
               ct.linear().domain(0) == 2 && ct.linear().domain(1) == 2) {
      has_slack_sum = true;
    }
  }
  EXPECT_GE(num_exactly_one, 1);
  EXPECT_TRUE(has_slack_sum);
}

TEST(ExpandAllDiffTest, ExpandsAndDoesNotKeepPermutationEvenWithLinear3) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 1, 1, 2, 2, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_exactly_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      has_exactly_one = true;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_TRUE(has_exactly_one);
}

TEST(ExpandAllDiffTest, DoesNotKeepLargerExpandedAllDiff) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 15 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 0, 1, 2, 1, 2, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_at_most_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      has_at_most_one = true;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_TRUE(has_at_most_one);
}

TEST(ExpandAllDiffTest, DoesNotExpandUnencodedPermutation) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 1, 1, 2, 2, 3, 3, 0 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_exactly_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      has_exactly_one = true;
    }
  }
  // 2 of 4 variables fully encoded => sum_encoded_values == sum_domain_sizes /
  // 2, which is not strictly greater than half.
  EXPECT_TRUE(has_all_diff);
  EXPECT_FALSE(has_exactly_one);
}

TEST(ExpandAllDiffTest, ExpandsUnencodedIntersectingPermutations) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_exactly_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      has_exactly_one = true;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_TRUE(has_exactly_one);
}

TEST(ExpandAllDiffTest, NearPermutationAccountsForEmptyValueDomains) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 4, 5 ] }
    variables { domain: [ 4, 5 ] }
    constraints {
      all_diff {
        exprs { offset: 0 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 offset: 2 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 4, 5, 5, 4 ]
      }
    }
  )pb");
  const int initial_num_vars = initial_model.variables_size();
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) {
      has_all_diff = true;
    }
  }
  int num_false_slacks = 0;
  for (int v = initial_num_vars; v < initial_model.variables_size(); ++v) {
    if (context.CanBeUsedAsLiteral(v) && context.LiteralIsFalse(v)) {
      ++num_false_slacks;
    }
  }
  EXPECT_FALSE(has_all_diff);
  EXPECT_EQ(num_false_slacks, 2);
}

TEST(ExpandAllDiffTest, DoesNotExpandLargeDomainAllDiff) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 40 ] }
    variables { domain: [ 0, 40 ] }
    variables { domain: [ 0, 40 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 1, 1, 2, 2, 0 ]
      }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  bool has_all_diff = false;
  bool has_at_most_one = false;
  for (const ConstraintProto& ct : initial_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) has_all_diff = true;
    if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      has_at_most_one = true;
    }
  }
  EXPECT_TRUE(has_all_diff);
  EXPECT_FALSE(has_at_most_one);
}

TEST(ExpandInverseTest, CountInvolution) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      inverse {
        f_direct: [ 0, 1, 2 ]
        f_inverse: [ 0, 1, 2 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());

  // On 3 elements, we either have the identity or one of the 3 two cycle.
  EXPECT_EQ(4, solutions.size());
}

TEST(ExpandInverseTest, CountInvolutionWithEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      inverse {
        f_direct: [ 0, 1, 2 ]
        f_inverse: [ 0, 1, 2 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());

  // On 3 elements, we either have the identity or one of the 3 two cycle (when
  // the constraint is enforced; otherwise all 10^3 combinations are valid).
  EXPECT_EQ(1004, solutions.size());
}

TEST(ExpandInverseTest, DuplicateAtDifferentPosition) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      inverse {
        f_direct: [ 0, 1, 2, 3 ]
        f_inverse: [ 4, 5, 6, 0 ]
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> solutions;
  const CpSolverResponse response =
      SolveAndCheck(initial_model, "", &solutions);
  EXPECT_EQ(OPTIMAL, response.status());

  // f(0) = 1 has 2 solutions, same with f(0) = 2.
  EXPECT_EQ(4, solutions.size());
}

TEST(ExpandInverseTest, ExpressionsWithDuplicateVariables) {
  absl::BitGen random;
  std::vector<std::pair<int, int>> coeff_and_offsets;
  for (int coeff = -2; coeff < 3; ++coeff) {
    for (int offset = -1; offset < 2; ++offset) {
      coeff_and_offsets.push_back({coeff, offset});
    }
  }
  for (int i = 0; i < 100; ++i) {
    CpModelProto initial_model;
    for (int j = 0; j < 4; ++j) {
      auto* var = initial_model.add_variables();
      var->add_domain(-1);
      var->add_domain(4);
    }
    auto* inverse = initial_model.add_constraints()->mutable_inverse();
    // Create an inverse constraint with direct expressions using variables
    // {0, 1, 2, 3} and inverse expressions using variables {1, 2, 3, 4}.
    for (int j = 0; j < 4; ++j) {
      int k = absl::Uniform(random, 0, (int)coeff_and_offsets.size());
      auto* f_direct = inverse->add_f_expr_direct();
      if (coeff_and_offsets[k].first != 0) {
        f_direct->add_vars(j);
        f_direct->add_coeffs(coeff_and_offsets[k].first);
      }
      f_direct->set_offset(coeff_and_offsets[k].second);

      k = absl::Uniform(random, 0, (int)coeff_and_offsets.size());
      auto* f_inverse = inverse->add_f_expr_inverse();
      if (coeff_and_offsets[k].first != 0) {
        f_inverse->add_vars((j + 1) % 4);
        f_inverse->add_coeffs(coeff_and_offsets[k].first);
      }
      f_inverse->set_offset(coeff_and_offsets[k].second);
    }
    absl::btree_set<std::vector<int>> solutions;
    SolveAndCheck(initial_model, "", &solutions);

    int num_expected_solutions = 0;
    for (int j = 0; j < 6 * 6 * 6 * 6; ++j) {
      if (SolutionIsFeasible(initial_model, {j / 216 - 1, (j / 36) % 6 - 1,
                                             (j / 6) % 6 - 1, j % 6 - 1})) {
        ++num_expected_solutions;
      }
    }
    EXPECT_EQ(solutions.size(), num_expected_solutions)
        << initial_model.DebugString();
  }
}

TEST(TableExpandTest, UsedToFail) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      table {
        vars: [ 0, 4, 1, 5 ]
        values: [ 0, 0, 2, 2 ]
        values: [ 1, 0, 3, 0 ]
        values: [ 2, 2, 0, 0 ]
        values: [ 3, 0, 1, 0 ]
      }
    }
    constraints {
      table {
        vars: [ 1, 5, 3, 6 ]
        values: [ 0, 0, 2, 2 ]
        values: [ 1, 0, 3, 0 ]
        values: [ 2, 2, 0, 0 ]
        values: [ 3, 0, 1, 0 ]
      }
    }
    constraints {
      table {
        vars: [ 2, 6, 3, 7 ]
        values: [ 0, 0, 2, 2 ]
        values: [ 1, 0, 3, 0 ]
        values: [ 2, 2, 0, 0 ]
        values: [ 3, 0, 1, 0 ]
      }
    }
    constraints {
      table {
        vars: [ 3, 7, 0, 4 ]
        values: [ 0, 0, 2, 2 ]
        values: [ 1, 0, 3, 0 ]
        values: [ 2, 2, 0, 0 ]
        values: [ 3, 0, 1, 0 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(INFEASIBLE, response.status());
}

TEST(TableExpandTest, LargeInt64ValuesInEnforcedTable) {
  // Value 3000000000 exceeds INT32_MAX; truncating to int32_t falls outside the
  // variable domain and would falsely forbid the enforced tuple.
  const CpModelProto out_of_domain_truncation_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 3000000000, 3000000001 ] }
    constraints {
      enforcement_literal: -1
      table {
        exprs { vars: 1 coeffs: 1 }
        values: 3000000000
      }
    }
    objective { vars: 0 coeffs: 1 }
  )pb");
  const CpSolverResponse out_of_domain_response = SolveWithParameters(
      out_of_domain_truncation_model, "cp_model_presolve:false");
  ASSERT_EQ(out_of_domain_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(out_of_domain_response.solution(0), 0);
  EXPECT_EQ(out_of_domain_response.solution(1), 3000000000);

  // Value -1966646743685194926 truncates to int32_t -1343404206, which lies
  // inside variable 1's domain and used to produce an infeasible solution when
  // presolve was disabled.
  const CpModelProto in_domain_truncation_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables {
      domain: [
        -2000000000000000000,
        1,
        2000000000000000000,
        2000000000000000001
      ]
    }
    constraints {
      enforcement_literal: -1
      table { vars: 1 values: -1966646743685194926 }
    }
    search_strategy {
      variable_selection_strategy: CHOOSE_LOWEST_MIN
      exprs { offset: 152611499891835901 }
    }
    floating_point_objective { vars: 1 coeffs: 1 offset: 5.2570550136088467 }
  )pb");
  EXPECT_EQ(
      SolveWithParameters(in_domain_truncation_model, "cp_model_presolve:true")
          .status(),
      CpSolverStatus::OPTIMAL);
  EXPECT_EQ(
      SolveWithParameters(in_domain_truncation_model, "cp_model_presolve:false")
          .status(),
      CpSolverStatus::OPTIMAL);
}

TEST(LinMaxExpansionTest, SimpleEnumeration) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 offset: 1 }
        exprs { vars: 1 coeffs: 2 }
        exprs: { vars: 2 coeffs: 1 offset: -3 }
      }
    }
  )pb");
  absl::btree_set<std::vector<int>> found_solutions;
  const CpSolverResponse response = SolveAndCheck(
      initial_model, "max_lin_max_size_for_expansion:4", &found_solutions);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  absl::btree_set<std::vector<int>> expected{
      {0, 0, 4}, {1, 0, 5}, {1, 1, 0}, {1, 1, 1}, {1, 1, 2}, {1, 1, 3},
      {1, 1, 4}, {1, 1, 5}, {2, 0, 6}, {2, 1, 6}, {3, 2, 0}, {3, 2, 1},
      {3, 2, 2}, {3, 2, 3}, {3, 2, 4}, {3, 2, 5}, {3, 2, 6}, {5, 3, 0},
      {5, 3, 1}, {5, 3, 2}, {5, 3, 3}, {5, 3, 4}, {5, 3, 5}, {5, 3, 6}};
  EXPECT_EQ(found_solutions, expected);
}

TEST(LinMaxExpansionTest, GoldenTest) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 offset: 1 }
        exprs { vars: 1 coeffs: 2 }
        exprs: { vars: 2 coeffs: 1 offset: -3 }
      }
    }
  )pb");
  Model model;
  model.GetOrCreate<SatParameters>()->set_max_lin_max_size_for_expansion(4);
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ -1, 4611686018427387903 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -4, 4611686018427387903 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ -4611686018427387903, -1 ]
      }
    }
    constraints {
      enforcement_literal: -4
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -4611686018427387903, -4 ]
      }
    }
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(LinMaxExpansionTest, GoldenTestWithEnforcementLiterals) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      lin_max {
        target { vars: 0 coeffs: 1 offset: 1 }
        exprs { vars: 1 coeffs: 2 }
        exprs: { vars: 2 coeffs: 1 offset: -3 }
      }
    }
  )pb");
  Model model;
  model.GetOrCreate<SatParameters>()->set_max_lin_max_size_for_expansion(4);
  PresolveContext context(&model, &initial_model, nullptr);
  EXPECT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ -1, 4611686018427387903 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -4, 4611686018427387903 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 4, 5 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: 4
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ -4611686018427387903, -1 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -4611686018427387903, -4 ]
      }
    }
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));
}

TEST(LinMaxExpansionTest, ExpandLinMaxPreservesSolutionHint) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 3, 2, 3, 3 ]
    }
  )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_max_lin_max_size_for_expansion(10);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(FinalExpansionForLinearConstraintTest, ComplexLinearExpansion) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2, 4, 6, 8, 10 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 5 ]
    }
  )pb");
  Model model;
  PresolveContext context(&model, &initial_model, nullptr);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.LoadAndClampSolutionHint();

  FinalExpansionForLinearConstraint(&context);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints { bool_or { literals: [ 2, 3, 4 ] } }
    constraints {
      enforcement_literal: 2
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 4, 6 ]
      }
    }
    constraints {
      enforcement_literal: 4
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 8, 10 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 5 ]
    }
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));

  // We should properly complete the hint and choose the bucket [4, 6].
  EXPECT_THAT(context.solution_crush().GetVarValues(),
              ::testing::ElementsAre(1, 5, 0, 1, 0));
  EXPECT_TRUE(context.DebugTestHintFeasibility());
}

TEST(FinalExpansionForLinearConstraintTest, ComplexLinearExpansionWithInteger) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2, 4, 6, 8, 10 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 5 ]
    }
  )pb");
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_encode_complex_linear_constraint_with_integer(true);
  PresolveContext context(&model, &initial_model, nullptr);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.LoadAndClampSolutionHint();

  FinalExpansionForLinearConstraint(&context);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 2, 4, 6, 8, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 5 ]
    }
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));

  // We should properly complete the hint with the new slack variable.
  EXPECT_THAT(context.solution_crush().GetVarValues(),
              ::testing::ElementsAre(1, 5, 6));
  EXPECT_TRUE(context.DebugTestHintFeasibility());
}

TEST(FinalExpansionForLinearConstraintTest,
     ComplexLinearExpansionWithEnforcementLiterals) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 2, -4 ]
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2, 4, 6 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 1, 5, 1, 0 ]
    }
  )pb");
  Model model;
  model.GetOrCreate<SatParameters>()->set_enumerate_all_solutions(true);
  PresolveContext context(&model, &initial_model, nullptr);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.LoadAndClampSolutionHint();

  FinalExpansionForLinearConstraint(&context);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {}
    constraints { bool_or { literals: [ -3, 3, 4, 5 ] } }
    constraints {
      enforcement_literal: 4
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 4, 6 ]
      }
    }
    constraints { bool_or { literals: [ -3, 3, 6 ] } }
    constraints {
      enforcement_literal: -3
      bool_and { literals: -7 }
    }
    constraints {
      enforcement_literal: 3
      bool_and { literals: -7 }
    }
    constraints {
      enforcement_literal: -7
      bool_and { literals: -5 }
    }
    constraints {
      enforcement_literal: -7
      bool_and { literals: -6 }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3 ]
      values: [ 1, 5, 1, 0 ]
    }
  )pb");
  EXPECT_THAT(initial_model, testing::EqualsProto(expected_model));

  // We should properly complete the hint and choose the bucket [4, 6], as well
  // as set the new linear_is_enforced hint to true.
  EXPECT_THAT(context.solution_crush().GetVarValues(),
              ::testing::ElementsAre(1, 5, 1, 0, 0, 1, 1));
  EXPECT_TRUE(context.DebugTestHintFeasibility());
}

TEST(ExpandCpModelOverflowTest,
     SkipsReservoirCircuitAndCumulativeReservoirOnOverflow) {
  const CpModelProto reservoir_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 2000000000000000000 ] }
    variables { domain: [ -2000000000000000000, 0 ] }
    constraints {
      reservoir {
        min_level: -2000000000000000000
        max_level: 2000000000000000000
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { vars: 2 coeffs: 1 }
        level_changes { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(reservoir_model), "");
  SatParameters params;
  params.set_expand_reservoir_using_circuit(true);
  const CpSolverResponse r1 = SolveWithParameters(reservoir_model, params);
  ASSERT_EQ(r1.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(reservoir_model, r1.solution()));

  const CpModelProto cumulative_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1500000000000000000 ] }
    variables { domain: [ 0, 1500000000000000000 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 offset: 1000000000000000000 }
        size { offset: 1 }
        end { vars: 0 coeffs: 1 offset: 1000000000000000001 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 offset: 1000000000000000000 }
        size { offset: 1 }
        end { vars: 1 coeffs: 1 offset: 1000000000000000001 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ]
        demands { offset: 1 }
        demands { offset: 1 }
        capacity { offset: 1 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(cumulative_model), "");
  SatParameters cum_params;
  cum_params.set_encode_cumulative_as_reservoir(true);
  const CpSolverResponse r2 = SolveWithParameters(cumulative_model, cum_params);
  ASSERT_EQ(r2.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(cumulative_model, r2.solution()));
}

TEST(ExpandCpModelOverflowTest,
     ComplexLinearSlackAndUnusedElementIndexFallbackOnOverflow) {
  // Complex linear constraint whose sum + slack range exceeds kint64max / 2
  // falls back to Boolean encoding instead of integer slack.
  const CpModelProto complex_lin_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2000000000000000000 ] }
    variables { domain: [ 0, 2000000000000000000 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 10, 1000000000000000000, 3000000000000000000 ]
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(complex_lin_model), "");
  SatParameters slack_params;
  slack_params.set_encode_complex_linear_constraint_with_integer(true);
  const CpSolverResponse r1 =
      SolveWithParameters(complex_lin_model, slack_params);
  ASSERT_EQ(r1.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(complex_lin_model, r1.solution()));

  // Variable element with an unused index shifted near kint64max / 2 via offset
  // (so mapping_ct would exceed kint64max / 2) falls back to the standard
  // element expansion.
  const CpModelProto element_model = ParseTestProto(R"pb(
    variables { domain: [ 4611686018427387901, 4611686018427387903 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 3, 5 ] }
    variables { domain: [ 6, 8 ] }
    variables { domain: [ 9, 10 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 offset: -4611686018427387901 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(element_model), "");
  SatParameters expand_only_params;
  expand_only_params.set_cp_model_presolve(false);
  const CpSolverResponse r2 =
      SolveWithParameters(element_model, expand_only_params);
  ASSERT_EQ(r2.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(element_model, r2.solution()));
}

TEST(ExpandCpModelTest,
     ExpandEnforcedAtMostOneAndExactlyOneRemapsNonRepresentatives) {
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 2 ]
      at_most_one { literals: [ 3, 4 ] }
    }
    constraints {
      enforcement_literal: [ 2 ]
      exactly_one { literals: [ 3, 4 ] }
    }
  )pb");
  Model model;
  PresolveContext context(&model, &working_model, nullptr);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  // Demote both an enforcement literal (v2 = ~v0) and a constraint literal
  // (v4 = ~v1) before ExpandCpModel() converts enforced AMO/EXO to linear.
  ASSERT_EQ(context.StoreBooleanEqualityRelation(2, NegatedRef(0)), kOk);
  ASSERT_EQ(context.StoreBooleanEqualityRelation(4, NegatedRef(1)), kOk);

  ASSERT_EQ(ExpandCpModel(&context), kOk);

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 1, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 1, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  EXPECT_THAT(working_model, testing::EqualsProto(expected_model));
}

TEST(ExpandCpModelTest, ExpandEnforcedElementBeforeInverseDemotingLiteral) {
  // Expanding the enforced element emits an enforced exactly_one referencing
  // v2; expanding the inverse next merges v2 = ~v0 before
  // ExpandAllEnforcedAtMostOneAndExactlyOne() converts the enforced
  // exactly_one to linear.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 2 ]
      element {
        target: 1
        vars: [ 2, 2, 0 ]
      }
    }
    constraints {
      inverse {
        f_direct: [ 0, 2 ]
        f_inverse: [ 1, 2 ]
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  absl::btree_set<std::vector<int>> solutions_with_presolve;
  const CpSolverResponse with_presolve =
      SolveAndCheck(initial_model, "", &solutions_with_presolve);
  ASSERT_EQ(with_presolve.status(), CpSolverStatus::OPTIMAL);

  absl::btree_set<std::vector<int>> solutions_without_presolve;
  const CpSolverResponse without_presolve = SolveAndCheck(
      initial_model, "cp_model_presolve: false", &solutions_without_presolve);
  ASSERT_EQ(without_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(solutions_with_presolve, solutions_without_presolve);
  EXPECT_FALSE(solutions_with_presolve.empty());
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
