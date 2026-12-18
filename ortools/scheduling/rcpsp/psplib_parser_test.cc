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

#include "ortools/scheduling/rcpsp/psplib_parser.h"

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/psplib.pb.h"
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

TEST(PsplibParserTest, ParseStandardMultiMode) {
  constexpr absl::string_view kInput = R"(
************************************************************************
file with basedata            : test.bas
initial value random generator: 42
************************************************************************
projects                      :  1
jobs (incl. supersource/sink ):  3
horizon                       :  20
RESOURCES
  - renewable                 :  1   R
  - nonrenewable              :  1   N
  - doubly constrained        :  0   D
************************************************************************
PROJECT INFORMATION:
pronr.  #jobs rel.date duedate tardcost  MPM-Time
    1      1      0      10       5        4
************************************************************************
PRECEDENCE RELATIONS:
jobnr.    #modes  #successors   successors
   1        1          1           2
   2        2          1           3
   3        1          0
************************************************************************
REQUESTS/DURATIONS:
jobnr. mode duration  R 1  N 1
------------------------------------------------------------------------
  1      1     0       0    0
  2      1     4       3    0
         2     2       0    5
  3      1     0       0    0
************************************************************************
RESOURCEAVAILABILITIES:
  R 1  N 1
   10   20
************************************************************************
)";
  ASSERT_OK_AND_ASSIGN(const PsplibProblem raw, ParsePsplibFromString(kInput));
  EXPECT_THAT(
      raw, EqualsProto(R"pb(
        generator_header { basedata: "test.bas" seed: 42 }
        num_projects: 1
        num_jobs_with_sentinels: 3
        horizon: 20
        resource_counts { renewable: 1 nonrenewable: 1 doubly_constrained: 0 }
        project_info {
          project_number: 1
          num_jobs: 1
          release_date: 0
          due_date: 10
          tardiness_cost: 5
          mpm_time: 4
        }
        precedences {
          job_id: 1
          num_modes: 1
          successors: [ 2 ]
        }
        precedences {
          job_id: 2
          num_modes: 2
          successors: [ 3 ]
        }
        precedences { job_id: 3 num_modes: 1 }
        job_requests {
          job_id: 1
          modes {
            mode_id: 1
            duration: 0
            demands: [ 0, 0 ]
          }
        }
        job_requests {
          job_id: 2
          modes {
            mode_id: 1
            duration: 4
            demands: [ 3, 0 ]
          }
          modes {
            mode_id: 2
            duration: 2
            demands: [ 0, 5 ]
          }
        }
        job_requests {
          job_id: 3
          modes {
            mode_id: 1
            duration: 0
            demands: [ 0, 0 ]
          }
        }
        resource_availabilities: [ 10, 20 ]
      )pb"));

  EXPECT_THAT(PsplibToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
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
                    demands: [ 3 ]
                    resources: [ 0 ]
                  }
                  recipes {
                    duration: 2
                    demands: [ 5 ]
                    resources: [ 1 ]
                  }
                }
                tasks { recipes { duration: 0 } }
                deadline: -1
                horizon: 20
                release_date: 0
                due_date: 10
                tardiness_cost: 5
                mpm_time: 4
                seed: 42
                basedata: "test.bas"
              )pb")));
}

