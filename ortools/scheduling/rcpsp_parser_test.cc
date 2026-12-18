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

#include "ortools/scheduling/rcpsp_parser.h"

#include <string>

#include "absl/status/status.h"
#include "absl/status/status_matchers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/util/data_path_resolver.h"

namespace operations_research::scheduling::rcpsp {
namespace {

using ::absl_testing::StatusIs;

std::string GetPath(absl::string_view filename) {
  return ortools::GetDataDependencyFilepath(
      absl::StrCat("ortools/scheduling/testdata/", filename));
}

TEST(RcpspParserTest, SingleMode) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("j301_1.sm")));
  EXPECT_EQ(32, problem.tasks_size());
  EXPECT_EQ(4, problem.resources_size());
}

TEST(RcpspParserTest, MultiMode) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("c1510_1.mm.txt")));
  EXPECT_EQ(18, problem.tasks_size());
  EXPECT_EQ(4, problem.resources_size());
}

TEST(RcpspParserTest, MultiModeMax) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("psp1.sch")));
  EXPECT_EQ(12, problem.tasks_size());
  EXPECT_EQ(7, problem.resources_size());
  EXPECT_TRUE(problem.is_rcpsp_max());
}

TEST(RcpspParserTest, SingleModeMax) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("ubo_10_psp2.sch")));
  EXPECT_EQ(12, problem.tasks_size());
  EXPECT_EQ(5, problem.resources_size());
  EXPECT_TRUE(problem.is_rcpsp_max());
  EXPECT_FALSE(problem.is_consumer_producer());
}

TEST(RcpspParserTest, SingleModeMaxReservoir) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("psp10_1.sch")));
  EXPECT_EQ(12, problem.tasks_size());
  EXPECT_EQ(5, problem.resources_size());
  EXPECT_TRUE(problem.is_rcpsp_max());
  EXPECT_TRUE(problem.is_consumer_producer());
}

TEST(RcpspParserTest, SingleModeInvestment) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("rip1.sch")));
  EXPECT_EQ(12, problem.tasks_size());
  EXPECT_EQ(1, problem.resources_size());
  EXPECT_TRUE(problem.is_resource_investment());
  EXPECT_EQ(19, problem.deadline());
}

TEST(RcpspParserTest, SingleModePatterson) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("rg30_set1_pat1.rcp")));
  EXPECT_EQ(32, problem.tasks_size());
  EXPECT_EQ(4, problem.resources_size());
}

TEST(RcpspParserTest, SingleModeLargePatterson) {
  ASSERT_OK_AND_ASSIGN(const RcpspProblem problem,
                       RcpspParser::ParseFile(GetPath("rg300_1.rcp")));
  EXPECT_EQ(302, problem.tasks_size());
  EXPECT_EQ(4, problem.resources_size());
}

TEST(RcpspParserTest, MultiModeMmLib) {
  ASSERT_OK_AND_ASSIGN(
      const RcpspProblem problem,
      RcpspParser::ParseFile(GetPath("mmlib100_j100100_1.mm.txt")));
  EXPECT_EQ(102, problem.tasks_size());
  EXPECT_EQ(4, problem.resources_size());
}

TEST(RcpspParserTest, MultiModeMaxLarge) {
  ASSERT_OK_AND_ASSIGN(
      const RcpspProblem problem,
      RcpspParser::ParseFile(GetPath("testset_mm30_psp3.sch")));
  EXPECT_EQ(32, problem.tasks_size());
  EXPECT_EQ(6, problem.resources_size());
  EXPECT_TRUE(problem.is_rcpsp_max());
}

TEST(RcpspParserTest, NonExistentFile) {
  EXPECT_THAT(RcpspParser::ParseFile(GetPath("nonexistent_rcpsp_file.sm")),
              StatusIs(absl::StatusCode::kNotFound));
}

}  // namespace
}  // namespace operations_research::scheduling::rcpsp
