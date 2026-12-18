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

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/strings/strip.h"
#include "absl/types/span.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/progen_max.pb.h"
#include "ortools/util/line_reader.h"

namespace operations_research::scheduling::rcpsp {

// --- Stage 1: Syntax parsing (text -> ProgenMaxProblem) ---

namespace {

absl::StatusOr<std::vector<int>> ParseIntLine(absl::string_view line) {
  std::vector<int> values;
  for (const absl::string_view token :
       absl::StrSplit(line, absl::ByAsciiWhitespace(), absl::SkipEmpty())) {
    int value = 0;
    if (!absl::SimpleAtoi(token, &value)) {
      return absl::InvalidArgumentError(
          absl::StrCat("Cannot parse integer token '", token, "'"));
    }
    values.push_back(value);
  }
  return values;
}

absl::StatusOr<absl::string_view> ReadRequiredLine(LineReader& reader,
                                                   absl::string_view section) {
  while (true) {
    ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line,
                          reader.NextLine());
    if (!line.has_value()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unexpected end of ProGen/max input in ", section));
    }
    if (!absl::StripAsciiWhitespace(*line).empty()) {
      return *line;
    }
  }
}

// Reads a required line composed of `expected_size` whitespace-separated ints.
absl::StatusOr<std::vector<int>> ReadIntLineOfSize(LineReader& reader,
                                                   size_t expected_size,
                                                   absl::string_view section) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        ReadRequiredLine(reader, section));
  ABSL_ASSIGN_OR_RETURN(std::vector<int> values, ParseIntLine(line));
  if (values.size() != expected_size) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected ", expected_size, " integers in ", section,
                     ", got ", values.size(), ": ", line));
  }
  return values;
}

struct HeaderInfo {
  // `num_real_tasks` (N below) + 2 sentinels (source 0 and sink N+1).
  int total_tasks = 0;
  // Total resources: K (consumer-producer) or R + NR (standard / RIP) below.
  int total_resources = 0;
  bool is_consumer_producer = false;
};

// Header line grammar:
//   Consumer-producer (2 ints): <N> <K>
//   Standard          (4 ints): <N> <R> <NR> <D>
//   RIP/max           (5 ints): <N> <R> <NR> <D> <deadline>
absl::StatusOr<HeaderInfo> ParseHeader(LineReader& reader,
                                       ProgenMaxProblem& problem) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        ReadRequiredLine(reader, "header"));
  ABSL_ASSIGN_OR_RETURN(const std::vector<int> values, ParseIntLine(line));

  HeaderInfo info;
  if (values.size() == 2) {
    const int num_real_tasks = values[0];
    const int num_cumulative = values[1];
    if (num_real_tasks < 0 || num_cumulative < 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("Negative count in header: ", line));
    }
    problem.set_num_real_tasks(num_real_tasks);
    problem.mutable_consumer_producer()->set_num_cumulative_resources(
        num_cumulative);
    info.total_resources = num_cumulative;
    info.is_consumer_producer = true;
  } else if (values.size() == 4 || values.size() == 5) {
    const int num_real_tasks = values[0];
    const int num_renewable = values[1];
    const int num_nonrenewable = values[2];
    const int num_doubly = values[3];
    if (num_real_tasks < 0 || num_renewable < 0 || num_nonrenewable < 0 ||
        num_doubly < 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("Negative count in header: ", line));
    }
    if (num_renewable > std::numeric_limits<int>::max() - num_nonrenewable) {
      return absl::InvalidArgumentError("Resource count overflow in header");
    }
    problem.set_num_real_tasks(num_real_tasks);
    info.total_resources = num_renewable + num_nonrenewable;
    if (values.size() == 4) {
      ProgenMaxProblem::StandardVariant* const standard =
          problem.mutable_standard();
      standard->set_num_renewable_resources(num_renewable);
      standard->set_num_nonrenewable_resources(num_nonrenewable);
      standard->set_num_doubly_constrained_resources(num_doubly);
    } else {
      ProgenMaxProblem::ResourceInvestmentVariant* const resource_investment =
          problem.mutable_resource_investment();
      resource_investment->set_num_renewable_resources(num_renewable);
      resource_investment->set_num_nonrenewable_resources(num_nonrenewable);
      resource_investment->set_num_doubly_constrained_resources(num_doubly);
      resource_investment->set_deadline(values[4]);
    }
  } else {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected 2, 4, or 5 integers in header, got ",
                     values.size(), ": ", line));
  }

  if (problem.num_real_tasks() > std::numeric_limits<int>::max() - 2) {
    return absl::InvalidArgumentError("Task count overflow in header");
  }
  info.total_tasks = problem.num_real_tasks() + 2;
  return info;
}

