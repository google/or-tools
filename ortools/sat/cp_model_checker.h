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

#ifndef ORTOOLS_SAT_CP_MODEL_CHECKER_H_
#define ORTOOLS_SAT_CP_MODEL_CHECKER_H_

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/sat_parameters.pb.h"

namespace operations_research {
namespace sat {

// Selects which invariants ValidateCpModel() enforces.
enum class CpModelValidationMode {
  // User-supplied input model before presolve.
  kInputModel,
  // Presolved working model (tighter linear RHS bounds, intervals defined
  // before constraints referencing them, etc.).
  kPresolvedModel,
  // Postsolve mapping model produced by presolve. Same as kPresolvedModel
  // except that the sum-of-all-variable-domains check (needed only for int128
  // LP/cut computation) is skipped.
  kMappingModel,
};

// Verifies that the given model satisfies all the properties described in the
// proto comments. Returns an empty string if it is the case, otherwise fails at
// the first error and returns a human-readable description of the issue.
//
// The mode parameter is internal and mainly for debugging.
//
// TODO(user): Add any needed overflow validation because we are far from
// exhaustive. We could also run a small presolve that tightens variable bounds
// before the overflow check to facilitate the lives of our users, but it is
// some work to put in place.
std::string ValidateCpModel(
    const CpModelProto& model,
    CpModelValidationMode mode = CpModelValidationMode::kInputModel);

// Some validation (in particular the floating point objective) requires reading
// parameters.
//
// TODO(user): Ideally we would have just one ValidateCpModel() function but
// this was introduced after many users already used ValidateCpModel() without
// parameters.
std::string ValidateInputCpModel(const SatParameters& params,
                                 const CpModelProto& model);

// This is the logic used by PossibleIntegerOverflow().
// It is exposed so that we can reuse it in more situations.
struct LinearOverflowChecker {
  // Returns false if adding coeff * X for X in [min_domain, max_domain] to a
  // linear equation does not satisfy our overflow preconditions.
  bool AddTerm(int64_t coeff, int64_t min_domain, int64_t max_domain);

  // Returns true if adding `offset` to the accumulated term sums stays in
  // [-limit, limit].
  bool CheckOffset(int64_t offset) const;

  // Returns the contributions of coeff * X for X in [min_domain, max_domain]
  // to sum_min and sum_max, or std::nullopt if the term alone does not satisfy
  // our overflow preconditions. The contributions are respectively
  // non-positive and non-negative.
  static std::optional<std::pair<int64_t, int64_t>> TermContributions(
      int64_t coeff, int64_t min_domain, int64_t max_domain);

  // Returns true if `sum_min` and `sum_max` satisfy our overflow preconditions
  // for `limit`. Note that this is monotonic: if it holds for some sums, it
  // also holds for any smaller sum_max and any larger sum_min.
  bool SumsAreValid() const;

  int64_t sum_min = 0;
  int64_t sum_max = 0;
  int64_t limit = std::numeric_limits<int64_t>::max() / 2;
};

// Checks if a given linear expression can create overflow. If it doesn't, sets
// `implied_domain` to a superset of the implied domain of the expression.
// This is exposed to test new constraints created during the presolve.
//
// The terms, without the offset, must pass the LinearOverflowChecker with the
// given `limit`, and the sum of the offset and of any subset of the terms
// (possibly empty, in any order) must be in [-limit, limit]. In particular,
// the offset and all the values of the expression are in this range.
bool PossibleIntegerOverflow(
    const CpModelProto& model, absl::Span<const int> vars,
    absl::Span<const int64_t> coeffs, int64_t offset = 0,
    std::pair<int64_t, int64_t>* implied_domain = nullptr,
    int64_t limit = std::numeric_limits<int64_t>::max() / 2);

// Verifies that the given variable assignment is a feasible solution of the
// given model. The values vector should be in one-to-one correspondence with
// the model.variables() list of variables.
//
// The last two arguments are optional and help debug a failing constraint due
// to presolve.
bool SolutionIsFeasible(const CpModelProto& model,
                        absl::Span<const int64_t> variable_values,
                        const CpModelProto* mapping_proto = nullptr,
                        const std::vector<int>* postsolve_mapping = nullptr);

// Verifies some invariants that any optimal solution must satisfy.
bool SolutionCanBeOptimal(const CpModelProto& model,
                          absl::Span<const int64_t> variable_values);

// Checks a single constraint for feasibility.
// This has some overhead, and should only be used for debugging.
// The full model is needed for scheduling constraints that refer to intervals.
bool ConstraintIsFeasible(const CpModelProto& model,
                          const ConstraintProto& constraint,
                          absl::Span<const int64_t> variable_values);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CP_MODEL_CHECKER_H_
