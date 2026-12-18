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

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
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
#include "ortools/scheduling/rcpsp/psplib.pb.h"
#include "ortools/util/line_reader.h"

namespace operations_research::scheduling::rcpsp {

// --- Stage 1: Syntax parsing (text -> PsplibProblem) ---

namespace {

// Returns true for PSPLIB section divider lines ("***..." or "---...").
bool IsDividerLine(absl::string_view trimmed) {
  return trimmed.size() >= 3 &&
         (trimmed.find_first_not_of('*') == absl::string_view::npos ||
          trimmed.find_first_not_of('-') == absl::string_view::npos);
}

// Returns true if `text` is empty or starts with ASCII whitespace.
bool IsAtWordBoundary(absl::string_view text) {
  return text.empty() || absl::ascii_isspace(text.front());
}

// Consumes leading ASCII whitespace and `word` if followed by a word boundary.
bool ConsumeWord(absl::string_view& line, absl::string_view word) {
  absl::string_view rest = absl::StripLeadingAsciiWhitespace(line);
  if (!absl::ConsumePrefix(&rest, word) || !IsAtWordBoundary(rest)) {
    return false;
  }
  line = rest;
  return true;
}

// If `line` starts with `key` followed by optional ASCII whitespace and ':',
// returns the whitespace-trimmed remainder after ':'.
std::optional<absl::string_view> ConsumeKeyColon(absl::string_view line,
                                                 absl::string_view key) {
  if (!absl::ConsumePrefix(&line, key)) {
    return std::nullopt;
  }
  line = absl::StripLeadingAsciiWhitespace(line);
  if (!absl::ConsumePrefix(&line, ":")) {
    return std::nullopt;
  }
  return absl::StripAsciiWhitespace(line);
}

// Parses `text` as a single integer of type `IntType`.
template <typename IntType>
absl::StatusOr<IntType> ParseSingleInt(absl::string_view text) {
  IntType value = 0;
  if (!absl::SimpleAtoi(text, &value)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Cannot parse integer '", text, "'"));
  }
  return value;
}

// Parses all whitespace-separated integers on `line`.
absl::StatusOr<std::vector<int>> ParseIntLine(absl::string_view line) {
  std::vector<int> values;
  for (const absl::string_view token :
       absl::StrSplit(line, absl::ByAsciiWhitespace(), absl::SkipEmpty())) {
    ABSL_ASSIGN_OR_RETURN(const int value, ParseSingleInt<int>(token));
    values.push_back(value);
  }
  return values;
}

// Streams non-empty, non-divider lines with 1-line lookahead. Any returned
// string_view stays valid until the next call on this LineStream or its
// destruction.
class LineStream {
 public:
  explicit LineStream(LineReader reader) : reader_(std::move(reader)) {}
  LineStream(const LineStream&) = delete;
  LineStream& operator=(const LineStream&) = delete;

  // Reads and consumes the next meaningful trimmed line, failing at EOF.
  absl::StatusOr<absl::string_view> NextRequired(absl::string_view section)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> line, Peek());
    if (!line.has_value()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unexpected end of PSPLIB input in ", section));
    }
    buffered_.reset();
    return *line;
  }

  // If the next meaningful trimmed line equals `expected`, consumes it and
  // returns true; otherwise leaves it unread and returns false.
  absl::StatusOr<bool> ConsumeIf(absl::string_view expected) {
    ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> line, Peek());
    if (!line.has_value() || *line != expected) {
      return false;
    }
    buffered_.reset();
    return true;
  }

  // If the next meaningful trimmed line starts with `<key> :`, consumes it and
  // returns the trimmed remainder after ':'; otherwise leaves it unread and
  // returns std::nullopt.
  absl::StatusOr<std::optional<absl::string_view>> TryConsumeKeyColon(
      absl::string_view key) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> line, Peek());
    if (!line.has_value()) {
      return std::nullopt;
    }
    const std::optional<absl::string_view> value = ConsumeKeyColon(*line, key);
    if (!value.has_value()) {
      return std::nullopt;
    }
    buffered_.reset();
    return *value;
  }

  // Returns an error if any meaningful line remains in the stream.
  absl::Status ExpectEof() {
    ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> trailing,
                          Peek());
    if (trailing.has_value()) {
      return absl::InvalidArgumentError(
          absl::StrCat("Unexpected trailing PSPLIB line: ", *trailing));
    }
    return absl::OkStatus();
  }

 private:
  // Returns the next meaningful trimmed line without consuming it, or
  // std::nullopt at EOF, skipping blank and divider lines.
  absl::StatusOr<std::optional<absl::string_view>> Peek() {
    if (!buffered_.has_value()) {
      while (true) {
        ABSL_ASSIGN_OR_RETURN(std::optional<absl::string_view> line,
                              reader_.NextLine());
        if (!line.has_value()) {
          return std::nullopt;
        }
        const absl::string_view trimmed = absl::StripAsciiWhitespace(*line);
        if (!trimmed.empty() && !IsDividerLine(trimmed)) {
          buffered_ = trimmed;
          break;
        }
      }
    }
    return buffered_;
  }

  LineReader reader_;
  // Points into `reader_`'s current line buffer until the next NextLine() call.
  std::optional<absl::string_view> buffered_;
};