// Precedence row grammar:
//   <task_id> <num_modes> <S> <succ_0> ... <succ_{S-1}> [<delays_0>] ...
absl::Status ParsePrecedenceLine(absl::string_view line,
                                 ProgenMaxProblem::TaskPrecedence& precedence) {
  const std::vector<absl::string_view> parts = absl::StrSplit(line, '[');
  ABSL_ASSIGN_OR_RETURN(const std::vector<int> prefix, ParseIntLine(parts[0]));
  if (prefix.size() < 3) {
    return absl::InvalidArgumentError(
        absl::StrCat("Too few tokens in precedence line: ", line));
  }
  const int task_id = prefix[0];
  const int num_modes = prefix[1];
  const int num_successors = prefix[2];
  if (num_modes < 1) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Invalid number of modes ", num_modes, " in line: ", line));
  }
  if (num_successors < 0 ||
      static_cast<size_t>(num_successors) != prefix.size() - 3 ||
      static_cast<size_t>(num_successors) != parts.size() - 1) {
    return absl::InvalidArgumentError(
        absl::StrCat("Mismatched successor/delay count in line: ", line));
  }

  precedence.set_task_id(task_id);
  precedence.set_num_modes(num_modes);
  for (int s = 0; s < num_successors; ++s) {
    absl::string_view group = absl::StripTrailingAsciiWhitespace(parts[1 + s]);
    if (!absl::ConsumeSuffix(&group, "]")) {
      return absl::InvalidArgumentError(
          absl::StrCat("Malformed delay bracket in line: ", line));
    }
    ABSL_ASSIGN_OR_RETURN(const std::vector<int> delays, ParseIntLine(group));
    ProgenMaxProblem::Successor* const successor = precedence.add_successors();
    successor->set_task_id(prefix[3 + s]);
    successor->mutable_delays()->Add(delays.begin(), delays.end());
  }
  return absl::OkStatus();
}

absl::Status ParsePrecedences(LineReader& reader, int total_tasks,
                              ProgenMaxProblem& problem) {
  for (int t = 0; t < total_tasks; ++t) {
    ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                          ReadRequiredLine(reader, "precedence section"));
    ABSL_RETURN_IF_ERROR(ParsePrecedenceLine(line, *problem.add_precedences()));
  }
  return absl::OkStatus();
}

// Requests section grammar:
//   Consumer-producer: 1 row per task: <task_id> <mode_id> <demands...>
//   Standard / RIP:    mode 1:         <task_id> <mode_id> <dur> <demands...>
//                      modes 2..M:     <mode_id> <dur> <demands...>
absl::Status ParseRequests(LineReader& reader, const HeaderInfo& header,
                           ProgenMaxProblem& problem) {
  const size_t num_resources = static_cast<size_t>(header.total_resources);
  for (int t = 0; t < header.total_tasks; ++t) {
    const int num_modes = problem.precedences(t).num_modes();
    if (header.is_consumer_producer) {
      if (num_modes != 1) {
        return absl::InvalidArgumentError(
            absl::StrCat("Consumer-producer task ", t,
                         " must have 1 mode, got ", num_modes));
      }
      ABSL_ASSIGN_OR_RETURN(
          const std::vector<int> values,
          ReadIntLineOfSize(reader, num_resources + 2, "request section"));
      ProgenMaxProblem::TaskRequests* const requests =
          problem.add_task_requests();
      requests->set_task_id(values[0]);
      ProgenMaxProblem::Mode* const mode = requests->add_modes();
      mode->set_mode_id(values[1]);
      mode->set_duration(0);
      mode->mutable_demands()->Add(values.begin() + 2, values.end());
      continue;
    }

    ABSL_ASSIGN_OR_RETURN(
        const std::vector<int> first_values,
        ReadIntLineOfSize(reader, num_resources + 3, "request section"));
    ProgenMaxProblem::TaskRequests* const requests =
        problem.add_task_requests();
    requests->set_task_id(first_values[0]);
    ProgenMaxProblem::Mode* const first_mode = requests->add_modes();
    first_mode->set_mode_id(first_values[1]);
    first_mode->set_duration(first_values[2]);
    first_mode->mutable_demands()->Add(first_values.begin() + 3,
                                       first_values.end());

    for (int m = 1; m < num_modes; ++m) {
      ABSL_ASSIGN_OR_RETURN(
          const std::vector<int> values,
          ReadIntLineOfSize(reader, num_resources + 2, "request section"));
      ProgenMaxProblem::Mode* const mode = requests->add_modes();
      mode->set_mode_id(values[0]);
      mode->set_duration(values[1]);
      mode->mutable_demands()->Add(values.begin() + 2, values.end());
    }
  }
  return absl::OkStatus();
}

