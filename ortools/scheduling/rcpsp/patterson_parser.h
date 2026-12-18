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

// Parser and converter for Patterson (.rcp) RCPSP benchmark files
// (Patterson, 1984; RanGen / RG30 / RG300).
//
// File grammar (whitespace-delimited integer stream; arbitrary line wrapping
// and blank lines are allowed):
//
//   patterson_file = num_tasks, num_resources,
//                    num_resources * max_capacity,
//                    num_tasks * task_record ;
//   task_record    = duration, num_resources * demand,
//                    num_successors, num_successors * successor_id ;
//
// Task and successor IDs are 1-based (1 = source, num_tasks = sink).

#ifndef ORTOOLS_SCHEDULING_RCPSP_PATTERSON_PARSER_H_
#define ORTOOLS_SCHEDULING_RCPSP_PATTERSON_PARSER_H_

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/patterson.pb.h"

namespace operations_research::scheduling::rcpsp {

// Parses a Patterson (.rcp) formatted problem from an in-memory string.
absl::StatusOr<PattersonProblem> ParsePattersonFromString(
    absl::string_view content);

// Parses a Patterson (.rcp) formatted problem from `filename`.
absl::StatusOr<PattersonProblem> ParsePattersonFromFile(
    absl::string_view filename);

// Validates and converts a raw PattersonProblem into a canonical RcpspProblem.
absl::StatusOr<RcpspProblem> PattersonToRcpsp(const PattersonProblem& problem);

}  // namespace operations_research::scheduling::rcpsp

#endif  // ORTOOLS_SCHEDULING_RCPSP_PATTERSON_PARSER_H_