// Reads the next required line in `section` and verifies it matches one of
// `allowed` (using the first entry in error messages).
absl::Status ExpectLine(LineStream& stream, absl::string_view section,
                        std::initializer_list<absl::string_view> allowed) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        stream.NextRequired(section));
  if (absl::c_linear_search(allowed, line)) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Expected '", *allowed.begin(), "', got: ", line));
}

// Reads the next required line in `section` and verifies it consists of the
// exact whitespace-separated words in `expected`.
absl::Status ExpectWords(LineStream& stream, absl::string_view section,
                         std::initializer_list<absl::string_view> expected) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        stream.NextRequired(section));
  absl::string_view rest = line;
  if (absl::c_all_of(
          expected,
          [&](absl::string_view word) { return ConsumeWord(rest, word); }) &&
      absl::StripAsciiWhitespace(rest).empty()) {
    return absl::OkStatus();
  }
  return absl::InvalidArgumentError(
      absl::StrCat("Unexpected ", section, " column header: ", line));
}

// Reads the next required line in `section`, matches `<key> :`, and returns the
// trimmed remainder after ':'.
absl::StatusOr<absl::string_view> ExpectKeyColon(
    LineStream& stream ABSL_ATTRIBUTE_LIFETIME_BOUND, absl::string_view section,
    absl::string_view key) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        stream.NextRequired(section));
  const std::optional<absl::string_view> value = ConsumeKeyColon(line, key);
  if (!value.has_value()) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected '", key, " : ...', got: ", line));
  }
  return *value;
}

// Reads a required line composed of `expected_size` whitespace-separated ints.
absl::StatusOr<std::vector<int>> ReadIntLineOfSize(LineStream& stream,
                                                   size_t expected_size,
                                                   absl::string_view section) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                        stream.NextRequired(section));
  ABSL_ASSIGN_OR_RETURN(std::vector<int> values, ParseIntLine(line));
  if (values.size() != expected_size) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected ", expected_size, " integers in ", section,
                     ", got ", values.size(), ": ", line));
  }
  return values;
}

// Optional ProGen generator header (omitted in MMLIB files):
//   file with basedata            : <token>
//   initial value random generator: <int64>
absl::Status ParseGeneratorHeader(LineStream& stream, PsplibProblem& problem) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> basedata,
                        stream.TryConsumeKeyColon("file with basedata"));
  if (!basedata.has_value()) {
    return absl::OkStatus();
  }
  if (basedata->empty() || absl::c_any_of(*basedata, absl::ascii_isspace)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected single basedata token, got: '", *basedata, "'"));
  }
  problem.mutable_generator_header()->set_basedata(*basedata);

  ABSL_ASSIGN_OR_RETURN(const absl::string_view seed_value,
                        ExpectKeyColon(stream, "generator header",
                                       "initial value random generator"));
  ABSL_ASSIGN_OR_RETURN(const int64_t seed,
                        ParseSingleInt<int64_t>(seed_value));
  problem.mutable_generator_header()->set_seed(seed);
  return absl::OkStatus();
}

struct HeaderInfo {
  int num_jobs = 0;          // Total jobs including source (1) and sink (N).
  int num_renewable = 0;     // R
  int num_nonrenewable = 0;  // NR