// Footer grammar (omitted when K == 0):
//   Consumer-producer: 2 lines of K ints (min_capacities, then max_capacities)
//   Standard:          1 line  of K ints (max_capacities)
//   RIP/max:           1 line  of K ints (unit_costs)
absl::Status ParseResourceFooter(LineReader& reader, const HeaderInfo& header,
                                 ProgenMaxProblem& problem) {
  if (header.total_resources == 0) {
    return absl::OkStatus();
  }
  const size_t num_resources = static_cast<size_t>(header.total_resources);
  if (header.is_consumer_producer) {
    ABSL_ASSIGN_OR_RETURN(
        const std::vector<int> min_capacities,
        ReadIntLineOfSize(reader, num_resources, "resource min capacities"));
    problem.mutable_consumer_producer()->mutable_min_capacities()->Add(
        min_capacities.begin(), min_capacities.end());
    ABSL_ASSIGN_OR_RETURN(
        const std::vector<int> max_capacities,
        ReadIntLineOfSize(reader, num_resources, "resource max capacities"));
    problem.mutable_consumer_producer()->mutable_max_capacities()->Add(
        max_capacities.begin(), max_capacities.end());
    return absl::OkStatus();
  }
  if (problem.has_standard()) {
    ABSL_ASSIGN_OR_RETURN(
        const std::vector<int> capacities,
        ReadIntLineOfSize(reader, num_resources, "resource capacities"));
    problem.mutable_standard()->mutable_max_capacities()->Add(
        capacities.begin(), capacities.end());
    return absl::OkStatus();
  }
  ABSL_ASSIGN_OR_RETURN(
      const std::vector<int> costs,
      ReadIntLineOfSize(reader, num_resources, "resource unit costs"));
  problem.mutable_resource_investment()->mutable_unit_costs()->Add(
      costs.begin(), costs.end());
  return absl::OkStatus();
}

absl::StatusOr<ProgenMaxProblem> ParseProgenMax(LineReader reader) {
  ProgenMaxProblem problem;
  ABSL_ASSIGN_OR_RETURN(const HeaderInfo header, ParseHeader(reader, problem));
  ABSL_RETURN_IF_ERROR(ParsePrecedences(reader, header.total_tasks, problem));
  ABSL_RETURN_IF_ERROR(ParseRequests(reader, header, problem));
  ABSL_RETURN_IF_ERROR(ParseResourceFooter(reader, header, problem));
  return problem;
}

}  // namespace

absl::StatusOr<ProgenMaxProblem> ParseProgenMaxFromString(
    absl::string_view content) {
  return ParseProgenMax(
      LineReader::FromString(content, LineReader::Defaults()));
}

absl::StatusOr<ProgenMaxProblem> ParseProgenMaxFromFile(
    absl::string_view filename) {
  ABSL_ASSIGN_OR_RETURN(LineReader reader,
                        LineReader::Open(filename, LineReader::Defaults()));
  return ParseProgenMax(std::move(reader));
}

// --- Stage 2: Semantic validation & conversion (ProgenMax -> RcpspProblem) ---

namespace {

absl::Status ValidateTaskCounts(const ProgenMaxProblem& problem) {
  if (problem.num_real_tasks() < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Negative num_real_tasks: ", problem.num_real_tasks()));
  }
  const int64_t expected_tasks = int64_t{problem.num_real_tasks()} + 2;
  if (problem.precedences_size() != expected_tasks) {
    return absl::InvalidArgumentError(absl::StrCat("Expected ", expected_tasks,
                                                   " precedence rows, got ",
                                                   problem.precedences_size()));
  }
  if (problem.task_requests_size() != expected_tasks) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected ", expected_tasks, " task request blocks, got ",
                     problem.task_requests_size()));
  }
  return absl::OkStatus();
}

enum class ResourceValueKind {
  kMaxCapacity,
  kUnitCost,
};

