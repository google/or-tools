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

#ifndef ORTOOLS_SAT_SHAVING_SEARCH_H_
#define ORTOOLS_SAT_SHAVING_SEARCH_H_

#include <cstdint>
#include <optional>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Round-robin shaving search heuristic for decision level 0.
//
// At decision level 0, selects either a Boolean literal or an integer lower-
// bound slice (`var <= lb + delta`, applied to both `var` and `NegationOf(var)`
// to shave both lower and upper bounds) so the subsearch can try to refute it
// and prove tighter root-level bounds.
//
// Architecture:
// - Separate integer and Boolean candidate pools alternated 1-to-1 in model
//   proto order (compacting fixed entries on wrap-around and falling back when
//   one pool empties), so integer variables are not starved on models with many
//   Booleans.
// - Symmetry-orbit filtering: only one representative per variable symmetry
//   orbit is added to the pools.
// - Per-attempt restart accounting: `ShouldRestart()` measures conflicts and
//   deterministic time relative to the start of the current shaving attempt and
//   supports combining both limits.
class RoundRobinShavingSearch {
 public:
  explicit RoundRobinShavingSearch(Model* model);

  // Returns a shaving decision if at decision level 0 and an unfixed candidate
  // exists, or an empty BooleanOrIntegerLiteral otherwise. Alternates 1-to-1
  // between the integer and Boolean round-robin pools, automatically falling
  // back to the other pool if one empties.
  // If this returns an empty decision at level 0, both pools have been
  // compacted and `HasCandidates()` is guaranteed to be false.
  BooleanOrIntegerLiteral NextDecision();

  // Returns true if the current shaving attempt exceeded its configured
  // conflict or deterministic-time budget. Never triggers at or below
  // `AssumptionLevel()`, and resets the per-attempt counters when returning
  // true so search paths that bypass level-0 `NextDecision()` cannot loop
  // restarts on every decision.
  bool ShouldRestart(int conflict_limit, double dtime_limit);

  // Returns true if at least one candidate pool is currently non-empty.
  bool HasCandidates() const {
    return !int_candidates_.empty() || !bool_candidates_.empty();
  }

 private:
  bool IsBoolActive(Literal lit) const;
  void CompactIntCandidates();
  void CompactBoolCandidates();

  // Pool scanners; each returns the next unfixed candidate or `std::nullopt`
  // when its pool is exhausted (compacting fixed entries on wrap-around).
  std::optional<IntegerVariable> NextIntCandidate();
  std::optional<Literal> NextBoolCandidate();

  BooleanOrIntegerLiteral StartIntAttempt(IntegerVariable var);
  BooleanOrIntegerLiteral StartBoolAttempt(Literal lit);
  void ResetAttemptCounters();

  SatSolver* const sat_solver_;
  IntegerTrail* const integer_trail_;
  BinaryImplicationGraph* const binary_implication_graph_;
  TimeLimit* const time_limit_;
  absl::BitGenRef random_;

  // Separate integer and Boolean candidate pools (orbit representatives only).
  std::vector<IntegerVariable> int_candidates_;
  int int_index_ = 0;
  std::vector<Literal> bool_candidates_;
  int bool_index_ = 0;
  bool next_pool_is_bool_ = false;

  // Per-attempt conflict and deterministic-time counters. Deterministic time is
  // accumulated incrementally from `last_seen_dtime_` so attempts survive
  // `TimeLimit` resets at `interleave_search` chunk boundaries.
  int64_t attempt_start_failures_ = 0;
  double attempt_elapsed_dtime_ = 0.0;
  double last_seen_dtime_ = 0.0;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_SHAVING_SEARCH_H_
