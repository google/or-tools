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

#include "ortools/scheduling/rcpsp/patterson_parser.h"

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/patterson.pb.h"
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

TEST(PattersonParserTest, ParseWrappedString) {
  constexpr absl::string_view kInput = R"(
    4 2
    10 8

    0  0 0  2
       2 3
    3  4 0  1 4
    5  0 2  1 4
    0  0 0  0
  )";
  ASSERT_OK_AND_ASSIGN(const PattersonProblem raw,
                       ParsePattersonFromString(kInput));
  EXPECT_THAT(raw, EqualsProto(R"pb(
                resource_capacities: [ 10, 8 ]
                tasks {
                  duration: 0
                  demands: [ 0, 0 ]
                  successors: [ 2, 3 ]
                }
                tasks {
                  duration: 3
                  demands: [ 4, 0 ]
                  successors: [ 4 ]
                }
                tasks {
                  duration: 5
                  demands: [ 0, 2 ]
                  successors: [ 4 ]
                }
                tasks {
                  duration: 0
                  demands: [ 0, 0 ]
                }
              )pb"));

  EXPECT_THAT(PattersonToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                resources { max_capacity: 10 min_capacity: -1 renewable: true }
                resources { max_capacity: 8 min_capacity: -1 renewable: true }
                tasks {
                  successors: [ 1, 2 ]
                  recipes { duration: 0 }
                }
                tasks {
                  successors: [ 3 ]
                  recipes {
                    duration: 3
                    demands: [ 4 ]
                    resources: [ 0 ]
                  }
                }
                tasks {
                  successors: [ 3 ]
                  recipes {
                    duration: 5
                    demands: [ 2 ]
                    resources: [ 1 ]
                  }
                }
                tasks { recipes { duration: 0 } }
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(PattersonParserTest, ParseTestdataFiles) {
  ASSERT_OK_AND_ASSIGN(const PattersonProblem pat1,
                       ParsePattersonFromFile(GetPath("rg30_set1_pat1.rcp")));
  EXPECT_EQ(pat1.tasks_size(), 32);
  EXPECT_EQ(pat1.resource_capacities_size(), 4);
  ASSERT_OK_AND_ASSIGN(const RcpspProblem rcpsp1, PattersonToRcpsp(pat1));
  EXPECT_EQ(rcpsp1.tasks_size(), 32);
  EXPECT_EQ(rcpsp1.resources_size(), 4);

  ASSERT_OK_AND_ASSIGN(const PattersonProblem rg300,
                       ParsePattersonFromFile(GetPath("rg300_1.rcp")));
  EXPECT_EQ(rg300.tasks_size(), 302);
  EXPECT_EQ(rg300.resource_capacities_size(), 4);
  ASSERT_OK_AND_ASSIGN(const RcpspProblem rcpsp300, PattersonToRcpsp(rg300));
  EXPECT_EQ(rcpsp300.tasks_size(), 302);
  EXPECT_EQ(rcpsp300.resources_size(), 4);
}

TEST(PattersonParserTest, NonExistentFile) {
  EXPECT_THAT(ParsePattersonFromFile(GetPath("nonexistent_patterson.rcp")),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(PattersonParserTest, MalformedInputs) {
  EXPECT_THAT(ParsePattersonFromString(""),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("abc 1\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Missing whitespace between tokens / trailing junk / int32 overflow.
  EXPECT_THAT(ParsePattersonFromString("2-0\n0 1 2\n0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("2abc 0\n0 1 2\n0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("999999999999 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("-1 1\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("2 -1\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Truncated capacities / tasks / successors.
  EXPECT_THAT(ParsePattersonFromString("2 2\n10\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("2 1\n10\n0 0 1 2\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("2 1\n10\n0 0 2 2\n0 0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Negative successor count.
  EXPECT_THAT(ParsePattersonFromString("2 0\n0 -1\n0 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Unexpected trailing tokens.
  EXPECT_THAT(ParsePattersonFromString("2 0\n0 1 2\n0 0\n99\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Huge declared counts must not OOM.
  EXPECT_THAT(ParsePattersonFromString("2000000000 0\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePattersonFromString("2 2000000000\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PattersonParserTest, ConversionValidationErrors) {
  // Too few tasks.
  EXPECT_THAT(PattersonToRcpsp(ParseTextProtoOrDie(R"pb(
                tasks { duration: 0 }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Demand count mismatch.
  EXPECT_THAT(PattersonToRcpsp(ParseTextProtoOrDie(R"pb(
                resource_capacities: [ 5, 6 ]
                tasks {
                  duration: 0
                  demands: [ 1 ]
                }
                tasks {
                  duration: 0
                  demands: [ 0, 0 ]
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Out-of-range successor IDs (0 and N+1).
  EXPECT_THAT(PattersonToRcpsp(ParseTextProtoOrDie(R"pb(
                tasks {
                  duration: 0
                  successors: [ 0 ]
                }
                tasks { duration: 0 }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(PattersonToRcpsp(ParseTextProtoOrDie(R"pb(
                tasks {
                  duration: 0
                  successors: [ 3 ]
                }
                tasks { duration: 0 }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace operations_research::scheduling::rcpsp