absl::StatusOr<int> AddRenewableAndNonRenewableResources(
    int num_renewable, int num_nonrenewable, int num_doubly_constrained,
    absl::Span<const int> values, ResourceValueKind value_kind,
    RcpspProblem& rcpsp) {
  if (num_renewable < 0 || num_nonrenewable < 0) {
    return absl::InvalidArgumentError("Negative resource count");
  }
  if (num_doubly_constrained != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Doubly constrained resources are not supported, got ",
                     num_doubly_constrained));
  }
  const bool is_unit_cost = value_kind == ResourceValueKind::kUnitCost;
  const int64_t expected = int64_t{num_renewable} + num_nonrenewable;
  if (static_cast<int64_t>(values.size()) != expected) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected ", expected, is_unit_cost ? " unit costs" : " max capacities",
        ", got ", values.size()));
  }
  for (int i = 0; i < num_renewable; ++i) {
    Resource* const resource = rcpsp.add_resources();
    resource->set_max_capacity(is_unit_cost ? -1 : values[i]);
    resource->set_renewable(true);
    resource->set_unit_cost(is_unit_cost ? values[i] : 0);
  }
  for (int i = 0; i < num_nonrenewable; ++i) {
    Resource* const resource = rcpsp.add_resources();
    const int value = values[num_renewable + i];
    resource->set_max_capacity(is_unit_cost ? -1 : value);
    resource->set_min_capacity(-1);
    resource->set_renewable(false);
    resource->set_unit_cost(is_unit_cost ? value : 0);
  }
  return static_cast<int>(values.size());
}

absl::StatusOr<int> ConvertResources(const ProgenMaxProblem& problem,
                                     RcpspProblem& rcpsp) {
  switch (problem.variant_case()) {
    case ProgenMaxProblem::kStandard: {
      const ProgenMaxProblem::StandardVariant& standard = problem.standard();
      return AddRenewableAndNonRenewableResources(
          standard.num_renewable_resources(),
          standard.num_nonrenewable_resources(),
          standard.num_doubly_constrained_resources(),
          standard.max_capacities(), ResourceValueKind::kMaxCapacity, rcpsp);
    }
    case ProgenMaxProblem::kResourceInvestment: {
      const ProgenMaxProblem::ResourceInvestmentVariant& rip =
          problem.resource_investment();
      rcpsp.set_is_resource_investment(true);
      rcpsp.set_deadline(rip.deadline());
      return AddRenewableAndNonRenewableResources(
          rip.num_renewable_resources(), rip.num_nonrenewable_resources(),
          rip.num_doubly_constrained_resources(), rip.unit_costs(),
          ResourceValueKind::kUnitCost, rcpsp);
    }
    case ProgenMaxProblem::kConsumerProducer: {
      const ProgenMaxProblem::ConsumerProducerVariant& cp =
          problem.consumer_producer();
      if (cp.num_cumulative_resources() < 0) {
        return absl::InvalidArgumentError("Negative cumulative resource count");
      }
      if (cp.min_capacities_size() != cp.num_cumulative_resources() ||
          cp.max_capacities_size() != cp.num_cumulative_resources()) {
        return absl::InvalidArgumentError(absl::StrCat(
            "Expected ", cp.num_cumulative_resources(),
            " min and max capacities, got ", cp.min_capacities_size(), " and ",
            cp.max_capacities_size()));
      }
      rcpsp.set_is_consumer_producer(true);
      for (int i = 0; i < cp.num_cumulative_resources(); ++i) {
        Resource* const resource = rcpsp.add_resources();
        resource->set_min_capacity(cp.min_capacities(i));
        resource->set_max_capacity(cp.max_capacities(i));
        resource->set_renewable(false);
        resource->set_unit_cost(0);
      }
      return cp.num_cumulative_resources();
    }
    case ProgenMaxProblem::VARIANT_NOT_SET:
      return absl::InvalidArgumentError("ProgenMaxProblem variant is not set");
  }
  return absl::InternalError("Unhandled ProgenMaxProblem variant");
}

absl::StatusOr<std::vector<int>> ExtractModeCounts(
    const ProgenMaxProblem& problem) {
  const int total_tasks = problem.precedences_size();
  std::vector<int> mode_counts(total_tasks, 0);
  for (int t = 0; t < total_tasks; ++t) {
    const ProgenMaxProblem::TaskPrecedence& precedence = problem.precedences(t);
    if (precedence.task_id() != t) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Expected precedence task_id ", t, ", got ", precedence.task_id()));
    }
    if (precedence.num_modes() < 1) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Task ", t, " has invalid num_modes ", precedence.num_modes()));
    }
    if (problem.has_consumer_producer() && precedence.num_modes() != 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Consumer-producer task ", t, " must have 1 mode, got ",
                       precedence.num_modes()));
    }
    mode_counts[t] = precedence.num_modes();
  }
  return mode_counts;
}

