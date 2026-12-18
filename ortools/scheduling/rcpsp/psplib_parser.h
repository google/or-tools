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

// Parser and converter for PSPLIB (.sm / .mm; Kolisch & Sprecher, 1996) and
// MMLIB (.mm; Van Peteghem & Vanhoucke, 2014) benchmark files.
//
// File grammar (blank lines and "***..." / "---..." divider lines are ignored;
// 1-based job IDs 1..N with 1 = source and N = sink; 1-based mode IDs;
// MMLIB omits gen_header, projects, horizon, and info_section):
//
//   psplib_file   = [ gen_header ], project_hdr, [ info_section ],
//                   prec_section, req_section, avail_section ;
//   gen_header    = "file with basedata :", token, NL,
//                   "initial value random generator:", int64, NL ;
//   project_hdr   = [ "projects :", int, NL ],
//                   "jobs (incl. supersource/sink ):", N, NL,
//                   [ "horizon :", int, NL ],
//                   "RESOURCES", NL,
//                   "- renewable :", R, "R", NL,
//                   "- nonrenewable :", NR, "N", NL,
//                   "- doubly constrained :", D, "D", NL ;
//   info_section  = "PROJECT INFORMATION:", NL,
//                   "pronr. #jobs rel.date duedate tardcost MPM-Time", NL,
//                   6 * int, NL ;
//   prec_section  = "PRECEDENCE RELATIONS:", NL,
//                   "jobnr. #modes #successors successors", NL,
//                   N * ( job_id, num_modes, S, S * succ_id, NL ) ;
//   req_section   = ( "REQUESTS/DURATIONS:" | "REQUESTS/DURATIONS" ), NL,
//                   "jobnr. mode", ( "duration" | "dur" ),
//                   (R + NR) * ( ("R"|"N"), int ), NL,
//                   N * ( job_id, 1, dur, (R + NR) * demand, NL,
//                         (num_modes - 1) * ( mode_id, dur,
//                                             (R + NR) * demand, NL ) ) ;
//   avail_section = ( "RESOURCEAVAILABILITIES:" | "RESOURCE AVAILABILITIES" ),
//                   NL, [ (R + NR) * ( ("R"|"N"), int ), NL,
//                         (R + NR) * capacity, NL ] ;  // omitted when R+NR ==
//                         0

#ifndef ORTOOLS_SCHEDULING_RCPSP_PSPLIB_PARSER_H_
#define ORTOOLS_SCHEDULING_RCPSP_PSPLIB_PARSER_H_

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/psplib.pb.h"

namespace operations_research::scheduling::rcpsp {

// Parses a PSPLIB/MMLIB (.sm / .mm) problem from an in-memory string.
absl::StatusOr<PsplibProblem> ParsePsplibFromString(absl::string_view content);

// Parses a PSPLIB/MMLIB (.sm / .mm) problem from `filename`.
absl::StatusOr<PsplibProblem> ParsePsplibFromFile(absl::string_view filename);

// Validates and converts a raw PsplibProblem into a canonical RcpspProblem.
absl::StatusOr<RcpspProblem> PsplibToRcpsp(const PsplibProblem& problem);

}  // namespace operations_research::scheduling::rcpsp

#endif  // ORTOOLS_SCHEDULING_RCPSP_PSPLIB_PARSER_H_
