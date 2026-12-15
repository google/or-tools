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

#include "ortools/sat/rins.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

void RecordLPRelaxationValues(Model* model) {
  auto* lp_solutions = model->Mutable<SharedLPSolutionRepository>();
  if (lp_solutions == nullptr) return;

  auto* time_limit = model->GetOrCreate<TimeLimit>();
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  auto* lp_values = model->GetOrCreate<ModelLpValues>();
  const int size = lp_values->size();
  DeterministicTimer<{.scale = 2.0e-08}> timer(time_limit, size / 2);

  // TODO(user): The default of ::infinity() for variables for which we do not
  // have any LP solution is weird and inconsistent with the ModelLpValues
  // default which is zero. Fix. Note that in practice, at linearization level
  // 2, all variables will eventually have an LP relaxation value, so it
  // shouldn't matter much to just use zero in RINS/RENS.
  std::vector<double> relaxation_values(
      mapping->NumProtoVariables(), std::numeric_limits<double>::infinity());

  // We only loop over the positive variables.
  for (IntegerVariable var(0); var < size; var += 2) {
    const int proto_var = mapping->GetProtoVariableFromIntegerVariable(var);
    if (proto_var != -1) {
      relaxation_values[proto_var] = (*lp_values)[var];
    }
  }
  if (!lp_solutions->HasContinuousVariables()) {
    if (const auto* continuous = model->Get<ContinuousVariables>();
        continuous != nullptr && continuous->num_continuous > 0) {
      std::vector<bool> is_continuous(mapping->NumProtoVariables(), false);
      for (int v = 0; v < mapping->NumProtoVariables(); ++v) {
        if (mapping->IsInteger(v) &&
            continuous->IsContinuous(mapping->Integer(v))) {
          is_continuous[v] = true;
        }
      }
      lp_solutions->MaybeSetContinuousVariables(std::move(is_continuous));
    }
  }

  lp_solutions->NewLPSolution(std::move(relaxation_values));
}

namespace {

std::vector<double> GetLPRelaxationValues(
    const SharedLPSolutionRepository* lp_solutions, absl::BitGenRef random) {
  std::vector<double> relaxation_values;

  if (lp_solutions == nullptr || lp_solutions->NumSolutions() == 0) {
    return relaxation_values;
  }

  std::shared_ptr<const SharedSolutionRepository<double>::Solution>
      lp_solution = lp_solutions->GetRandomBiasedSolution(random);

  for (int model_var = 0; model_var < lp_solution->variable_values.size();
       ++model_var) {
    relaxation_values.push_back(lp_solution->variable_values[model_var]);
  }
  return relaxation_values;
}

std::vector<double> GetIncompleteSolutionValues(
    SharedIncompleteSolutionManager* incomplete_solutions) {
  std::vector<double> empty_solution_values;

  if (incomplete_solutions == nullptr || !incomplete_solutions->HasSolution()) {
    return empty_solution_values;
  }

  return incomplete_solutions->PopLast();
}

static double kEpsilon = 1e-7;

struct VarWeight {
  int model_var;
  // Variables with minimum weight will be fixed in the neighborhood.
  double weight;

