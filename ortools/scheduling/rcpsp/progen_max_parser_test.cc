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

#include "ortools/scheduling/rcpsp/progen_max_parser.h"

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/progen_max.pb.h"
#include "ortools/util/data_path_resolver.h"

namespace operations_research::scheduling::rcpsp {
namespace {

using ::absl_testing::IsOkAndHolds;
using ::absl_testing::StatusIs;
using ::google::protobuf::contrib::parse_proto::ParseTextProtoOrDie;
using ::testing::EqualsProto;

std::string GetPath(absl::string_view filename) {
  return ortools::GetDataDependencyFilepath(
      absl::StrCat("ortools/scheduling/testdata/", filename));
}

TEST(ProgenMaxParserTest, ParseStandardMultiMode) {
  constexpr absl::string_view kInput = R"(
1 1 1 0
0 1 1 1 [0 0]
1 2 1 2 [3 -2]
2 1 0
0 1 0 0 0
1 1 4 2 0
  2 2 0 5
2 1 0 0 0
10 20
)";
  ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw,
                       ParseProgenMaxFromString(kInput));
  EXPECT_THAT(raw, EqualsProto(R"pb(
                num_real_tasks: 1
                standard {
                  num_renewable_resources: 1
                  num_nonrenewable_resources: 1
                  num_doubly_constrained_resources: 0
                  max_capacities: [ 10, 20 ]
                }
                precedences {
                  task_id: 0
                  num_modes: 1
                  successors {
                    task_id: 1
                    delays: [ 0, 0 ]
                  }
                }
                precedences {
                  task_id: 1
                  num_modes: 2
                  successors {
                    task_id: 2
                    delays: [ 3, -2 ]
                  }
                }
                precedences { task_id: 2 num_modes: 1 }
                task_requests {
                  task_id: 0
                  modes {
                    mode_id: 1
                    duration: 0
                    demands: [ 0, 0 ]
                  }
                }
                task_requests {
                  task_id: 1
                  modes {
                    mode_id: 1
                    duration: 4
                    demands: [ 2, 0 ]
                  }
                  modes {
                    mode_id: 2
                    duration: 2
                    demands: [ 0, 5 ]
                  }
                }
                task_requests {
                  task_id: 2
                  modes {
                    mode_id: 1
                    duration: 0
                    demands: [ 0, 0 ]
                  }
                }
              )pb"));

  EXPECT_THAT(ProgenMaxToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                resources { max_capacity: 10 renewable: true }
                resources { max_capacity: 20 min_capacity: -1 renewable: false }
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 2 ]
                  recipes {
                    duration: 4
                    demands: [ 2 ]
                    resources: [ 0 ]
                  }
                  recipes {
                    duration: 2
                    demands: [ 5 ]
                    resources: [ 1 ]
                  }
                  successor_delays {
                    recipe_delays { min_delays: [ 3 ] }
                    recipe_delays { min_delays: [ -2 ] }
                  }
                }
                tasks { recipes { duration: 0 } }
                is_rcpsp_max: true
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(ProgenMaxParserTest, ParseResourceInvestment) {
  constexpr absl::string_view kInput = R"(
1 1 0 0 15
0 1 1 1 [0]
1 1 1 2 [5]
2 1 0
0 1 0 0
1 1 5 3
2 1 0 0
7
)";
  ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw,
                       ParseProgenMaxFromString(kInput));
  EXPECT_THAT(ProgenMaxToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                resources { max_capacity: -1 renewable: true unit_cost: 7 }
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 2 ]
                  recipes {
                    duration: 5
                    demands: [ 3 ]
                    resources: [ 0 ]
                  }
                  successor_delays { recipe_delays { min_delays: [ 5 ] } }
                }
                tasks { recipes { duration: 0 } }
                is_resource_investment: true
                is_rcpsp_max: true
                deadline: 15
                horizon: -1
              )pb")));
}

TEST(ProgenMaxParserTest, ParseConsumerProducer) {
  constexpr absl::string_view kInput = R"(
1 2
0 1 1 1 [0]
1 1 1 2 [4]
2 1 0
0 1 0 0
1 1 -3 2
2 1 0 0
-5 -1
4 6
)";
  ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw,
                       ParseProgenMaxFromString(kInput));
  EXPECT_THAT(ProgenMaxToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                resources { max_capacity: 4 min_capacity: -5 renewable: false }
                resources { max_capacity: 6 min_capacity: -1 renewable: false }
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 2 ]
                  recipes {
                    duration: 0
                    demands: [ -3, 2 ]
                    resources: [ 0, 1 ]
                  }
                  successor_delays { recipe_delays { min_delays: [ 4 ] } }
                }
                tasks { recipes { duration: 0 } }
                is_consumer_producer: true
                is_rcpsp_max: true
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(ProgenMaxParserTest, ParseZeroResources) {
  constexpr absl::string_view kStandard = R"(
1 0 0 0
0 1 1 1 [0]
1 1 1 2 [3]
2 1 0
0 1 0
1 1 4
2 1 0
)";
  ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw_std,
                       ParseProgenMaxFromString(kStandard));
  EXPECT_THAT(ProgenMaxToRcpsp(raw_std), IsOkAndHolds(EqualsProto(R"pb(
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 2 ]
                  recipes { duration: 4 }
                  successor_delays { recipe_delays { min_delays: [ 3 ] } }
                }
                tasks { recipes { duration: 0 } }
                is_rcpsp_max: true
                deadline: -1
                horizon: -1
              )pb")));

  constexpr absl::string_view kConsumerProducer = R"(