  int total_resources() const { return num_renewable + num_nonrenewable; }
};

// Matches "jobs (incl. supersource/sink ): <value>" (allowing multiple spaces
// after "jobs" as in MMLIB files and optional whitespace before ')').
std::optional<absl::string_view> ConsumeJobsHeader(absl::string_view line) {
  if (!ConsumeWord(line, "jobs") || !ConsumeWord(line, "(incl.")) {
    return std::nullopt;
  }
  line = absl::StripLeadingAsciiWhitespace(line);
  if (!absl::ConsumePrefix(&line, "supersource/sink")) {
    return std::nullopt;
  }
  return ConsumeKeyColon(absl::StripLeadingAsciiWhitespace(line), ")");
}

// If the next line matches `<key> : <int>`, consumes it and returns the int;
// returns std::nullopt at EOF or if the next line does not start with
// `<key> :`.
absl::StatusOr<std::optional<int>> TryParseOptionalIntKey(
    LineStream& stream, absl::string_view key) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<absl::string_view> value,
                        stream.TryConsumeKeyColon(key));
  if (!value.has_value()) {
    return std::nullopt;
  }
  return ParseSingleInt<int>(*value);
}

// Parses "- <kind> : <non-negative int> <unit_suffix>".
absl::StatusOr<int> ParseResourceCountLine(LineStream& stream,
                                           absl::string_view key,
                                           absl::string_view unit_suffix) {
  ABSL_ASSIGN_OR_RETURN(const absl::string_view value,
                        ExpectKeyColon(stream, "RESOURCES", key));
  const std::vector<absl::string_view> tokens =
      absl::StrSplit(value, absl::ByAsciiWhitespace(), absl::SkipEmpty());
  if (tokens.size() != 2 || tokens[1] != unit_suffix) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected '<count> ", unit_suffix, "' for '", key, "', got: ", value));
  }
  ABSL_ASSIGN_OR_RETURN(const int count, ParseSingleInt<int>(tokens[0]));
  if (count < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Negative resource count for '", key, "': ", count));
  }
  return count;
}

// Project header grammar:
//   [ projects                      : <int> ]
//     jobs (incl. supersource/sink ): <N>
//   [ horizon                       : <int> ]
//     RESOURCES
//       - renewable                 : <R> R
//       - nonrenewable              : <NR> N
//       - doubly constrained        : <D> D
absl::StatusOr<HeaderInfo> ParseProjectHeader(LineStream& stream,
                                              PsplibProblem& problem) {
  ABSL_ASSIGN_OR_RETURN(const std::optional<int> num_projects,
                        TryParseOptionalIntKey(stream, "projects"));
  if (num_projects.has_value()) {
    problem.set_num_projects(*num_projects);
  }

  ABSL_ASSIGN_OR_RETURN(const absl::string_view jobs_line,
                        stream.NextRequired("project header"));
  const std::optional<absl::string_view> jobs_value =
      ConsumeJobsHeader(jobs_line);
  if (!jobs_value.has_value()) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected 'jobs (incl. supersource/sink ): <N>', got: ", jobs_line));
  }
  ABSL_ASSIGN_OR_RETURN(const int num_jobs, ParseSingleInt<int>(*jobs_value));
  if (num_jobs < 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Negative job count in: ", jobs_line));
  }
  problem.set_num_jobs_with_sentinels(num_jobs);

  ABSL_ASSIGN_OR_RETURN(const std::optional<int> horizon,
                        TryParseOptionalIntKey(stream, "horizon"));
  if (horizon.has_value()) {
    problem.set_horizon(*horizon);
  }

  ABSL_RETURN_IF_ERROR(ExpectLine(stream, "RESOURCES", {"RESOURCES"}));

  ABSL_ASSIGN_OR_RETURN(const int num_renewable,
                        ParseResourceCountLine(stream, "- renewable", "R"));
  ABSL_ASSIGN_OR_RETURN(const int num_nonrenewable,
                        ParseResourceCountLine(stream, "- nonrenewable", "N"));
  ABSL_ASSIGN_OR_RETURN(
      const int num_doubly_constrained,
      ParseResourceCountLine(stream, "- doubly constrained", "D"));
  if (num_renewable > std::numeric_limits<int>::max() - num_nonrenewable) {
    return absl::InvalidArgumentError("Total resource count overflow");
  }

  PsplibProblem::ResourceCounts* const counts =
      problem.mutable_resource_counts();
  counts->set_renewable(num_renewable);
  counts->set_nonrenewable(num_nonrenewable);
  counts->set_doubly_constrained(num_doubly_constrained);

  return HeaderInfo{
      .num_jobs = num_jobs,
      .num_renewable = num_renewable,
      .num_nonrenewable = num_nonrenewable,
  };
}