  // Comparator with tolerance and random tie breaking.
  bool operator<(const VarWeight& o) const { return weight < o.weight; }
};

void FillRinsNeighborhood(absl::Span<const int64_t> solution,
                          absl::Span<const double> relaxation_values,
                          const std::vector<bool>& skip_vars, double difficulty,
                          absl::BitGenRef random,
                          ReducedDomainNeighborhood& reduced_domains) {
  auto collect_pairs = [&](bool apply_skip) {
    std::vector<VarWeight> pairs;
    for (int model_var = 0; model_var < relaxation_values.size(); ++model_var) {
      if (apply_skip && model_var < skip_vars.size() && skip_vars[model_var]) {
        continue;
      }
      const double relaxation_value = relaxation_values[model_var];
      if (relaxation_value == std::numeric_limits<double>::infinity()) continue;

      const int64_t best_solution_value = solution[model_var];
      const double pertubation = absl::Uniform(random, -kEpsilon, kEpsilon);
      pairs.push_back({
          model_var,
          std::abs(relaxation_value -
                   static_cast<double>(best_solution_value)) +
              pertubation,
      });
    }
    return pairs;
  };
  std::vector<VarWeight> var_lp_gap_pairs =
      collect_pairs(/*apply_skip=*/!skip_vars.empty());
  if (var_lp_gap_pairs.empty() && !skip_vars.empty()) {
    var_lp_gap_pairs = collect_pairs(/*apply_skip=*/false);
  }
  std::sort(var_lp_gap_pairs.begin(), var_lp_gap_pairs.end());

  int num_agree = 0;
  for (const auto& [model_var, weight] : var_lp_gap_pairs) {
    if (std::abs(static_cast<double>(solution[model_var]) -
                 relaxation_values[model_var]) <= 1e-4) {
      ++num_agree;
    }
  }
  int target_size = static_cast<int>(std::round(
      static_cast<double>(var_lp_gap_pairs.size()) * (1.0 - difficulty)));
  if (num_agree < static_cast<int>(var_lp_gap_pairs.size()) &&
      num_agree > target_size && absl::Bernoulli(random, 0.5)) {
    target_size = num_agree;
  }
  for (int i = 0; i < target_size; ++i) {
    const int model_var = var_lp_gap_pairs[i].model_var;
    reduced_domains.fixed_vars.push_back({model_var, solution[model_var]});
  }
}

void FillRensNeighborhood(absl::Span<const double> relaxation_values,
                          const std::vector<bool>& skip_vars, double difficulty,
                          absl::BitGenRef random,
                          ReducedDomainNeighborhood& reduced_domains) {
  // On continuous MIPs, fixing 0-valued setup/indicator variables to 0 often
  // makes the subproblem infeasible, whereas fixing nonzero integer LP values
  // before 0s is easier to complete. Alternate with standard tie-breaking on
  // 50% of calls.
  const bool prefer_fix_nonzero =
      !skip_vars.empty() && absl::Bernoulli(random, 0.5);
  auto collect_pairs = [&](bool apply_skip) {
    std::vector<VarWeight> pairs;
    for (int model_var = 0; model_var < relaxation_values.size(); ++model_var) {
      if (apply_skip && model_var < skip_vars.size() && skip_vars[model_var]) {
        continue;
      }
      const double relaxation_value = relaxation_values[model_var];
      if (relaxation_value == std::numeric_limits<double>::infinity()) continue;

      const double pertubation = absl::Uniform(random, -kEpsilon, kEpsilon);
      const double frac =
          std::abs(std::round(relaxation_value) - relaxation_value);
      double weight = frac + pertubation;
      if (prefer_fix_nonzero) {
        if (frac > 1e-4) {
          weight += 2e-3;
        } else if (std::abs(relaxation_value) < 0.5) {
          weight += 1e-3;
        }
      }
      pairs.push_back({model_var, weight});
    }
    return pairs;
  };
  std::vector<VarWeight> var_fractionality_pairs =
      collect_pairs(/*apply_skip=*/!skip_vars.empty());
  if (var_fractionality_pairs.empty() && !skip_vars.empty()) {
    var_fractionality_pairs = collect_pairs(/*apply_skip=*/false);
  }
  std::sort(var_fractionality_pairs.begin(), var_fractionality_pairs.end());
  int num_integral = 0;
  int num_integral_nonzero = 0;
  for (const auto& [model_var, weight] : var_fractionality_pairs) {
    const double val = relaxation_values[model_var];
    if (std::abs(std::round(val) - val) <= 1e-4) {
      ++num_integral;
      if (std::abs(val) >= 0.5) ++num_integral_nonzero;
    }
  }
  int target_size = static_cast<int>(
      std::round(static_cast<double>(var_fractionality_pairs.size()) *
                 (1.0 - difficulty)));
  // Classic RENS: when most discrete variables are already integral in the LP
  // relaxation, try fixing all integral ones directly on 50% of calls instead
  // of waiting for difficulty to decay down to num_fractional / N. When
  // prefer_fix_nonzero is active on continuous MIPs, fix only the nonzero
  // integral variables so 0-valued setup/indicator variables can still open.
  const int classic_target =
      prefer_fix_nonzero ? num_integral_nonzero : num_integral;
  if (num_integral < static_cast<int>(var_fractionality_pairs.size()) &&
      classic_target > target_size && absl::Bernoulli(random, 0.5)) {
    target_size = classic_target;
  }
  for (int i = 0; i < var_fractionality_pairs.size(); ++i) {
    const int model_var = var_fractionality_pairs[i].model_var;
    const double relaxation_value = relaxation_values[model_var];
    if (i < target_size) {
      // Fix the variable.
      reduced_domains.fixed_vars.push_back(
          {model_var, static_cast<int64_t>(std::round(relaxation_value))});
    } else {
      // Important: the LP relaxation doesn't know about holes in the variable
      // domains, so the intersection of [domain_lb, domain_ub] with the
      // initial variable domain might be empty.
      const int64_t domain_lb =
          static_cast<int64_t>(std::floor(relaxation_value));
      // TODO(user): Use the domain here.
      reduced_domains.reduced_domain_vars.push_back(
          {model_var, {domain_lb, domain_lb + 1}});
    }
  }
}

}  // namespace