TEST(PsplibParserTest, ParseMmLibDialect) {
  constexpr absl::string_view kMmLib = R"(
jobs  (incl. supersource/sink ):  2
RESOURCES
- renewable                 : 1 R
- nonrenewable              : 0 N
- doubly constrained        : 0 D
************************************************************************
PRECEDENCE RELATIONS:
jobnr.    #modes  #successors   successors
1  1  1  2
2  1  0
************************************************************************
REQUESTS/DURATIONS:
jobnr. mode duration R 1
1  1  0  0
2  1  0  0
************************************************************************

 RESOURCE AVAILABILITIES
  R 1
  8
************************************************************************
)";
  ASSERT_OK_AND_ASSIGN(const PsplibProblem raw, ParsePsplibFromString(kMmLib));
  EXPECT_FALSE(raw.has_generator_header());
  EXPECT_FALSE(raw.has_project_info());
  EXPECT_FALSE(raw.has_horizon());

  EXPECT_THAT(PsplibToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                resources { max_capacity: 8 renewable: true }
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks { recipes { duration: 0 } }
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(PsplibParserTest, ParseTestdataFiles) {
  struct Case {
    absl::string_view filename;
    int num_tasks;
    int num_resources;
  };
  for (const Case& test_case : {
           Case{.filename = "j301_1.sm", .num_tasks = 32, .num_resources = 4},
           Case{.filename = "c1510_1.mm.txt",
                .num_tasks = 18,
                .num_resources = 4},
           Case{.filename = "mmlib100_j100100_1.mm.txt",
                .num_tasks = 102,
                .num_resources = 4},
       }) {
    SCOPED_TRACE(test_case.filename);
    ASSERT_OK_AND_ASSIGN(const PsplibProblem raw,
                         ParsePsplibFromFile(GetPath(test_case.filename)));
    ASSERT_OK_AND_ASSIGN(const RcpspProblem rcpsp, PsplibToRcpsp(raw));
    EXPECT_EQ(rcpsp.tasks_size(), test_case.num_tasks);
    EXPECT_EQ(rcpsp.resources_size(), test_case.num_resources);
  }
}

TEST(PsplibParserTest, ParseZeroResources) {
  constexpr absl::string_view kZeroResources = R"(
jobs (incl. supersource/sink ): 2
RESOURCES
  - renewable                 : 0 R
  - nonrenewable              : 0 N
  - doubly constrained        : 0 D
PRECEDENCE RELATIONS:
jobnr. #modes #successors successors
1 1 1 2
2 1 0
REQUESTS/DURATIONS:
jobnr. mode duration
1 1 0
2 1 0
RESOURCEAVAILABILITIES:
************************************************************************
)";
  ASSERT_OK_AND_ASSIGN(const PsplibProblem raw,
                       ParsePsplibFromString(kZeroResources));
  EXPECT_THAT(PsplibToRcpsp(raw), IsOkAndHolds(EqualsProto(R"pb(
                tasks {
                  successors: [ 1 ]
                  recipes { duration: 0 }
                }
                tasks { recipes { duration: 0 } }
                deadline: -1
                horizon: -1
              )pb")));
}

TEST(PsplibParserTest, ParseCompactAndTwoDigitResourceHeaders) {
  constexpr absl::string_view kInput = R"(
jobs (incl. supersource/sink ): 2
RESOURCES
- renewable : 10 R
- nonrenewable : 0 N
- doubly constrained : 0 D
PRECEDENCE RELATIONS:
jobnr. #modes #successors successors
1 1 1 2
2 1 0
REQUESTS/DURATIONS
jobnr. mode dur R 1 R 2 R 3 R 4 R 5 R 6 R 7 R 8 R 9 R10
1 1 0 0 0 0 0 0 0 0 0 0 0
2 1 0 0 0 0 0 0 0 0 0 0 0
RESOURCE AVAILABILITIES
R1 R2 R3 R4 R5 R6 R7 R8 R9 R10
1 2 3 4 5 6 7 8 9 10
)";
  ASSERT_OK_AND_ASSIGN(const PsplibProblem raw, ParsePsplibFromString(kInput));
  ASSERT_OK_AND_ASSIGN(const RcpspProblem rcpsp, PsplibToRcpsp(raw));
  EXPECT_EQ(rcpsp.resources_size(), 10);
  EXPECT_EQ(rcpsp.resources(9).max_capacity(), 10);
}

TEST(PsplibParserTest, NonExistentFile) {
  EXPECT_THAT(ParsePsplibFromFile(GetPath("nonexistent_psplib.sm")),
              StatusIs(absl::StatusCode::kNotFound));
}

TEST(PsplibParserTest, MalformedInputs) {
  EXPECT_THAT(ParsePsplibFromString(""),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Malformed generator header lines and loose prefix mismatches.
  EXPECT_THAT(ParsePsplibFromString("file\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("file foo bar baz\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("file with basedata : a.bas extra\n"
                                    "initial value random generator: 1\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("file with basedata : a.bas\n"
                                    "initial a b c: 42\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("file with basedata : a.bas\n"
                                    "initial value random generator: abc\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("file with basedata : a.bas\n"
                                    "initial value random generator: 42 99\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Malformed project header and resource count lines.
  EXPECT_THAT(ParsePsplibFromString("jobs 1\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs foo bar baz : 2\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("projects : 1 extra\n"
                                    "jobs (incl. supersource/sink ): 2\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs (incl. supersource/sink ): 2\n"
                                    "horizon\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs (incl. supersource/sink ): 2\n"
                                    "RESOURCES\n"
                                    "x renewable : 1 R\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs (incl. supersource/sink ): 2\n"
                                    "RESOURCES\n"
                                    "- renewable : 1R\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs (incl. supersource/sink ): 2\n"
                                    "RESOURCES\n"
                                    "- renewable : 1 N\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString("jobs (incl. supersource/sink ): 2\n"
                                    "RESOURCES\n"
                                    "- renewable : 1 R extra\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Non-divider line starting with "***".
  EXPECT_THAT(ParsePsplibFromString("***not a divider\n"
                                    "jobs (incl. supersource/sink ): 2\n"),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Malformed section banners and column headers.
  constexpr absl::string_view kValidHeader =
      "jobs (incl. supersource/sink ): 2\n"
      "RESOURCES\n"
      "- renewable : 1 R\n"
      "- nonrenewable : 0 N\n"
      "- doubly constrained : 0 D\n";
  EXPECT_THAT(
      ParsePsplibFromString(absl::StrCat(kValidHeader, "PROJECT bogus:\n")),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidHeader,
                                                 "PROJECT INFORMATION:\n"
                                                 "pronr. bogus\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(
      ParsePsplibFromString(absl::StrCat(kValidHeader, "PRECEDENCE bogus:\n")),
      StatusIs(absl::StatusCode::kInvalidArgument));
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidHeader,
                                                 "PRECEDENCE RELATIONS:\n"
                                                 "jobnr. bogus\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  constexpr absl::string_view kValidThroughPrec =
      "jobs (incl. supersource/sink ): 2\n"
      "RESOURCES\n"
      "- renewable : 1 R\n"
      "- nonrenewable : 0 N\n"
      "- doubly constrained : 0 D\n"
      "PRECEDENCE RELATIONS:\n"
      "jobnr. #modes #successors successors\n"
      "1 1 1 2\n"
      "2 1 0\n";
  // Bad REQUESTS/DURATIONS column header.
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidThroughPrec,
                                                 "REQUESTS/DURATIONS:\n"
                                                 "jobnr. mode duration X 1\n"
                                                 "1 1 0 0\n"
                                                 "2 1 0 0\n"
                                                 "RESOURCEAVAILABILITIES:\n"
                                                 "R 1\n"
                                                 "5\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Continuation mode before any job in REQUESTS/DURATIONS.
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidThroughPrec,
                                                 "REQUESTS/DURATIONS:\n"
                                                 "jobnr. mode duration R 1\n"
                                                 "2 5 0\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Malformed RESOURCEAVAILABILITIES banner.
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidThroughPrec,
                                                 "REQUESTS/DURATIONS:\n"
                                                 "jobnr. mode duration R 1\n"
                                                 "1 1 0 0\n"
                                                 "2 1 0 0\n"
                                                 "RESOURCE\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Arbitrary 2*K tokens must not pass as RESOURCEAVAILABILITIES column header.
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidThroughPrec,
                                                 "REQUESTS/DURATIONS:\n"
                                                 "jobnr. mode duration R 1\n"
                                                 "1 1 0 0\n"
                                                 "2 1 0 0\n"
                                                 "RESOURCEAVAILABILITIES:\n"
                                                 "foo bar\n"
                                                 "5\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
  // Trailing non-divider line after RESOURCEAVAILABILITIES.
  EXPECT_THAT(ParsePsplibFromString(absl::StrCat(kValidThroughPrec,
                                                 "REQUESTS/DURATIONS:\n"
                                                 "jobnr. mode duration R 1\n"
                                                 "1 1 0 0\n"
                                                 "2 1 0 0\n"
                                                 "RESOURCEAVAILABILITIES:\n"
                                                 "R 1\n"
                                                 "5\n"
                                                 "trailing garbage\n")),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

TEST(PsplibParserTest, ConversionValidationErrors) {
  // Doubly constrained != 0.
  EXPECT_THAT(PsplibToRcpsp(ParseTextProtoOrDie(R"pb(
                num_jobs_with_sentinels: 2
                resource_counts { doubly_constrained: 1 }
                precedences { job_id: 1 num_modes: 1 }
                precedences { job_id: 2 num_modes: 1 }
                job_requests {
                  job_id: 1
                  modes { mode_id: 1 }
                }
                job_requests {
                  job_id: 2
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // Mode count mismatch between PRECEDENCE RELATIONS and REQUESTS/DURATIONS.
  EXPECT_THAT(PsplibToRcpsp(ParseTextProtoOrDie(R"pb(
                num_jobs_with_sentinels: 2
                precedences { job_id: 1 num_modes: 2 }
                precedences { job_id: 2 num_modes: 1 }
                job_requests {
                  job_id: 1
                  modes { mode_id: 1 }
                }
                job_requests {
                  job_id: 2
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));

  // PROJECT INFORMATION #jobs mismatch.
  EXPECT_THAT(PsplibToRcpsp(ParseTextProtoOrDie(R"pb(
                num_jobs_with_sentinels: 2
                project_info { num_jobs: 5 }
                precedences { job_id: 1 num_modes: 1 }
                precedences { job_id: 2 num_modes: 1 }
                job_requests {
                  job_id: 1
                  modes { mode_id: 1 }
                }
                job_requests {
                  job_id: 2
                  modes { mode_id: 1 }
                }
              )pb")),
              StatusIs(absl::StatusCode::kInvalidArgument));
}

}  // namespace
}  // namespace operations_research::scheduling::rcpsp