// Optional PROJECT INFORMATION section (omitted in MMLIB files):
//   PROJECT INFORMATION:
//   pronr. #jobs rel.date duedate tardcost MPM-Time
//   <6 ints>
absl::Status ParseProjectInfo(LineStream& stream, PsplibProblem& problem) {
  static constexpr absl::string_view kSection = "PROJECT INFORMATION";
  ABSL_ASSIGN_OR_RETURN(const bool has_info,
                        stream.ConsumeIf("PROJECT INFORMATION:"));
  if (!has_info) {
    return absl::OkStatus();
  }

  ABSL_RETURN_IF_ERROR(ExpectWords(
      stream, kSection,
      {"pronr.", "#jobs", "rel.date", "duedate", "tardcost", "MPM-Time"}));

  ABSL_ASSIGN_OR_RETURN(const std::vector<int> values,
                        ReadIntLineOfSize(stream, 6, kSection));
  PsplibProblem::ProjectInfo* const info = problem.mutable_project_info();
  info->set_project_number(values[0]);
  info->set_num_jobs(values[1]);
  info->set_release_date(values[2]);
  info->set_due_date(values[3]);
  info->set_tardiness_cost(values[4]);
  info->set_mpm_time(values[5]);
  return absl::OkStatus();
}

// PRECEDENCE RELATIONS section:
//   PRECEDENCE RELATIONS:
//   jobnr. #modes #successors successors
//   N * ( <job_id> <num_modes> <S> <succ_0> ... <succ_{S-1}> )
absl::Status ParsePrecedences(LineStream& stream, int num_jobs,
                              PsplibProblem& problem) {
  static constexpr absl::string_view kSection = "PRECEDENCE RELATIONS";
  ABSL_RETURN_IF_ERROR(ExpectLine(stream, kSection, {"PRECEDENCE RELATIONS:"}));
  ABSL_RETURN_IF_ERROR(ExpectWords(
      stream, kSection, {"jobnr.", "#modes", "#successors", "successors"}));

  for (int j = 0; j < num_jobs; ++j) {
    ABSL_ASSIGN_OR_RETURN(const absl::string_view line,
                          stream.NextRequired(kSection));
    ABSL_ASSIGN_OR_RETURN(const std::vector<int> values, ParseIntLine(line));
    if (values.size() < 3) {
      return absl::InvalidArgumentError(
          absl::StrCat("Too few tokens in precedence row: ", line));
    }
    const int job_id = values[0];
    const int num_modes = values[1];
    const int num_successors = values[2];
    if (num_modes < 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Invalid number of modes ", num_modes, " in: ", line));
    }
    if (num_successors < 0 ||
        static_cast<size_t>(num_successors) != values.size() - 3) {
      return absl::InvalidArgumentError(
          absl::StrCat("Mismatched successor count in: ", line));
    }
    PsplibProblem::Precedence* const precedence = problem.add_precedences();
    precedence->set_job_id(job_id);
    precedence->set_num_modes(num_modes);
    precedence->mutable_successors()->Add(values.begin() + 3, values.end());
  }
  return absl::OkStatus();
}

// Validates that `text` consists exclusively of `R 1 .. R <R>` (or `R1 ..
// R<R>`) followed by `N 1 .. N <NR>` (or `N1 .. N<NR>`), separated by
// whitespace.
bool ValidateResourceColumns(absl::string_view text, const HeaderInfo& header) {
  auto consume_series = [&text](absl::string_view prefix, int count) {
    for (int i = 1; i <= count; ++i) {
      text = absl::StripLeadingAsciiWhitespace(text);
      if (!absl::ConsumePrefix(&text, prefix) ||
          !ConsumeWord(text, absl::StrCat(i))) {
        return false;
      }
    }
    return true;
  };
  return consume_series("R", header.num_renewable) &&
         consume_series("N", header.num_nonrenewable) &&
         absl::StripAsciiWhitespace(text).empty();
}