ReducedDomainNeighborhood GetRinsRensNeighborhood(
    const SharedResponseManager* response_manager,
    const SharedLPSolutionRepository* lp_solutions,
    SharedIncompleteSolutionManager* incomplete_solutions, double difficulty,
    absl::BitGenRef random) {
  ReducedDomainNeighborhood reduced_domains;
  CHECK(lp_solutions != nullptr);
  CHECK(incomplete_solutions != nullptr);
  const bool lp_solution_available = lp_solutions->NumSolutions() > 0;
  const bool incomplete_solution_available =
      incomplete_solutions->HasSolution();

  if (!lp_solution_available && !incomplete_solution_available) {
    return reduced_domains;  // Not generated.
  }

  // Using a partial LP relaxation computed by feasibility_pump, and a full LP
  // relaxation periodically dumped by linearization=2 workers are equiprobable.
  std::bernoulli_distribution random_bool(0.5);

  const bool use_lp_relaxation =
      lp_solution_available && incomplete_solution_available
          ? random_bool(random)
          : lp_solution_available;

  const std::vector<double> relaxation_values =
      use_lp_relaxation ? GetLPRelaxationValues(lp_solutions, random)
                        : GetIncompleteSolutionValues(incomplete_solutions);
  if (relaxation_values.empty()) return reduced_domains;  // Not generated.

  const std::vector<bool> skip_vars = lp_solutions->ContinuousVariables();
  const bool has_feasible_solution =
      response_manager != nullptr && response_manager->HasFeasibleSolution();
  const double rins_prob = skip_vars.empty() ? 0.75 : 0.5;
  if (has_feasible_solution && absl::Bernoulli(random, rins_prob)) {  // Rins.
    std::shared_ptr<const SharedSolutionRepository<int64_t>::Solution>
        solution =
            response_manager->SolutionPool().GetSolutionToImprove(random);
    reduced_domains.emphasis_lp = !skip_vars.empty();
    FillRinsNeighborhood(solution->variable_values, relaxation_values,
                         skip_vars, difficulty, random, reduced_domains);
    reduced_domains.source_info = "rins_";
  } else {  // Rens.
    // Skip continuous variables in RENS so they remain free for LP completion
    // instead of being fixed or narrowed to [floor, ceil], and emphasize LP
    // solving on the subproblem so unfixed continuous variables are optimized.
    reduced_domains.emphasis_lp = !skip_vars.empty();
    FillRensNeighborhood(relaxation_values, skip_vars, difficulty, random,
                         reduced_domains);
    reduced_domains.source_info = "rens_";
  }

  absl::StrAppend(&reduced_domains.source_info,
                  use_lp_relaxation ? "lp" : "pump");
  return reduced_domains;
}

}  // namespace sat
}  // namespace operations_research