1 0
0 1 1 1 [0]
1 1 1 2 [2]
2 1 0
0 1
1 1
2 1
)";
  ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw_cp,
                       ParseProgenMaxFromString(kConsumerProducer));
  EXPECT_THAT(ProgenMaxToRcpsp(raw_cp), IsOkAndHolds(EqualsProto(R"pb(
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 2 ]
                  recipes { duration: 0 }
                  successor_delays { recipe_delays { min_delays: [ 2 ] } }
                }
                tasks { recipes { duration: 0 } }
                is_consumer_producer: true
                is_rcpsp_max: true
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(ProgenMaxParserTest, ParseTestdataFiles) {
  struct Case {
    absl::string_view filename;
    int num_tasks;
    int num_resources;
    bool is_consumer_producer;
    bool is_resource_investment;
    int deadline;
  };
  for (const Case& test_case : {
           Case{.filename = "psp1.sch",
                .num_tasks = 12,
                .num_resources = 7,
                .is_consumer_producer = false,
                .is_resource_investment = false,
                .deadline = -1},
           Case{.filename = "ubo_10_psp2.sch",
                .num_tasks = 12,
                .num_resources = 5,
                .is_consumer_producer = false,
                .is_resource_investment = false,
                .deadline = -1},
           Case{.filename = "psp10_1.sch",
                .num_tasks = 12,
                .num_resources = 5,
                .is_consumer_producer = true,
                .is_resource_investment = false,
                .deadline = -1},
           Case{.filename = "rip1.sch",
                .num_tasks = 12,
                .num_resources = 1,
                .is_consumer_producer = false,
                .is_resource_investment = true,
                .deadline = 19},
           Case{.filename = "testset_mm30_psp3.sch",
                .num_tasks = 32,
                .num_resources = 6,
                .is_consumer_producer = false,
                .is_resource_investment = false,
                .deadline = -1},
       }) {
    SCOPED_TRACE(test_case.filename);
    ASSERT_OK_AND_ASSIGN(const ProgenMaxProblem raw,
                         ParseProgenMaxFromFile(GetPath(test_case.filename)));
    ASSERT_OK_AND_ASSIGN(const RcpspProblem rcpsp, ProgenMaxToRcpsp(raw));
    EXPECT_EQ(rcpsp.tasks_size(), test_case.num_tasks);
    EXPECT_EQ(rcpsp.resources_size(), test_case.num_resources);
    EXPECT_TRUE(rcpsp.is_rcpsp_max());
    EXPECT_EQ(rcpsp.is_consumer_producer(), test_case.is_consumer_producer);
    EXPECT_EQ(rcpsp.is_resource_investment(), test_case.is_resource_investment);
    EXPECT_EQ(rcpsp.deadline(), test_case.deadline);
  }
}

TEST(ProgenMaxParserTest, NonExistentFile) {
  EXPECT_THAT(ParseProgenMaxFromFile(GetPath("nonexistent_progen.sch")),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(ProgenMaxParserTest, MalformedInputs) {
  EXPECT_THAT(ParseProgenMaxFromString(""),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Wrong header token count.
  EXPECT_THAT(ParseProgenMaxFromString("1 1 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Unclosed / nested / missing brackets.
  EXPECT_THAT(ParseProgenMaxFromString("0 1 0 0\n0 1 1 1 [0\n1 1 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParseProgenMaxFromString("0 1 0 0\n0 1 1 1 [[0]]\n1 1 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParseProgenMaxFromString("0 1 0 0\n0 1 1 1\n1 1 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Huge declared counts must not OOM.
  EXPECT_THAT(ParseProgenMaxFromString("2000000000 1 0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParseProgenMaxFromString("1 2000000000 0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(ProgenMaxParserTest, ConversionValidationErrors) {
  // Missing variant.
  EXPECT_THAT(ProgenMaxToRcpsp(ParseTextProtoOrDie("num_real_tasks: 0")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Doubly constrained != 0.
  EXPECT_THAT(ProgenMaxToRcpsp(ParseTextProtoOrDie(R"pb(
                num_real_tasks: 0
                standard {
                  num_renewable_resources: 0
                  num_nonrenewable_resources: 0
                  num_doubly_constrained_resources: 1
                }
                precedences { task_id: 0 num_modes: 1 }
                precedences { task_id: 1 num_modes: 1 }
                task_requests {
                  task_id: 0
                  modes { mode_id: 1 }
                }
                task_requests {
                  task_id: 1
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Delay vector length mismatch.
  EXPECT_THAT(ProgenMaxToRcpsp(ParseTextProtoOrDie(R"pb(
                num_real_tasks: 0
                standard {}
                precedences {
                  task_id: 0
                  num_modes: 1
                  successors {
                    task_id: 1
                    delays: [ 0, 1 ]
                  }
                }
                precedences { task_id: 1 num_modes: 1 }
                task_requests {
                  task_id: 0
                  modes { mode_id: 1 }
                }
                task_requests {
                  task_id: 1
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Out-of-range successor ID.
  EXPECT_THAT(ProgenMaxToRcpsp(ParseTextProtoOrDie(R"pb(
                num_real_tasks: 0
                standard {}
                precedences {
                  task_id: 0
                  num_modes: 1
                  successors {
                    task_id: 5
                    delays: [ 0 ]
                  }
                }
                precedences { task_id: 1 num_modes: 1 }
                task_requests {
                  task_id: 0
                  modes { mode_id: 1 }
                }
                task_requests {
                  task_id: 1
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace operations_research::scheduling::rcpsp