// Populates `mode` from a `[mode_id, duration, demands...]` slice (size >= 2).
void PopulateMode(absl::Span<const int> values, PsplibProblem::Mode& mode) {
  mode.set_mode_id(values[0]);
  mode.set_duration(values[1]);
  mode.mutable_demands()->Add(values.begin() + 2, values.end());
}

// REQUESTS/DURATIONS section:
//   REQUESTS/DURATIONS[:]
//   jobnr. mode (duration|dur) R 1 ... N <NR>   (or R1 ... N<NR>)
//   N * ( <job_id> <mode_id> <dur> <demands...>
//         (num_modes - 1) * ( <mode_id> <dur> <demands...> ) )
absl::Status ParseRequests(LineStream& stream, const HeaderInfo& header,
                           PsplibProblem& problem) {
  static constexpr absl::string_view kSection = "REQUESTS/DURATIONS";
  ABSL_RETURN_IF_ERROR(
      ExpectLine(stream, kSection, {"REQUESTS/DURATIONS:", kSection}));
  ABSL_ASSIGN_OR_RETURN(const absl::string_view col_header,
                        stream.NextRequired(kSection));
  absl::string_view rest = col_header;
  if (!ConsumeWord(rest, "jobnr.") || !ConsumeWord(rest, "mode") ||
      !(ConsumeWord(rest, "duration") || ConsumeWord(rest, "dur")) ||
      !ValidateResourceColumns(rest, header)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unexpected ", kSection, " column header: ", col_header));
  }

  const size_t num_resources = static_cast<size_t>(header.total_resources());
  for (int j = 0; j < header.num_jobs; ++j) {
    const int num_modes = problem.precedences(j).num_modes();
    ABSL_ASSIGN_OR_RETURN(
        const std::vector<int> first_values,
        ReadIntLineOfSize(stream, num_resources + 3, kSection));
    PsplibProblem::JobRequests* const requests = problem.add_job_requests();
    requests->set_job_id(first_values[0]);
    PopulateMode(absl::MakeConstSpan(first_values).subspan(1),
                 *requests->add_modes());

    for (int m = 1; m < num_modes; ++m) {
      ABSL_ASSIGN_OR_RETURN(
          const std::vector<int> values,
          ReadIntLineOfSize(stream, num_resources + 2, kSection));
      PopulateMode(values, *requests->add_modes());
    }
  }
  return absl::OkStatus();
}

// RESOURCEAVAILABILITIES section (column header and capacities omitted when
// R + NR == 0):
//   RESOURCEAVAILABILITIES[:] | RESOURCE AVAILABILITIES[:]
//   R 1 ... N <NR>   (or R1 ... N<NR>)
//   <cap_0> ... <cap_{R+NR-1}>
absl::Status ParseResourceAvailabilities(LineStream& stream,
                                         const HeaderInfo& header,
                                         PsplibProblem& problem) {
  static constexpr absl::string_view kSection = "RESOURCEAVAILABILITIES";
  ABSL_RETURN_IF_ERROR(
      ExpectLine(stream, kSection,
                 {"RESOURCEAVAILABILITIES:", kSection,
                  "RESOURCE AVAILABILITIES", "RESOURCE AVAILABILITIES:"}));
  if (header.total_resources() == 0) {
    return absl::OkStatus();
  }

  ABSL_ASSIGN_OR_RETURN(const absl::string_view col_header,
                        stream.NextRequired(kSection));
  if (!ValidateResourceColumns(col_header, header)) {
    return absl::InvalidArgumentError(
        absl::StrCat("Unexpected ", kSection, " column header: ", col_header));
  }

  ABSL_ASSIGN_OR_RETURN(
      const std::vector<int> capacities,
      ReadIntLineOfSize(stream, static_cast<size_t>(header.total_resources()),
                        kSection));
  problem.mutable_resource_availabilities()->Add(capacities.begin(),
                                                 capacities.end());
  return absl::OkStatus();
}

