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

#include "ortools/sat/shaving_search.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/distributions.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/symmetry_util.h"
#include "ortools/sat/util.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

RoundRobinShavingSearch::RoundRobinShavingSearch(Model* model)
    : sat_solver_(model->GetOrCreate<SatSolver>()),
      integer_trail_(model->GetOrCreate<IntegerTrail>()),
      binary_implication_graph_(model->GetOrCreate<BinaryImplicationGraph>()),
      time_limit_(model->GetOrCreate<TimeLimit>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()) {
  ResetAttemptCounters();

  const CpModelMapping* const mapping = model->Get<CpModelMapping>();
  if (mapping == nullptr || mapping->ModelProto() == nullptr) return;

  // Compute variable symmetry orbits so we only shave one representative per
  // orbit (shaving symmetric members is redundant at level 0).
  CompactVectorVector<int, int> orbits;
  std::vector<int> var_to_orbit_index;
  std::vector<int> var_to_representative;
  GetOrbitsAndRepresentatives(*mapping->ModelProto(), orbits,
                              var_to_orbit_index, var_to_representative);

  const int num_model_vars = mapping->ModelProto()->variables_size();
  const int num_bool_vars = mapping->NumBooleanVariables();

  // Build separate Boolean and integer pools in model proto order. Adding both
  // `var` and `NegationOf(var)` lets StartIntAttempt() shave both lower and
  // upper bounds via the uniform `var <= lb + delta` form.
  bool_candidates_.reserve(2 * num_bool_vars);
  int_candidates_.reserve(2 * std::max(0, num_model_vars - num_bool_vars));
  for (int v = 0; v < num_model_vars; ++v) {
    if (!var_to_representative.empty() && var_to_representative[v] != v) {
      continue;
    }
    if (mapping->IsBoolean(v)) {
      const Literal pos_lit(mapping->Literal(v).Variable(), true);
      if (!IsBoolActive(pos_lit)) continue;
      bool_candidates_.push_back(pos_lit);
      bool_candidates_.push_back(pos_lit.Negated());
    } else if (mapping->IsInteger(v)) {
      const IntegerVariable var = mapping->Integer(v);
      if (integer_trail_->IsFixed(var)) continue;
      int_candidates_.push_back(var);
      int_candidates_.push_back(NegationOf(var));
    }
  }
}

bool RoundRobinShavingSearch::IsBoolActive(Literal lit) const {
  return !sat_solver_->Assignment().LiteralIsAssigned(lit) &&
         !binary_implication_graph_->IsRedundant(Literal(lit.Variable(), true));
}

void RoundRobinShavingSearch::CompactIntCandidates() {
  int new_size = 0;
  for (int i = 0; i < int_candidates_.size(); ++i) {
    if (!integer_trail_->IsFixed(int_candidates_[i])) {
      int_candidates_[new_size++] = int_candidates_[i];
    }
  }
  int_candidates_.resize(new_size);
  int_index_ = 0;
}

void RoundRobinShavingSearch::CompactBoolCandidates() {
  int new_size = 0;
  for (int i = 0; i < bool_candidates_.size(); ++i) {
    if (IsBoolActive(bool_candidates_[i])) {
      bool_candidates_[new_size++] = bool_candidates_[i];
    }
  }
  bool_candidates_.resize(new_size);
  bool_index_ = 0;
}

std::optional<IntegerVariable> RoundRobinShavingSearch::NextIntCandidate() {
  for (int pass = 0; pass < 2; ++pass) {
    while (int_index_ < int_candidates_.size()) {
      const IntegerVariable var = int_candidates_[int_index_++];
      if (!integer_trail_->IsFixed(var)) return var;
    }
    CompactIntCandidates();
    if (int_candidates_.empty()) return std::nullopt;
  }
  return std::nullopt;
}

