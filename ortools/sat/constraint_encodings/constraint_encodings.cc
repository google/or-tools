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

#include "ortools/sat/constraint_encodings/constraint_encodings.h"

#include <array>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "ortools/sat/constraint_encodings/detect_cumulative.h"
#include "ortools/sat/constraint_encodings/detect_linear_ordering.h"
#include "ortools/sat/constraint_encodings/detect_no_overlap.h"
#include "ortools/sat/constraint_encodings/detect_no_overlap_2d.h"
#include "ortools/sat/constraint_encodings/detect_routes.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

struct EncodingStatSpec {
  absl::string_view rule_name;
  absl::string_view display_label;
};

constexpr std::array<EncodingStatSpec, 11> kConvertedStatSpecs = {{
    {"routes: detected from linear and mtz", "kRoutes (MTZ)"},
    {"circuit: detected from positional matrix", "kCircuit (positional)"},
    {"no_overlap: detected from linear constraints", "kNoOverlap (linear)"},
    {"no_overlap: detected optional from linear constraints",
     "kNoOverlap (optional linear)"},
    {"no_overlap: detected from linear ordering",
     "kNoOverlap (linear ordering)"},
    {"no_overlap: detected from positional encoding",
     "kNoOverlap (positional)"},
    {"no_overlap: detected from time-indexed encoding",
     "kNoOverlap (time-indexed)"},
    {"all_diff: detected from linear constraints", "kAllDiff (linear)"},
    {"all_diff: detected from assignment matrix",
     "kAllDiff (assignment matrix)"},
    {"no_overlap_2d: detected from linear constraints",
     "kNoOverlap2D (linear)"},
    {"cumulative: detected from time-indexed encoding",
     "kCumulative (time-indexed)"},
}};

constexpr std::array<EncodingStatSpec, 14> kCleanupStatSpecs = {{
    {"routes: added enforced linear from mtz", "enforced MTZ linear added"},
    {"routes: promoted at_most_one by counting",
     "at_most_one promoted by counting"},
    {"routes: removed redundant big-M mtz linear", "big-M MTZ linear removed"},
    {"routes: removed redundant lifted mtz linear",
     "lifted MTZ linear removed"},
    {"circuit: removed redundant positional permutation matrix",
     "positional permutation matrices removed"},
    {"no_overlap: replaced big-M with outer bound",
     "big-M rows replaced by outer bound"},
    {"no_overlap: removed redundant big-M constraints",
     "big-M disjunctive rows removed"},
    {"no_overlap: replaced 2-bool big-M with outer bound",
     "2-bool big-M rows replaced by outer bound"},
    {"no_overlap: removed redundant 2-bool clause disjunction",
     "2-bool clause disjunctions removed"},
    {"no_overlap: removed redundant positional encoding",
     "positional encodings removed"},
    {"no_overlap: removed redundant linear ordering transitivity",
     "linear-ordering transitivity clauses removed"},
    {"no_overlap_2d: removed redundant 4-bool clause disjunction",
     "4-bool 2D disjunctions removed"},
    {"no_overlap_2d: removed redundant quadrant disjunction",
     "2-bool quadrant 2D disjunctions removed"},
    {"cumulative: removed redundant time-indexed encoding",
     "time-indexed encodings removed"},
}};

template <size_t N>
std::vector<std::string> FormatMatchingStats(
    const absl::flat_hash_map<std::string, int>& stats_by_rule_name,
    const std::array<EncodingStatSpec, N>& specs) {
  std::vector<std::string> parts;
  for (const EncodingStatSpec& spec : specs) {
    const auto it = stats_by_rule_name.find(spec.rule_name);
    if (it == stats_by_rule_name.end() || it->second <= 0) continue;
    parts.push_back(absl::StrCat(it->second, " ", spec.display_label));
  }
  return parts;
}

}  // namespace

FeasibilityStatus ConvertEncodedConstraints(PresolveContext* context,
                                            SolverLogger* logger,
                                            TimeLimit* time_limit) {
  if (!context->params().convert_encoded_constraints() ||
      time_limit->LimitReached()) {
    return kOk;
  }
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  if (DetectRoutesConstraints(context, logger, time_limit).unsat()) {
    return kUnsat;
  }
  if (DetectLinearOrderingNoOverlapConstraints(context, logger, time_limit)
          .unsat()) {
    return kUnsat;
  }
  if (DetectNoOverlapConstraints(context, logger, time_limit).unsat()) {
    return kUnsat;
  }
  if (DetectNoOverlap2DConstraints(context, logger, time_limit).unsat()) {
    return kUnsat;
  }
  if (DetectCumulativeConstraints(context, logger, time_limit).unsat()) {
    return kUnsat;
  }
  return kOk;
}

void LogConstraintEncodingSummary(const PresolveContext& context,
                                  SolverLogger* logger) {
  if (logger == nullptr || !logger->LoggingIsEnabled()) return;
  const absl::flat_hash_map<std::string, int>& stats =
      context.stats_by_rule_name();
  const std::vector<std::string> converted =
      FormatMatchingStats(stats, kConvertedStatSpecs);
  const std::vector<std::string> cleanup =
      FormatMatchingStats(stats, kCleanupStatSpecs);
  if (converted.empty() && cleanup.empty()) return;

  SOLVER_LOG(logger, "");
  SOLVER_LOG(logger, "Constraint encoding conversion summary:");
  if (!converted.empty()) {
    SOLVER_LOG(logger, "  - converted: ", absl::StrJoin(converted, ", "));
  }
  if (!cleanup.empty()) {
    SOLVER_LOG(logger,
               "  - simplified / removed: ", absl::StrJoin(cleanup, ", "));
  }
}

}  // namespace sat
}  // namespace operations_research