absl::StatusOr<PsplibProblem> ParsePsplib(LineReader reader) {
  LineStream stream(std::move(reader));
  PsplibProblem problem;
  ABSL_RETURN_IF_ERROR(ParseGeneratorHeader(stream, problem));
  ABSL_ASSIGN_OR_RETURN(const HeaderInfo header,
                        ParseProjectHeader(stream, problem));
  ABSL_RETURN_IF_ERROR(ParseProjectInfo(stream, problem));
  ABSL_RETURN_IF_ERROR(ParsePrecedences(stream, header.num_jobs, problem));
  ABSL_RETURN_IF_ERROR(ParseRequests(stream, header, problem));
  ABSL_RETURN_IF_ERROR(ParseResourceAvailabilities(stream, header, problem));
  ABSL_RETURN_IF_ERROR(stream.ExpectEof());
  return problem;
}

}  // namespace

absl::StatusOr<PsplibProblem> ParsePsplibFromString(absl::string_view content) {
  return ParsePsplib(LineReader::FromString(content, LineReader::Defaults()));
}

absl::StatusOr<PsplibProblem> ParsePsplibFromFile(absl::string_view filename) {
  ABSL_ASSIGN_OR_RETURN(LineReader reader,
                        LineReader::Open(filename, LineReader::Defaults()));
  return ParsePsplib(std::move(reader));
}

// --- Stage 2: Semantic validation & conversion (Psplib -> RcpspProblem) ---

namespace {

// Checks that the sentinel count, optional PROJECT INFORMATION #jobs,
// precedence rows, and job request blocks all agree.
absl::Status ValidateJobCounts(const PsplibProblem& problem) {
  const int num_jobs = problem.num_jobs_with_sentinels();
  if (num_jobs < 2) {
    return absl::InvalidArgumentError(absl::StrCat(
        "PSPLIB problem must have at least 2 sentinel jobs, got ", num_jobs));
  }
  if (problem.has_project_info() &&
      int64_t{problem.project_info().num_jobs()} + 2 != num_jobs) {
    return absl::InvalidArgumentError(absl::StrCat(
        "PROJECT INFORMATION #jobs (", problem.project_info().num_jobs(),
        ") + 2 does not match declared total jobs (", num_jobs, ")"));
  }
  if (problem.precedences_size() != num_jobs) {
    return absl::InvalidArgumentError(absl::StrCat("Expected ", num_jobs,
                                                   " precedence rows, got ",
                                                   problem.precedences_size()));
  }
  if (problem.job_requests_size() != num_jobs) {
    return absl::InvalidArgumentError(
        absl::StrCat("Expected ", num_jobs, " job request blocks, got ",
                     problem.job_requests_size()));
  }
  return absl::OkStatus();
}

// Copies generator and project metadata to `rcpsp`, defaulting unset deadline
// and horizon to -1.
void CopyMetadata(const PsplibProblem& problem, RcpspProblem& rcpsp) {
  rcpsp.set_deadline(-1);
  rcpsp.set_horizon(problem.has_horizon() ? problem.horizon() : -1);
  rcpsp.set_basedata(problem.generator_header().basedata());
  rcpsp.set_seed(problem.generator_header().seed());
  const PsplibProblem::ProjectInfo& info = problem.project_info();
  rcpsp.set_release_date(info.release_date());
  rcpsp.set_due_date(info.due_date());
  rcpsp.set_tardiness_cost(info.tardiness_cost());
  rcpsp.set_mpm_time(info.mpm_time());
}

// Validates resource counts and availabilities, populates `rcpsp` resources
// (renewable first, then nonrenewable with `min_capacity = -1`), and returns
// the total number of resources.
absl::StatusOr<int> ConvertResources(const PsplibProblem& problem,
                                     RcpspProblem& rcpsp) {
  const PsplibProblem::ResourceCounts& counts = problem.resource_counts();
  if (counts.renewable() < 0 || counts.nonrenewable() < 0) {
    return absl::InvalidArgumentError("Negative resource count");
  }
  if (counts.doubly_constrained() != 0) {
    return absl::InvalidArgumentError(
        absl::StrCat("Doubly constrained resources are not supported, got ",
                     counts.doubly_constrained()));
  }
  const int64_t expected_resources =
      int64_t{counts.renewable()} + counts.nonrenewable();
  if (problem.resource_availabilities_size() != expected_resources) {
    return absl::InvalidArgumentError(absl::StrCat(
        "Expected ", expected_resources, " resource availabilities, got ",
        problem.resource_availabilities_size()));
  }

  for (int i = 0; i < counts.renewable(); ++i) {
    Resource* const resource = rcpsp.add_resources();
    resource->set_max_capacity(problem.resource_availabilities(i));
    resource->set_renewable(true);
    resource->set_unit_cost(0);
  }
  for (int i = 0; i < counts.nonrenewable(); ++i) {
    Resource* const resource = rcpsp.add_resources();
    resource->set_max_capacity(
        problem.resource_availabilities(counts.renewable() + i));
    resource->set_min_capacity(-1);
    resource->set_renewable(false);
    resource->set_unit_cost(0);
  }
  return problem.resource_availabilities_size();
}

// Validates 1-based successor IDs against `1..num_jobs` and appends 0-based
// indices to `task`.
absl::Status ConvertJobSuccessors(const PsplibProblem::Precedence& precedence,
                                  int num_jobs, Task& task) {
  for (const int successor : precedence.successors()) {
    if (successor < 1 || successor > num_jobs) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Job ", precedence.job_id(), " has out-of-range successor ",
          successor, " (valid range: 1..", num_jobs, ")"));
    }
    task.add_successors(successor - 1);
  }
  return absl::OkStatus();
}

