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

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/base/path.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/patterson.pb.h"
#include "ortools/scheduling/rcpsp/patterson_parser.h"
#include "ortools/scheduling/rcpsp/progen_max.pb.h"
#include "ortools/scheduling/rcpsp/progen_max_parser.h"
#include "ortools/scheduling/rcpsp/psplib.pb.h"
#include "ortools/scheduling/rcpsp/psplib_parser.h"

namespace operations_research::scheduling::rcpsp {
namespace {

enum class Format {
  kPsplib,
  kPatterson,
  kProgenMax,
};

Format DetectFormat(absl::string_view file_name) {
  const absl::string_view extension = file::Extension(file_name);
  if (extension == "sch" || extension == "SCH") {
    return Format::kProgenMax;
  }
  if (extension == "rcp") {
    return Format::kPatterson;
  }
  return Format::kPsplib;
}

absl::StatusOr<RcpspProblem> ParseByFormat(Format format,
                                           absl::string_view file_name) {
  switch (format) {
    case Format::kProgenMax: {
      ABSL_ASSIGN_OR_RETURN(const ProgenMaxProblem raw,
                            ParseProgenMaxFromFile(file_name));
      return ProgenMaxToRcpsp(raw);
    }
    case Format::kPatterson: {
      ABSL_ASSIGN_OR_RETURN(const PattersonProblem raw,
                            ParsePattersonFromFile(file_name));
      return PattersonToRcpsp(raw);
    }
    case Format::kPsplib: {
      ABSL_ASSIGN_OR_RETURN(const PsplibProblem raw,
                            ParsePsplibFromFile(file_name));
      return PsplibToRcpsp(raw);
    }
  }
  return absl::InternalError("Unhandled RCPSP format");
}

}  // namespace

absl::StatusOr<RcpspProblem> RcpspParser::ParseFile(
    absl::string_view file_name) {
  const Format format = DetectFormat(file_name);
  ABSL_ASSIGN_OR_RETURN(RcpspProblem problem, ParseByFormat(format, file_name));
  problem.set_name(file::Stem(file_name));
  LOG(INFO) << "Read file: " << file_name
            << ", max = " << (format == Format::kProgenMax)
            << ", patterson = " << (format == Format::kPatterson) << ", with "
            << problem.tasks_size() << " tasks, and "
            << problem.resources_size() << " resources.";
  return problem;
}

}  // namespace operations_research::scheduling::rcpsp