std::optional<Literal> RoundRobinShavingSearch::NextBoolCandidate() {
  for (int pass = 0; pass < 2; ++pass) {
    while (bool_index_ < bool_candidates_.size()) {
      const Literal lit = bool_candidates_[bool_index_++];
      if (IsBoolActive(lit)) return lit;
    }
    CompactBoolCandidates();
    if (bool_candidates_.empty()) return std::nullopt;
  }
  return std::nullopt;
}

void RoundRobinShavingSearch::ResetAttemptCounters() {
  attempt_start_failures_ = sat_solver_->num_failures();
  attempt_elapsed_dtime_ = 0.0;
  last_seen_dtime_ = time_limit_->GetElapsedDeterministicTime();
}

BooleanOrIntegerLiteral RoundRobinShavingSearch::StartIntAttempt(
    IntegerVariable var) {
  ResetAttemptCounters();

  const IntegerValue lb = integer_trail_->LowerBound(var);
  const IntegerValue ub = integer_trail_->UpperBound(var);
  DCHECK_LT(lb, ub);
  // Test at most the lower half of the remaining domain; LogUniform biases
  // random probes toward small slices near `lb` while occasionally trying
  // larger jumps up to `half_range`. IntegerTrail enforces ub - lb <=
  // kint64max, so (ub - lb) / 2 cannot overflow.
  const IntegerValue half_range = (ub - lb) / 2;
  const IntegerValue delta(
      absl::LogUniform<int64_t>(random_, 0, half_range.value()));
  return BooleanOrIntegerLiteral(IntegerLiteral::LowerOrEqual(var, lb + delta));
}

BooleanOrIntegerLiteral RoundRobinShavingSearch::StartBoolAttempt(Literal lit) {
  ResetAttemptCounters();
  return BooleanOrIntegerLiteral(lit.Index());
}

bool RoundRobinShavingSearch::ShouldRestart(int conflict_limit,
                                            double dtime_limit) {
  // Never trigger a restart at or below the assumption level: at level 0 the
  // next call to NextDecision() picks a fresh shaving candidate directly, and
  // assumptions cannot be backtracked past.
  if (sat_solver_->CurrentDecisionLevel() <= sat_solver_->AssumptionLevel()) {
    return false;
  }
  bool dtime_exceeded = false;
  if (dtime_limit > 0.0) {
    const double current_dtime = time_limit_->GetElapsedDeterministicTime();
    // FullProblemSolver resets TimeLimit at each interleave_search chunk
    // boundary (setting elapsed deterministic time back to 0.0).
    attempt_elapsed_dtime_ += current_dtime >= last_seen_dtime_
                                  ? current_dtime - last_seen_dtime_
                                  : current_dtime;
    last_seen_dtime_ = current_dtime;
    dtime_exceeded = attempt_elapsed_dtime_ >= dtime_limit;
  }
  const bool conflict_exceeded =
      conflict_limit > 0 &&
      sat_solver_->num_failures() - attempt_start_failures_ >= conflict_limit;
  if (conflict_exceeded || dtime_exceeded) {
    ResetAttemptCounters();
    return true;
  }
  return false;
}

BooleanOrIntegerLiteral RoundRobinShavingSearch::NextDecision() {
  if (sat_solver_->CurrentDecisionLevel() > 0) return BooleanOrIntegerLiteral();

  // Alternate 1-to-1 between the integer and Boolean pools, automatically
  // falling back to the other pool if one empties.
  for (int attempt = 0; attempt < 2; ++attempt) {
    const bool use_bool_pool = !bool_candidates_.empty() &&
                               (int_candidates_.empty() || next_pool_is_bool_);
    next_pool_is_bool_ = !next_pool_is_bool_;

    if (use_bool_pool) {
      if (const std::optional<Literal> lit = NextBoolCandidate();
          lit.has_value()) {
        return StartBoolAttempt(*lit);
      }
    } else if (!int_candidates_.empty()) {
      if (const std::optional<IntegerVariable> var = NextIntCandidate();
          var.has_value()) {
        return StartIntAttempt(*var);
      }
    }
  }

  return BooleanOrIntegerLiteral();
}

}  // namespace sat
}  // namespace operations_research