absl::Status ConvertTaskSuccessors(
    const ProgenMaxProblem::TaskPrecedence& precedence,
    absl::Span<const int> mode_counts, bool emit_delays, Task& task) {
  const int task_id = precedence.task_id();
  const int num_modes = mode_counts[task_id];
  const int total_tasks = static_cast<int>(mode_counts.size());

  for (const ProgenMaxProblem::Successor& successor : precedence.successors()) {
    const int successor_id = successor.task_id();
    if (successor_id < 0 || successor_id >= total_tasks) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Task ", task_id, " has out-of-range successor ", successor_id,
          " (valid range: 0..", total_tasks - 1, ")"));
    }
    const int num_successor_modes = mode_counts[successor_id];
    const int64_t expected_delays = int64_t{num_modes} * num_successor_modes;
    if (successor.delays_size() != expected_delays) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Task ", task_id, " -> ", successor_id, " has ",
          successor.delays_size(), " delays, expected ", expected_delays));
    }
    task.add_successors(successor_id);
    if (!emit_delays) {
      continue;
    }

    PerSuccessorDelays* const successor_delays = task.add_successor_delays();
    int delay_index = 0;
    for (int r1 = 0; r1 < num_modes; ++r1) {
      PerRecipeDelays* const recipe_delays =
          successor_delays->add_recipe_delays();
      for (int r2 = 0; r2 < num_successor_modes; ++r2) {
        recipe_delays->add_min_delays(successor.delays(delay_index++));
      }
    }
  }
  return absl::OkStatus();
}

absl::Status ConvertTaskRecipes(const ProgenMaxProblem::TaskRequests& requests,
                                int task_id, int expected_modes,
                                int total_resources, bool is_consumer_producer,
                                Task& task) {
  if (requests.task_id() != task_id) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected request task_id ", task_id, ", got ", requests.task_id()));
  }
  if (requests.modes_size() != expected_modes) {
    return absl::InvalidArgumentError(
        absl::StrCat("Task ", task_id, " has ", requests.modes_size(),
                     " modes, expected ", expected_modes));
  }

  for (int m = 0; m < expected_modes; ++m) {
    const ProgenMaxProblem::Mode& mode = requests.modes(m);
    if (mode.mode_id() != m + 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Task ", task_id, " expected mode_id ", m + 1, ", got ",
                       mode.mode_id()));
    }
    if (mode.demands_size() != total_resources) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Task ", task_id, " mode ", mode.mode_id(), " has ",
          mode.demands_size(), " demands, expected ", total_resources));
    }
    Recipe* const recipe = task.add_recipes();
    recipe->set_duration(is_consumer_producer ? 0 : mode.duration());
    for (int r = 0; r < total_resources; ++r) {
      const int demand = mode.demands(r);
      if (demand != 0) {
        recipe->add_demands(demand);
        recipe->add_resources(r);
      }
    }
  }
  return absl::OkStatus();
}

absl::Status ConvertTasks(const ProgenMaxProblem& problem,
                          absl::Span<const int> mode_counts,
                          int total_resources, RcpspProblem& rcpsp) {
  const int total_tasks = static_cast<int>(mode_counts.size());
  for (int t = 0; t < total_tasks; ++t) {
    Task* const task = rcpsp.add_tasks();
    // Only real tasks (1..N) populate successor_delays; sentinels keep empty.
    const bool emit_delays = t >= 1 && t <= problem.num_real_tasks();
    ABSL_RETURN_IF_ERROR(ConvertTaskSuccessors(
        problem.precedences(t), mode_counts, emit_delays, *task));
    ABSL_RETURN_IF_ERROR(ConvertTaskRecipes(
        problem.task_requests(t), t, mode_counts[t], total_resources,
        problem.has_consumer_producer(), *task));
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<RcpspProblem> ProgenMaxToRcpsp(const ProgenMaxProblem& problem) {
  ABSL_RETURN_IF_ERROR(ValidateTaskCounts(problem));

  RcpspProblem rcpsp;
  rcpsp.set_deadline(-1);
  rcpsp.set_horizon(-1);
  rcpsp.set_is_rcpsp_max(true);

  ABSL_ASSIGN_OR_RETURN(const int total_resources,
                        ConvertResources(problem, rcpsp));
  ABSL_ASSIGN_OR_RETURN(const std::vector<int> mode_counts,
                        ExtractModeCounts(problem));
  ABSL_RETURN_IF_ERROR(
      ConvertTasks(problem, mode_counts, total_resources, rcpsp));
  return rcpsp;
}

}  // namespace operations_research::scheduling::rcpsp