// Validates sequential 1-based mode IDs and demand widths, converting each mode
// into a sparse `Recipe` (omitting zero demands).
absl::Status ConvertJobRecipes(const PsplibProblem::JobRequests& requests,
                               int expected_modes, int total_resources,
                               Task& task) {
  if (requests.modes_size() != expected_modes) {
    return absl::InvalidArgumentError(
        absl::StrCat("Job ", requests.job_id(), " has ", requests.modes_size(),
                     " modes, expected ", expected_modes));
  }
  for (int m = 0; m < expected_modes; ++m) {
    const PsplibProblem::Mode& mode = requests.modes(m);
    if (mode.mode_id() != m + 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Job ", requests.job_id(), " expected mode_id ", m + 1,
                       ", got ", mode.mode_id()));
    }
    if (mode.demands_size() != total_resources) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Job ", requests.job_id(), " mode ", mode.mode_id(), " has ",
          mode.demands_size(), " demands, expected ", total_resources));
    }
    Recipe* const recipe = task.add_recipes();
    recipe->set_duration(mode.duration());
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

// Validates sequential 1-based job IDs and converts all jobs into `rcpsp`.
absl::Status ConvertJobs(const PsplibProblem& problem, int total_resources,
                         RcpspProblem& rcpsp) {
  const int num_jobs = problem.num_jobs_with_sentinels();
  for (int i = 0; i < num_jobs; ++i) {
    const PsplibProblem::Precedence& precedence = problem.precedences(i);
    const PsplibProblem::JobRequests& requests = problem.job_requests(i);
    if (precedence.job_id() != i + 1) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Expected precedence job_id ", i + 1, ", got ", precedence.job_id()));
    }
    if (precedence.num_modes() < 1) {
      return absl::InvalidArgumentError(
          absl::StrCat("Job ", precedence.job_id(), " has invalid num_modes ",
                       precedence.num_modes()));
    }
    if (requests.job_id() != i + 1) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Expected request job_id ", i + 1, ", got ", requests.job_id()));
    }

    Task* const task = rcpsp.add_tasks();
    ABSL_RETURN_IF_ERROR(ConvertJobSuccessors(precedence, num_jobs, *task));
    ABSL_RETURN_IF_ERROR(ConvertJobRecipes(requests, precedence.num_modes(),
                                           total_resources, *task));
  }
  return absl::OkStatus();
}

}  // namespace

absl::StatusOr<RcpspProblem> PsplibToRcpsp(const PsplibProblem& problem) {
  ABSL_RETURN_IF_ERROR(ValidateJobCounts(problem));

  RcpspProblem rcpsp;
  CopyMetadata(problem, rcpsp);
  ABSL_ASSIGN_OR_RETURN(const int total_resources,
                        ConvertResources(problem, rcpsp));
  ABSL_RETURN_IF_ERROR(ConvertJobs(problem, total_resources, rcpsp));
  return rcpsp;
}

}  // namespace operations_research::scheduling::rcpsp
