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

#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/log/check.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/patterson.pb.h"
#include "ortools/util/line_reader.h"

namespace operations_research::scheduling::rcpsp {
namespace {

// Streams whitespace-delimited tokens from a LineReader, supporting arbitrary
// line wrapping and blank lines.
class TokenReader {
 public:
  explicit TokenReader(LineReader reader) : reader_(std::move(reader)) {}
  TokenReader(const TokenReader&) = delete;
  TokenReader& operator=(const TokenReader&) = delete;

  // Returns the next whitespace-delimited token, or std::nullopt at EOF.
  // The returned view points into `reader_`'s current line buffer and remains
  // valid until the next call to `GetNextToken()`.
  absl::StatusOr<std::optional<absl::string_view>> GetNextToken() {
    while (current_line_tokens_.empty()) {
      ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line,
                            reader_.NextLine());
      if (!line.has_value()) {
        return std::nullopt;
      }
      current_line_tokens_ =
          absl::StrSplit(*line, absl::ByAsciiWhitespace(), absl::SkipEmpty());
      absl::c_reverse(current_line_tokens_);
    }
    DCHECK(!current_line_tokens_.empty());
    const absl::string_view token = current_line_tokens_.back();
    current_line_tokens_.pop_back();
    return token;
  }

 private:
  LineReader reader_;
  // Views into `reader_`'s current line buffer, stored in reverse order.
  std::vector<absl::string_view> current_line_tokens_;
};

// Streams whitespace-delimited int32 tokens from a LineReader, supporting
// arbitrary line wrapping and blank lines.
class IntTokenReader {
 public:
  explicit IntTokenReader(LineReader reader) : reader_(std::move(reader)) {}
  IntTokenReader(const IntTokenReader&) = delete;
  IntTokenReader& operator=(const IntTokenReader&) = delete;

  // Reads the next whitespace-delimited int32 token, or std::nullopt at EOF.
  absl::StatusOr<std::optional<int>> NextInt() {
    ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> token,
                          reader_.GetNextToken());
    if (!token.has_value()) {
      return std::nullopt;
    }
    int value = 0;
    if (!absl::SimpleAtoi(*token, &value)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Cannot parse integer token '", *token, "'"));
    }
    return value;
  }

  // Reads the next int32 token, failing on premature EOF.
  absl::StatusOr<int> ReadInt(absl::string_view field_name) {
    ABSL_ASSIGN_OR_RETURN(std::optional<int> value, NextInt());
    if (!value.has_value()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Unexpected end of Patterson input while reading ", field_name));
    }
    return *value;
  }

 private:
  TokenReader reader_;
};

absl::StatusOr<PattersonProblem> ParsePatterson(LineReader reader) {
  IntTokenReader tokens(std::move(reader));

  ABSL_ASSIGN_OR_RETURN(const int num_tasks, tokens.ReadInt("number of tasks"));
  if (num_tasks < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Negative number of tasks: ", num_tasks));
  }
  ABSL_ASSIGN_OR_RETURN(const int num_resources,
                        tokens.ReadInt("number of resources"));
  if (num_resources < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Negative number of resources: ", num_resources));
  }

  PattersonProblem problem;
  for (int i = 0; i < num_resources; ++i) {
    ABSL_ASSIGN_OR_RETURN(const int capacity,
                          tokens.ReadInt("resource capacity"));
    problem.add_resource_capacities(capacity);
  }

  for (int t = 0; t < num_tasks; ++t) {
    ABSL_ASSIGN_OR_RETURN(const int duration, tokens.ReadInt("task duration"));
    PattersonProblem::Task* const task = problem.add_tasks();
    task->set_duration(duration);
    for (int r = 0; r < num_resources; ++r) {
      ABSL_ASSIGN_OR_RETURN(const int demand, tokens.ReadInt("task demand"));
      task->add_demands(demand);
    }
    ABSL_ASSIGN_OR_RETURN(const int num_successors,
                          tokens.ReadInt("number of successors"));
    if (num_successors < 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("Negative number of successors: ", num_successors));
    }
    for (int s = 0; s < num_successors; ++s) {
      ABSL_ASSIGN_OR_RETURN(const int successor,
                            tokens.ReadInt("successor task id"));
      task->add_successors(successor);
    }
  }

  ABSL_ASSIGN_OR_RETURN(const std::optional<int> trailing, tokens.NextInt());
  if (trailing.has_value()) {
    return absl::InvalidArgumentError(
        "Unexpected trailing data at end of Patterson input");
  }
  return problem;
}

}  // namespace

absl::StatusOr<PattersonProblem> ParsePattersonFromString(
    absl::string_view content) {
  return ParsePatterson(
      LineReader::FromString(content, LineReader::Defaults()));
}

absl::StatusOr<PattersonProblem> ParsePattersonFromFile(
    absl::string_view filename) {
  ABSL_ASSIGN_OR_RETURN(LineReader reader,
                        LineReader::Open(filename, LineReader::Defaults()));
  return ParsePatterson(std::move(reader));
}

absl::StatusOr<RcpspProblem> PattersonToRcpsp(const PattersonProblem& problem) {
  const int num_tasks = problem.tasks_size();
  if (num_tasks < 2) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Patterson problem must have at least 2 sentinel tasks, got ",
        num_tasks));
  }

  RcpspProblem rcpsp;
  rcpsp.set_deadline(-1);
  rcpsp.set_horizon(-1);

  const int num_resources = problem.resource_capacities_size();
  for (const int capacity : problem.resource_capacities()) {
    Resource* const resource = rcpsp.add_resources();
    resource->set_max_capacity(capacity);
    resource->set_min_capacity(-1);
    resource->set_renewable(true);
    resource->set_unit_cost(0);
  }

  for (int t = 0; t < num_tasks; ++t) {
    const PattersonProblem::Task& patterson_task = problem.tasks(t);
    if (patterson_task.demands_size() != num_resources) {
      return absl::InvalidArgumentError(
          absl::StrCat("Task ", t + 1, " has ", patterson_task.demands_size(),
                       " demands, expected ", num_resources));
    }
    Task* const task = rcpsp.add_tasks();
    Recipe* const recipe = task->add_recipes();
    recipe->set_duration(patterson_task.duration());
    for (int r = 0; r < num_resources; ++r) {
      const int demand = patterson_task.demands(r);
      if (demand != 0) {
        recipe->add_demands(demand);
        recipe->add_resources(r);
      }
    }
    for (const int successor : patterson_task.successors()) {
      if (successor < 1 || successor > num_tasks) {
        return absl::InvalidArgumentError(
            absl::StrCat("Task ", t + 1, " has out-of-range successor ",
                         successor, " (valid range: 1..", num_tasks, ")"));
      }
      task->add_successors(successor - 1);
    }
  }

  return rcpsp;
}

}  // namespace operations_research::scheduling::rcpsp
