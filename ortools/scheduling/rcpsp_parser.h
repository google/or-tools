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

// A Resource-Constrained Project Scheduling Problem (RCPSP) file parser.
// Supports PSPLIB/MMLIB (.sm/.mm), ProGen/max (.sch), and Patterson (.rcp)
// formats (see rcpsp/psplib_parser.h, rcpsp/progen_max_parser.h, and
// rcpsp/patterson_parser.h).

#ifndef ORTOOLS_SCHEDULING_RCPSP_PARSER_H_
#define ORTOOLS_SCHEDULING_RCPSP_PARSER_H_

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/scheduling/rcpsp.pb.h"

namespace operations_research::scheduling::rcpsp {

// RCPSP parser.
// Parses an RCPSP problem and loads it into an RcpspProblem proto.
// See description of the problem in ./rcpsp.proto.
class RcpspParser {
 public:
  RcpspParser() = delete;

  // Parses an RCPSP problem from `file_name`.
  static absl::StatusOr<RcpspProblem> ParseFile(absl::string_view file_name);
};

}  // namespace operations_research::scheduling::rcpsp

#endif  // ORTOOLS_SCHEDULING_RCPSP_PARSER_H_
