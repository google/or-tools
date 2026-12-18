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

// Parser and converter for ProGen/max (.sch / .SCH) benchmark files
// (Schwindt, 1998; Neumann & Schwindt, 2002).
// Covers RCPSP/max, MRCPSP/max, RIP/max, and RCPSP/max-CR (consumer-producer).
//
// File grammar (blank lines ignored; 0-based task IDs 0..N+1 with 0 = source
// and N+1 = sink; 1-based mode IDs):
//
//   sch_file = header, (N + 2) * prec_row, req_rows, footer ;
//   header   = N, R, NR, D, NL                    (* standard; K = R + NR *)
//            | N, R, NR, D, deadline, NL          (* RIP/max;  K = R + NR *)
//            | N, K, NL ;                         (* consumer-producer *)
//   prec_row = task_id, M_i, S, S * succ_id,
//              S * ( "[", (M_i * M_succ) * int, "]" ), NL ;
//   req_rows = (N + 2) * ( task_id, 1, [dur], K * demand, NL,
//                          (M_i - 1) * ( mode_id, dur, K * demand, NL ) ) ;
//              (* duration omitted and M_i = 1 for consumer-producer *)
//   footer   = K * max_cap, NL                    (* standard *)
//            | K * unit_cost, NL                  (* RIP/max *)
//            | K * min_cap, NL, K * max_cap, NL ; (* consumer-producer *)

#ifndef ORTOOLS_SCHEDULING_RCPSP_PROGEN_MAX_PARSER_H_
#define ORTOOLS_SCHEDULING_RCPSP_PROGEN_MAX_PARSER_H_

#include "absl/status/statusor.h"
#include "absl/strings/string_view.h"
#include "ortools/scheduling/rcpsp.pb.h"
#include "ortools/scheduling/rcpsp/progen_max.pb.h"

namespace operations_research::scheduling::rcpsp {

// Parses a ProGen/max (.sch / .SCH) formatted problem from an in-memory string.
absl::StatusOr<ProgenMaxProblem> ParseProgenMaxFromString(
    absl::string_view content);

// Parses a ProGen/max (.sch / .SCH) formatted problem from `filename`.
absl::StatusOr<ProgenMaxProblem> ParseProgenMaxFromFile(
    absl::string_view filename);

// Validates and converts a raw ProgenMaxProblem into a canonical RcpspProblem.
absl::StatusOr<RcpspProblem> ProgenMaxToRcpsp(const ProgenMaxProblem& problem);

}  // namespace operations_research::scheduling::rcpsp

#endif  // ORTOOLS_SCHEDULING_RCPSP_PROGEN_MAX_PARSER_H_
