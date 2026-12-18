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

#ifndef ORTOOLS_GLOP_SIFTING_H_
#define ORTOOLS_GLOP_SIFTING_H_

#include <optional>

#include "absl/base/nullability.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace glop {

// Result of a sifting solve.
struct SiftingResult {
  SolveStatus solve_status;
  ProblemSolution solution;
  int num_iterations = 0;
  double deterministic_time = 0.0;
};

// Returns true if the sifting algorithm should be attempted on `lp` given
// `parameters`. Respects `parameters.use_sifting()` (`NEVER_DO`, `ALWAYS_DO`,
// or `LET_SOLVER_DECIDE`) and requires no finite objective limits.
// TODO(user): Return the reason for not performing sifting (e.g. an enum) so
// callers can log or learn better triggering thresholds, and retry with relaxed
// constraints when very little time was spent.
bool ShouldUseSifting(const LinearProgram& lp,
                      const GlopParameters& parameters);

// Solves `lp` using the sifting algorithm (column generation over the explicit
// columns of `lp`).
//
// Sifting maintains a working subset W of columns while fixing the remaining
// columns at a finite bound (adjusting constraint bounds accordingly). It
// iteratively solves the smaller sub-LP over W with `RevisedSimplex`, prices
// excluded columns against the sub-LP's dual values (when OPTIMAL) or Farkas
// dual ray (when PRIMAL_INFEASIBLE / DUAL_UNBOUNDED), and adds the most
// violating columns until full-LP optimality, infeasibility, or unboundedness
// is proven.
//
// Returns std::nullopt if sifting cannot be applied (e.g., too many free
// variables) or falls back (e.g., sub-LP returned ABNORMAL/IMPRECISE or the
// working set grew close to the full matrix), in which case the caller should
// fall back to solving the full LP directly with `RevisedSimplex`.
// TODO(user): Return the reason for falling back / not performing sifting;
// if very little time was spent, it may be useful to retry with less stringent
// constraints.
std::optional<SiftingResult> SolveWithSifting(
    const LinearProgram& lp, const GlopParameters& parameters,
    TimeLimit& time_limit, SolverLogger* absl_nullable logger);

}  // namespace glop
}  // namespace operations_research

#endif  // ORTOOLS_GLOP_SIFTING_H_
