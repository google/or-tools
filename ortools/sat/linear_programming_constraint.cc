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

#include "ortools/sat/linear_programming_constraint.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/flags/flag.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/mathutil.h"
#include "ortools/base/strong_vector.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/revised_simplex.h"
#include "ortools/glop/variables_info.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_data_utils.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/scattered_vector.h"
#include "ortools/lp_data/sparse.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/debug_solution.h"
#include "ortools/sat/flow_path_cuts.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/linear_propagation.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/sat/zero_half_cuts.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/rev.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

ABSL_FLAG(bool, cp_model_dump_root_lps, false,
          "DEBUG ONLY. If true, dump root level LP so we can investigate the "
          "relaxation. This should be only used in single-thread and also when "
          "we don't have multiple independent LPs.");

namespace operations_research {
namespace sat {

using glop::ColIndex;
using glop::Fractional;
using glop::RowIndex;

namespace {

// Maximum magnitude allowed before adding a 64x64 product to an absl::int128
// accumulator: any product of two int64_t values has magnitude <= 2^126, so
// |*result| <= 2^125 guarantees |*result + a * b| <= 3 * 2^125 < 2^127 - 1
// without signed 128-bit overflow, while leaving >= 2^125 headroom for
// subsequent variable shifting/complementation in CutData.
constexpr absl::int128 kMaxSafeInt128 = absl::MakeInt128(int64_t{1} << 61, 0);

inline bool AddProductTo128(IntegerValue a, IntegerValue b,
                            absl::int128* result) {
  if (*result > kMaxSafeInt128 || *result < -kMaxSafeInt128) return false;
  *result += absl::int128(a.value()) * absl::int128(b.value());
  return *result <= kMaxSafeInt128 && *result >= -kMaxSafeInt128;
}

}  // namespace

void ScatteredIntegerVector::ClearAndResize(int size) {
  if (is_sparse_) {
    for (const glop::ColIndex col : non_zeros_) {
      dense_vector_[col] = IntegerValue(0);
    }
    dense_vector_.resize(size, IntegerValue(0));
  } else {
    dense_vector_.assign(size, IntegerValue(0));
  }
  for (const glop::ColIndex col : non_zeros_) {
    is_zeros_[col] = true;
  }
  is_zeros_.resize(size, true);
  non_zeros_.clear();
  is_sparse_ = true;
}

bool ScatteredIntegerVector::Add(glop::ColIndex col, IntegerValue value) {
  if (!AddTo(value, &dense_vector_[col])) return false;
  if (is_sparse_ && is_zeros_[col]) {
    is_zeros_[col] = false;
    non_zeros_.push_back(col);
  }
  return true;
}

template <bool check_overflow>
bool ScatteredIntegerVector::AddLinearExpressionMultiple(
    const IntegerValue multiplier, absl::Span<const glop::ColIndex> cols,
    absl::Span<const IntegerValue> coeffs, IntegerValue max_coeff_magnitude) {
  // Since we have the norm, this avoids checking each product below.
  if constexpr (check_overflow) {
    if (ProdOverflow(multiplier, max_coeff_magnitude)) return false;
  }

  IntegerValue* data = dense_vector_.data();
  const double threshold = 0.1 * static_cast<double>(dense_vector_.size());
  const int num_terms = cols.size();
  if (is_sparse_ && static_cast<double>(num_terms) < threshold) {
    for (int i = 0; i < num_terms; ++i) {
      const glop::ColIndex col = cols[i];
      if (is_zeros_[col]) {
        is_zeros_[col] = false;
        non_zeros_.push_back(col);
      }
      const IntegerValue product = multiplier * coeffs[i];
      if constexpr (check_overflow) {
        if (!AddTo(product, &data[col.value()])) return false;
      } else {
        data[col.value()] += product;
      }
    }
    if (static_cast<double>(non_zeros_.size()) > threshold) {
      is_sparse_ = false;
    }
  } else {
    is_sparse_ = false;
    for (int i = 0; i < num_terms; ++i) {
      const glop::ColIndex col = cols[i];
      const IntegerValue product = multiplier * coeffs[i];
      if constexpr (check_overflow) {
        if (!AddTo(product, &data[col.value()])) return false;
      } else {
        data[col.value()] += product;
      }
    }
  }
  return true;
}

// Force instantiations for tests.
template bool ScatteredIntegerVector::AddLinearExpressionMultiple<true>(
    IntegerValue multiplier, absl::Span<const glop::ColIndex> cols,
    absl::Span<const IntegerValue> coeffs, IntegerValue max_coeff_magnitude);

template bool ScatteredIntegerVector::AddLinearExpressionMultiple<false>(
    IntegerValue multiplier, absl::Span<const glop::ColIndex> cols,
    absl::Span<const IntegerValue> coeffs, IntegerValue max_coeff_magnitude);

LinearLE128 ScatteredIntegerVector::ConvertToLinearLE128(
    absl::Span<const IntegerVariable> col_to_integer_variable,
    absl::int128 upper_bound,
    std::optional<std::pair<IntegerVariable, IntegerValue>> extra_term) {
  // We first do one pass to compute the exact size and not overallocate.
  int final_size = 0;
  if (is_sparse_) {
    for (const glop::ColIndex col : non_zeros_) {
      const IntegerValue coeff = dense_vector_[col];
      if (coeff == 0) continue;
      ++final_size;
    }
  } else {
    for (const IntegerValue coeff : dense_vector_) {
      if (coeff != 0) ++final_size;
    }
  }
  if (extra_term != std::nullopt) {
    ++final_size;
    if (!VariableIsPositive(extra_term->first)) {
      extra_term->first = NegationOf(extra_term->first);
      extra_term->second = -extra_term->second;
    }
  }

  // Allocate once.
  LinearLE128 result;
  result.resize(final_size);

  // Copy terms.
  int new_size = 0;
  if (is_sparse_) {
    std::sort(non_zeros_.begin(), non_zeros_.end());
    for (const glop::ColIndex col : non_zeros_) {
      IntegerValue coeff = dense_vector_[col];
      if (coeff == 0) continue;
      result.vars[new_size] = col_to_integer_variable[col.value()];

      // Corner case if the extra term is part of the linear constraint.
      if (extra_term != std::nullopt &&
          result.vars[new_size] == extra_term->first) {
        coeff += extra_term->second;
        extra_term = std::nullopt;
        if (coeff == 0) continue;
      }

      result.coeffs[new_size] = coeff;
      ++new_size;
    }
  } else {
    const int size = dense_vector_.size();
    for (glop::ColIndex col(0); col < size; ++col) {
      IntegerValue coeff = dense_vector_[col];
      if (coeff == 0) continue;
      result.vars[new_size] = col_to_integer_variable[col.value()];

      // Corner case if the extra term is part of the linear constraint.
      if (extra_term != std::nullopt &&
          result.vars[new_size] == extra_term->first) {
        coeff += extra_term->second;
        extra_term = std::nullopt;
        if (coeff == 0) continue;
      }

      result.coeffs[new_size] = coeff;
      ++new_size;
    }
  }

  if (extra_term != std::nullopt) {
    result.vars[new_size] = extra_term->first;
    result.coeffs[new_size] = extra_term->second;
    ++new_size;
  }

  result.num_terms = new_size;
  CHECK_LE(new_size, final_size);

  int64_t gcd = 0;
  for (int i = 0; i < result.num_terms; ++i) {
    gcd = std::gcd(gcd, std::abs(result.coeffs[i].value()));
    if (gcd == 1) break;
  }
  if (gcd > 1) {
    for (int i = 0; i < result.num_terms; ++i) {
      result.coeffs[i] /= IntegerValue(gcd);
    }
    upper_bound = MathUtil::FloorOfRatio(upper_bound, absl::int128(gcd));
  }
  result.ub = upper_bound;
  return result;
}

bool ScatteredIntegerVector::ConvertToLinearConstraint(
    absl::Span<const IntegerVariable> col_to_integer_variable,
    absl::int128 upper_bound, LinearConstraint* result) {
  LinearLE128 le = ConvertToLinearLE128(col_to_integer_variable, upper_bound);
  if (le.ub >= absl::int128(kMaxIntegerValue.value()) ||
      le.ub <= absl::int128(kMinIntegerValue.value())) {
    return false;
  }
  result->lb = kMinIntegerValue;
  result->ub = IntegerValue(static_cast<int64_t>(le.ub));
  result->num_terms = le.num_terms;
  result->vars = std::move(le.vars);
  result->coeffs = std::move(le.coeffs);
  return true;
}

void ScatteredIntegerVector::ConvertToCutData(
    absl::int128 rhs, absl::Span<const IntegerVariable> col_to_integer_variable,
    absl::Span<const double> lp_solution, IntegerTrail* integer_trail,
    CutData* result) {
  result->terms.clear();
  result->rhs = rhs;
  absl::Span<const IntegerValue> dense_vector = dense_vector_;
  if (is_sparse_) {
    std::sort(non_zeros_.begin(), non_zeros_.end());
    for (const glop::ColIndex col : non_zeros_) {
      const IntegerValue coeff = dense_vector[col.value()];
      if (coeff == 0) continue;
      const IntegerVariable var = col_to_integer_variable[col.value()];
      CHECK(result->AppendOneTerm(var, coeff, lp_solution[col.value()],
                                  integer_trail->LevelZeroLowerBound(var),
                                  integer_trail->LevelZeroUpperBound(var)));
    }
  } else {
    for (int col(0); col < dense_vector.size(); ++col) {
      const IntegerValue coeff = dense_vector[col];
      if (coeff == 0) continue;
      const IntegerVariable var = col_to_integer_variable[col];
      CHECK(result->AppendOneTerm(var, coeff, lp_solution[col],
                                  integer_trail->LevelZeroLowerBound(var),
                                  integer_trail->LevelZeroUpperBound(var)));
    }
  }
}

std::vector<std::pair<glop::ColIndex, IntegerValue>>
ScatteredIntegerVector::GetTerms() {
  std::vector<std::pair<glop::ColIndex, IntegerValue>> result;
  if (is_sparse_) {
    std::sort(non_zeros_.begin(), non_zeros_.end());
    for (const glop::ColIndex col : non_zeros_) {
      const IntegerValue coeff = dense_vector_[col];
      if (coeff != 0) result.push_back({col, coeff});
    }
  } else {
    const int size = dense_vector_.size();
    for (glop::ColIndex col(0); col < size; ++col) {
      const IntegerValue coeff = dense_vector_[col];
      if (coeff != 0) result.push_back({col, coeff});
    }
  }
  return result;
}

// TODO(user): make SatParameters singleton too, otherwise changing them after
// a constraint was added will have no effect on this class.
LinearProgrammingConstraint::LinearProgrammingConstraint(
    Model* model, absl::Span<const IntegerVariable> vars)
    : constraint_manager_(model),
      parameters_(*(model->GetOrCreate<SatParameters>())),
      model_(model),
      time_limit_(model->GetOrCreate<TimeLimit>()),
      integer_trail_(model->GetOrCreate<IntegerTrail>()),
      trail_(model->GetOrCreate<Trail>()),
      sat_solver_(model->GetOrCreate<SatSolver>()),
      watcher_(model->GetOrCreate<GenericLiteralWatcher>()),
      product_detector_(model->GetOrCreate<ProductDetector>()),
      objective_definition_(model->GetOrCreate<ObjectiveDefinition>()),
      shared_stats_(model->GetOrCreate<SharedStatistics>()),
      shared_response_manager_(model->GetOrCreate<SharedResponseManager>()),
      cp_model_mapping_(model->GetOrCreate<CpModelMapping>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()),
      symmetrizer_(model->GetOrCreate<LinearConstraintSymmetrizer>()),
      linear_propagator_(model->GetOrCreate<LinearPropagator>()),
      cover_cut_helper_(model),
      integer_rounding_cut_helper_(model),
      rlt_cut_helper_(model),
      implied_bounds_processor_(model->GetOrCreate<ImpliedBoundsProcessor>()),
      dispatcher_(model->GetOrCreate<LinearProgrammingDispatcher>()),
      mirror_lp_variable_(*model->GetOrCreate<ModelLpVariableMapping>()),
      expanded_lp_solution_(*model->GetOrCreate<ModelLpValues>()),
      expanded_reduced_costs_(*model->GetOrCreate<ModelReducedCosts>()),
      incomplete_solutions_(model->Mutable<SharedIncompleteSolutionManager>()),
      near_feasible_(model->Mutable<SharedNearFeasibleSolutionRepository>()),
      use_primal_simplex_(parameters_.is_primal_lp_worker()),
      shared_root_basis_(model->Mutable<SharedRootLpBasis>()) {
  // Tweak the default parameters to make the solve incremental.
  simplex_params_.set_use_dual_simplex(!use_primal_simplex_);
  simplex_params_.set_primal_feasibility_tolerance(
      parameters_.lp_primal_tolerance());
  simplex_params_.set_dual_feasibility_tolerance(
      parameters_.lp_dual_tolerance());
  if (parameters_.use_exact_lp_reason()) {
    simplex_params_.set_change_status_to_imprecise(false);
  }
  simplex_.SetParameters(simplex_params_);
  // Warning: SetRandom() must be called after SetParameters().
  simplex_.SetRandom(random_);
  if (parameters_.search_branching() == SatParameters::LP_SEARCH) {
    compute_reduced_cost_averages_ = true;
  }

  // Register our local rev int repository.
  integer_trail_->RegisterReversibleClass(&rc_rev_int_repository_);
  mirror_lp_variable_.resize(integer_trail_->NumIntegerVariables(),
                             glop::kInvalidCol);

  // Initialize the IntegerVariable -> ColIndex mapping.
  CHECK(std::is_sorted(vars.begin(), vars.end()));

  int num_proto_variables = 0;

  // TODO(user): We shouldn't need to add variables from the orbit here in the
  // presence of symmetry. However they can still appear in cut, so it is a
  // bit tricky and requires some refactoring to be tried.
  ColIndex col{0};
  for (const IntegerVariable positive_variable : vars) {
    CHECK(VariableIsPositive(positive_variable));
    (*dispatcher_)[positive_variable] = this;

    if (cp_model_mapping_->GetProtoVariableFromIntegerVariable(
            positive_variable) != -1) {
      ++num_proto_variables;
    }

    if (!symmetrizer_->AppearInFoldedProblem(positive_variable)) continue;

    integer_variables_.push_back(positive_variable);
    extended_integer_variables_.push_back(positive_variable);
    DCHECK_EQ(mirror_lp_variable_[positive_variable], glop::kInvalidCol);
    mirror_lp_variable_[positive_variable] = col;
    ++col;
  }

  if (num_proto_variables == cp_model_mapping_->NumProtoVariables() &&
      parameters_.linearization_level() > 1) {
    integer_solution_are_likely_feasible_ = true;
  }

  // Complete the extended variables with the orbit afterwards.
  if (symmetrizer_->HasSymmetry()) {
    for (const IntegerVariable var : integer_variables_) {
      if (!symmetrizer_->IsOrbitSumVar(var)) continue;
      const int orbit_index = symmetrizer_->OrbitIndex(var);
      for (const IntegerVariable var : symmetrizer_->Orbit(orbit_index)) {
        extended_integer_variables_.push_back(var);
        DCHECK_EQ(mirror_lp_variable_[var], glop::kInvalidCol);
        mirror_lp_variable_[var] = col;
        ++col;
      }
    }
  }

  // We use the "extended" vector for lp_solution_/lp_reduced_cost_.
  CHECK_EQ(vars.size(), extended_integer_variables_.size());
  lp_solution_.assign(vars.size(), std::numeric_limits<double>::infinity());
  lp_reduced_cost_.assign(vars.size(), 0.0);

  if (!vars.empty()) {
    const IntegerVariable max_index = std::max(
        NegationOf(vars.back()), integer_trail_->NumIntegerVariables() - 1);
    if (max_index >= expanded_lp_solution_.size()) {
      expanded_lp_solution_.assign(max_index.value() + 1, 0.0);
    }
    if (max_index >= expanded_reduced_costs_.size()) {
      expanded_reduced_costs_.assign(max_index.value() + 1, 0.0);
    }
  }
}

LinearProgrammingConstraint::~LinearProgrammingConstraint() {
  if (!VLOG_IS_ON(1)) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"LinearProgrammingConstraint/num_root_level_skips",
                   num_root_level_skips_});
  stats.push_back({"LinearProgrammingConstraint/num_root_level_solves",
                   num_root_level_solves_});
  if (num_continuous_completions_ > 0) {
    stats.push_back({"LinearProgrammingConstraint/num_continuous_completions",
                     num_continuous_completions_});
    stats.push_back(
        {"LinearProgrammingConstraint/num_continuous_completion_solutions",
         num_continuous_completion_solutions_});
  }
  if (num_cut_overflows_ > 0) {
    stats.push_back(
        {"LinearProgrammingConstraint/num_cut_overflows", num_cut_overflows_});
  }
  if (num_trivial_infeasible_lp_constraints_ > 0) {
    stats.push_back(
        {"LinearProgrammingConstraint/num_trivial_infeasible_lp_constraints",
         num_trivial_infeasible_lp_constraints_});
  }
  if (num_exact_lp_reason_aborts_ > 0) {
    stats.push_back({"LinearProgrammingConstraint/num_exact_lp_reason_aborts",
                     num_exact_lp_reason_aborts_});
  }
  if (num_exact_dual_ray_reason_aborts_ > 0) {
    stats.push_back(
        {"LinearProgrammingConstraint/num_exact_dual_ray_reason_aborts",
         num_exact_dual_ray_reason_aborts_});
  }
  if (num_exact_dual_ray_not_infeasible_ > 0) {
    stats.push_back(
        {"LinearProgrammingConstraint/num_exact_dual_ray_not_infeasible",
         num_exact_dual_ray_not_infeasible_});
  }
  shared_stats_->AddStats(stats);
}

void LinearProgrammingConstraint::SubstituteEquivalentVariablesInObjective() {
  if (constraint_manager_.SubstitutedVariables().empty()) return;

  // Rewrite integer_objective_ in place using tmp_terms_ as a buffer.
  bool need_substitution = false;
  for (const auto [col, coeff] : integer_objective_) {
    if (constraint_manager_.GetSubstitution(integer_variables_[col.value()],
                                            nullptr)) {
      need_substitution = true;
      break;
    }
  }
  if (!need_substitution) return;
  objective_cp_is_part_of_lp_ = false;

  tmp_terms_.clear();
  for (const auto [col, coeff] : integer_objective_) {
    const IntegerVariable var = integer_variables_[col.value()];
    AffineExpression expr;
    if (!constraint_manager_.GetSubstitution(var, &expr)) {
      tmp_terms_.push_back({col, coeff});
      continue;
    }

    // var == expr.var + expr.constant, with expr.var possibly negated.
    integer_objective_offset_ += coeff * expr.constant;
    const IntegerVariable rep = PositiveVariable(expr.var);
    const glop::ColIndex rep_col = GetMirrorVariable(rep);
    CHECK_NE(rep_col, glop::kInvalidCol);
    tmp_terms_.push_back(
        {rep_col, VariableIsPositive(expr.var) ? coeff : -coeff});
  }

  // Merge terms on the same column.
  std::sort(tmp_terms_.begin(), tmp_terms_.end());
  integer_objective_.clear();
  for (const auto [col, coeff] : tmp_terms_) {
    if (!integer_objective_.empty() && integer_objective_.back().first == col) {
      integer_objective_.back().second += coeff;
    } else {
      integer_objective_.push_back({col, coeff});
    }
  }
  int new_size = 0;
  for (const auto& entry : integer_objective_) {
    if (entry.second == 0) continue;
    integer_objective_[new_size++] = entry;
  }
  integer_objective_.resize(new_size);
}

void LinearProgrammingConstraint::FillLpValuesOfSubstitutedVariables() {
  for (const IntegerVariable var : constraint_manager_.SubstitutedVariables()) {
    const glop::ColIndex col = GetMirrorVariable(var);
    if (col == glop::kInvalidCol) continue;
    AffineExpression expr;
    CHECK(constraint_manager_.GetSubstitution(var, &expr));
    const glop::ColIndex rep_col =
        GetMirrorVariable(PositiveVariable(expr.var));
    if (rep_col == glop::kInvalidCol) continue;

    const double sign = VariableIsPositive(expr.var) ? 1.0 : -1.0;
    const double value =
        sign * lp_solution_[rep_col.value()] + ToDouble(expr.constant);
    lp_solution_[col.value()] = value;
    expanded_lp_solution_[var] = value;
    expanded_lp_solution_[NegationOf(var)] = -value;

    const double rc = sign * lp_reduced_cost_[rep_col.value()];
    lp_reduced_cost_[col.value()] = rc;
    expanded_reduced_costs_[var] = rc;
    expanded_reduced_costs_[NegationOf(var)] = -rc;
  }
}

void LinearProgrammingConstraint::AddLinearConstraint(LinearConstraint ct) {
  DCHECK(!lp_constraint_is_registered_);
  bool added = false;
  bool folded = false;
  const auto index = constraint_manager_.Add(std::move(ct), &added, &folded);

  // If we added a folded constraint, let's add it to the CP propagators.
  // This is important as this should tighten the bounds of the orbit sum vars.
  if (added && folded) {
    const auto& info = constraint_manager_.AllConstraints()[index];
    const LinearConstraint& new_ct = info.constraint;
    const absl::Span<const IntegerVariable> vars = new_ct.VarsAsSpan();
    if (!info.ub_is_trivial) {
      linear_propagator_->AddConstraint({}, vars, new_ct.CoeffsAsSpan(),
                                        new_ct.ub);
    }
    if (!info.lb_is_trivial) {
      tmp_vars_.assign(vars.begin(), vars.end());
      for (IntegerVariable& var : tmp_vars_) var = NegationOf(var);
      linear_propagator_->AddConstraint({}, tmp_vars_, new_ct.CoeffsAsSpan(),
                                        -new_ct.lb);
    }
  }
}

void LinearProgrammingConstraint::RegisterWith(Model* model) {
  DCHECK(!lp_constraint_is_registered_);
  lp_constraint_is_registered_ = true;
  model->GetOrCreate<LinearProgrammingConstraintCollection>()->push_back(this);

  // Copy objective data to the constraint_manager_.
  //
  // NOTE(user): the sort is not really needed but should lead to better cache
  // locality.
  std::sort(integer_objective_.begin(), integer_objective_.end());
  objective_infinity_norm_ = 0;
  for (const auto [col, coeff] : integer_objective_) {
    constraint_manager_.SetObjectiveCoefficient(integer_variables_[col.value()],
                                                coeff);
    objective_infinity_norm_ =
        std::max(objective_infinity_norm_, IntTypeAbs(coeff));
  }

  // Set the LP to its initial content.
  //
  // Note that we always add LP constraint lazily if we have A LOT of them.
  // This is because currently on large problems with millions of constraints,
  // our LP is usually not fast enough anyway.
  //
  // Before that, we exploit any Boolean equivalences already detected during
  // the loading of the model (i.e. by the initial probing).
  if (constraint_manager_.UpdateBooleanEquivalences()) {
    constraint_manager_.SimplifyAllConstraints();
  }
  if (!parameters_.add_lp_constraints_lazily() &&
      constraint_manager_.num_constraints() < 1e6) {
    constraint_manager_.AddAllConstraintsToLp();
  }
  is_continuous_col_.assign(extended_integer_variables_.size(), false);
  num_continuous_cols_ = 0;
  if (const auto* continuous = model->Get<ContinuousVariables>();
      continuous != nullptr && continuous->num_continuous > 0) {
    for (int i = 0; i < extended_integer_variables_.size(); ++i) {
      if (continuous->IsContinuous(extended_integer_variables_[i])) {
        is_continuous_col_[i] = true;
        ++num_continuous_cols_;
      }
    }
  }
  if (!CreateLpFromConstraintManager()) {
    model->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
    return;
  }

  watcher_id_ = watcher_->Register(this);
  const int num_vars = integer_variables_.size();
  orbit_indices_.clear();
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable pos_var = integer_variables_[i];
    DCHECK(symmetrizer_->AppearInFoldedProblem(pos_var));
    watcher_->WatchIntegerVariable(pos_var, watcher_id_, i);
    if (symmetrizer_->IsOrbitSumVar(pos_var)) {
      orbit_indices_.push_back(symmetrizer_->OrbitIndex(pos_var));
    }
  }
  if (objective_is_defined_) {
    watcher_->WatchUpperBound(objective_cp_, watcher_id_);
  }
  watcher_->SetPropagatorPriority(watcher_id_, 2);
  watcher_->AlwaysCallAtLevelZero(watcher_id_);

  // Registering it with the trail makes sure this class is always in sync when
  // it is used in the decision heuristics.
  integer_trail_->RegisterReversibleClass(this);
  watcher_->RegisterReversibleInt(watcher_id_, &rev_optimal_constraints_size_);
}

glop::ColIndex LinearProgrammingConstraint::GetMirrorVariable(
    IntegerVariable positive_variable) {
  DCHECK(VariableIsPositive(positive_variable));
  return mirror_lp_variable_[positive_variable];
}

void LinearProgrammingConstraint::SetObjectiveCoefficient(IntegerVariable ivar,
                                                          IntegerValue coeff) {
  CHECK(!lp_constraint_is_registered_);
  objective_is_defined_ = true;
  IntegerVariable pos_var = VariableIsPositive(ivar) ? ivar : NegationOf(ivar);
  if (ivar != pos_var) coeff = -coeff;
  integer_objective_.push_back({GetMirrorVariable(pos_var), coeff});
}

// TODO(user): As the search progresses, some variables might get fixed or
// substituted by an equivalent one (see BooleanViewEquivalences). The
// constraint manager already removes them from the constraints, but they are
// still columns of the LP (empty ones). We should remove them from
// integer_variables_ and re-index the local ColIndex to keep a dense indexing.
//
// TODO(user): On TSP/VRP with a lot of cuts, this can take 20% of the overall
// running time. We should be able to almost remove most of this from the
// profile by being more incremental (modulo LP scaling).
//
// TODO(user): A longer term idea for LP with a lot of variables is to not
// add all variables to each LP solve and do some "sifting". That can be useful
// for TSP for instance where the number of edges is large, but only a small
// fraction will be used in the optimal solution.
bool LinearProgrammingConstraint::CreateLpFromConstraintManager() {
  // Fill integer_lp_.
  integer_lp_.clear();
  integer_lp_cols_.clear();
  integer_lp_coeffs_.clear();

  infinity_norms_.clear();
  row_max_step_.clear();
  const IntegerValue kMaxWantedCoeff = kMaxIntegerValue - 1;
  const auto& all_constraints = constraint_manager_.AllConstraints();
  {
    DeterministicTimer2<{
        .scale1 = 1.1e-07, .scale2 = 2.0e-08, .offset = 8.2e-07}>
        timer(time_limit_);
    for (const auto index : constraint_manager_.LpConstraints()) {
      const LinearConstraint& ct = all_constraints[index].constraint;
      if (ct.lb > ct.ub) {
        ++num_trivial_infeasible_lp_constraints_;
        VLOG(2) << "Trivial infeasible bound in an LP constraint";
        return false;
      }

      integer_lp_.push_back(LinearConstraintInternal());
      LinearConstraintInternal& new_ct = integer_lp_.back();
      new_ct.lb = ct.lb;
      new_ct.ub = ct.ub;
      new_ct.lb_is_trivial = all_constraints[index].lb_is_trivial;
      new_ct.ub_is_trivial = all_constraints[index].ub_is_trivial;

      IntegerValue infinity_norm = 0;
      new_ct.start_in_buffer = integer_lp_cols_.size();

      // TODO(user): Make sure we don't have empty constraint!
      // this currently can happen in some corner cases.
      const int size = ct.num_terms;
      new_ct.num_terms = size;
      for (int i = 0; i < size; ++i) {
        // We only use positive variables inside this class.
        const IntegerVariable var = ct.vars[i];
        const IntegerValue coeff = ct.coeffs[i];
        infinity_norm = std::max(infinity_norm, IntTypeAbs(coeff));
        integer_lp_cols_.push_back(GetMirrorVariable(var));
        integer_lp_coeffs_.push_back(coeff);
      }
      infinity_norms_.push_back(infinity_norm);
      row_max_step_.push_back(
          infinity_norm > 0 ? FloorRatio(kMaxWantedCoeff, infinity_norm).value()
                            : 0);

      // It is important to keep lp_data_ "clean".
      DCHECK(std::is_sorted(
          integer_lp_cols_.data() + new_ct.start_in_buffer,
          integer_lp_cols_.data() + new_ct.start_in_buffer + new_ct.num_terms));
    }
    timer.Advance(integer_lp_.size(), integer_lp_cols_.size());
  }

  // We remove fixed variables from the objective. This should help the LP
  // scaling, but also our integer reason computation. We also substitute
  // equivalent variables, so that the substituted columns are empty.
  SubstituteEquivalentVariablesInObjective();
  int new_size = 0;
  objective_infinity_norm_ = 0;
  {
    DeterministicTimer<{.scale = 1.2e-08, .offset = 1.9e-07}> timer(
        time_limit_, integer_objective_.size());
    for (const auto& entry : integer_objective_) {
      const IntegerVariable var = integer_variables_[entry.first.value()];
      if (integer_trail_->IsFixedAtLevelZero(var)) {
        integer_objective_offset_ +=
            entry.second * integer_trail_->LevelZeroLowerBound(var);
        continue;
      }
      objective_infinity_norm_ =
          std::max(objective_infinity_norm_, IntTypeAbs(entry.second));
      integer_objective_[new_size++] = entry;
    }
  }
  integer_objective_.resize(new_size);

  // For debugging / testing the strength of the linear relaxation.
  if (trail_->CurrentDecisionLevel() == 0 &&
      absl::GetFlag(FLAGS_cp_model_dump_root_lps)) {
    DumpIntegerLp();
  }

  // Scale everything.
  // TODO(user): As we have an idea of the LP optimal after the first solves,
  // maybe we can adapt the scaling accordingly.
  ComputeIntegerLpScalingFactors();

  // Tricky: we use level zero bounds here for the second scaling step below.
  FillLpData();

  // Fills the helper.
  // TODO(user): Experiment with AverageMagnitudeBoundScaling() instead of
  // ContainOneBoundScaling().
  scaler_.ConfigureFromFactors(row_factors_, col_factors_);
  scaler_.AverageCostScaling(&obj_with_slack_);
  scaler_.ContainOneBoundScaling(simplex_.MutableLowerBounds(),
                                 simplex_.MutableUpperBounds());

  // Since we used level zero bounds above, fix them.
  UpdateBoundsOfLpVariables();

  // Set the integrality information for the step to polish the LP basis.
  if (parameters_.polish_lp_solution()) {
    simplex_params_.set_dual_polish(true);

    simplex_.ClearIntegralityScales();
    const int num_vars = integer_variables_.size();
    for (int i = 0; i < num_vars; ++i) {
      simplex_.SetIntegralityScale(
          glop::ColIndex(i),
          1.0 / scaler_.VariableScalingFactor(glop::ColIndex(i)));
    }
  }

  VLOG(3) << "LP relaxation: " << integer_lp_.size() << " x "
          << integer_variables_.size() << ". "
          << constraint_manager_.AllConstraints().size()
          << " Managed constraints.";
  return true;
}

void LinearProgrammingConstraint::DumpIntegerLp() {
  MPModelProto proto;

  // Set variable and objective (with the proper offset/scaling).
  const int num_vars = integer_variables_.size();
  const double factor = objective_definition_->scaling_factor;
  for (int i = 0; i < num_vars; ++i) {
    auto* var = proto.add_variable();
    var->set_is_integer(true);
    var->set_lower_bound(
        integer_trail_->LowerBound(integer_variables_[i]).value());
    var->set_upper_bound(
        integer_trail_->UpperBound(integer_variables_[i]).value());
  }
  for (const auto [col, i_coeff] : integer_objective_) {
    proto.mutable_variable(col.value())
        ->set_objective_coefficient(static_cast<double>(i_coeff.value()) *
                                    factor);
  }
  proto.set_objective_offset(
      (static_cast<double>(integer_objective_offset_.value()) +
       objective_definition_->offset) *
      factor);

  // Set constraints.
  const double kInfinity = std::numeric_limits<double>::infinity();
  IntegerValue* coeffs = integer_lp_coeffs_.data();
  glop::ColIndex* cols = integer_lp_cols_.data();
  for (int i = 0; i < integer_lp_.size(); ++i) {
    const LinearConstraintInternal& ct = integer_lp_[glop::RowIndex(i)];
    auto* new_ct = proto.add_constraint();
    new_ct->set_lower_bound(
        ct.lb_is_trivial ? -kInfinity : static_cast<double>(ct.lb.value()));
    new_ct->set_upper_bound(
        ct.ub_is_trivial ? kInfinity : static_cast<double>(ct.ub.value()));
    for (int i = 0; i < ct.num_terms; ++i) {
      const int index = ct.start_in_buffer + i;
      const int col = cols[index].value();
      const double coeff = static_cast<double>(coeffs[index].value());
      new_ct->add_var_index(col);
      new_ct->add_coefficient(coeff);
    }
  }

  const std::string filename =
      absl::StrCat("/tmp/integer_lp_", dump_index_++, ".pb.txt");
  LOG(INFO) << "Dumping '" << filename << "'";
  CHECK(WriteModelProtoToFile(proto, filename));
}

// TODO(user): This is a duplicate of glop scaling code, but it allows to
// work directly on our representation...
void LinearProgrammingConstraint::ComputeIntegerLpScalingFactors() {
  const int num_rows = integer_lp_.size();
  const int num_cols = integer_variables_.size();
  DeterministicTimer2<{.scale1 = 2.5e-08, .scale2 = 4.1e-08}> timer(
      time_limit_, num_cols, integer_lp_cols_.size());

  // Cache pointers to avoid refetching them.
  IntegerValue* coeffs = integer_lp_coeffs_.data();
  glop::ColIndex* cols = integer_lp_cols_.data();

  // We only recompute the column scaling factors from scratch if the LP size
  // changed a lot since the last time we did so. Otherwise, we keep them and
  // just equilibrate the rows. This way, the scaled version of the rows that
  // did not change is exactly the same as before, which allows the simplex to
  // transfer more information (like the dual edge norms) between consecutive
  // solves. This is also what most MIP solvers do when they add cuts.
  const double infinity = std::numeric_limits<double>::infinity();
  const auto& old_row_of_row = constraint_manager_.OldLpRowOfLpRow();
  lp_scaling_is_incremental_ =
      col_factors_.size() == num_cols && col_max_.size() == num_cols &&
      old_row_of_row.size() == num_rows && !row_factors_.empty() &&
      num_rows_at_last_full_scaling_ > 0 &&
      num_rows <= 2 * num_rows_at_last_full_scaling_ &&
      2 * num_rows >= num_rows_at_last_full_scaling_;
  if (lp_scaling_is_incremental_) {
    std::vector<double> new_row_factors(num_rows, 1.0);
    const double* col_factors = col_factors_.data();
    const double* col_max = col_max_.data();
    const double max_allowed_ratio =
        std::max(1e4, 2.0 * max_row_ratio_at_last_full_scaling_);
    for (int row = 0; row < num_rows; ++row) {
      const glop::RowIndex old_row = old_row_of_row[row];
      if (old_row != glop::kInvalidRow &&
          old_row.value() < row_factors_.size()) {
        new_row_factors[row] = row_factors_[old_row.value()];
        continue;
      }
      double max_scaled = 0.0;
      double min_scaled = infinity;
      const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
      for (int i = 0; i < ct.num_terms; ++i) {
        const int index = ct.start_in_buffer + i;
        const int col = cols[index].value();
        if (col_max[col] == 0.0) {
          lp_scaling_is_incremental_ = false;
          break;
        }
        const double coeff = static_cast<double>(coeffs[index].value());
        const double scaled = col_factors[col] * std::abs(coeff);
        max_scaled = std::max(max_scaled, scaled);
        min_scaled = std::min(min_scaled, scaled);
      }
      if (!lp_scaling_is_incremental_) break;
      if (ct.num_terms == 0) continue;
      if (max_scaled > max_allowed_ratio * min_scaled) {
        lp_scaling_is_incremental_ = false;
        break;
      }
      new_row_factors[row] = 1.0 / max_scaled;
    }
    if (lp_scaling_is_incremental_) {
      row_factors_ = std::move(new_row_factors);
      return;
    }
  }
  num_rows_at_last_full_scaling_ = num_rows;

  // Assign vectors.
  row_factors_.assign(num_rows, 1.0);
  double* row_factors = row_factors_.data();
  col_factors_.assign(num_cols, 1.0);
  double* col_factors = col_factors_.data();

  col_min_.assign(num_cols, infinity);
  col_max_.assign(num_cols, 0.0);
  double* col_min = col_min_.data();
  double* col_max = col_max_.data();

  for (int i = 0; i < 4; ++i) {
    // Scale row geometrically.
    for (int row = 0; row < num_rows; ++row) {
      double min_scaled = +infinity;
      double max_scaled = 0.0;
      const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
      for (int i = 0; i < ct.num_terms; ++i) {
        const int index = ct.start_in_buffer + i;
        const int col = cols[index].value();
        const double coeff = static_cast<double>(coeffs[index].value());
        const double scaled_magnitude = col_factors[col] * std::abs(coeff);
        min_scaled = std::min(min_scaled, scaled_magnitude);
        max_scaled = std::max(max_scaled, scaled_magnitude);
      }

      if (ct.num_terms == 0) continue;
      const Fractional factor(std::sqrt(max_scaled * min_scaled));
      row_factors[row] = 1.0 / factor;
    }

    // Scale columns geometrically.
    for (int row = 0; row < num_rows; ++row) {
      const double row_factor = row_factors[row];
      const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
      for (int i = 0; i < ct.num_terms; ++i) {
        const int index = ct.start_in_buffer + i;
        const int col = cols[index].value();
        const double coeff = static_cast<double>(coeffs[index].value());
        const double scaled_magnitude = row_factor * std::abs(coeff);
        col_min[col] = std::min(col_min[col], scaled_magnitude);
        col_max[col] = std::max(col_max[col], scaled_magnitude);
      }
    }
    for (int col = 0; col < num_cols; ++col) {
      if (col_min[col] == infinity) continue;  // Empty.
      col_factors[col] = 1.0 / std::sqrt(col_min[col] * col_max[col]);

      // Reset, in case we have many fixed variable, faster than assign again.
      col_min[col] = infinity;
      col_max[col] = 0;
    }
  }

  // Now we equilibrate (i.e. just divide by the max) the row
  max_row_ratio_at_last_full_scaling_ = 1.0;
  for (int row = 0; row < num_rows; ++row) {
    double max_scaled = 0.0;
    double min_scaled = infinity;
    const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
    for (int i = 0; i < ct.num_terms; ++i) {
      const int index = ct.start_in_buffer + i;
      const int col = cols[index].value();
      const double coeff = static_cast<double>(coeffs[index].value());
      const double scaled_magnitude = col_factors[col] * std::abs(coeff);
      max_scaled = std::max(max_scaled, scaled_magnitude);
      min_scaled = std::min(min_scaled, scaled_magnitude);
    }
    if (ct.num_terms == 0) continue;
    row_factors[row] = 1.0 / max_scaled;
    if (min_scaled > 0.0) {
      max_row_ratio_at_last_full_scaling_ = std::max(
          max_row_ratio_at_last_full_scaling_, max_scaled / min_scaled);
    }
  }

  // And finally the columns.
  for (int row = 0; row < num_rows; ++row) {
    const double row_factor = row_factors[row];
    const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
    for (int i = 0; i < ct.num_terms; ++i) {
      const int index = ct.start_in_buffer + i;
      const int col = cols[index].value();
      const double coeff = static_cast<double>(coeffs[index].value());
      const double scaled_magnitude = row_factor * std::abs(coeff);
      col_max[col] = std::max(col_max[col], scaled_magnitude);
    }
  }
  for (int col = 0; col < num_cols; ++col) {
    if (col_max[col] == 0) continue;  // Empty.
    col_factors[col] = 1.0 / col_max[col];
  }
}

void LinearProgrammingConstraint::FillLpData() {
  const int num_rows = integer_lp_.size();
  const int num_cols = integer_variables_.size();
  DeterministicTimer2<{.scale1 = 1.5e-08, .scale2 = 3.9e-08}> timer(
      time_limit_, num_cols, integer_lp_cols_.size());
  IntegerValue* coeffs = integer_lp_coeffs_.data();
  glop::ColIndex* cols = integer_lp_cols_.data();
  double* row_factors = row_factors_.data();
  double* col_factors = col_factors_.data();

  // Now fill the transposed matrix
  glop::CompactSparseMatrix* data = simplex_.MutableTransposedMatrixWithSlack();
  data->Reset(glop::RowIndex(num_cols + num_rows));
  data->Reserve(glop::ColIndex(num_rows),
                glop::EntryIndex(integer_lp_cols_.size() + num_rows));
  for (int row = 0; row < num_rows; ++row) {
    const LinearConstraintInternal& ct = integer_lp_[RowIndex(row)];
    const double row_factor = row_factors[row];
    for (int i = 0; i < ct.num_terms; ++i) {
      const int index = ct.start_in_buffer + i;
      const int col = cols[index].value();
      const double coeff = static_cast<double>(coeffs[index].value());
      const double scaled_coeff = row_factor * col_factors[col] * coeff;
      data->AddEntryToCurrentColumn(RowIndex(col), scaled_coeff);
    }

    // Add slack.
    data->AddEntryToCurrentColumn(RowIndex(num_cols + row), 1.0);

    // Close column.
    data->CloseCurrentColumn();
  }
  DCHECK_EQ(data->num_cols(), integer_lp_.size());

  // Fill and scale the objective.
  const glop::ColIndex num_cols_with_slacks(num_rows + num_cols);
  obj_with_slack_.assign(num_cols_with_slacks, 0.0);
  for (const auto [col, value] : integer_objective_) {
    obj_with_slack_[col] = ToDouble(value) * col_factors[col.value()];
  }

  // Fill and scale the bounds.
  simplex_.MutableLowerBounds()->resize(num_cols_with_slacks);
  simplex_.MutableUpperBounds()->resize(num_cols_with_slacks);
  Fractional* lb_with_slack = simplex_.MutableLowerBounds()->data();
  Fractional* ub_with_slack = simplex_.MutableUpperBounds()->data();
  const double infinity = std::numeric_limits<double>::infinity();
  for (int row = 0; row < integer_lp_.size(); ++row) {
    const LinearConstraintInternal& ct = integer_lp_[glop::RowIndex(row)];

    // TODO(user): Using trivial bound might be good for things like
    // sum bool <= 1 since setting the slack in [0, 1] can lead to bound flip in
    // the simplex. However if the bound is large, maybe it makes more sense to
    // use +/- infinity.
    const double factor = row_factors[row];
    lb_with_slack[num_cols + row] =
        ct.ub_is_trivial ? -infinity : ToDouble(-ct.ub) * factor;
    ub_with_slack[num_cols + row] =
        ct.lb_is_trivial ? +infinity : ToDouble(-ct.lb) * factor;
  }

  // We scale the LP using the level zero bounds that we later override
  // with the current ones.
  //
  // TODO(user): As part of the scaling, we may also want to shift the initial
  // variable bounds so that each variable contains the value zero in its
  // domain. Maybe just once and for all at the beginning.
  const int num_vars = integer_variables_.size();
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable cp_var = integer_variables_[i];
    const double factor = 1.0 / col_factors[i];
    lb_with_slack[i] =
        ToDouble(integer_trail_->LevelZeroLowerBound(cp_var)) * factor;
    ub_with_slack[i] =
        ToDouble(integer_trail_->LevelZeroUpperBound(cp_var)) * factor;
  }
}

void LinearProgrammingConstraint::FillReducedCostReasonIn(
    const glop::DenseRow& reduced_costs,
    std::vector<IntegerLiteral>* integer_reason) {
  integer_reason->clear();
  const int num_vars = integer_variables_.size();
  for (int i = 0; i < num_vars; i++) {
    const double rc = reduced_costs[glop::ColIndex(i)];
    if (rc > kLpEpsilon) {
      integer_reason->push_back(
          integer_trail_->LowerBoundAsLiteral(integer_variables_[i]));
    } else if (rc < -kLpEpsilon) {
      integer_reason->push_back(
          integer_trail_->UpperBoundAsLiteral(integer_variables_[i]));
    }
  }

  integer_trail_->RemoveLevelZeroBounds(integer_reason);
}

void LinearProgrammingConstraint::SetLevel(int level) {
  // Get rid of all optimal constraints each time we go back to level zero.
  if (level == 0) rev_optimal_constraints_size_ = 0;
  optimal_constraints_.resize(rev_optimal_constraints_size_);
  cumulative_optimal_constraint_sizes_.resize(rev_optimal_constraints_size_);
  if (lp_solution_is_set_ && level < lp_solution_level_) {
    lp_solution_is_set_ = false;
  }

  if (level < previous_level_) {
    lp_at_optimal_ = false;
    lp_objective_lower_bound_ = -std::numeric_limits<double>::infinity();
  }
  previous_level_ = level;

  // Special case for level zero, we "reload" any previously known optimal
  // solution from that level.
  //
  // TODO(user): Keep all optimal solutions in the current branch?
  // TODO(user): Still try to add cuts/constraints though!
  // TODO(user): Reload the basis? This might cause issue with the basis
  // saving/loading code in lb_tree_search.
  if (level == 0 && !lp_solution_is_set_ && !level_zero_lp_solution_.empty()) {
    lp_solution_is_set_ = true;
    lp_solution_ = level_zero_lp_solution_;
    lp_solution_level_ = 0;
    // Add the fixed variables. They might have been skipped when we did the
    // linear relaxation of the model, but cut generators expect all variables
    // to have an LP value.
    if (expanded_lp_solution_.size() < integer_trail_->NumIntegerVariables()) {
      expanded_lp_solution_.resize(integer_trail_->NumIntegerVariables());
    }
    for (IntegerVariable i(0); i < integer_trail_->NumIntegerVariables(); ++i) {
      if (integer_trail_->IsFixed(i)) {
        expanded_lp_solution_[i] = ToDouble(integer_trail_->LowerBound(i));
      }
    }
    for (int i = 0; i < lp_solution_.size(); i++) {
      const IntegerVariable var = extended_integer_variables_[i];
      expanded_lp_solution_[var] = lp_solution_[i];
      expanded_lp_solution_[NegationOf(var)] = -lp_solution_[i];
    }
  }
}

void LinearProgrammingConstraint::AddCutGenerator(CutGenerator generator) {
  cut_generators_.push_back(std::move(generator));
}

bool LinearProgrammingConstraint::OptimalConstraintsUseTooMuchMemory() const {
  if (cumulative_optimal_constraint_sizes_.empty()) return false;

  // If we have a really deep branch, with a lot of LP explanation constraints,
  // we could take a quadratic amount of memory: O(num_var) per number of
  // propagation in that branch. To avoid that, once the memory starts to be
  // over a few GB, we only propagate from time to time. This way we do not need
  // to keep that many constraints around.
  //
  // Note that 100 Millions int32_t variables, with the int128 coefficients and
  // extra propagation vector is already a few GB.
  const double current_size =
      static_cast<double>(cumulative_optimal_constraint_sizes_.back());
  const double low_limit = 1e7;
  if (current_size <= low_limit) return false;

  // The relative limit below is not enough on its own: in very deep branches
  // the integer trail itself is huge, so the memory used by the explanations
  // kept growing linearly with time (e.g. tens of GB after a few minutes on
  // cost266-UUE with 32 workers, mostly in workers that almost never
  // backtrack). So we also use an absolute limit of about 1-2 GB per LP.
  const double high_limit = 1e8;
  if (current_size > high_limit) return true;

  // We only propagate if we use less than 100 times the number of current
  // integer literal enqueued.
  const double num_enqueues = static_cast<double>(integer_trail_->Index());
  return (current_size - low_limit) > 100 * num_enqueues;
}

bool LinearProgrammingConstraint::IncrementalPropagate(
    absl::Span<const int> watch_indices) {
  if (!enabled_) return true;
  if (OptimalConstraintsUseTooMuchMemory()) return true;

  if (!lp_solution_is_set_ || num_force_lp_call_on_next_propagate_ > 0) {
    return Propagate();
  }

  // At level zero, if there is still a chance to add cuts or lazy constraints,
  // we re-run the LP.
  //
  // TODO(user): I am not sure this does anything anymore because of
  // AlwaysCallAtLevelZero() that might bypass IncrementalPropagate() completely
  // if no variables changed.
  if (trail_->CurrentDecisionLevel() == 0 && !lp_at_level_zero_is_final_) {
    return Propagate();
  }

  // Check whether the change breaks the current LP solution. If it does, call
  // Propagate() on the current LP.
  for (const int index : watch_indices) {
    const double lb =
        ToDouble(integer_trail_->LowerBound(integer_variables_[index]));
    const double ub =
        ToDouble(integer_trail_->UpperBound(integer_variables_[index]));
    const double value = lp_solution_[index];
    if (value < lb - kCpEpsilon || value > ub + kCpEpsilon) {
      return Propagate();
    }
  }

  // TODO(user): The saved lp solution is still valid given the current variable
  // bounds, so the LP optimal didn't change. However we might still want to add
  // new cuts or new lazy constraints?
  //
  // TODO(user): Propagate the last optimal_constraint? Note that we need
  // to be careful since the reversible int in IntegerSumLE are not registered.
  // However, because we delete "optimalconstraints" on backtrack, we might not
  // care.
  //
  // Remark: Note that if we do the sequence SetBasis() / Propagate() /
  // GetAndSaveBasis() and we are in the case where the solution is still
  // optimal, we should get the basis from when the lp solution was set which
  // should be what we want. Even if we set garbage during SetBasis() it should
  // be ignored. TODO(user): We might still have problem at level zero.
  return true;
}

glop::Fractional LinearProgrammingConstraint::GetVariableValueAtCpScale(
    glop::ColIndex var) {
  return scaler_.UnscaleVariableValue(var, simplex_.GetVariableValue(var));
}

double LinearProgrammingConstraint::GetSolutionValue(
    IntegerVariable variable) const {
  return lp_solution_[mirror_lp_variable_[variable].value()];
}

void LinearProgrammingConstraint::UpdateBoundsOfLpVariables() {
  const int num_vars = integer_variables_.size();
  Fractional* lb_with_slack = simplex_.MutableLowerBounds()->data();
  Fractional* ub_with_slack = simplex_.MutableUpperBounds()->data();
  DeterministicTimer<{.scale = 8.0e-09, .offset = 3.3e-07}> timer(time_limit_,
                                                                  num_vars);
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable cp_var = integer_variables_[i];
    const double lb =
        static_cast<double>(integer_trail_->LowerBound(cp_var).value());
    const double ub =
        static_cast<double>(integer_trail_->UpperBound(cp_var).value());
    const double factor = scaler_.VariableScalingFactor(glop::ColIndex(i));
    lb_with_slack[i] = lb * factor;
    ub_with_slack[i] = ub * factor;
  }
}

void SharedRootLpBasis::NotifyPrimalDone() {
  absl::MutexLock lock(mutex_);
  primal_done_ = true;
  for (const Entry& entry : bases_) {
    primal_basis_available_[entry.has_symmetry].store(true);
  }
}

void SharedRootLpBasis::AddBasis(bool has_symmetry, bool all_components_optimal,
                                 std::vector<IntegerVariable> vars,
                                 std::vector<size_t> row_hashes,
                                 glop::BasisState state) {
  {
    absl::MutexLock lock(mutex_);
    bases_.push_back(Entry{has_symmetry, std::move(vars), std::move(row_hashes),
                           std::move(state)});
  }
  if (all_components_optimal) {
    primal_basis_available_[has_symmetry].store(true);
  }
}

std::optional<glop::BasisState> SharedRootLpBasis::GetBasis(
    bool has_symmetry, absl::Span<const IntegerVariable> vars,
    absl::Span<const size_t> row_hashes) const {
  if (!HasBasis(has_symmetry)) return std::nullopt;
  absl::MutexLock lock(mutex_);
  for (const Entry& entry : bases_) {
    if (entry.has_symmetry == has_symmetry && entry.vars == vars &&
        entry.row_hashes == row_hashes) {
      return entry.state;
    }
  }
  return std::nullopt;
}

std::vector<size_t> LinearProgrammingConstraint::CurrentLpRowHashes() const {
  const auto& all_constraints = constraint_manager_.AllConstraints();
  const auto& lp_constraints = constraint_manager_.LpConstraints();
  std::vector<size_t> hashes;
  hashes.reserve(lp_constraints.size());
  for (const auto index : lp_constraints) {
    hashes.push_back(all_constraints[index].hash);
  }
  return hashes;
}

bool LinearProgrammingConstraint::MaybeLoadSharedRootBasis() {
  if (shared_root_basis_ == nullptr) return false;
  const std::optional<glop::BasisState> shared_state =
      shared_root_basis_->GetBasis(symmetrizer_->HasSymmetry(),
                                   integer_variables_, CurrentLpRowHashes());
  if (!shared_state.has_value()) return false;
  has_loaded_shared_basis_ = true;
  LoadBasisState(*shared_state);
  shared_stats_->AddStats(
      {{"LinearProgrammingConstraint/num_shared_root_basis_loaded", 1}});
  VLOG(1) << model_->Name() << " loaded shared primal root basis ("
          << integer_lp_.size() << " rows, " << integer_variables_.size()
          << " cols).";
  return true;
}

bool LinearProgrammingConstraint::SolveLp() {
  pending_continuous_completion_ = false;
  const int level = trail_->CurrentDecisionLevel();
  if (level == 0) {
    lp_at_level_zero_is_final_ = false;
  }

  const bool has_sym = symmetrizer_->HasSymmetry();
  const bool is_full_dual_worker = !use_primal_simplex_ &&
                                   shared_root_basis_ != nullptr &&
                                   parameters_.linearization_level() >= 2 &&
                                   !parameters_.add_lp_constraints_lazily();
  const bool can_use_shared_basis =
      is_full_dual_worker && !has_loaded_shared_basis_ && level == 0 &&
      num_lp_changes_ == 0 && !integer_lp_.empty();
  if (can_use_shared_basis && shared_root_basis_->HasBasis(has_sym)) {
    MaybeLoadSharedRootBasis();
  }

  const double factor =
      scaler_.ObjectiveScalingFactor() * scaler_.BoundsScalingFactor();
  const double unscaling_factor = 1.0 / factor;
  const double offset_before_unscaling =
      ToDouble(integer_objective_offset_) * factor;
  auto status = [&]() {
    if (can_use_shared_basis && !has_loaded_shared_basis_ && !lp_at_optimal_ &&
        time_limit_->SecondaryExternalBooleanAsLimit() == nullptr &&
        !shared_root_basis_->PrimalDone()) {
      TimeLimit simplex_time_limit;
      simplex_time_limit.MergeWithGlobalTimeLimit(time_limit_);
      shared_root_basis_->RegisterPrimalBasisAsLimit(has_sym,
                                                     &simplex_time_limit);
      ScopedDeterministicTimeAccounting dtime_accounting(time_limit_,
                                                         &simplex_time_limit);
      auto first_status = simplex_.MinimizeFromTransposedMatrixWithSlack(
          obj_with_slack_, unscaling_factor, offset_before_unscaling,
          simplex_time_limit);
      dtime_accounting.AccountNow();
      if (!first_status.Is<glop::SolveStatus::Optimal>() &&
          shared_root_basis_->HasBasis(has_sym) &&
          !time_limit_->LimitReached()) {
        total_num_simplex_iterations_ += simplex_.GetNumberOfIterations();
        // If no matching basis exists for this component (e.g., multi-component
        // LP where primal solved another component), avoid retrying and resume
        // the interrupted dual solve.
        if (!MaybeLoadSharedRootBasis()) {
          has_loaded_shared_basis_ = true;
        }
        return simplex_.MinimizeFromTransposedMatrixWithSlack(
            obj_with_slack_, unscaling_factor, offset_before_unscaling,
            *time_limit_);
      }
      return first_status;
    }
    return simplex_.MinimizeFromTransposedMatrixWithSlack(
        obj_with_slack_, unscaling_factor, offset_before_unscaling,
        *time_limit_);
  }();
  DCHECK_EQ(simplex_.GetProblemNumRows(), integer_lp_.size());

  // Let's resolve from scratch if we encounter an error.
  if (status.Is<glop::SolveStatus::Abnormal>()) {
    VLOG(2) << "The LP solver returned " << status
            << ", resolving from scratch";
    simplex_.ClearStateForNextSolve();
    status = simplex_.MinimizeFromTransposedMatrixWithSlack(
        obj_with_slack_, unscaling_factor, offset_before_unscaling,
        *time_limit_);
  }

  state_ = simplex_.GetState();
  total_num_simplex_iterations_ += simplex_.GetNumberOfIterations();
  if (status.Is<glop::SolveStatus::Abnormal>()) {
    VLOG(2) << "The LP solver encountered an error: " << status;
    simplex_.ClearStateForNextSolve();
    return false;
  }
  average_degeneracy_.AddData(CalculateDegeneracy());
  if (average_degeneracy_.CurrentAverage() >= 1000.0) {
    VLOG(2) << "High average degeneracy: "
            << average_degeneracy_.CurrentAverage();
  }

  const int status_as_int = static_cast<int>(status.problem_status());
  if (status_as_int >= num_solves_by_status_.size()) {
    num_solves_by_status_.resize(status_as_int + 1);
  }
  num_solves_++;
  num_solves_by_status_[status_as_int]++;
  VLOG(2) << DimensionString() << " lvl:" << trail_->CurrentDecisionLevel()
          << " " << status << " iter:" << simplex_.GetNumberOfIterations()
          << " obj:" << simplex_.GetObjectiveValue() << " scaled:"
          << objective_definition_->ScaleObjective(
                 simplex_.GetObjectiveValue());

  if (status.Is<glop::SolveStatus::Optimal>() ||
      status.Is<glop::SolveStatus::DualFeasible>()) {
    lp_objective_lower_bound_ = simplex_.GetObjectiveValue();
  }
  lp_at_optimal_ = status.Is<glop::SolveStatus::Optimal>();
  if (lp_at_optimal_) {
    has_loaded_shared_basis_ = true;
    if (level == 0 && shared_root_basis_ != nullptr && !integer_lp_.empty()) {
      const auto* lps = model_->Get<LinearProgrammingConstraintCollection>();
      const bool all_components_optimal =
          lps != nullptr &&
          absl::c_all_of(*lps, [](const LinearProgrammingConstraint* lp) {
            return lp->AtOptimal();
          });
      if (use_primal_simplex_ && parameters_.linearization_level() >= 2 &&
          !parameters_.add_lp_constraints_lazily()) {
        if (all_components_optimal) {
          // Avoid letting a newly woken dual worker set DualSolvedRootLp() and
          // cut short post-solve LP completion, relaxation recording, or
          // level-zero bound export.
          shared_root_basis_->ClearDualSolvedAsLimit(time_limit_);
        }
        shared_root_basis_->AddBasis(has_sym, all_components_optimal,
                                     integer_variables_, CurrentLpRowHashes(),
                                     state_);
        shared_stats_->AddStats(
            {{"LinearProgrammingConstraint/num_shared_root_basis_added", 1}});
        VLOG(1) << model_->Name() << " shared optimal root basis ("
                << integer_lp_.size() << " rows, " << integer_variables_.size()
                << " cols) in " << simplex_.GetNumberOfIterations()
                << " iters.";
      } else if (is_full_dual_worker && all_components_optimal) {
        shared_root_basis_->NotifyDualSolvedRootLp();
      }
    }
  }

  // If stop_after_root_propagation() is true, we still copy whatever we have as
  // these values will be used for the local-branching lns heuristic.
  if (status.Is<glop::SolveStatus::Optimal>() ||
      parameters_.stop_after_root_propagation()) {
    lp_solution_is_set_ = true;
    lp_solution_level_ = trail_->CurrentDecisionLevel();
    const int num_vars = integer_variables_.size();
    const auto reduced_costs = simplex_.GetReducedCosts().const_view();
    {
      DeterministicTimer<{.scale = 2.1e-08, .offset = 1.7e-07}> timer(
          time_limit_, num_vars);
      for (int i = 0; i < num_vars; i++) {
        const glop::ColIndex col(i);
        const IntegerVariable var = integer_variables_[i];

        const glop::Fractional value = GetVariableValueAtCpScale(col);
        lp_solution_[i] = value;
        expanded_lp_solution_[var] = value;
        expanded_lp_solution_[NegationOf(var)] = -value;

        const glop::Fractional rc =
            scaler_.UnscaleReducedCost(col, reduced_costs[col]);
        lp_reduced_cost_[i] = rc;
        expanded_reduced_costs_[var] = rc;
        expanded_reduced_costs_[NegationOf(var)] = -rc;
      }
    }

    // Let's fix the result in case of symmetry since the variables in symmetry
    // are actually not part of the LP, they will just be at their bounds.
    {
      DeterministicTimer<{.scale = 4.4e-08}> timer(time_limit_);
      uint64_t orbit_vars = 0;
      for (const int orbit_index : orbit_indices_) {
        const IntegerVariable sum_var = symmetrizer_->OrbitSumVar(orbit_index);
        const double lp_value = expanded_lp_solution_[sum_var];
        const absl::Span<const IntegerVariable> orbit =
            symmetrizer_->Orbit(orbit_index);
        orbit_vars += orbit.size();

        // At level zero, we want to focus on the cuts, and we split the value
        // evenly across the whole orbit. However at positive level we don't do
        // cuts and we want values that make more sense to follow heuristically.
        // In particular, if the sum_var is at its lower/upper bounds, we want
        // the same for all variables from the orbit. This partially addresses
        // the TODO below.
        bool to_lower = false;
        bool to_upper = false;
        if (trail_->CurrentDecisionLevel() > 0) {
          const double lb =
              static_cast<double>(integer_trail_->LowerBound(sum_var).value());
          const double ub =
              static_cast<double>(integer_trail_->UpperBound(sum_var).value());
          if (std::abs(lp_value - lb) < 1e-2) {
            to_lower = true;
          } else if (std::abs(lp_value - ub) < 1e-2) {
            to_upper = true;
          }
        }

        // We assign sum / orbit_size to each variable.
        // This is still an LP optimal, but not necessarily a good heuristic.
        //
        // TODO(user): using sum / orbit_size is good for the cut generation
        // that might still use these variables, any violated cuts on the
        // original problem where all variables in the orbit have the same value
        // will result in a violated cut for the folded problem. However it is
        // probably not so good for the heuristics that use the LP values. In
        // particular it might result in LP values not even within the bounds of
        // the individual variable since as we branch, we don't have an
        // identical domain for all variables in an orbit. Maybe we can generate
        // two solution vectors, one for the cuts and one for the heuristics, or
        // we can add custom code to the cuts so that they don't depend on this.
        const double even_split = lp_value / static_cast<double>(orbit.size());

        // For the reduced costs, they are the same. There should be no
        // complication there.
        const double new_rc = expanded_reduced_costs_[sum_var];

        for (const IntegerVariable var : orbit) {
          const glop::ColIndex col = GetMirrorVariable(var);

          double new_value = even_split;
          if (to_lower) {
            new_value =
                static_cast<double>(integer_trail_->LowerBound(var).value());
          } else if (to_upper) {
            new_value =
                static_cast<double>(integer_trail_->UpperBound(var).value());
          }

          lp_solution_[col.value()] = new_value;
          expanded_lp_solution_[var] = new_value;
          expanded_lp_solution_[NegationOf(var)] = -new_value;

          lp_reduced_cost_[col.value()] = new_rc;
          expanded_reduced_costs_[var] = new_rc;
          expanded_reduced_costs_[NegationOf(var)] = -new_rc;
        }
      }
      timer.Advance(orbit_vars);
    }

    // Similarly, the variables substituted by equivalent ones have empty
    // columns, so we need to fill their values from their representative.
    FillLpValuesOfSubstitutedVariables();

    // Compute integrality. When continuous-like variables are present alongside
    // discrete ones, consider the LP solution integer as soon as all discrete
    // variables are integer so we still try basic rounding and completion.
    // Track all_discrete_vars_integer separately so pure-continuous LPs (e.g.
    // LNS subproblems with all discrete vars fixed) also try rounding and
    // completion without changing SolutionIsInteger() branching behavior.
    lp_solution_is_integer_ = true;
    bool all_vars_integer = true;
    bool all_discrete_vars_integer = true;
    const bool has_discrete_cols = num_continuous_cols_ < lp_solution_.size();
    {
      int num_checked = 0;
      DeterministicTimer<{.scale = 2.6e-09}> timer(time_limit_);
      for (int i = 0; i < lp_solution_.size(); ++i) {
        ++num_checked;
        const double value = lp_solution_[i];
        if (std::abs(value - std::round(value)) > kCpEpsilon) {
          all_vars_integer = false;
          const bool is_continuous =
              i < is_continuous_col_.size() && is_continuous_col_[i];
          if (!is_continuous) {
            all_discrete_vars_integer = false;
            lp_solution_is_integer_ = false;
            break;
          }
          if (!has_discrete_cols) {
            lp_solution_is_integer_ = false;
          }
        }
      }
      timer.Advance(num_checked);
    }

    // When we have an integer solution, it can be way faster to just check
    // feasibility and report it rather than branching one variable at a
    // time and propagating until we get to the solution.
    //
    // And also sometimes, we don't even do the branching! like in
    // lb_tree_search or even probing.
    const bool check_integer_solution =
        integer_solution_are_likely_feasible_ &&
        (all_vars_integer || num_infeasible_continuous_rounding_ < 100);
    if (parameters_.exploit_integer_lp_solution() &&
        !parameters_.enumerate_all_solutions() && all_discrete_vars_integer &&
        check_integer_solution && cp_model_mapping_->ModelProto() != nullptr) {
      const int num_proto_vars = cp_model_mapping_->NumProtoVariables();
      absl::Span<const IntegerVariable> proto_vars =
          cp_model_mapping_->GetVariableMapping();
      std::vector<int64_t> solution(num_proto_vars, 0);
      for (int i = 0; i < num_proto_vars; ++i) {
        const IntegerVariable var = proto_vars[i];
        CHECK_NE(var, kNoIntegerVariable);
        if (integer_trail_->IsFixed(var)) {
          solution[i] = integer_trail_->LowerBound(var).value();
        } else {
          solution[i] = std::clamp<int64_t>(
              SafeDoubleToInt64(std::round(expanded_lp_solution_[var])),
              integer_trail_->LowerBound(var).value(),
              integer_trail_->UpperBound(var).value());
        }
      }
      // SolutionIsFeasible() does not check assumptions. An integral LP
      // solution can satisfy the constraints by disabling assumed enforcement
      // literals.
      const CpModelProto& model_proto = *cp_model_mapping_->ModelProto();
      bool meets_assumptions = true;
      for (const int ref : model_proto.assumptions()) {
        if (solution[PositiveRef(ref)] != (RefIsPositive(ref) ? 1 : 0)) {
          meets_assumptions = false;
          break;
        }
      }
      if (meets_assumptions && SolutionIsFeasible(model_proto, solution)) {
        // TODO(user): Shall we report all such solution? hopefully there
        // shouldn't be too many.
        //
        // TODO(user): This should be the best reachable solution in that
        // subtree, so we should likely backtrack right away.
        if (!all_vars_integer) num_infeasible_continuous_rounding_ = 0;
        shared_response_manager_->NewSolution(
            solution, absl::StrCat(model_->Name(), " (lp)"), model_);
      } else if (!all_vars_integer) {
        // When discrete variables are integer but basic rounding of continuous
        // variables is not immediately feasible, hand the discrete values to
        // RINS/RENS before a feasible solution exists so LNS can try to
        // complete the continuous variables without starving rins_lp later.
        if (incomplete_solutions_ != nullptr &&
            !shared_response_manager_->HasFeasibleSolution() &&
            num_pushed_incomplete_solutions_ < 100) {
          const auto* continuous = model_->Get<ContinuousVariables>();
          std::vector<double> incomplete(
              num_proto_vars, std::numeric_limits<double>::infinity());
          for (int i = 0; i < num_proto_vars; ++i) {
            const IntegerVariable var = proto_vars[i];
            if (continuous != nullptr && continuous->IsContinuous(var)) {
              continue;
            }
            incomplete[i] = static_cast<double>(solution[i]);
          }
          const size_t hash = absl::HashOf(incomplete);
          if (hash != last_incomplete_solution_hash_) {
            last_incomplete_solution_hash_ = hash;
            ++num_pushed_incomplete_solutions_;
            incomplete_solutions_->AddSolution(incomplete);
          }
        }
        ++num_infeasible_continuous_rounding_;
        if (num_continuous_cols_ > 0) {
          pending_continuous_completion_ = true;
        }
      } else {
        // We disable this if our integer solutions do not seem to be feasible.
        // TODO(user): find better heuristic?
        if (++num_infeasible_integer_lp_solutions_ > 100) {
          integer_solution_are_likely_feasible_ = false;
        }
      }
    }

    if (lp_solution_level_ == 0) {
      level_zero_lp_solution_ = lp_solution_;
    }
  }

  return true;
}

bool ContinuousLpCompleter::Init(absl::Span<const IntegerVariable> vars,
                                 const std::vector<bool>& is_continuous,
                                 absl::Span<const double> lp_values,
                                 const IntegerTrail& integer_trail,
                                 std::optional<size_t>& last_discrete_hash) {
  num_cols_ = vars.size();
  if (num_cols_ == 0 || num_cols_ >= 50'000 || lp_values.size() < num_cols_) {
    return false;
  }

  lp_col_of_col_.assign(num_cols_, glop::kInvalidCol);
  discrete_values_.assign(num_cols_, IntegerValue(0));
  col_lb_.clear();
  col_ub_.clear();
  nudged_rows_.clear();
  exact_rows_.clear();
  lp_.Clear();
  std::vector<int64_t> discrete_key;

  for (int c = 0; c < num_cols_; ++c) {
    const IntegerVariable var = vars[c];
    const IntegerValue lb = integer_trail.LowerBound(var);
    const IntegerValue ub = integer_trail.UpperBound(var);
    const bool is_unfixed_continuous =
        c < is_continuous.size() && is_continuous[c] && lb < ub;
    if (is_unfixed_continuous) {
      lp_col_of_col_[c] = glop::ColIndex(col_lb_.size());
      col_lb_.push_back(lb);
      col_ub_.push_back(ub);
    } else {
      const IntegerValue val =
          lb == ub ? lb
                   : IntegerValue(std::clamp<int64_t>(
                         SafeDoubleToInt64(std::round(lp_values[c])),
                         lb.value(), ub.value()));
      discrete_values_[c] = val;
      discrete_key.push_back(val.value());
    }
  }
  if (col_lb_.empty()) return false;

  const size_t hash = absl::HashOf(discrete_key);
  if (hash == last_discrete_hash) return false;
  last_discrete_hash = hash;

  for (int k = 0; k < col_lb_.size(); ++k) {
    lp_.CreateNewVariable();
  }
  return true;
}

bool ContinuousLpCompleter::AddConstraint(
    IntegerValue lb, IntegerValue ub, bool lb_is_trivial, bool ub_is_trivial,
    absl::Span<const std::pair<glop::ColIndex, IntegerValue>> terms) {
  if (lb_is_trivial && ub_is_trivial) return true;

  IntegerValue discrete_activity(0);
  double continuous_l1_norm = 0.0;
  continuous_terms_.clear();
  for (const auto [col, coeff] : terms) {
    if (coeff == 0) continue;
    const int c = col.value();
    DCHECK_GE(c, 0);
    DCHECK_LT(c, num_cols_);
    const glop::ColIndex lp_col = lp_col_of_col_[c];
    if (lp_col != glop::kInvalidCol) {
      continuous_terms_.push_back({lp_col, coeff});
      continuous_l1_norm += std::abs(ToDouble(coeff));
    } else {
      discrete_activity += coeff * discrete_values_[c];
    }
  }

  if (continuous_terms_.empty()) {
    return (lb_is_trivial || discrete_activity >= lb) &&
           (ub_is_trivial || discrete_activity <= ub);
  }

  const IntegerValue remaining_lb =
      lb_is_trivial ? kMinIntegerValue : lb - discrete_activity;
  const IntegerValue remaining_ub =
      ub_is_trivial ? kMaxIntegerValue : ub - discrete_activity;
  if (!lb_is_trivial && !ub_is_trivial && remaining_lb > remaining_ub) {
    return false;
  }

  if (continuous_terms_.size() == 1) {
    const int k = continuous_terms_[0].first.value();
    const IntegerValue coeff = continuous_terms_[0].second;
    if (coeff > 0) {
      if (!lb_is_trivial) {
        col_lb_[k] = std::max(col_lb_[k], CeilRatio(remaining_lb, coeff));
      }
      if (!ub_is_trivial) {
        col_ub_[k] = std::min(col_ub_[k], FloorRatio(remaining_ub, coeff));
      }
    } else {
      if (!ub_is_trivial) {
        col_lb_[k] = std::max(col_lb_[k], CeilRatio(-remaining_ub, -coeff));
      }
      if (!lb_is_trivial) {
        col_ub_[k] = std::min(col_ub_[k], FloorRatio(-remaining_lb, -coeff));
      }
    }
    return col_lb_[k] <= col_ub_[k];
  }

  const double original_lb = lb_is_trivial
                                 ? -glop::kInfinity
                                 : static_cast<double>(remaining_lb.value());
  const double original_ub = ub_is_trivial
                                 ? glop::kInfinity
                                 : static_cast<double>(remaining_ub.value());

  double nudged_lb = original_lb;
  double nudged_ub = original_ub;
  if (original_lb < original_ub) {
    // Tighten inequalities and narrow epsilon-equalities inward by
    // 0.5 * continuous_l1_norm (without crossing 0) so rounding continuous
    // variables to the nearest integer stays inside [original_lb, original_ub].
    // On wide constraints, also include a small relative tolerance margin so
    // Glop's primal feasibility tolerance does not leave large scaled
    // activities slightly outside exact bounds.
    const double bound_scale =
        std::max(lb_is_trivial ? 0.0 : std::abs(original_lb),
                 ub_is_trivial ? 0.0 : std::abs(original_ub));
    double margin = 0.5 * continuous_l1_norm + 1e-7 * bound_scale;
    if (!lb_is_trivial && !ub_is_trivial) {
      // Leave at least 10% of the width on two-sided constraints so
      // discretization discrepancies in epsilon-equality cycles stay feasible.
      margin = std::min(margin, 0.45 * (original_ub - original_lb));
    }
    if (!lb_is_trivial && original_lb != 0.0) {
      nudged_lb += margin;
      if (original_lb < 0.0 && nudged_lb > 0.0) nudged_lb = 0.0;
    }
    if (!ub_is_trivial && original_ub != 0.0) {
      nudged_ub -= margin;
      if (original_ub > 0.0 && nudged_ub < 0.0) nudged_ub = 0.0;
    }
  }

  const glop::RowIndex row = lp_.CreateNewConstraint();
  ExactRow exact_row{
      .lb = remaining_lb.value(),
      .ub = remaining_ub.value(),
      .lb_trivial = lb_is_trivial,
      .ub_trivial = ub_is_trivial,
  };
  exact_row.terms.reserve(continuous_terms_.size());
  for (const auto [lp_col, coeff] : continuous_terms_) {
    lp_.SetCoefficient(row, lp_col, ToDouble(coeff));
    exact_row.terms.push_back({lp_col.value(), coeff.value()});
  }
  exact_rows_.push_back(std::move(exact_row));
  lp_.SetConstraintBounds(row, nudged_lb, nudged_ub);
  if (nudged_lb != original_lb || nudged_ub != original_ub) {
    nudged_rows_.push_back({row, original_lb, original_ub});
  }
  return true;
}

int ContinuousLpCompleter::RepairRoundedSolution(
    std::vector<int64_t>* continuous_values) const {
  const int num_rows = exact_rows_.size();
  const int num_continuous_cols = continuous_values->size();
  if (num_rows == 0 || num_continuous_cols == 0) return 0;

  const auto is_row_violated = [&](int r, int64_t activity) {
    const ExactRow& row = exact_rows_[r];
    return (!row.lb_trivial && activity < row.lb) ||
           (!row.ub_trivial && activity > row.ub);
  };

  std::vector<int64_t> row_activity(num_rows, 0);
  int num_violated = 0;
  for (int r = 0; r < num_rows; ++r) {
    int64_t activity = 0;
    for (const auto [k, coeff] : exact_rows_[r].terms) {
      activity += coeff * (*continuous_values)[k];
    }
    row_activity[r] = activity;
    if (is_row_violated(r, activity)) ++num_violated;
  }
  if (num_violated == 0) return 0;

  std::vector<std::vector<std::pair<int, int64_t>>> col_to_rows(
      num_continuous_cols);
  for (int r = 0; r < num_rows; ++r) {
    for (const auto [k, coeff] : exact_rows_[r].terms) {
      col_to_rows[k].push_back({r, coeff});
    }
  }

  // Greedy single-variable coordinate repair: on each pass, scan all violated
  // rows and look for a single continuous variable whose minimal exact integer
  // shift (`step = ceil(deficit / |coeff|)`) fixes that row without leaving its
  // bounds or increasing the total number of violated rows across adjacent
  // constraints. For equalities, only shifts that hit the exact target
  // (`deficit % |coeff| == 0`) are considered. Zero-net-change sideways moves
  // are allowed up to 4 times per variable to traverse chains of coupled rows.
  // Among valid moves, prefer the largest reduction in violated rows, breaking
  // ties by fewest prior moves and smallest step size.
  const int initial_violated = num_violated;
  std::vector<int> move_count(num_continuous_cols, 0);
  for (int pass = 0; pass < 20 && num_violated > 0; ++pass) {
    bool moved = false;
    for (int r = 0; r < num_rows; ++r) {
      const ExactRow& row = exact_rows_[r];
      const int64_t activity = row_activity[r];
      if (!is_row_violated(r, activity)) continue;

      const bool too_low = !row.lb_trivial && activity < row.lb;
      const int64_t deficit =
          too_low ? (row.lb - activity) : (activity - row.ub);
      const bool is_equality =
          !row.lb_trivial && !row.ub_trivial && row.lb == row.ub;

      int best_col = -1;
      int64_t best_delta = 0;
      int best_net_violation_delta = 1;
      int best_moves = std::numeric_limits<int>::max();
      int64_t best_step = std::numeric_limits<int64_t>::max();

      for (const auto [k, coeff] : row.terms) {
        if (coeff == 0) continue;
        const int64_t abs_coeff = std::abs(coeff);
        if (is_equality && (deficit % abs_coeff) != 0) continue;
        const int64_t step =
            CeilRatio(IntegerValue(deficit), IntegerValue(abs_coeff)).value();
        const bool move_up = (coeff > 0) == too_low;
        const int64_t room =
            move_up ? (col_ub_[k].value() - (*continuous_values)[k])
                    : ((*continuous_values)[k] - col_lb_[k].value());
        if (step > room) continue;
        const int64_t delta = move_up ? step : -step;
        if (is_row_violated(r, activity + coeff * delta)) continue;

        int net_violation_delta = 0;
        for (const auto [adjacent_row, adjacent_coeff] : col_to_rows[k]) {
          const bool was_violated =
              is_row_violated(adjacent_row, row_activity[adjacent_row]);
          const bool now_violated =
              is_row_violated(adjacent_row, row_activity[adjacent_row] +
                                                adjacent_coeff * delta);
          net_violation_delta +=
              static_cast<int>(now_violated) - static_cast<int>(was_violated);
        }
        if (net_violation_delta > 0) continue;
        if (net_violation_delta == 0 && move_count[k] >= 4) continue;
        if (std::tie(net_violation_delta, move_count[k], step) <
            std::tie(best_net_violation_delta, best_moves, best_step)) {
          best_net_violation_delta = net_violation_delta;
          best_moves = move_count[k];
          best_step = step;
          best_col = k;
          best_delta = delta;
        }
      }

      if (best_col >= 0) {
        (*continuous_values)[best_col] += best_delta;
        ++move_count[best_col];
        for (const auto [adjacent_row, adjacent_coeff] :
             col_to_rows[best_col]) {
          row_activity[adjacent_row] += adjacent_coeff * best_delta;
        }
        num_violated += best_net_violation_delta;
        moved = true;
      }
    }
    if (!moved) break;
  }
  VLOG(2) << "ContinuousLpCompleter repair: " << initial_violated << " -> "
          << num_violated << " violated rows";
  return num_violated;
}

bool ContinuousLpCompleter::Solve(
    absl::Span<const std::pair<glop::ColIndex, IntegerValue>> integer_objective,
    TimeLimit* time_limit, absl::BitGenRef random,
    std::vector<int64_t>* col_values, int64_t* num_simplex_iterations) {
  const int num_continuous_cols = col_lb_.size();
  for (int k = 0; k < num_continuous_cols; ++k) {
    lp_.SetVariableBounds(glop::ColIndex(k), ToDouble(col_lb_[k]),
                          ToDouble(col_ub_[k]));
  }
  for (const auto [col, coeff] : integer_objective) {
    DCHECK_GE(col.value(), 0);
    DCHECK_LT(col.value(), num_cols_);
    const glop::ColIndex lp_col = lp_col_of_col_[col.value()];
    if (lp_col != glop::kInvalidCol) {
      lp_.SetObjectiveCoefficient(lp_col, ToDouble(coeff));
    }
  }

  col_values->resize(num_cols_);
  for (int c = 0; c < num_cols_; ++c) {
    (*col_values)[c] = discrete_values_[c].value();
  }

  if (lp_.num_constraints() == glop::RowIndex(0)) {
    for (int c = 0; c < num_cols_; ++c) {
      const glop::ColIndex lp_col = lp_col_of_col_[c];
      if (lp_col == glop::kInvalidCol) continue;
      const int k = lp_col.value();
      const double objective_coeff = lp_.objective_coefficients()[lp_col];
      (*col_values)[c] =
          objective_coeff < 0.0 ? col_ub_[k].value() : col_lb_[k].value();
    }
    return true;
  }

  lp_.CleanUp();
  glop::LpScalingHelper scaler;
  scaler.Scale(&lp_);

  glop::RevisedSimplex completion_simplex;
  glop::GlopParameters completion_params;
  completion_params.set_use_dual_simplex(true);
  completion_params.set_max_number_of_iterations(10000);
  completion_simplex.SetParameters(completion_params);
  completion_simplex.SetRandom(random);
  const auto solve_lp = [&]() {
    const auto solve_status = completion_simplex.Solve(lp_, *time_limit);
    if (num_simplex_iterations != nullptr) {
      *num_simplex_iterations += completion_simplex.GetNumberOfIterations();
    }
    return solve_status;
  };
  auto status = solve_lp();

  bool exact_bounds_restored = false;
  const auto restore_exact_bounds = [&]() {
    for (const NudgedRow& nudged_row : nudged_rows_) {
      const double scale = scaler.VariableScalingFactorWithSlack(
          glop::ColIndex(num_continuous_cols + nudged_row.row.value()));
      lp_.SetConstraintBounds(
          nudged_row.row,
          std::isinf(nudged_row.original_lb) ? -glop::kInfinity
                                             : nudged_row.original_lb * scale,
          std::isinf(nudged_row.original_ub) ? glop::kInfinity
                                             : nudged_row.original_ub * scale);
    }
    exact_bounds_restored = true;
  };

  // If inward row margins caused infeasibility, restore exact bounds on
  // nudged rows and retry once (warm-started from Pass 1).
  if ((status.problem_status() == glop::ProblemStatus::PRIMAL_INFEASIBLE ||
       status.problem_status() == glop::ProblemStatus::DUAL_UNBOUNDED) &&
      !nudged_rows_.empty() && !time_limit->LimitReached()) {
    restore_exact_bounds();
    status = solve_lp();
  }

  const auto is_usable = [](const glop::SolveStatus& solve_status) {
    return solve_status.Is<glop::SolveStatus::Optimal>() ||
           solve_status.Is<glop::SolveStatus::Imprecise>() ||
           solve_status.Is<glop::SolveStatus::PrimalFeasible>();
  };
  if (!is_usable(status)) return false;

  const auto extract_and_repair = [&](std::vector<int64_t>* continuous_values) {
    continuous_values->resize(num_continuous_cols);
    for (int k = 0; k < num_continuous_cols; ++k) {
      const glop::ColIndex lp_col(k);
      const double val = scaler.UnscaleVariableValue(
          lp_col, completion_simplex.GetVariableValue(lp_col));
      (*continuous_values)[k] =
          std::clamp<int64_t>(SafeDoubleToInt64(std::round(val)),
                              col_lb_[k].value(), col_ub_[k].value());
    }
    return RepairRoundedSolution(continuous_values);
  };

  // Glop can return IMPRECISE with a point that is far from satisfying the
  // rows. Rounding such a point is useless, so we check the row activities of
  // the unrounded point against the original row bounds, in integer units.
  const auto lp_point_satisfies_rows = [&]() {
    int num_rows_off = 0;
    double max_violation = 0.0;
    for (glop::RowIndex row(0); row < lp_.num_constraints(); ++row) {
      const double activity = scaler.UnscaleConstraintActivity(
          row, completion_simplex.GetConstraintActivity(row));
      const ExactRow& exact_row = exact_rows_[row.value()];
      const double lb = exact_row.lb_trivial
                            ? -glop::kInfinity
                            : static_cast<double>(exact_row.lb);
      const double ub = exact_row.ub_trivial
                            ? glop::kInfinity
                            : static_cast<double>(exact_row.ub);
      double violation = 0.0;
      double tolerance = 0.5;
      if (activity < lb) {
        violation = lb - activity;
        tolerance += 1e-6 * std::abs(lb);
      } else if (activity > ub) {
        violation = activity - ub;
        tolerance += 1e-6 * std::abs(ub);
      }
      if (violation > tolerance) ++num_rows_off;
      max_violation = std::max(max_violation, violation);
    }
    if (num_rows_off > 0) {
      VLOG(2) << "ContinuousLpCompleter: LP point violates " << num_rows_off
              << " of " << lp_.num_constraints().value()
              << " rows, max_violation=" << max_violation
              << " status=" << status.problem_status();
    }
    return num_rows_off == 0;
  };

  // Try rounding and repairing the Pass 1 (nudged) solution directly first,
  // even when Glop flags IMPRECISE on a few rows: if exact repair succeeds,
  // all rows are feasible and we avoid throwing away the inward margins.
  std::vector<int64_t> best_continuous_values;
  int best_num_violated = extract_and_repair(&best_continuous_values);
  if (best_num_violated > 0) {
    bool point_is_ok = lp_point_satisfies_rows();
    if (!exact_bounds_restored && !nudged_rows_.empty() &&
        !time_limit->LimitReached()) {
      restore_exact_bounds();
      completion_simplex.ClearStateForNextSolve();
      status = solve_lp();
      if (is_usable(status)) {
        std::vector<int64_t> pass2_values;
        const int pass2_num_violated = extract_and_repair(&pass2_values);
        const bool pass2_is_ok =
            pass2_num_violated == 0 || lp_point_satisfies_rows();
        if (pass2_is_ok &&
            (!point_is_ok || pass2_num_violated < best_num_violated)) {
          best_num_violated = pass2_num_violated;
          best_continuous_values = std::move(pass2_values);
          point_is_ok = true;
        }
      }
    }
    if (best_num_violated > 0 && !point_is_ok) return false;
  }

  for (int c = 0; c < num_cols_; ++c) {
    const glop::ColIndex lp_col = lp_col_of_col_[c];
    if (lp_col == glop::kInvalidCol) continue;
    (*col_values)[c] = best_continuous_values[lp_col.value()];
  }
  return true;
}

void LinearProgrammingConstraint::MaybeTryCompleteContinuousLpSolution() {
  if (!pending_continuous_completion_) return;
  pending_continuous_completion_ = false;
  if (time_limit_->LimitReached()) return;
  if (cp_model_mapping_->ModelProto() == nullptr) return;

  const int num_cols = integer_variables_.size();
  const auto& all_constraints = constraint_manager_.AllConstraints();
  if (num_cols == 0 || num_cols >= 50'000 || all_constraints.size() >= 50'000) {
    return;
  }

  ContinuousLpCompleter completer;
  if (!completer.Init(integer_variables_, is_continuous_col_, lp_solution_,
                      *integer_trail_, last_completion_discrete_hash_)) {
    return;
  }

  std::vector<std::pair<glop::ColIndex, IntegerValue>> terms;
  for (const auto& info : all_constraints) {
    if (info.is_deletable) continue;
    if (info.lb_is_trivial && info.ub_is_trivial) continue;
    const LinearConstraint& ct = info.constraint;
    terms.clear();
    terms.reserve(ct.num_terms);
    for (int i = 0; i < ct.num_terms; ++i) {
      terms.push_back({GetMirrorVariable(ct.vars[i]), ct.coeffs[i]});
    }
    if (!completer.AddConstraint(ct.lb, ct.ub, info.lb_is_trivial,
                                 info.ub_is_trivial, terms)) {
      return;
    }
  }
  ++num_continuous_completions_;
  std::vector<int64_t> col_values;
  if (!completer.Solve(integer_objective_, time_limit_, random_, &col_values)) {
    return;
  }

  // Reconstruct full CpModelProto solution: keep discrete values (including
  // substituted Booleans and symmetry orbits) from expanded_lp_solution_, and
  // substitute the completed continuous values. `mirror_lp_variable_` is shared
  // across LP components and assigns columns >= integer_variables_.size() to
  // unfolded symmetry orbit variables, so verify local ownership.
  const auto get_local_col = [this](IntegerVariable pos_var) -> glop::ColIndex {
    if (pos_var == kNoIntegerVariable ||
        pos_var >= mirror_lp_variable_.size()) {
      return glop::kInvalidCol;
    }
    const glop::ColIndex col = mirror_lp_variable_[pos_var];
    if (col == glop::kInvalidCol || col >= integer_variables_.size() ||
        integer_variables_[col.value()] != pos_var) {
      return glop::kInvalidCol;
    }
    return col;
  };
  const int num_proto_vars = cp_model_mapping_->NumProtoVariables();
  absl::Span<const IntegerVariable> proto_vars =
      cp_model_mapping_->GetVariableMapping();
  std::vector<int64_t> solution(num_proto_vars, 0);
  for (int i = 0; i < num_proto_vars; ++i) {
    const IntegerVariable var = proto_vars[i];
    if (var == kNoIntegerVariable) {
      if (cp_model_mapping_->IsBoolean(i)) {
        const Literal lit = cp_model_mapping_->Literal(i);
        if (trail_->Assignment().VariableIsAssigned(lit.Variable())) {
          solution[i] = trail_->Assignment().LiteralIsTrue(lit) ? 1 : 0;
          continue;
        }
      }
      solution[i] = cp_model_mapping_->ModelProto()->variables(i).domain(0);
      continue;
    }
    const IntegerVariable pos_var = PositiveVariable(var);
    const glop::ColIndex col = get_local_col(pos_var);
    if (col != glop::kInvalidCol && completer.IsContinuousCol(col.value())) {
      const int64_t val = col_values[col.value()];
      solution[i] = VariableIsPositive(var) ? val : -val;
    } else if (integer_trail_->IsFixed(var)) {
      solution[i] = integer_trail_->LowerBound(var).value();
    } else if (var < expanded_lp_solution_.size()) {
      solution[i] = std::clamp<int64_t>(
          SafeDoubleToInt64(std::round(expanded_lp_solution_[var])),
          integer_trail_->LowerBound(var).value(),
          integer_trail_->UpperBound(var).value());
    } else {
      solution[i] = integer_trail_->LowerBound(var).value();
    }
  }

  if (SolutionIsFeasible(*cp_model_mapping_->ModelProto(), solution)) {
    num_infeasible_continuous_rounding_ = 0;
    ++num_continuous_completion_solutions_;
    shared_response_manager_->NewSolution(
        solution, absl::StrCat(model_->Name(), " (lp_complete)"), model_);
  } else if (near_feasible_ != nullptr &&
             !shared_response_manager_->HasFeasibleSolution()) {
    int num_violated_rows = 0;
    for (const auto& info : all_constraints) {
      if (info.is_deletable) continue;
      if (info.lb_is_trivial && info.ub_is_trivial) continue;
      const LinearConstraint& ct = info.constraint;
      IntegerValue activity(0);
      for (int i = 0; i < ct.num_terms; ++i) {
        const glop::ColIndex col = GetMirrorVariable(ct.vars[i]);
        if (col == glop::kInvalidCol) continue;
        activity += ct.coeffs[i] * IntegerValue(col_values[col.value()]);
      }
      if ((!info.lb_is_trivial && activity < ct.lb) ||
          (!info.ub_is_trivial && activity > ct.ub)) {
        ++num_violated_rows;
      }
    }
    near_feasible_->AddSolution(std::move(solution), num_violated_rows,
                                model_->Name());
  }
}

bool LinearProgrammingConstraint::AnalyzeLp() {
  // A dual-unbounded (or primal-infeasible) problem is infeasible. We use the
  // dual ray reason.
  if (simplex_.GetProblemStatus() == glop::ProblemStatus::DUAL_UNBOUNDED ||
      simplex_.GetProblemStatus() == glop::ProblemStatus::PRIMAL_INFEASIBLE) {
    if (parameters_.use_exact_lp_reason()) {
      return PropagateExactDualRay();
    }
    FillReducedCostReasonIn(simplex_.GetDualRayRowCombination(),
                            &integer_reason_);
    return integer_trail_->ReportConflict(integer_reason_);
  }

  // TODO(user): Update limits for DUAL_UNBOUNDED status as well.
  UpdateSimplexIterationLimit(/*min_iter=*/10, /*max_iter=*/1000);

  // Optimality deductions if problem has an objective.
  // If there is no objective, then all duals will just be zero.
  if (objective_is_defined_ &&
      (simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL ||
       simplex_.GetProblemStatus() == glop::ProblemStatus::DUAL_FEASIBLE)) {
    // TODO(user): Maybe do a bit less computation when we cannot propagate
    // anything.
    if (parameters_.use_exact_lp_reason()) {
      if (!PropagateExactLpReason()) return false;

      // Display when the inexact bound would have propagated more.
      if (VLOG_IS_ON(2)) {
        const double relaxed_optimal_objective = simplex_.GetObjectiveValue();
        const IntegerValue approximate_new_lb(static_cast<int64_t>(
            std::ceil(relaxed_optimal_objective - kCpEpsilon)));
        const IntegerValue propagated_lb =
            integer_trail_->LowerBound(objective_cp_);
        if (approximate_new_lb > propagated_lb) {
          VLOG(2) << "LP objective [ " << ToDouble(propagated_lb) << ", "
                  << ToDouble(integer_trail_->UpperBound(objective_cp_))
                  << " ] approx_lb += "
                  << ToDouble(approximate_new_lb - propagated_lb) << " gap: "
                  << integer_trail_->UpperBound(objective_cp_) - propagated_lb;
        }
      }
    } else {
      // Try to filter optimal objective value. Note that GetObjectiveValue()
      // already takes care of the scaling so that it returns an objective in
      // the CP world.
      FillReducedCostReasonIn(simplex_.GetReducedCosts(), &integer_reason_);
      const double objective_cp_ub =
          ToDouble(integer_trail_->UpperBound(objective_cp_));
      const double relaxed_optimal_objective = simplex_.GetObjectiveValue();
      ReducedCostStrengtheningDeductions(objective_cp_ub -
                                         relaxed_optimal_objective);
      if (!deductions_.empty()) {
        deductions_reason_ = integer_reason_;
        deductions_reason_.push_back(
            integer_trail_->UpperBoundAsLiteral(objective_cp_));
      }

      // Push new objective lb.
      const IntegerValue approximate_new_lb(static_cast<int64_t>(
          std::ceil(relaxed_optimal_objective - kCpEpsilon)));
      if (approximate_new_lb > integer_trail_->LowerBound(objective_cp_)) {
        const IntegerLiteral deduction =
            IntegerLiteral::GreaterOrEqual(objective_cp_, approximate_new_lb);
        if (!integer_trail_->Enqueue(deduction, {}, integer_reason_)) {
          return false;
        }
      }

      // Push reduced cost strengthening bounds.
      if (!deductions_.empty()) {
        const int trail_index_with_same_reason = integer_trail_->Index();
        for (const IntegerLiteral deduction : deductions_) {
          if (!integer_trail_->Enqueue(deduction, {}, deductions_reason_,
                                       trail_index_with_same_reason)) {
            return false;
          }
        }
      }
    }
  }

  // Copy more info about the current solution.
  if (compute_reduced_cost_averages_ &&
      simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL) {
    CHECK(lp_solution_is_set_);
    UpdateAverageReducedCosts();
  }

  // On some problems, LP solves and cut rounds can be slow, so we report
  // the current possible objective improvement in the middle of the
  // propagation, not just at the end.
  //
  // Note that we currently only do that if the LP is "full" and its objective
  // is the same as the one of the whole problem.
  if (objective_is_defined_ &&
      objective_definition_->objective_var == objective_cp_ &&
      trail_->CurrentDecisionLevel() == 0) {
    shared_response_manager_->UpdateInnerObjectiveBounds(
        model_->Name(), integer_trail_->LowerBound(objective_cp_),
        integer_trail_->UpperBound(objective_cp_));
  }

  return true;
}

// Note that since we call this on the constraint with slack, we actually have
// linear expression == rhs, we can use this to propagate more!
//
// TODO(user): Also propagate on -cut ? in practice we already do that in many
// places where we try to generate the cut on -cut... But we could do it sooner
// and more cleanly here.
bool LinearProgrammingConstraint::PreprocessCut(IntegerVariable first_slack,
                                                CutData* cut) {
  // Because of complement, all coeffs and all terms are positive after this.
  cut->ComplementForPositiveCoefficients();
  if (cut->rhs < 0) {
    problem_proven_infeasible_by_cuts_ = true;
    return false;
  }

  // Limited DP to compute first few reachable values.
  // Note that all coeffs are positive.
  reachable_.Reset();
  {
    DeterministicTimer<{.scale = 3.4e-08, .offset = 4.2e-07}> timer(
        time_limit_, cut->terms.size());
    for (const CutTerm& term : cut->terms) {
      reachable_.Add(term.coeff.value());
    }
  }

  // Extra propag since we know it is actually an equality constraint.
  if (cut->rhs < absl::int128(reachable_.LastValue()) &&
      !reachable_.MightBeReachable(static_cast<int64_t>(cut->rhs))) {
    problem_proven_infeasible_by_cuts_ = true;
    return false;
  }

  bool some_fixed_terms = false;
  bool some_fractional_positions = false;
  {
    DeterministicTimer<{.scale = 1.1e-08, .offset = 1.0e-09}> timer(
        time_limit_, cut->terms.size());
    for (CutTerm& term : cut->terms) {
      const absl::int128 magnitude128 = term.coeff.value();
      const absl::int128 range =
          absl::int128(term.bound_diff.value()) * magnitude128;

      IntegerValue new_diff = term.bound_diff;
      if (range > cut->rhs) {
        new_diff = static_cast<int64_t>(cut->rhs / magnitude128);
      }
      // Extra propag since we know it is actually an equality constraint.
      absl::int128 rest128 =
          cut->rhs - absl::int128(new_diff.value()) * magnitude128;
      while (rest128 < absl::int128(reachable_.LastValue()) &&
             !reachable_.MightBeReachable(static_cast<int64_t>(rest128))) {
        ++total_num_eq_propagations_;
        CHECK_GT(new_diff, 0);
        --new_diff;
        rest128 += magnitude128;
      }

      if (new_diff < term.bound_diff) {
        term.bound_diff = new_diff;

        const IntegerVariable var = term.expr_vars[0];
        if (var < first_slack) {
          // Normal variable.
          ++total_num_cut_propagations_;

          // Note that at this stage we only have X - lb or ub - X.
          if (term.expr_coeffs[0] == 1) {
            // X + offset <= bound_diff
            if (!integer_trail_->Enqueue(
                    IntegerLiteral::LowerOrEqual(
                        var, term.bound_diff - term.expr_offset),
                    {}, {})) {
              problem_proven_infeasible_by_cuts_ = true;
              return false;
            }
          } else {
            CHECK_EQ(term.expr_coeffs[0], -1);
            // offset - X <= bound_diff
            if (!integer_trail_->Enqueue(
                    IntegerLiteral::GreaterOrEqual(
                        var, term.expr_offset - term.bound_diff),
                    {}, {})) {
              problem_proven_infeasible_by_cuts_ = true;
              return false;
            }
          }
        } else {
          // This is a tighter bound on one of the constraints! like a cut. Note
          // that in some corner cases, a new cut can be merged and update the
          // bounds of the constraint before this code.
          const int slack_index = (var.value() - first_slack.value()) / 2;
          const glop::RowIndex row = tmp_slack_rows_[slack_index];
          const LinearConstraintManager::ConstraintIndex ct_index =
              constraint_manager_.LpConstraints()[row.value()];
          // UpdateConstraintUb() and UpdateConstraintLb() recompute derived
          // bounds from current level-zero variable bounds, which can invert
          // the row when it is already root-infeasible.
          if (term.expr_coeffs[0] == 1) {
            // slack = ct + offset <= bound_diff;
            const IntegerValue new_ub = term.bound_diff - term.expr_offset;
            if (constraint_manager_.UpdateConstraintUb(row, new_ub)) {
              const auto& info = constraint_manager_.AllConstraints()[ct_index];
              if (info.constraint.lb > info.constraint.ub) {
                problem_proven_infeasible_by_cuts_ = true;
                return false;
              }
              integer_lp_[row].ub = info.constraint.ub;
              integer_lp_[row].ub_is_trivial = info.ub_is_trivial;
            }
          } else {
            // slack = offset - ct <= bound_diff;
            CHECK_EQ(term.expr_coeffs[0], -1);
            const IntegerValue new_lb = term.expr_offset - term.bound_diff;
            if (constraint_manager_.UpdateConstraintLb(row, new_lb)) {
              const auto& info = constraint_manager_.AllConstraints()[ct_index];
              if (info.constraint.lb > info.constraint.ub) {
                problem_proven_infeasible_by_cuts_ = true;
                return false;
              }
              integer_lp_[row].lb = info.constraint.lb;
              integer_lp_[row].lb_is_trivial = info.lb_is_trivial;
            }
          }
        }
      }

      if (term.bound_diff == 0) {
        some_fixed_terms = true;
      } else {
        if (term.IsFractional()) {
          some_fractional_positions = true;
        }
      }
    }
  }

  // Remove fixed terms if any.
  if (some_fixed_terms) {
    int new_size = 0;
    for (const CutTerm& term : cut->terms) {
      if (term.bound_diff == 0) continue;
      cut->terms[new_size++] = term;
    }
    cut->terms.resize(new_size);
  }
  return some_fractional_positions;
}

bool LinearProgrammingConstraint::AddCutFromConstraints(
    absl::string_view name,
    absl::Span<const std::pair<RowIndex, IntegerValue>> integer_multipliers,
    TopNCuts* cut_pool) {
  DCHECK(!problem_proven_infeasible_by_cuts_);

  // This is initialized to a valid linear constraint (by taking linear
  // combination of the LP rows) and will be transformed into a cut if
  // possible.
  //
  // TODO(user): For CG cuts, Ideally this linear combination should have only
  // one fractional variable (basis_col). But because of imprecision, we can get
  // a bunch of fractional entries with small coefficients (relative to the one
  // of basis_col). We try to handle that in IntegerRoundingCut(), but it might
  // be better to add small multiples of the involved rows to get rid of them.
  absl::int128 cut_ub;
  if (!ComputeNewLinearConstraint(integer_multipliers, &tmp_scattered_vector_,
                                  &cut_ub)) {
    ++num_cut_overflows_;
    VLOG(2) << "Issue, overflow!";
    return false;
  }

  // Important: because we use integer_multipliers below to create the slack,
  // we cannot try to adjust this linear combination easily.
  //
  // TODO(user): the conversion col_index -> IntegerVariable is slow and could
  // in principle be removed. Easy for cuts, but not so much for
  // implied_bounds_processor_. Note that in theory this could allow us to
  // use Literal directly without the need to have an IntegerVariable for them.
  {
    DeterministicTimer<{.scale = 1.4e-08, .offset = 6.0e-07}> timer(
        time_limit_, tmp_scattered_vector_.num_non_zeros());
    tmp_scattered_vector_.ConvertToCutData(cut_ub, extended_integer_variables_,
                                           lp_solution_, integer_trail_,
                                           &base_ct_);
  }

  // If there are no integers (all Booleans), no need to try implied bounds
  // heuristics. By setting this to nullptr, we are a bit faster.
  ImpliedBoundsProcessor* ib_processor = nullptr;
  {
    bool some_ints = false;
    bool some_fractional_positions = false;
    {
      DeterministicTimer<{.scale = 6.1e-09}> timer(time_limit_,
                                                   base_ct_.terms.size());
      for (const CutTerm& term : base_ct_.terms) {
        if (term.bound_diff > 1) some_ints = true;
        if (term.IsFractional()) {
          some_fractional_positions = true;
        }
      }
    }

    // If all values are integers, we will not be able to cut anything.
    if (!some_fractional_positions) return false;
    if (some_ints) ib_processor = implied_bounds_processor_;
  }

  // Add constraint slack.
  // This is important for correctness here.
  //
  // We also record the infinity norm of each slack's row so that the cut
  // heuristics can bound the coefficients obtained once the slacks are
  // substituted back by their rows in ConvertCutToLinearConstraint().
  const IntegerVariable first_slack(expanded_lp_solution_.size());
  CHECK_EQ(first_slack.value() % 2, 0);
  tmp_slack_rows_.clear();
  base_ct_.first_slack = first_slack;
  base_ct_.slack_infinity_norms.clear();
  for (const auto [row, coeff] : integer_multipliers) {
    DCHECK_GT(infinity_norms_[row], 0);
    if (coeff == 0 || integer_lp_[row].lb == integer_lp_[row].ub) continue;
    if (tmp_slack_rows_.size() >=
        static_cast<size_t>((kNoSlackVariable.value() - first_slack.value()) /
                            2)) {
      ++num_cut_overflows_;
      return false;
    }

    CutTerm entry;
    entry.coeff = coeff > 0 ? coeff : -coeff;
    entry.lp_value = 0.0;
    DCHECK_GT(integer_lp_[row].ub, integer_lp_[row].lb);
    entry.bound_diff = integer_lp_[row].ub - integer_lp_[row].lb;
    entry.expr_vars[0] =
        first_slack + 2 * IntegerVariable(tmp_slack_rows_.size());
    entry.expr_coeffs[1] = 0;
    const double activity = scaler_.UnscaleConstraintActivity(
        row, simplex_.GetConstraintActivity(row));
    if (coeff > 0) {
      // Slack = ub - constraint;
      entry.lp_value = ToDouble(integer_lp_[row].ub) - activity;
      entry.expr_coeffs[0] = IntegerValue(-1);
      entry.expr_offset = integer_lp_[row].ub;
    } else {
      // Slack = constraint - lb;
      entry.lp_value = activity - ToDouble(integer_lp_[row].lb);
      entry.expr_coeffs[0] = IntegerValue(1);
      entry.expr_offset = -integer_lp_[row].lb;
    }

    base_ct_.terms.push_back(entry);
    base_ct_.slack_infinity_norms.push_back(infinity_norms_[row]);
    tmp_slack_rows_.push_back(row);
  }

  // This also makes all coefficients positive.
  if (!PreprocessCut(first_slack, &base_ct_)) return false;

  // Ensure complementing any subset of terms (including LP row slacks) in the
  // cut generators below keeps rhs within kMaxSafeInt128.
  {
    absl::int128 max_span = base_ct_.rhs;
    for (const CutTerm& term : base_ct_.terms) {
      if (!AddProductTo128(term.coeff, term.bound_diff, &max_span)) {
        ++num_cut_overflows_;
        return false;
      }
    }
  }

  // We cannot cut sum Bool <= 1.
  if (base_ct_.rhs == 1) return false;

  // Constraint with slack should be tight.
  if (DEBUG_MODE) {
    double activity = 0.0;
    double norm = 0.0;
    for (const CutTerm& term : base_ct_.terms) {
      const double coeff = ToDouble(term.coeff);
      activity += term.lp_value * coeff;
      norm += coeff * coeff;
    }
    if (std::abs(activity - static_cast<double>(base_ct_.rhs)) / norm > 1e-4) {
      VLOG(1) << "Cut not tight " << activity
              << " <= " << static_cast<double>(base_ct_.rhs);
      return false;
    }
  }

  bool at_least_one_added = false;
  DCHECK(base_ct_.AllCoefficientsArePositive());

  // We do not want to add cuts that are too dense compared to the LP, because
  // they slow down all the subsequent simplex iterations. We allow cuts that
  // are up to twice the size of the problem constraints they are derived from,
  // and otherwise we limit the density relative to the LP size.
  //
  // TODO(user): Tune this, and maybe make it a parameter. Note that a limit as
  // low as max(500, 10 * avg_row_size) prevents neos-520729.mps.gz from being
  // closed, while no limit at all makes the LP of bab5.mps.gz way too dense.
  int max_cut_size = 0;
  if (!integer_multipliers.empty() && !integer_lp_.empty()) {
    const double avg_row_size = static_cast<double>(integer_lp_cols_.size()) /
                                static_cast<double>(integer_lp_.size());
    int max_from_inputs = 0;
    const auto& lp_constraints = constraint_manager_.LpConstraints();
    const auto& all_constraints = constraint_manager_.AllConstraints();
    for (const auto [row, _] : integer_multipliers) {
      const int row_size = integer_lp_[row].num_terms;
      const bool is_deletable =
          all_constraints[lp_constraints[row.value()]].is_deletable;
      max_from_inputs =
          std::max(max_from_inputs, is_deletable ? row_size : 2 * row_size);
    }
    const int num_cols = integer_variables_.size();
    max_cut_size = std::max({500, num_cols / 20, max_from_inputs,
                             static_cast<int>(10.0 * avg_row_size)});
  }

  // Try RLT cuts.
  //
  // TODO(user): try this for more than just "base" constraints?
  if (integer_multipliers.size() == 1 && parameters_.add_rlt_cuts()) {
    if (rlt_cut_helper_.TrySimpleSeparation(base_ct_)) {
      at_least_one_added |= PostprocessAndAddCut(
          absl::StrCat(name, "_RLT"), rlt_cut_helper_.Info(), first_slack,
          rlt_cut_helper_.cut(), max_cut_size, cut_pool);
    }
  }

  // Note that the indexing will survive ComplementForSmallerLpValues() below.
  if (ib_processor != nullptr) {
    if (!ib_processor->CacheDataForCut(first_slack, &base_ct_)) {
      ib_processor = nullptr;
    }
  }

  // Try cover approach to find cut.
  // TODO(user): Share common computation between kinds.
  {
    cover_cut_helper_.ClearCache();

    if (cover_cut_helper_.TrySingleNodeFlow(base_ct_, ib_processor)) {
      at_least_one_added |= PostprocessAndAddCut(
          absl::StrCat(name, "_FF"), cover_cut_helper_.Info(), first_slack,
          cover_cut_helper_.cut(), max_cut_size, cut_pool);
    }
    if (cover_cut_helper_.TrySimpleKnapsack(base_ct_, ib_processor)) {
      at_least_one_added |= PostprocessAndAddCut(
          absl::StrCat(name, "_K"), cover_cut_helper_.Info(), first_slack,
          cover_cut_helper_.cut(), max_cut_size, cut_pool);
    }

    // This one needs to be called after TrySimpleKnapsack() in order to reuse
    // some cached data if possible.
    if (cover_cut_helper_.TryWithLetchfordSouliLifting(base_ct_,
                                                       ib_processor)) {
      at_least_one_added |= PostprocessAndAddCut(
          absl::StrCat(name, "_KL"), cover_cut_helper_.Info(), first_slack,
          cover_cut_helper_.cut(), max_cut_size, cut_pool);
    }
  }

  // Try integer rounding heuristic to find cut.
  {
    base_ct_.ComplementForSmallerLpValues();

    struct RoundingCandidate {
      std::string name;
      std::string info;
      LinearConstraint cut;
      double efficacy = 0.0;
    };
    std::array<RoundingCandidate, 3> candidates;
    int num_candidates = 0;
    auto maybe_add_candidate = [&](absl::string_view suffix) {
      std::string cand_name = absl::StrCat(name, suffix);
      std::string info =
          VLOG_IS_ON(2) ? integer_rounding_cut_helper_.Info() : std::string();
      LinearConstraint converted_cut;
      if (!ConvertCutToLinearConstraint(cand_name, info, first_slack,
                                        integer_rounding_cut_helper_.cut(),
                                        max_cut_size, &converted_cut)) {
        return;
      }
      if (DEBUG_MODE && !constraint_manager_.DebugCheckConstraint(
                            converted_cut, /*only_check_ub=*/true)) {
        LogCutViolatedByDebugSolution(cand_name, info, first_slack,
                                      integer_rounding_cut_helper_.cut());
      }
      candidates[num_candidates++] = {std::move(cand_name), std::move(info),
                                      std::move(converted_cut)};
    };

    RoundingOptions options;
    options.max_scaling = parameters_.max_integer_rounding_scaling();
    options.use_tight_upper_ib =
        parameters_.use_tight_upper_implied_bounds_in_cuts();
    options.use_ib_before_heuristic = false;
    if (integer_rounding_cut_helper_.ComputeCut(options, base_ct_,
                                                ib_processor)) {
      maybe_add_candidate("_R");
    }

    if (ib_processor != nullptr) {
      options.use_ib_before_heuristic = true;
      options.prefer_positive_ib = false;
      if (integer_rounding_cut_helper_.ComputeCut(options, base_ct_,
                                                  ib_processor)) {
        maybe_add_candidate("_RB");
      }

      options.prefer_positive_ib = true;
      if (integer_rounding_cut_helper_.ComputeCut(options, base_ct_,
                                                  ib_processor)) {
        maybe_add_candidate("_RBP");
      }
    }

    if (num_candidates > 1) {
      for (int i = 0; i < num_candidates; ++i) {
        candidates[i].efficacy =
            candidates[i].cut.NormalizedViolation(expanded_lp_solution_);
      }
      std::stable_sort(
          candidates.begin(), candidates.begin() + num_candidates,
          [](const RoundingCandidate& a, const RoundingCandidate& b) {
            return a.efficacy > b.efficacy;
          });
    }
    for (int i = 0; i < num_candidates; ++i) {
      RoundingCandidate& cand = candidates[i];
      if (cut_pool != nullptr) {
        if (!constraint_manager_.SkipOrTightenExisting(cand.cut) &&
            cut_pool->AddCut(std::move(cand.cut), cand.name,
                             expanded_lp_solution_)) {
          at_least_one_added = true;
          break;
        }
        continue;
      }
      if (constraint_manager_.AddCut(std::move(cand.cut), std::move(cand.name),
                                     std::move(cand.info))) {
        at_least_one_added = true;
        break;
      }
    }
  }

  return at_least_one_added;
}

bool LinearProgrammingConstraint::ConvertCutToLinearConstraint(
    absl::string_view name, absl::string_view info, IntegerVariable first_slack,
    const CutData& cut, int max_cut_size, LinearConstraint* result) {
  if (cut.rhs > kMaxSafeInt128 || cut.rhs < -kMaxSafeInt128) {
    VLOG(2) << "RHS overflow " << name << " " << info;
    ++num_cut_overflows_;
    return false;
  }

  // We test this here to avoid doing the costly conversion below.
  //
  // TODO(user): Ideally we should detect this even earlier during the cut
  // generation.
  if (cut.ComputeViolation() < 1e-4) {
    VLOG(3) << "Bad cut " << name << " " << info;
    ++num_bad_cuts_;
    return false;
  }

  // Substitute any slack left.
  tmp_scattered_vector_.ClearAndResize(extended_integer_variables_.size());
  absl::int128 cut_ub = cut.rhs;
  {
    DeterministicTimer<{.scale = 1.3e-08, .offset = 8.4e-07}> timer(
        time_limit_);
    uint64_t work2 = 0;
    for (const CutTerm& term : cut.terms) {
      if (term.coeff == 0) continue;
      if (term.coeff.value() == std::numeric_limits<int64_t>::min() ||
          !AddProductTo128(-term.coeff, term.expr_offset, &cut_ub)) {
        VLOG(2) << "Overflow in conversion " << name << " " << info;
        ++num_cut_overflows_;
        timer.Advance(work2);
        return false;
      }
      for (int i = 0; i < 2; ++i) {
        if (term.expr_coeffs[i] == 0) continue;
        const IntegerVariable var = term.expr_vars[i];
        IntegerValue coeff;
        if (MulIntoOverflow(term.coeff, term.expr_coeffs[i], &coeff)) {
          VLOG(2) << "Overflow in conversion " << name << " " << info;
          ++num_cut_overflows_;
          timer.Advance(work2);
          return false;
        }

        // Simple copy for non-slack variables.
        if (var < first_slack) {
          const glop::ColIndex col = mirror_lp_variable_[PositiveVariable(var)];
          if (!tmp_scattered_vector_.Add(
                  col, VariableIsPositive(var) ? coeff : -coeff)) {
            VLOG(2) << "Overflow in conversion " << name << " " << info;
            ++num_cut_overflows_;
            timer.Advance(work2);
            return false;
          }
        } else {
          // Replace slack from LP constraints.
          const int slack_index = (var.value() - first_slack.value()) / 2;
          const glop::RowIndex row = tmp_slack_rows_[slack_index];
          work2 += IntegerLpRowCols(row).size();
          if (!tmp_scattered_vector_.AddLinearExpressionMultiple(
                  coeff, IntegerLpRowCols(row), IntegerLpRowCoeffs(row),
                  infinity_norms_[row])) {
            VLOG(2) << "Overflow in slack removal " << name << " " << info;
            ++num_cut_overflows_;
            timer.Advance(work2);
            return false;
          }
        }
      }
    }
    timer.Advance(work2);
  }

  // TODO(user): avoid allocating memory if it turns out this is a duplicate of
  // something we already added. This tends to happen if the duplicate was
  // already a generated cut which is currently not part of the LP.
  {
    DeterministicTimer<{.scale = 9.9e-09, .offset = 7.9e-07}> timer(
        time_limit_, tmp_scattered_vector_.num_non_zeros());
    if (!tmp_scattered_vector_.ConvertToLinearConstraint(
            extended_integer_variables_, cut_ub, result)) {
      VLOG(2) << "RHS overflow " << name << " " << info;
      ++num_cut_overflows_;
      return false;
    }
  }
  if (result->num_terms == 0) {
    ++num_bad_cuts_;
    return false;
  }
  if (max_cut_size > 0 && result->num_terms > max_cut_size) {
    return false;
  }
  return true;
}

// Identifies the generator of a cut that cuts off the loaded debug solution
// (see --cp_model_load_debug_solution) before the DCHECK in
// LinearConstraintManager::Add() fires, and logs everything needed to replay
// it: the cut, the base constraint and the debug solution values of all the
// variables involved (LP slacks are given by their row activity).
void LinearProgrammingConstraint::LogCutViolatedByDebugSolution(
    absl::string_view name, absl::string_view info, IntegerVariable first_slack,
    const CutData& cut) const {
  std::string values;
  if (const DebugSolution* debug_solution = model_->Get<DebugSolution>();
      debug_solution != nullptr) {
    const auto& ivar_values = debug_solution->IntegerVariableValues();
    std::vector<IntegerVariable> vars;
    std::vector<IntegerVariable> slacks;
    for (const CutData* data : {&cut, &base_ct_}) {
      for (const CutTerm& term : data->terms) {
        for (int i = 0; i < 2; ++i) {
          if (term.expr_coeffs[i] == 0) continue;
          const IntegerVariable var = PositiveVariable(term.expr_vars[i]);
          if (var >= first_slack) {
            slacks.push_back(var);
          } else if (var < ivar_values.size()) {
            vars.push_back(var);
          }
        }
      }
    }
    std::sort(vars.begin(), vars.end());
    vars.erase(std::unique(vars.begin(), vars.end()), vars.end());
    for (const IntegerVariable var : vars) {
      absl::StrAppend(&values, " V", var.value(), "=",
                      ivar_values[var].value());
    }
    std::sort(slacks.begin(), slacks.end());
    slacks.erase(std::unique(slacks.begin(), slacks.end()), slacks.end());
    for (const IntegerVariable var : slacks) {
      const int slack_index = (var.value() - first_slack.value()) / 2;
      const glop::RowIndex row = tmp_slack_rows_[slack_index];
      absl::int128 activity = 0;
      bool known = true;
      const auto cols = IntegerLpRowCols(row);
      const auto coeffs = IntegerLpRowCoeffs(row);
      for (int i = 0; i < cols.size(); ++i) {
        const IntegerVariable col_var = integer_variables_[cols[i].value()];
        if (col_var >= ivar_values.size()) {
          known = false;
          break;
        }
        activity += absl::int128(coeffs[i].value()) *
                    absl::int128(ivar_values[col_var].value());
      }
      absl::StrAppend(&values, " V", var.value(), "(row ", row.value(), " in [",
                      integer_lp_[row].lb.value(), ",",
                      integer_lp_[row].ub.value(),
                      "])=", known ? absl::StrCat(activity) : "?");
    }
  }
  LOG(ERROR) << "Cut " << name << " " << info
             << " is violated by the debug solution.\ncut: "
             << cut.DebugString() << "\nbase: " << base_ct_.DebugString()
             << "\ndebug solution values:" << values;
}

bool LinearProgrammingConstraint::PostprocessAndAddCut(
    const std::string& name, const std::string& info,
    IntegerVariable first_slack, const CutData& cut, int max_cut_size,
    TopNCuts* cut_pool) {
  LinearConstraint converted_cut;
  if (!ConvertCutToLinearConstraint(name, info, first_slack, cut, max_cut_size,
                                    &converted_cut)) {
    return false;
  }

  if (DEBUG_MODE && !constraint_manager_.DebugCheckConstraint(
                        converted_cut, /*only_check_ub=*/true)) {
    LogCutViolatedByDebugSolution(name, info, first_slack, cut);
  }

  if (cut_pool != nullptr) {
    if (constraint_manager_.SkipOrTightenExisting(converted_cut)) {
      return false;
    }
    return cut_pool->AddCut(std::move(converted_cut), name,
                            expanded_lp_solution_);
  }
  return constraint_manager_.AddCut(std::move(converted_cut), name, info);
}

// TODO(user): This can be still too slow on some problems like
// 30_70_45_05_100.mps.gz. Not this actual function, but the set of computation
// it triggers. We should add heuristics to abort earlier if a cut is not
// promising. Or only test a few positions and not all rows.
void LinearProgrammingConstraint::AddCGCuts() {
  std::vector<std::pair<RowIndex, double>> sorted_columns;
  const RowIndex num_rows(integer_lp_.size());
  glop::DenseColumn::ConstView norms = simplex_.GetDualSquaredNorms();
  for (RowIndex index(0); index < num_rows; ++index) {
    const ColIndex basis_col = simplex_.GetBasis(index);
    if (basis_col >= integer_variables_.size()) continue;

    // Get the variable value at cp-scale. Similar to
    // GetVariableValueAtCpScale() but this works for slack variable too.
    const Fractional lp_value =
        simplex_.GetVariableValue(basis_col) /
        scaler_.VariableScalingFactorWithSlack(basis_col);

    // Only consider fractional basis elements. We ignore elements that are
    // close to an integer to reduce the amount of positions we try.
    const double fractionality = std::abs(lp_value - std::round(lp_value));
    if (fractionality < 0.01) continue;

    const double score = fractionality * (1.0 - fractionality) / norms[index];
    sorted_columns.push_back({index, score});
  }
  const auto by_descending_score = [](const std::pair<RowIndex, double>& a,
                                      const std::pair<RowIndex, double>& b) {
    return a.second > b.second;
  };
  constexpr int kMaxStructuralCols = 50;
  if (sorted_columns.size() > kMaxStructuralCols) {
    std::partial_sort(sorted_columns.begin(),
                      sorted_columns.begin() + kMaxStructuralCols,
                      sorted_columns.end(), by_descending_score);
    sorted_columns.resize(kMaxStructuralCols);
  } else {
    absl::c_sort(sorted_columns, by_descending_score);
  }

  TopNCuts cg_top_n_cuts(12);
  int num_generated = 0;
  int64_t dtime_num_entries = 0;
  for (const auto [index, _] : sorted_columns) {
    if (time_limit_->LimitReached()) break;
    // We multiply by row_factors_ directly, which might be slightly more
    // precise than dividing by 1/factor like UnscaleLeftSolveValue() does.
    //
    // TODO(user): Avoid code duplication between the sparse/dense path.
    tmp_lp_multipliers_.clear();
    const glop::ScatteredRow& lambda = simplex_.GetUnitRowLeftInverse(index);
    if (lambda.non_zeros.empty()) {
      for (RowIndex row(0); row < num_rows; ++row) {
        const double value = lambda.values[glop::RowToColIndex(row)];
        if (std::abs(value) < kZeroTolerance) continue;
        tmp_lp_multipliers_.push_back({row, row_factors_[row.value()] * value});
      }
    } else {
      for (const ColIndex col : lambda.non_zeros) {
        const RowIndex row = glop::ColToRowIndex(col);
        const double value = lambda.values[col];
        if (std::abs(value) < kZeroTolerance) continue;
        tmp_lp_multipliers_.push_back({row, row_factors_[row.value()] * value});
      }
    }

    dtime_num_entries += tmp_lp_multipliers_.size();
    // Size 1 is already done with MIR.
    if (tmp_lp_multipliers_.size() <= 1) continue;

    for (int i = 0; i < 2; ++i) {
      tmp_cg_multipliers_ = tmp_lp_multipliers_;
      if (i == 1) {
        // Try other sign.
        for (std::pair<RowIndex, double>& p : tmp_cg_multipliers_) {
          p.second = -p.second;
        }
      }

      auto try_current_multipliers = [&]() -> bool {
        ScaleMultipliers(tmp_cg_multipliers_,
                         /*take_objective_into_account=*/false,
                         &tmp_integer_multipliers_);
        if (tmp_integer_multipliers_.empty()) return false;
        for (const auto [row, _] : tmp_integer_multipliers_) {
          dtime_num_entries += integer_lp_[row].num_terms;
        }
        return AddCutFromConstraints("CG", tmp_integer_multipliers_,
                                     &cg_top_n_cuts);
      };

      // Filter trivial-bound rows first to preserve sparse single-sided
      // flow/MIR aggregations; fall back to the full tableau row only when
      // filtering leaves <= 1 row and the tableau row is reasonably sparse.
      bool generated = false;
      IgnoreTrivialConstraintMultipliers(&tmp_cg_multipliers_);
      if (tmp_cg_multipliers_.size() > 1) {
        generated = try_current_multipliers();
      } else if (tmp_lp_multipliers_.size() <= 20) {
        tmp_cg_multipliers_ = tmp_lp_multipliers_;
        if (i == 1) {
          for (std::pair<RowIndex, double>& p : tmp_cg_multipliers_) {
            p.second = -p.second;
          }
        }
        generated = try_current_multipliers();
      }
      if (problem_proven_infeasible_by_cuts_) return;
      if (generated) ++num_generated;
    }

    // Keep the effort bounded while collecting enough candidates for
    // cg_top_n_cuts to select the highest-efficacy distinct cuts.
    if (num_generated >= 15 || dtime_num_entries > 100'000) break;
  }
  cg_top_n_cuts.TransferToManager(&constraint_manager_);
}

// Because we know the objective is integer, the constraint objective >= lb can
// sometimes cut the current lp optimal, and it can make a big difference to add
// it. Or at least use it when constructing more advanced cuts. See
// 'multisetcover_batch_0_case_115_instance_0_small_subset_elements_3_sumreqs
//  _1295_candidates_41.fzn'
//
// TODO(user): It might be better to just integrate this with the MIR code so
// that we not only consider MIR1 involving the objective but we also consider
// combining it with other constraints.
void LinearProgrammingConstraint::AddObjectiveCut() {
  if (integer_objective_.size() <= 1) return;

  // We only try to add such a cut if the LB objective is "far" from the current
  // objective lower bound. Note that this is in terms of the "internal" integer
  // objective.
  const double obj_lp_value = simplex_.GetObjectiveValue();
  const IntegerValue obj_lower_bound =
      integer_trail_->LevelZeroLowerBound(objective_cp_);
  if (obj_lp_value + 1.0 >= ToDouble(obj_lower_bound)) return;

  // We negate everything to have a <= base constraint.
  LinearConstraint objective_ct;
  objective_ct.lb = kMinIntegerValue;
  objective_ct.ub = integer_objective_offset_ -
                    integer_trail_->LevelZeroLowerBound(objective_cp_);
  IntegerValue obj_coeff_magnitude(0);
  objective_ct.resize(integer_objective_.size());
  int i = 0;
  for (const auto& [col, coeff] : integer_objective_) {
    const IntegerVariable var = integer_variables_[col.value()];
    objective_ct.vars[i] = var;
    objective_ct.coeffs[i] = -coeff;
    obj_coeff_magnitude = std::max(obj_coeff_magnitude, IntTypeAbs(coeff));
    ++i;
  }

  if (!base_ct_.FillFromLinearConstraint(objective_ct, expanded_lp_solution_,
                                         integer_trail_)) {
    return;
  }

  // If the magnitude is small enough, just try to add the full objective. Other
  // cuts will be derived in subsequent passes. Otherwise, try normal cut
  // heuristic that should result in a cut with reasonable coefficients.
  if (obj_coeff_magnitude < 1e9 &&
      constraint_manager_.AddCut(std::move(objective_ct), "Objective")) {
    return;
  }

  // If there are no integers (all Booleans), no need to try implied bounds
  // heuristics. By setting this to nullptr, we are a bit faster.
  ImpliedBoundsProcessor* ib_processor = nullptr;
  {
    bool some_ints = false;
    bool some_relevant_positions = false;
    for (const CutTerm& term : base_ct_.terms) {
      if (term.bound_diff > 1) some_ints = true;
      if (term.HasRelevantLpValue()) some_relevant_positions = true;
    }

    // If all values are integers, we will not be able to cut anything.
    if (!some_relevant_positions) return;
    if (some_ints) ib_processor = implied_bounds_processor_;
  }

  // Note that the indexing will survive the complement of terms below.
  const IntegerVariable first_slack(
      std::numeric_limits<IntegerVariable::ValueType>::max());
  if (ib_processor != nullptr) {
    if (!ib_processor->CacheDataForCut(first_slack, &base_ct_)) {
      ib_processor = nullptr;
    }
  }

  // Try knapsack.
  base_ct_.ComplementForPositiveCoefficients();
  cover_cut_helper_.ClearCache();
  if (cover_cut_helper_.TrySimpleKnapsack(base_ct_, ib_processor)) {
    PostprocessAndAddCut("Objective_K", cover_cut_helper_.Info(), first_slack,
                         cover_cut_helper_.cut());
  }

  // Try rounding.
  RoundingOptions options;
  options.max_scaling = parameters_.max_integer_rounding_scaling();
  options.use_tight_upper_ib =
      parameters_.use_tight_upper_implied_bounds_in_cuts();
  base_ct_.ComplementForSmallerLpValues();
  if (integer_rounding_cut_helper_.ComputeCut(options, base_ct_,
                                              ib_processor)) {
    PostprocessAndAddCut("Objective_R", integer_rounding_cut_helper_.Info(),
                         first_slack, integer_rounding_cut_helper_.cut());
  }
}

void LinearProgrammingConstraint::AddMirCuts() {
  // Heuristic to generate MIR_n cuts by combining a small number of rows. This
  // works greedily and follows more or less the MIR cut description in the
  // literature. We have a current cut, and we add one more row to it while
  // eliminating a variable of the current cut whose LP value is far from its
  // bound.
  //
  // A notable difference is that we randomize the variable we eliminate and
  // the row we use to do so. We still have weights to indicate our preferred
  // choices. This allows to generate different cuts when called again and
  // again.
  //
  // TODO(user): We could combine n rows to make sure we eliminate n variables
  // far away from their bounds by solving exactly in integer small linear
  // system.
  util_intops::StrongVector<ColIndex, IntegerValue> dense_cut(
      integer_variables_.size(), IntegerValue(0));
  SparseBitset<ColIndex> non_zeros_(ColIndex(integer_variables_.size()));

  // We compute all the rows that are tight, these will be used as the base row
  // for the MIR_n procedure below.
  const int num_cols = integer_variables_.size();
  const int num_rows = integer_lp_.size();
  std::vector<std::pair<RowIndex, IntegerValue>> base_rows;
  util_intops::StrongVector<RowIndex, double> row_weights(num_rows, 0.0);
  Fractional* lb_with_slack = simplex_.MutableLowerBounds()->data();
  Fractional* ub_with_slack = simplex_.MutableUpperBounds()->data();
  for (RowIndex row(0); row < num_rows; ++row) {
    // We only consider tight rows.
    // We use both the status and activity to have as much options as possible.
    //
    // TODO(user): shall we consider rows that are not tight?
    // TODO(user): Ignore trivial rows? Note that we do that for MIR1 since it
    // cannot be good.
    const auto status = simplex_.GetConstraintStatus(row);
    const double activity = simplex_.GetConstraintActivity(row);
    const double ct_lb = -ub_with_slack[num_cols + row.value()];
    const double ct_ub = -lb_with_slack[num_cols + row.value()];
    const bool tight_ub = activity > ct_ub - 1e-4 ||
                          status == glop::ConstraintStatus::AT_UPPER_BOUND ||
                          status == glop::ConstraintStatus::FIXED_VALUE;
    const bool tight_lb = activity < ct_lb + 1e-4 ||
                          status == glop::ConstraintStatus::AT_LOWER_BOUND ||
                          status == glop::ConstraintStatus::FIXED_VALUE;
    if (tight_ub || tight_lb) {
      // Skip tight rows whose variables are all integral at bounds: MIR_1 has
      // zero violation on them, and MIR_n row aggregation only pivots on
      // variables strictly away from their bounds (which includes degenerate
      // basic variables at an interior integer value).
      bool has_fractional_or_interior = false;
      for (const ColIndex col : IntegerLpRowCols(row)) {
        const double lp_val = lp_solution_[col.value()];
        if (std::abs(lp_val - std::round(lp_val)) > 1e-4) {
          has_fractional_or_interior = true;
          break;
        }
        if (simplex_.GetVariableStatus(col) == glop::VariableStatus::BASIC) {
          const IntegerVariable var = integer_variables_[col.value()];
          const double lb = ToDouble(integer_trail_->LevelZeroLowerBound(var));
          const double ub = ToDouble(integer_trail_->LevelZeroUpperBound(var));
          if (std::min(ub - lp_val, lp_val - lb) > 1e-2) {
            has_fractional_or_interior = true;
            break;
          }
        }
      }
      if (has_fractional_or_interior) {
        if (tight_ub) base_rows.push_back({row, IntegerValue(1)});
        if (tight_lb) base_rows.push_back({row, IntegerValue(-1)});
      }
    }

    // For now, we use the dual values for the row "weights".
    //
    // Note that we use the dual at LP scale so that it makes more sense when
    // we compare different rows since the LP has been scaled.
    //
    // TODO(user): In Kati Wolter PhD "Implementation of Cutting Plane
    // Separators for Mixed Integer Programs" which describes SCIP's MIR cuts
    // implementation (or at least an early version of it), a more complex
    // score is used.
    //
    // NOTE(user): Because we only consider tight rows under the current lp
    // solution (i.e. non-basic rows), most should have a non-zero dual
    // values. But there are some degenerate problems where these rows have a
    // really low weight (or even zero), and having only weights of exactly
    // zero in std::discrete_distribution will result in a crash.
    row_weights[row] =
        std::max(Fractional(1e-8), std::abs(simplex_.GetDualValue(row)));
  }

  // The code here can be really slow, so we put a limit on the number of
  // entries we process. We randomize the base_rows so that on the next calls
  // we do not do exactly the same if we can't process many base rows.
  int64_t dtime_num_entries = 0;
  std::shuffle(base_rows.begin(), base_rows.end(), random_);

  std::vector<double> weights;
  SparseBitset<RowIndex> used_rows{RowIndex(num_rows)};
  std::vector<std::pair<RowIndex, IntegerValue>> integer_multipliers;
  const auto matrix = simplex_.MatrixWithSlack().view();
  for (const std::pair<RowIndex, IntegerValue>& entry : base_rows) {
    if (time_limit_->LimitReached()) break;
    if (dtime_num_entries > 1e6) break;

    const glop::RowIndex base_row = entry.first;
    const IntegerValue multiplier = entry.second;

    // First try to generate a cut directly from this base row (MIR1).
    //
    // NOTE(user): We abort on success like it seems to be done in the
    // literature. Note that we don't succeed that often in generating an
    // efficient cut, so I am not sure aborting will make a big difference
    // speedwise. We might generate similar cuts though, but hopefully the cut
    // management can deal with that.
    integer_multipliers = {entry};
    if ((multiplier > 0 && !integer_lp_[base_row].ub_is_trivial) ||
        (multiplier < 0 && !integer_lp_[base_row].lb_is_trivial)) {
      dtime_num_entries += integer_lp_[base_row].num_terms;
      if (AddCutFromConstraints("MIR_1", integer_multipliers)) continue;
      if (problem_proven_infeasible_by_cuts_) return;
    }

    // Cleanup.
    for (const ColIndex col : non_zeros_.PositionsSetAtLeastOnce()) {
      dense_cut[col] = IntegerValue(0);
    }
    non_zeros_.ResetAllToFalse();

    // Copy cut.
    const LinearConstraintInternal& ct = integer_lp_[entry.first];
    for (int i = 0; i < ct.num_terms; ++i) {
      const int index = ct.start_in_buffer + i;
      const ColIndex col = integer_lp_cols_[index];
      const IntegerValue coeff = integer_lp_coeffs_[index];
      non_zeros_.Set(col);
      dense_cut[col] += coeff * multiplier;
    }

    used_rows.ResetAllToFalse();
    used_rows.Set(entry.first);

    // We will aggregate at most kMaxAggregation more rows.
    //
    // TODO(user): optim + tune.
    const int kMaxAggregation = 5;
    for (int i = 0; i < kMaxAggregation; ++i) {
      // First pick a variable to eliminate. We currently pick a random one with
      // a weight that depends on how far it is from its closest bound.
      IntegerValue max_magnitude(0);
      weights.clear();
      std::vector<ColIndex> col_candidates;
      {
        const auto cur_positions = non_zeros_.PositionsSetAtLeastOnce();
        DeterministicTimer<{.scale = 2.0e-08, .offset = 3.3e-07}> timer(
            time_limit_, cur_positions.size());
        for (const ColIndex col : cur_positions) {
          if (dense_cut[col] == 0) continue;

          max_magnitude = std::max(max_magnitude, IntTypeAbs(dense_cut[col]));
          const int col_degree = matrix.ColumnNumEntries(col).value();
          if (col_degree <= 1) continue;
          if (simplex_.GetVariableStatus(col) != glop::VariableStatus::BASIC) {
            continue;
          }

          const IntegerVariable var = integer_variables_[col.value()];
          const double lp_value = expanded_lp_solution_[var];
          const double lb = ToDouble(integer_trail_->LevelZeroLowerBound(var));
          const double ub = ToDouble(integer_trail_->LevelZeroUpperBound(var));
          const double bound_distance = std::min(ub - lp_value, lp_value - lb);
          if (bound_distance > 1e-2) {
            weights.push_back(bound_distance);
            col_candidates.push_back(col);
          }
        }
      }
      if (col_candidates.empty()) break;

      const ColIndex var_to_eliminate =
          col_candidates[WeightedPick(weights, random_)];

      // What rows can we add to eliminate var_to_eliminate?
      std::vector<RowIndex> possible_rows;
      weights.clear();
      dtime_num_entries += matrix.ColumnNumEntries(var_to_eliminate).value();
      {
        DeterministicTimer<{.scale = 1.9e-08, .offset = 5.1e-07}> timer(
            time_limit_, matrix.ColumnNumEntries(var_to_eliminate).value());
        for (const auto entry_index : matrix.Column(var_to_eliminate)) {
          const RowIndex row = matrix.EntryRow(entry_index);
          const glop::Fractional coeff = matrix.EntryCoefficient(entry_index);

          // We disallow all the rows that contain a variable that we already
          // eliminated (or are about to). This means that we choose rows that
          // form a "triangular" matrix on the position we choose to eliminate.
          if (used_rows[row]) continue;
          used_rows.Set(row);

          // Note that we consider all rows here, not only tight ones. This
          // makes a big difference on problem like blp-ic98.pb.gz. We can also
          // use the integrality of the slack when adding a non-tight row to
          // derive good cuts. Also, non-tight row will have a low weight, so
          // they should still be chosen after the tight ones in most
          // situations.
          bool add_row = false;
          if (!integer_lp_[row].ub_is_trivial) {
            if (coeff > 0.0) {
              if (dense_cut[var_to_eliminate] < 0) add_row = true;
            } else {
              if (dense_cut[var_to_eliminate] > 0) add_row = true;
            }
          }
          if (!integer_lp_[row].lb_is_trivial) {
            if (coeff > 0.0) {
              if (dense_cut[var_to_eliminate] > 0) add_row = true;
            } else {
              if (dense_cut[var_to_eliminate] < 0) add_row = true;
            }
          }
          if (add_row) {
            possible_rows.push_back(row);
            weights.push_back(row_weights[row]);
          }
        }
      }
      if (possible_rows.empty()) break;

      const RowIndex row_to_combine =
          possible_rows[WeightedPick(weights, random_)];

      // Find the coefficient of the variable to eliminate.
      IntegerValue to_combine_coeff = 0;
      const LinearConstraintInternal& ct_to_combine =
          integer_lp_[row_to_combine];
      for (int i = 0; i < ct_to_combine.num_terms; ++i) {
        const int index = ct_to_combine.start_in_buffer + i;
        if (integer_lp_cols_[index] == var_to_eliminate) {
          to_combine_coeff = integer_lp_coeffs_[index];
          break;
        }
      }
      CHECK_NE(to_combine_coeff, 0);

      IntegerValue mult1 = -to_combine_coeff;
      IntegerValue mult2 = dense_cut[var_to_eliminate];
      CHECK_NE(mult2, 0);
      if (mult1 < 0) {
        mult1 = -mult1;
        mult2 = -mult2;
      }

      const IntegerValue gcd = IntegerValue(
          std::gcd(std::abs(mult1.value()), std::abs(mult2.value())));
      CHECK_NE(gcd, 0);
      mult1 /= gcd;
      mult2 /= gcd;

      // Overflow detection.
      //
      // TODO(user): do that in the possible_rows selection? only problem is
      // that we do not have the integer coefficient there...
      for (std::pair<RowIndex, IntegerValue>& entry : integer_multipliers) {
        max_magnitude = std::max(max_magnitude, IntTypeAbs(entry.second));
      }
      IntegerValue bound = 0;
      if (!AddProductTo(max_magnitude, IntTypeAbs(mult1), &bound) ||
          !AddProductTo(infinity_norms_[row_to_combine], IntTypeAbs(mult2),
                        &bound)) {
        break;
      }

      for (std::pair<RowIndex, IntegerValue>& entry : integer_multipliers) {
        dtime_num_entries += integer_lp_[entry.first].num_terms;
        entry.second *= mult1;
      }
      dtime_num_entries += integer_lp_[row_to_combine].num_terms;
      integer_multipliers.push_back({row_to_combine, mult2});

      // TODO(user): Not super efficient to recombine the rows.
      if (AddCutFromConstraints(absl::StrCat("MIR_", i + 2),
                                integer_multipliers)) {
        break;
      }
      if (problem_proven_infeasible_by_cuts_) return;

      // Minor optim: the computation below is only needed if we do one more
      // iteration.
      if (i + 1 == kMaxAggregation) break;

      {
        DeterministicTimer<{.scale = 1.0e-08, .offset = 1.6e-07}> timer(
            time_limit_, ct_to_combine.num_terms);
        for (const ColIndex col : non_zeros_.PositionsSetAtLeastOnce()) {
          dense_cut[col] *= mult1;
        }
        for (int i = 0; i < ct_to_combine.num_terms; ++i) {
          const int index = ct_to_combine.start_in_buffer + i;
          const ColIndex col = integer_lp_cols_[index];
          const IntegerValue coeff = integer_lp_coeffs_[index];
          non_zeros_.Set(col);
          dense_cut[col] += coeff * mult2;
        }
      }
    }
  }
}

void LinearProgrammingConstraint::AddZeroHalfCuts() {
  if (time_limit_->LimitReached()) return;

  tmp_lp_values_.clear();
  tmp_var_lbs_.clear();
  tmp_var_ubs_.clear();
  for (const IntegerVariable var : integer_variables_) {
    tmp_lp_values_.push_back(expanded_lp_solution_[var]);
    tmp_var_lbs_.push_back(integer_trail_->LevelZeroLowerBound(var));
    tmp_var_ubs_.push_back(integer_trail_->LevelZeroUpperBound(var));
  }

  // TODO(user): See if it makes sense to try to use implied bounds there.
  zero_half_cut_helper_.ProcessVariables(tmp_lp_values_, tmp_var_lbs_,
                                         tmp_var_ubs_);
  {
    DeterministicTimer<{.scale = 5.1e-08, .offset = 4.3e-06}> timer(
        time_limit_, integer_lp_.size());
    for (glop::RowIndex row(0); row < integer_lp_.size(); ++row) {
      // Even though we could use non-tight row, for now we prefer to use tight
      // ones.
      const auto status = simplex_.GetConstraintStatus(row);
      if (status == glop::ConstraintStatus::BASIC) continue;
      if (status == glop::ConstraintStatus::FREE) continue;

      zero_half_cut_helper_.AddOneConstraint(
          row, IntegerLpRowCols(row), IntegerLpRowCoeffs(row),
          integer_lp_[row].lb, integer_lp_[row].ub);
    }
  }
  for (const std::vector<std::pair<RowIndex, IntegerValue>>& multipliers :
       zero_half_cut_helper_.InterestingCandidates(random_)) {
    if (time_limit_->LimitReached()) break;

    // TODO(user): Make sure that if the resulting linear coefficients are not
    // too high, we do try a "divisor" of two and thus try a true zero-half cut
    // instead of just using our best MIR heuristic (which might still be better
    // though).
    AddCutFromConstraints("ZERO_HALF", multipliers);
    if (problem_proven_infeasible_by_cuts_) return;
  }
}

void LinearProgrammingConstraint::AddFlowPathCuts() {
  if (!objective_is_defined_) return;
  if (time_limit_->LimitReached()) return;

  bool has_non_binary = false;
  for (const IntegerVariable var : integer_variables_) {
    if (integer_trail_->LevelZeroLowerBound(var) + 1 <
        integer_trail_->LevelZeroUpperBound(var)) {
      has_non_binary = true;
      break;
    }
  }
  if (!has_non_binary) return;

  tmp_lp_values_.clear();
  tmp_var_lbs_.clear();
  tmp_var_ubs_.clear();
  for (const IntegerVariable var : integer_variables_) {
    tmp_lp_values_.push_back(expanded_lp_solution_[var]);
    tmp_var_lbs_.push_back(integer_trail_->LevelZeroLowerBound(var));
    tmp_var_ubs_.push_back(integer_trail_->LevelZeroUpperBound(var));
  }

  if (!flow_path_cut_helper_.ProcessVariables(tmp_lp_values_, tmp_var_lbs_,
                                              tmp_var_ubs_)) {
    return;
  }
  const auto& all_constraints = constraint_manager_.AllConstraints();
  const auto& lp_constraints = constraint_manager_.LpConstraints();
  for (glop::RowIndex row(0); row < integer_lp_.size(); ++row) {
    if (all_constraints[lp_constraints[row.value()]].is_deletable) continue;
    if (simplex_.GetConstraintStatus(row) == glop::ConstraintStatus::FREE) {
      continue;
    }
    flow_path_cut_helper_.AddOneConstraint(
        row, IntegerLpRowCols(row), IntegerLpRowCoeffs(row),
        integer_lp_[row].lb, integer_lp_[row].ub,
        integer_lp_[row].lb_is_trivial, integer_lp_[row].ub_is_trivial);
  }
  constexpr int kMaxAddedCutsPerRound = 50;
  int num_added = 0;
  for (const absl::Span<const std::pair<RowIndex, IntegerValue>> multipliers :
       flow_path_cut_helper_.InterestingCandidates(random_)) {
    if (time_limit_->LimitReached()) break;
    if (AddCutFromConstraints("FLOW_PATH", multipliers)) {
      if (++num_added >= kMaxAddedCutsPerRound) break;
    }
    if (problem_proven_infeasible_by_cuts_) return;
  }
}

void LinearProgrammingConstraint::UpdateSimplexIterationLimit(
    const int64_t min_iter, const int64_t max_iter) {
  if (parameters_.linearization_level() < 2) return;
  int64_t num_cols = 0;
  const int64_t num_degenerate_columns = CalculateDegeneracy(&num_cols);
  if (num_cols <= 0) {
    return;
  }
  CHECK_GT(num_cols, 0);
  const int64_t decrease_factor = (10 * num_degenerate_columns) / num_cols;
  if (simplex_.GetProblemStatus() == glop::ProblemStatus::DUAL_FEASIBLE) {
    // We reached here probably because we predicted wrong. We use this as a
    // signal to increase the iterations or punish less for degeneracy compared
    // to the other part.
    if (is_degenerate_) {
      next_simplex_iter_ =
          (num_cols / 40) / std::max(int64_t{1}, decrease_factor);
    } else {
      next_simplex_iter_ *= 2;
    }
  } else if (simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL) {
    if (is_degenerate_) {
      next_simplex_iter_ =
          (num_cols / 40) / std::max(int64_t{1}, 2 * decrease_factor);
    } else {
      // This is the most common case. We use the size of the problem to
      // determine the limit and ignore the previous limit.
      next_simplex_iter_ = num_cols / 40;
    }
  }
  next_simplex_iter_ =
      std::max(min_iter, std::min(max_iter, next_simplex_iter_));
}

bool LinearProgrammingConstraint::Propagate() {
  CHECK(!sat_solver_->ModelIsUnsat());

  const int old_num_force = num_force_lp_call_on_next_propagate_;
  num_force_lp_call_on_next_propagate_ = 0;
  if (!enabled_) return true;
  if (time_limit_->LimitReached()) return true;
  if (trail_->CurrentDecisionLevel() > 0 &&
      OptimalConstraintsUseTooMuchMemory()) {
    return true;
  }
  if (!objective_is_defined_ && trail_->CurrentDecisionLevel() > 0 &&
      old_num_force == 0 && parameters_.linearization_level() < 10) {
    if (non_root_lp_skip_counter_ > 0) {
      --non_root_lp_skip_counter_;
      return true;
    }
  }
  const int64_t timestamp_at_function_start = integer_trail_->num_enqueues();

  // Because of AlwaysCallAtLevelZero(), this function might be called many
  // times at level zero in case of frequent restarts, or if we just call
  // Propagate() many times in a row. This could happen because most of the code
  // assumes Propagate() is O(1) at fixed point.
  //
  // To alleviate any issue, we have some throttling in place, where we abort
  // if the deterministic time spent after the last level zero "solve" is lower
  // than the effort spent on that last solve.
  //
  // We use a really high level to disable this in some TEST only.
  //
  // TODO(user): also use the logic of lp_at_level_zero_is_final_. If we don't
  // have new info, there is no reason to rerun it. harder to make sure we
  // don't miss anything though.
  const double dtime_at_function_start =
      time_limit_->GetElapsedDeterministicTime();
  if (trail_->CurrentDecisionLevel() == 0 && old_num_force == 0 &&
      parameters_.linearization_level() < 10) {
    const double interval =
        dtime_at_function_start - last_root_level_deterministic_time_;
    if (last_root_level_deterministic_duration_ > interval) {
      ++num_root_level_skips_;
      return true;
    }
    ++num_root_level_solves_;
  }
  const auto cleanup = ::absl::MakeCleanup([dtime_at_function_start, this]() {
    if (trail_->CurrentDecisionLevel() == 0) {
      const double dtime_at_exit = time_limit_->GetElapsedDeterministicTime();
      last_root_level_deterministic_time_ = dtime_at_exit;
      last_root_level_deterministic_duration_ =
          dtime_at_exit - dtime_at_function_start;
    }
  });

  UpdateBoundsOfLpVariables();

  // TODO(user): It seems the time we lose by not stopping early might be worth
  // it because we end up with a better explanation at optimality.
  if (/* DISABLES CODE */ (false) && objective_is_defined_) {
    // We put a limit on the dual objective since there is no point increasing
    // it past our current objective upper-bound (we will already fail as soon
    // as we pass it). Note that this limit is properly transformed using the
    // objective scaling factor and offset stored in lp_data_.
    //
    // Note that we use a bigger epsilon here to be sure that if we abort
    // because of this, we will report a conflict.
    simplex_params_.set_objective_upper_limit(
        static_cast<double>(integer_trail_->UpperBound(objective_cp_).value() +
                            100.0 * kCpEpsilon));
  }

  // Put an iteration limit on the work we do in the simplex for this call. Note
  // that because we are "incremental", even if we don't solve it this time we
  // will make progress towards a solve in the lower node of the tree search.
  if (trail_->CurrentDecisionLevel() == 0) {
    simplex_params_.set_max_number_of_iterations(
        parameters_.root_lp_iterations());
  } else {
    simplex_params_.set_max_number_of_iterations(next_simplex_iter_);
  }

  simplex_.SetParameters(simplex_params_);
  simplex_.SetRandom(random_);
  if (!SolveLp()) return true;
  if (!objective_is_defined_ && trail_->CurrentDecisionLevel() > 0 &&
      parameters_.linearization_level() < 10) {
    ++num_non_root_lp_solves_;
    if (simplex_.GetProblemStatus() == glop::ProblemStatus::DUAL_UNBOUNDED) {
      ++num_non_root_dual_unbounded_;
      non_root_lp_skip_period_ = 1;
      non_root_lp_skip_counter_ = 0;
    } else if (num_non_root_lp_solves_ >= 32 &&
               num_non_root_dual_unbounded_ * 100 < num_non_root_lp_solves_) {
      non_root_lp_skip_period_ =
          std::min<int64_t>(256, non_root_lp_skip_period_ * 2);
      non_root_lp_skip_counter_ = non_root_lp_skip_period_ - 1;
    }
  }
  if (!AnalyzeLp()) return false;

  // Add new constraints to the LP and resolve?
  int min_cuts_rounds = 1;
  int max_cuts_rounds = 1;
  bool allow_adaptive_root_rounds = false;
  if (trail_->CurrentDecisionLevel() == 0) {
    max_cuts_rounds = parameters_.max_cut_rounds_at_level_zero();
    min_cuts_rounds =
        std::min(parameters_.min_cut_rounds_at_level_zero(), max_cuts_rounds);
    if (!objective_is_defined_ && num_root_level_solves_ > 1) {
      min_cuts_rounds = std::min(1, max_cuts_rounds);
      max_cuts_rounds = min_cuts_rounds;
    } else if (min_cuts_rounds < max_cuts_rounds) {
      if (objective_is_defined_ && parameters_.cut_level() > 0) {
        allow_adaptive_root_rounds = true;
        if (num_root_level_solves_ > 1) {
          max_cuts_rounds =
              std::max(min_cuts_rounds, std::min(max_cuts_rounds, 5));
        }
      } else {
        max_cuts_rounds = min_cuts_rounds;
      }
    }
  }
  const double max_adaptive_dtime = num_root_level_solves_ <= 1 ? 5.0 : 1.0;
  const int max_stall_rounds = num_root_level_solves_ <= 1 ? 2 : 1;
  int stall_rounds = 0;
  int cuts_round = 0;
  while (simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL &&
         cuts_round < max_cuts_rounds && !time_limit_->LimitReached()) {
    // We are about to spend some effort finding cuts or changing the LP.
    // If one of the LP solve done by this function propagated something, it
    // seems better to reach the propagation fix point first before doing that.
    //
    // Heuristic: if we seem to be in a propagation loop, we might need more
    // cut/lazy-constraints in order to just get out of it, so we loop only if
    // num_force_lp_call_on_next_propagate_ is small.
    if (integer_trail_->num_enqueues() > timestamp_at_function_start &&
        old_num_force < 3) {
      num_force_lp_call_on_next_propagate_ = old_num_force + 1;
      watcher_->CallAgainDuringThisPropagation();
      MaybeTryCompleteContinuousLpSolution();
      return true;
    }

    // We wait for the first batch of problem constraints to be added before we
    // begin to generate cuts. Note that we rely on num_solves_ since on some
    // problems there are no other constraints than the cuts.
    cuts_round++;
    if (parameters_.cut_level() > 0 &&
        (num_solves_ > 1 || !parameters_.add_lp_constraints_lazily())) {
      // This must be called first.
      implied_bounds_processor_->RecomputeCacheAndSeparateSomeImpliedBoundCuts(
          extended_integer_variables_, expanded_lp_solution_);
      if (parameters_.add_rlt_cuts()) {
        rlt_cut_helper_.Initialize(extended_integer_variables_);
      }

      // The "generic" cuts are currently part of this class as they are using
      // data from the current LP.
      //
      // TODO(user): Refactor so that they are just normal cut generators?
      const int level = trail_->CurrentDecisionLevel();
      if (trail_->CurrentDecisionLevel() == 0) {
        problem_proven_infeasible_by_cuts_ = false;
        if (parameters_.add_objective_cut()) AddObjectiveCut();
        if (parameters_.add_mir_cuts()) AddMirCuts();
        if (!problem_proven_infeasible_by_cuts_ &&
            parameters_.add_flow_path_cuts()) {
          AddFlowPathCuts();
        }
        if (!problem_proven_infeasible_by_cuts_ && parameters_.add_cg_cuts()) {
          AddCGCuts();
        }
        if (!problem_proven_infeasible_by_cuts_ &&
            parameters_.add_zero_half_cuts()) {
          AddZeroHalfCuts();
        }
        if (problem_proven_infeasible_by_cuts_) {
          return integer_trail_->ReportConflict({});
        }
        top_n_cuts_.TransferToManager(&constraint_manager_);
      }

      // Try to add cuts.
      if (level == 0 || !parameters_.only_add_cuts_at_level_zero()) {
        for (CutGenerator& generator : cut_generators_) {
          if (time_limit_->LimitReached()) break;
          if (level > 0 && generator.only_run_at_level_zero) continue;
          if (!generator.generate_cuts(&constraint_manager_)) return false;
        }
      }

      implied_bounds_processor_->IbCutPool().TransferToManager(
          &constraint_manager_);
      implied_bounds_processor_->AmoIbCutPool().TransferToManager(
          &constraint_manager_);
    }
    if (time_limit_->LimitReached()) break;

    int num_added = 0;
    if (constraint_manager_.ChangeLp(&state_, &num_added)) {
      ++num_lp_changes_;
      simplex_.LoadStateForNextSolve(state_);
      if (!CreateLpFromConstraintManager()) {
        sat_solver_->NotifyThatModelIsUnsat();
        return integer_trail_->ReportConflict({});
      }

      // If the scaling of the unchanged rows is the same as before, this
      // allows the simplex to transfer the dual steepest edge norms of the
      // previous solve instead of recomputing all of them, which can be the
      // bottleneck on large LPs.
      if (lp_scaling_is_incremental_) {
        simplex_.SetOldRowIndicesForNextSolve(
            constraint_manager_.OldLpRowOfLpRow());
      }

      // If we didn't add any new constraint, we delay the next Solve() since
      // likely the optimal didn't change.
      if (num_added == 0) {
        break;
      }

      const double old_obj = simplex_.GetObjectiveValue();
      if (!SolveLp()) return true;
      if (!AnalyzeLp()) return false;

      if (simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL) {
        const double new_obj = simplex_.GetObjectiveValue();
        const double obj_gain = new_obj - old_obj;
        VLOG(3) << "Relaxation improvement " << old_obj << " -> " << new_obj
                << " diff: " << obj_gain
                << " level: " << trail_->CurrentDecisionLevel();
        if (allow_adaptive_root_rounds && cuts_round >= min_cuts_rounds) {
          const double min_gain = 1e-4 * std::max(1.0, std::abs(old_obj));
          const double elapsed_dtime =
              time_limit_->GetElapsedDeterministicTime() -
              dtime_at_function_start;
          if (obj_gain < min_gain) {
            ++stall_rounds;
          } else {
            stall_rounds = 0;
          }
          if (stall_rounds >= max_stall_rounds ||
              elapsed_dtime >= max_adaptive_dtime) {
            break;
          }
        }
      }
    } else {
      if (trail_->CurrentDecisionLevel() == 0) {
        lp_at_level_zero_is_final_ = true;
      }
      break;
    }
  }

  MaybeTryCompleteContinuousLpSolution();
  return true;
}

absl::int128 LinearProgrammingConstraint::GetImpliedLowerBound(
    const LinearLE128& terms) const {
  absl::int128 lower_bound(0);
  const int size = terms.num_terms;
  for (int i = 0; i < size; ++i) {
    const IntegerVariable var = terms.vars[i];
    const IntegerValue coeff = terms.coeffs[i];
    const IntegerValue bound = coeff > 0 ? integer_trail_->LowerBound(var)
                                         : integer_trail_->UpperBound(var);
    lower_bound += absl::int128(bound.value()) * absl::int128(coeff.value());
  }
  return lower_bound;
}

void LinearProgrammingConstraint::IgnoreTrivialConstraintMultipliers(
    std::vector<std::pair<RowIndex, double>>* lp_multipliers) {
  int new_size = 0;
  {
    DeterministicTimer<{.scale = 9.1e-09, .offset = 3.0e-07}> timer(
        time_limit_, lp_multipliers->size());
    for (const std::pair<RowIndex, double>& p : *lp_multipliers) {
      const RowIndex row = p.first;
      const Fractional lp_multi = p.second;
      if (lp_multi > 0.0 && integer_lp_[row].ub_is_trivial) continue;
      if (lp_multi < 0.0 && integer_lp_[row].lb_is_trivial) continue;
      (*lp_multipliers)[new_size++] = p;
    }
  }
  lp_multipliers->resize(new_size);
}

namespace {

// Equivalent to FastStepUp(v) for doubles with sign bit 0 (v >= +0.0, not -0.0,
// not NaN). Inlined without branches in ScaleMultipliers() inner loops.
constexpr double FastStepUpNonNeg(double v) {
  static_assert(std::numeric_limits<double>::is_iec559);
  static_assert(std::numeric_limits<double>::radix == 2);
  static_assert(sizeof(double) == sizeof(uint64_t));
  constexpr int64_t kInfBits =
      std::bit_cast<int64_t>(std::numeric_limits<double>::infinity());
  const int64_t i = std::bit_cast<int64_t>(v);
  DCHECK_GE(i, 0);
  DCHECK_LE(i, kInfBits);
  return std::bit_cast<double>(i + (i != kInfBits));
}

// Returns a double >= n for any n >= 0. Exact when n < 2^53.
constexpr double NonNegInt64ToDoubleUb(int64_t n) {
  DCHECK_GE(n, 0);
  const double d = static_cast<double>(n);
  return n < (int64_t{1} << 53) ? d : FastStepUpNonNeg(d);
}

}  // namespace

bool LinearProgrammingConstraint::ScaleBound::IsFinite() const {
  return std::isfinite(scaled) && std::isfinite(unscaled);
}

void LinearProgrammingConstraint::ScaleBound::AddObjectiveTerm(
    int64_t abs_value) {
  if (abs_value == 0) return;
  scaled = FastStepUpNonNeg(scaled + NonNegInt64ToDoubleUb(abs_value));
}

void LinearProgrammingConstraint::ScaleBound::AddRowTermUb(
    double abs_mult, double abs_value_ub) {
  scaled = FastStepUpNonNeg(scaled + FastStepUpNonNeg(abs_mult * abs_value_ub));
  unscaled = FastStepUpNonNeg(unscaled + abs_value_ub);
}

void LinearProgrammingConstraint::ScaleBound::AddRowTerm(double abs_mult,
                                                         int64_t abs_value) {
  if (abs_value == 0) return;
  AddRowTermUb(abs_mult, NonNegInt64ToDoubleUb(abs_value));
}

int LinearProgrammingConstraint::ScaleBound::MaxShift(double cap) const {
  if (scaled <= 0.0) return std::numeric_limits<int>::max();
  // Since |round(x)| <= x + min(x, 0.5) for x >= 0, and `unscaled` holds an
  // upper bound on `sum |a_i|` (2x the 0.5-per-term rounding-error bound), a
  // shift `s` is safe if either:
  //   1. 2 * 2^s * scaled <= cap  <=>  scaled * 2^(s + 1) <= cap, or
  //   2. 2^s * scaled + 0.5 * unscaled <= cap (tight when unscaled << cap).
  const int e1 = MaxPowerOfTwoExponentWithinBound(scaled, cap);
  int s = (e1 == std::numeric_limits<int>::min()) ? e1 : (e1 - 1);
  const double half_unscaled = FastLdExp(unscaled, -1);
  if (half_unscaled < cap) {
    const double slack = ExactSumLb(cap, -half_unscaled);
    if (slack > 0.0) {
      s = std::max(s, MaxPowerOfTwoExponentWithinBound(scaled, slack));
    }
  }
  return s;
}

IntegerValue LinearProgrammingConstraint::ScaleMultipliers(
    absl::Span<const std::pair<RowIndex, double>> lp_multipliers,
    bool take_objective_into_account,
    std::vector<std::pair<RowIndex, IntegerValue>>* output) const {
  output->clear();
  if (lp_multipliers.empty()) return IntegerValue(0);

  // Pick the largest shift `s` such that rounding multipliers to
  // round(d_r * 2^s) (plus exact obj_scale = 2^s when enabled) provably keeps:
  //   - every column coefficient sum in [-kCoeffCap, kCoeffCap] (int64_t), and
  //   - the combined 128-bit RHS in [-kRhsCap, kRhsCap] (absl::int128).
  // All bounds use outward-rounded IEEE-754 ops (full_precision_inequalities.h)
  // so downstream <check_overflow=false> accumulation cannot overflow.
  ScaleBound global_bound;
  ScaleBound rhs_bound;
  if (take_objective_into_account) {
    global_bound.AddObjectiveTerm(objective_infinity_norm_.value());
    rhs_bound.AddObjectiveTerm(IntTypeAbs(integer_objective_offset_).value());
  }

  // Pass 1 (O(|lp_multipliers|)): multiplier range, coarse row-norm bound, and
  // 128-bit RHS bound.
  double max_magnitude = 0.0;
  double min_magnitude = std::numeric_limits<double>::infinity();
  {
    DeterministicTimer<{.scale = 1.7e-08, .offset = 1.0e-09}> timer(
        time_limit_, lp_multipliers.size());
    for (const auto [row, double_coeff] : lp_multipliers) {
      if (!std::isfinite(double_coeff)) {
        ++num_scaling_issues_;
        return IntegerValue(0);
      }
      const double abs_coeff = std::abs(double_coeff);
      if (abs_coeff == 0.0) continue;
      max_magnitude = std::max(max_magnitude, abs_coeff);
      min_magnitude = std::min(min_magnitude, abs_coeff);
      global_bound.AddRowTerm(abs_coeff, infinity_norms_[row].value());
      const IntegerValue bound =
          double_coeff > 0.0 ? integer_lp_[row].ub : integer_lp_[row].lb;
      rhs_bound.AddRowTerm(abs_coeff, IntTypeAbs(bound).value());
    }
  }
  if (max_magnitude == 0.0) return IntegerValue(0);
  if (!global_bound.IsFinite() || !rhs_bound.IsFinite()) {
    ++num_scaling_issues_;
    return IntegerValue(0);
  }

  // Exact IEEE-754 caps (no safety margin needed thanks to outward rounding):
  // - kCoeffCap = 2^63 - 1024 <= kMaxIntegerValue - 1 (= kMaxWantedCoeff).
  // - kRhsCap = 2^120 << kMaxSafeInt128 (= 2^125).
  const double kCoeffCap = FastStepDown(FastTwoExp(63));
  constexpr double kRhsCap = FastTwoExp(120);

  // Upper bound on `shift` independent of column sparsity: double exponent
  // range (<= 1020), individual multipliers (<= kCoeffCap), 128-bit RHS
  // (<= kRhsCap), and obj_scale (<= 2^62).
  int max_shift =
      std::min({1020, ScaleBound{max_magnitude, 1.0}.MaxShift(kCoeffCap),
                rhs_bound.MaxShift(kRhsCap)});
  if (take_objective_into_account) {
    max_shift = std::min(max_shift, 62);
  }

  int shift = std::min(max_shift, global_bound.MaxShift(kCoeffCap));

  // Pass 2 (sparse, only when needed): if the coarse row-norm bound limits
  // `shift` and not all multipliers are already exact integers at `shift`,
  // compute tighter per-column bounds over the active row nonzeros.
  const bool already_exact = shift + FastILogB(min_magnitude) >= 52 &&
                             (!take_objective_into_account || shift >= 0);
  if (shift < max_shift && !already_exact) {
    const int num_cols = extended_integer_variables_.size();
    if (tmp_col_scale_bounds_.size() < num_cols) {
      tmp_col_scale_bounds_.resize(num_cols);
      tmp_touched_cols_.resize(num_cols + 1);
    }
    ScaleBound* const col_bounds = tmp_col_scale_bounds_.data();
    int* touched_ptr = tmp_touched_cols_.data();
    // Every added term is nonzero, so `b.scaled` becomes strictly positive on
    // first touch. Branchless write into the `num_cols + 1` buffer avoids
    // unpredictable first-touch branches and vector capacity checks.
    auto get_col_bound = [&](int c) -> ScaleBound& {
      ScaleBound& b = col_bounds[c];
      *touched_ptr = c;
      touched_ptr += (b.scaled == 0.0);
      return b;
    };

    uint64_t work_done = 0;
    {
      DeterministicTimer<{.scale = 5.7e-09, .offset = 3.1e-07}> timer(
          time_limit_);
      if (take_objective_into_account) {
        work_done += integer_objective_.size();
        for (const auto [col, coeff] : integer_objective_) {
          if (coeff == 0) continue;
          get_col_bound(col.value())
              .AddObjectiveTerm(IntTypeAbs(coeff).value());
        }
      }
      for (const auto [row, double_coeff] : lp_multipliers) {
        const double abs_d = std::abs(double_coeff);
        if (abs_d == 0.0) continue;
        const auto cols = IntegerLpRowCols(row);
        const auto coeffs = IntegerLpRowCoeffs(row);
        const int num_terms = cols.size();
        const ColIndex* const cols_data = cols.data();
        const IntegerValue* const coeffs_data = coeffs.data();
        work_done += num_terms;
        if (infinity_norms_[row].value() < (int64_t{1} << 53)) {
          for (int i = 0; i < num_terms; ++i) {
            DCHECK_NE(coeffs_data[i], 0);
            get_col_bound(cols_data[i].value())
                .AddRowTermUb(abs_d, static_cast<double>(
                                         IntTypeAbs(coeffs_data[i]).value()));
          }
        } else {
          for (int i = 0; i < num_terms; ++i) {
            DCHECK_NE(coeffs_data[i], 0);
            get_col_bound(cols_data[i].value())
                .AddRowTermUb(abs_d, NonNegInt64ToDoubleUb(
                                         IntTypeAbs(coeffs_data[i]).value()));
          }
        }
      }
      timer.Advance(work_done);
    }

    shift = max_shift;
    bool all_finite = true;
    // Fast filter: whenever `2 * 2^shift * bound.scaled <= kCoeffCap`
    // (equivalently `bound.scaled <= kCoeffCap * 2^{-(shift + 1)}`, exact for
    // `shift in [-961, 1020]` and always true for `shift <= -962`),
    // `bound.MaxShift(kCoeffCap) >= shift` holds without calling `MaxShift`.
    auto safe_scaled_for = [&](int s) -> double {
      return s <= -962 ? std::numeric_limits<double>::infinity()
                       : FastLdExp(kCoeffCap, -(s + 1));
    };
    double safe_scaled = safe_scaled_for(shift);
    const int num_touched = touched_ptr - tmp_touched_cols_.data();
    const int* const touched_data = tmp_touched_cols_.data();
    for (int i = 0; i < num_touched; ++i) {
      const int c = touched_data[i];
      const ScaleBound bound = std::exchange(col_bounds[c], {});
      if (!bound.IsFinite()) {
        all_finite = false;
      } else if (bound.scaled > safe_scaled) {
        const int col_shift = bound.MaxShift(kCoeffCap);
        if (col_shift < shift) {
          shift = col_shift;
          safe_scaled = safe_scaled_for(shift);
        }
      }
    }
    if (!all_finite) {
      ++num_scaling_issues_;
      return IntegerValue(0);
    }
  }

  // Abort if even the largest multiplier would scale below 1 (2^shift * max<1).
  if (shift + FastILogB(max_magnitude) < 0) {
    ++num_scaling_issues_;
    return IntegerValue(0);
  }

  // Round each multiplier to round(d_r * 2^shift) and divide by the overall
  // GCD.
  int64_t obj_scale =
      (take_objective_into_account && shift >= 0) ? (int64_t{1} << shift) : 0;
  int64_t gcd = obj_scale;
  output->reserve(lp_multipliers.size());
  {
    DeterministicTimer<{.scale = 2.4e-08, .offset = 3.0e-07}> timer(
        time_limit_, lp_multipliers.size());
    for (const auto [row, double_coeff] : lp_multipliers) {
      const double rounded =
          RoundToPrecision(FastLdExp(double_coeff, shift), 0);
      DCHECK(std::isfinite(rounded));
      DCHECK_LE(std::abs(rounded), kCoeffCap);
      const IntegerValue coeff(static_cast<int64_t>(rounded));
      if (coeff != 0) {
        if (gcd != 1) gcd = std::gcd(gcd, std::abs(coeff.value()));
        output->push_back({row, coeff});
      }
    }
  }
  if (gcd > 1) {
    obj_scale /= gcd;
    for (auto& entry : *output) {
      entry.second /= gcd;
    }
  }
  return IntegerValue(obj_scale);
}

template <bool check_overflow>
bool LinearProgrammingConstraint::ComputeNewLinearConstraint(
    absl::Span<const std::pair<RowIndex, IntegerValue>> integer_multipliers,
    ScatteredIntegerVector* scattered_vector, absl::int128* upper_bound) const {
  // Initialize the new constraint.
  *upper_bound = 0;
  scattered_vector->ClearAndResize(extended_integer_variables_.size());

  // Compute the new constraint by taking the linear combination given by
  // integer_multipliers of the integer constraints in integer_lp_.
  DeterministicTimer<{.scale = 5.7e-09, .offset = 3.1e-07}> timer(time_limit_);
  uint64_t work2 = 0;
  for (const std::pair<RowIndex, IntegerValue>& term : integer_multipliers) {
    const RowIndex row = term.first;
    const IntegerValue multiplier = term.second;
    DCHECK_LT(row, integer_lp_.size());
    if (multiplier == 0) continue;

    // Update the constraint.
    work2 += IntegerLpRowCols(row).size();
    if (!scattered_vector->AddLinearExpressionMultiple<check_overflow>(
            multiplier, IntegerLpRowCols(row), IntegerLpRowCoeffs(row),
            infinity_norms_[row])) {
      timer.Advance(work2);
      return false;
    }

    // Update the upper bound.
    const IntegerValue bound =
        multiplier > 0 ? integer_lp_[row].ub : integer_lp_[row].lb;
    if constexpr (check_overflow) {
      if (!AddProductTo128(multiplier, bound, upper_bound)) {
        timer.Advance(work2);
        return false;
      }
    } else {
      *upper_bound +=
          absl::int128(multiplier.value()) * absl::int128(bound.value());
    }
  }
  timer.Advance(work2);

  return true;
}

bool LinearProgrammingConstraint::AdjustSingleRow(
    int idx, bool allow_sign_change, glop::ColIndex fixed_col,
    absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
        integer_multipliers,
    ScatteredIntegerVector* scattered_vector, absl::int128* upper_bound,
    bool* blocked_by_sign_change) const {
  const IntegerValue kMaxWantedCoeff = kMaxIntegerValue - 1;
  const RowIndex row = integer_multipliers[idx].first;
  const IntegerValue initial_multiplier = integer_multipliers[idx].second;
  if (initial_multiplier == 0 || infinity_norms_[row] == 0) return false;
  const IntegerValue multiplier = tmp_adjust_multipliers_[idx];

  // We only allow changes of the form "multiplier += to_add" with to_add in
  // [-neg_limit, pos_limit].
  //
  // We do not want to_add * row to overflow.
  int64_t neg_limit = row_max_step_[row];
  int64_t pos_limit = neg_limit;

  // Make sure we never change the sign of the multiplier (relative to
  // initial_multiplier), except if the row is an equality in which case we
  // don't care.
  const LinearConstraintInternal& ct = integer_lp_[row];
  const bool use_ub = initial_multiplier > 0;
  if (ct.ub != ct.lb) {
    if (use_ub) {
      neg_limit = std::min(neg_limit, std::max<int64_t>(0, multiplier.value()));
    } else {
      pos_limit =
          std::min(pos_limit, std::max<int64_t>(0, -multiplier.value()));
    }
  }

  // Make sure multiplier + to_add never overflows.
  if (multiplier > 0) {
    pos_limit = std::min(
        pos_limit,
        std::max<int64_t>(0, kMaxWantedCoeff.value() - multiplier.value()));
  } else if (multiplier < 0) {
    neg_limit = std::min(
        neg_limit,
        std::max<int64_t>(0, kMaxWantedCoeff.value() + multiplier.value()));
  }

  // Make sure upper_bound + to_add * row_bound never overflows 128-bit RHS cap.
  const IntegerValue row_bound = use_ub ? ct.ub : ct.lb;
  if (row_bound != 0) {
    constexpr absl::int128 kMaxWantedRhs = absl::int128(1) << 120;
    const absl::int128 abs_row_bound(std::abs(row_bound.value()));
    const int64_t max_limit = std::max(pos_limit, neg_limit);
    if (absl::int128(max_limit) * abs_row_bound > kMaxWantedRhs) {
      const int64_t max_step =
          static_cast<int64_t>(kMaxWantedRhs / abs_row_bound);
      pos_limit = std::min(pos_limit, max_step);
      neg_limit = std::min(neg_limit, max_step);
    }
    if (*upper_bound != 0) {
      const absl::int128 abs_ub =
          *upper_bound > 0 ? *upper_bound : -*upper_bound;
      const absl::int128 headroom =
          abs_ub < kMaxWantedRhs ? kMaxWantedRhs - abs_ub : absl::int128(0);
      // NOMUTANTS -- Defensive 128-bit RHS overflow guard near 2^120.
      int64_t& limit =
          ((*upper_bound > 0) == (row_bound > 0)) ? pos_limit : neg_limit;
      if (absl::int128(limit) * abs_row_bound > headroom) {
        limit = static_cast<int64_t>(headroom / abs_row_bound);
      }
    }
  }
  if (pos_limit == 0 && neg_limit == 0) return false;

  // Largest step in each direction that does not flip the sign of any non-fixed
  // column's coefficient in scattered_vector.
  int64_t pos_no_flip = pos_limit;
  int64_t neg_no_flip = neg_limit;

  // If we add the row to scattered_vector (increasing multiplier by 1),
  // positive_diff indicates by how much upper_bound -
  // ImpliedLB(scattered_vector) changes before any non-zero column coefficient
  // flips sign; -negative_diff is the analogous change when decreasing
  // multiplier by 1. Because !PossibleOverflow() holds on every LP row, all
  // sums of coeff * bound fit in absl::int128 without overflow.
  //
  // Columns with 0 < |current| < |coeff| flip sign already on the first unit
  // step (q = 0); their extra slack jump on step 1 and slope increase for
  // steps > 1 are accumulated in *_q0_partial and *_q0_full.
  absl::int128 common_diff = absl::int128(row_bound.value());
  absl::int128 positive_diff = 0;
  absl::int128 negative_diff = 0;
  absl::int128 pos_q0_partial = 0;
  absl::int128 pos_q0_full = 0;
  absl::int128 neg_q0_partial = 0;
  absl::int128 neg_q0_full = 0;
  bool has_pos_kinks = false;
  bool has_neg_kinks = false;

  const int num_terms = ct.num_terms;
  const ColIndex* const cols = integer_lp_cols_.data() + ct.start_in_buffer;
  const IntegerValue* const coeffs =
      integer_lp_coeffs_.data() + ct.start_in_buffer;
  const ColBounds* const cached_bounds = tmp_col_bounds_.data();
  const IntegerValue* const scattered_values = scattered_vector->dense_data();
  const int64_t max_wanted = kMaxWantedCoeff.value();

  DeterministicTimer<{.scale = 1.6e-08, .offset = 1.5e-09}> timer(time_limit_,
                                                                  num_terms);
  for (int i = 0; i < num_terms; ++i) {
    const ColIndex col = cols[i];
    if (col == fixed_col) return false;
    const int64_t coeff = coeffs[i].value();
    DCHECK_NE(coeff, 0);

    const int64_t lb = cached_bounds[col.value()].lb;
    const int64_t ub = cached_bounds[col.value()].ub;

    // Moving a variable away from zero can still improve the bound even if it
    // increases the number of non-zeros. Note that because of current == 0,
    // positive_diff and negative_diff are not the same.
    const int64_t current = scattered_values[col.value()].value();
    if (current == 0) {
      if (coeff > 0) {
        positive_diff -= absl::int128(coeff) * absl::int128(lb);
        negative_diff -= absl::int128(coeff) * absl::int128(ub);
      } else {
        positive_diff -= absl::int128(coeff) * absl::int128(ub);
        negative_diff -= absl::int128(coeff) * absl::int128(lb);
      }
      continue;
    }

    // Bound the step so (*scattered_vector)[col] stays within kMaxWantedCoeff,
    // and either forbid changing the sign of current (when !allow_sign_change,
    // except if lb == ub where the variable is fixed) or track sign-change
    // kinks.
    //
    // Corner cases:
    //  - std::abs(current) can be larger than kMaxWantedCoeff!
    //  - pos_limit * abs_coeff and neg_limit * abs_coeff never overflow int64_t
    //    because both limits were initialized using infinity_norms_[row] above.
    const int64_t abs_coeff = std::abs(coeff);
    const int64_t abs_current = std::abs(current);
    const int64_t overflow_threshold =
        std::max<int64_t>(0, max_wanted - abs_current);

    if ((current > 0) == (coeff > 0)) {  // Same sign.
      if (pos_limit * abs_coeff > overflow_threshold) {
        pos_limit = overflow_threshold / abs_coeff;
        pos_no_flip = std::min(pos_no_flip, pos_limit);
        if (pos_limit == 0 && neg_limit == 0) return false;
      }
      if (lb != ub) {
        if (abs_current < abs_coeff) {
          // Subtracting coeff flips the sign of current on step 1 (q = 0).
          neg_no_flip = 0;
          const absl::int128 width = absl::int128(ub) - absl::int128(lb);
          neg_q0_partial += absl::int128(abs_coeff - abs_current) * width;
          neg_q0_full += absl::int128(abs_coeff) * width;
        } else if (!allow_sign_change) {
          if (neg_no_flip * abs_coeff > abs_current) {
            neg_no_flip = abs_current / abs_coeff;
          }
        } else if (neg_limit * abs_coeff > abs_current) {
          has_neg_kinks = true;
        }
      }
    } else {
      if (neg_limit * abs_coeff > overflow_threshold) {
        neg_limit = overflow_threshold / abs_coeff;
        neg_no_flip = std::min(neg_no_flip, neg_limit);
        if (pos_limit == 0 && neg_limit == 0) return false;
      }
      if (lb != ub) {
        if (abs_current < abs_coeff) {
          // Adding coeff flips the sign of current on step 1 (q = 0).
          pos_no_flip = 0;
          const absl::int128 width = absl::int128(ub) - absl::int128(lb);
          pos_q0_partial += absl::int128(abs_coeff - abs_current) * width;
          pos_q0_full += absl::int128(abs_coeff) * width;
        } else if (!allow_sign_change) {
          if (pos_no_flip * abs_coeff > abs_current) {
            pos_no_flip = abs_current / abs_coeff;
          }
        } else if (pos_limit * abs_coeff > abs_current) {
          has_pos_kinks = true;
        }
      }
    }

    // This is how diff changes while current keeps its sign.
    const int64_t implied = current > 0 ? lb : ub;
    if (implied != 0) {
      common_diff -= absl::int128(coeff) * absl::int128(implied);
    }
  }

  positive_diff += common_diff;
  negative_diff += common_diff;

  // Only add a multiple of this row if it strictly tightens the constraint
  // slack upper_bound - ImpliedLB(scattered_vector). Because lb <= ub on every
  // column, negative_diff <= positive_diff, so at most one direction (+1 or -1)
  // can improve the slack:
  //  - When !allow_sign_change, the slack is linear on [0, *_no_flip], so the
  //    best step is *_no_flip (and if *_no_flip == 0, we record whether a q = 0
  //    sign flip would still tighten the constraint for a later pass).
  //  - When allow_sign_change, we check that step 1 still improves slack after
  //    any q = 0 sign flips, and compute the slope for steps > 1.
  int64_t dir = 0;
  int64_t limit = 0;
  absl::int128 slope = 0;
  bool has_kinks = false;
  if (positive_diff < 0 && pos_limit > 0) {
    if (!allow_sign_change) {
      if (pos_no_flip == 0) {
        if (positive_diff + pos_q0_partial < 0) *blocked_by_sign_change = true;
        return false;
      }
      dir = 1;
      limit = pos_no_flip;
    } else {
      if (positive_diff + pos_q0_partial >= 0) return false;
      dir = 1;
      limit = pos_limit;
      slope = positive_diff + pos_q0_full;
      has_kinks = has_pos_kinks;
    }
  } else if (negative_diff > 0 && neg_limit > 0) {
    if (!allow_sign_change) {
      if (neg_no_flip == 0) {
        if (-negative_diff + neg_q0_partial < 0) *blocked_by_sign_change = true;
        return false;
      }
      dir = -1;
      limit = neg_no_flip;
    } else {
      if (-negative_diff + neg_q0_partial >= 0) return false;
      dir = -1;
      limit = neg_limit;
      slope = -negative_diff + neg_q0_full;
      has_kinks = has_neg_kinks;
    }
  } else {
    return false;
  }

  // When allow_sign_change is true, slack(step) is convex and piecewise-linear
  // on [1, limit]. Each column opposing d = dir * coeff with |current| >= |d|
  // crosses zero between q = |current| / |d| and q + 1 (with r = |current| %
  // |d|), increasing the unit-step slack change from q to q + 1 by partial_jump
  // = (|d| - r) * (ub - lb), and the slope for steps > q + 1 by full_jump = |d|
  // * (ub - lb). Sorting kinks by q and sweeping until the marginal change
  // becomes >= 0 finds the exact integer minimizer on [1, limit].
  int64_t best_step = limit;
  if (allow_sign_change) {
    if (slope >= 0 || limit == 1) {
      best_step = 1;
    } else if (has_kinks) {
      tmp_kinks_.clear();
      for (int i = 0; i < num_terms; ++i) {
        const ColIndex col = cols[i];
        const int64_t current = (*scattered_vector)[col].value();
        if (current == 0) continue;
        const int64_t d = dir * coeffs[i].value();
        if ((current > 0) == (d > 0)) continue;

        const int64_t abs_current = std::abs(current);
        const int64_t abs_d = std::abs(d);
        if (abs_current < abs_d || abs_current >= limit * abs_d) continue;

        const int64_t lb = cached_bounds[col.value()].lb;
        const int64_t ub = cached_bounds[col.value()].ub;
        if (lb == ub) continue;

        const int64_t q = abs_current / abs_d;
        const int64_t r = abs_current % abs_d;
        const absl::int128 width = absl::int128(ub) - absl::int128(lb);
        tmp_kinks_.push_back(
            {q, absl::int128(abs_d - r) * width, absl::int128(abs_d) * width});
      }
      if (!tmp_kinks_.empty()) {
        std::sort(
            tmp_kinks_.begin(), tmp_kinks_.end(),
            [](const AdjustKink& a, const AdjustKink& b) { return a.q < b.q; });
        for (int i = 0; i < tmp_kinks_.size();) {
          const int64_t q = tmp_kinks_[i].q;
          absl::int128 group_partial = 0;
          absl::int128 group_full = 0;
          while (i < tmp_kinks_.size() && tmp_kinks_[i].q == q) {
            group_partial += tmp_kinks_[i].partial_jump;
            group_full += tmp_kinks_[i].full_jump;
            ++i;
          }
          if (slope + group_partial >= 0) {
            best_step = q;
            break;
          }
          slope += group_full;
          if (slope >= 0) {
            best_step = q + 1;
            break;
          }
        }
      }
    }
  }

  // Apply the multiplier adjustment to both upper_bound and scattered_vector.
  const IntegerValue to_add(dir * best_step);
  if (to_add == 0) return false;
  tmp_adjust_multipliers_[idx] += to_add;
  *upper_bound +=
      absl::int128(to_add.value()) * absl::int128(row_bound.value());
  timer.Advance(num_terms);
  scattered_vector->AddLinearExpressionMultiple</*check_overflow=*/false>(
      to_add, IntegerLpRowCols(row), IntegerLpRowCoeffs(row),
      infinity_norms_[row]);
  return true;
}

void LinearProgrammingConstraint::AdjustNewLinearConstraint(
    absl::Span<const std::pair<glop::RowIndex, IntegerValue>>
        integer_multipliers,
    ScatteredIntegerVector* scattered_vector, absl::int128* upper_bound,
    glop::ColIndex fixed_col) const {
  const int num_rows = integer_multipliers.size();
  if (num_rows == 0) return;

  tmp_adjust_multipliers_.resize(num_rows);
  for (int idx = 0; idx < num_rows; ++idx) {
    tmp_adjust_multipliers_[idx] = integer_multipliers[idx].second;
  }

  const int num_cols = integer_variables_.size();
  tmp_col_bounds_.resize(num_cols);
  const IntegerVariable* const vars = integer_variables_.data();
  ColBounds* const bounds = tmp_col_bounds_.data();
  for (int c = 0; c < num_cols; ++c) {
    const IntegerVariable var = vars[c];
    bounds[c] = {integer_trail_->LowerBound(var).value(),
                 integer_trail_->UpperBound(var).value()};
  }

  // Pass 0 tightens coefficients toward zero without crossing zero, avoiding
  // premature overshoot on coarse rows before finer rows have had a chance to
  // cancel residuals.
  bool adjusted = false;
  int first_sign_change_row = -1;
  for (int idx = 0; idx < num_rows; ++idx) {
    bool blocked_by_sign_change = false;
    if (AdjustSingleRow(idx, /*allow_sign_change=*/false, fixed_col,
                        integer_multipliers, scattered_vector, upper_bound,
                        &blocked_by_sign_change)) {
      adjusted = true;
    } else if (!adjusted && first_sign_change_row == -1 &&
               blocked_by_sign_change) {
      first_sign_change_row = idx;
    }
  }

  if (!adjusted && first_sign_change_row == -1) return;

  // Subsequent passes allow sign changes via exact 1D convex piecewise-linear
  // minimization to resolve sub-row-coefficient rounding residuals and
  // inter-row coupling.
  const int pass1_start = adjusted ? 0 : first_sign_change_row;
  for (int pass = 0; pass < 2; ++pass) {
    bool adjusted_in_pass = false;
    const int start = (pass == 0) ? pass1_start : 0;
    for (int idx = start; idx < num_rows; ++idx) {
      bool unused = false;
      if (AdjustSingleRow(idx, /*allow_sign_change=*/true, fixed_col,
                          integer_multipliers, scattered_vector, upper_bound,
                          &unused)) {
        adjusted = true;
        adjusted_in_pass = true;
      }
    }
    if (!adjusted_in_pass) break;
  }

  if (adjusted) ++num_adjusts_;
}

bool LinearProgrammingConstraint::PropagateLpConstraint(LinearLE128 ct) {
  DCHECK(constraint_manager_.DebugCheckConstraint(ct));

  // We need to cache this before we std::move() the constraint!
  const int num_terms = ct.num_terms;
  if (num_terms == 0) {
    if (ct.ub >= 0) return true;
    return integer_trail_->ReportConflict({});  // Unsat.
  }

  std::unique_ptr<IntegerSumLE128> cp_constraint(
      new IntegerSumLE128(std::move(ct), model_));

  // We always propagate level zero bounds first.
  // If we are at level zero, there is nothing else to do.
  if (!cp_constraint->PropagateAtLevelZero()) return false;
  if (trail_->CurrentDecisionLevel() == 0) return true;

  // To optimize the memory usage, if the constraint didn't propagate anything,
  // we don't need to keep it around.
  const int64_t stamp = integer_trail_->num_enqueues();
  const bool no_conflict = cp_constraint->Propagate();
  if (no_conflict && integer_trail_->num_enqueues() == stamp) return true;

  const int64_t current_size =
      cumulative_optimal_constraint_sizes_.empty()
          ? 0
          : cumulative_optimal_constraint_sizes_.back();
  optimal_constraints_.push_back(std::move(cp_constraint));
  cumulative_optimal_constraint_sizes_.push_back(current_size + num_terms);
  rev_optimal_constraints_size_ = optimal_constraints_.size();
  return no_conflict;
}

// The "exact" computation goes as follows:
//
// Given any INTEGER linear combination of the LP constraints, we can create a
// new integer constraint that is valid (its computation must not overflow
// though). Lets call this "linear_combination <= ub". We can then always add to
// it the inequality "objective_terms <= objective_var", so we get:
// ImpliedLB(objective_terms + linear_combination) - ub <= objective_var.
// where ImpliedLB() is computed from the variable current bounds.
//
// Now, if we use for the linear combination an approximation of the optimal
// negated dual LP values (by scaling them and rounding them to integer), we
// will get an EXACT objective lower bound that is more or less the same as the
// inexact bound given by the LP relaxation. This allows to derive exact reasons
// for any propagation done by this constraint.
bool LinearProgrammingConstraint::PropagateExactLpReason() {
  // Clear old reason and deductions.
  integer_reason_.clear();
  deductions_.clear();
  deductions_reason_.clear();

  // The row multipliers will be the negation of the LP duals.
  //
  // TODO(user): Provide and use a sparse API in Glop to get the duals.
  const RowIndex num_rows = simplex_.GetProblemNumRows();
  tmp_lp_multipliers_.clear();
  {
    DeterministicTimer<{.scale = 5.9e-09, .offset = 1.0e-09}> timer(
        time_limit_, num_rows.value());
    for (RowIndex row(0); row < num_rows; ++row) {
      const double value = -simplex_.GetDualValue(row);
      if (std::abs(value) < kZeroTolerance) continue;
      tmp_lp_multipliers_.push_back(
          {row, scaler_.UnscaleDualValue(row, value)});
    }
  }

  // In this case, the LP lower bound matches the basic objective "constraint"
  // propagation. That is there is an LP solution with all objective variables
  // at their current best bound. There is no need to do more work here.
  if (tmp_lp_multipliers_.empty()) return true;

  // For the corner case of an objective of size 1, we do not want or need
  // to take it into account.
  bool take_objective_into_account = true;
  if (objective_cp_is_part_of_lp_) {
    // The objective is part of the lp.
    // This should only happen for objective with a single term.
    //
    // Tricky: if that variable is fixed, we might have removed it from the
    // integer_objective_ completely as we filter it.
    if (!integer_objective_.empty()) {
      CHECK_EQ(integer_objective_.size(), 1);
      CHECK_EQ(integer_objective_[0].first, mirror_lp_variable_[objective_cp_]);
      CHECK_EQ(integer_objective_[0].second, IntegerValue(1));
    }

    take_objective_into_account = false;
  }

  IgnoreTrivialConstraintMultipliers(&tmp_lp_multipliers_);
  const IntegerValue obj_scale =
      ScaleMultipliers(tmp_lp_multipliers_, take_objective_into_account,
                       &tmp_integer_multipliers_);
  if (tmp_integer_multipliers_.empty()) {
    ++num_exact_lp_reason_aborts_;
    VLOG(2) << simplex_.GetProblemStatus();
    VLOG(2) << "Issue while computing the exact LP reason. Aborting.";
    return true;
  }

  absl::int128 rc_ub_128;
  ComputeNewLinearConstraint</*check_overflow=*/false>(
      tmp_integer_multipliers_, &tmp_scattered_vector_, &rc_ub_128);

  std::optional<std::pair<IntegerVariable, IntegerValue>> extra_term =
      std::nullopt;
  if (obj_scale != 0) {
    // The "objective constraint" behaves as if the unscaled cp multiplier was
    // 1.0, so we will multiply it by obj_scale and add it to reduced_costs.

    // TODO(user): Maybe avoid this conversion.
    tmp_cols_.clear();
    tmp_coeffs_.clear();
    {
      DeterministicTimer<{.scale = 1.7e-08, .offset = 4.0e-08}> timer(
          time_limit_, integer_objective_.size());
      for (const auto [col, coeff] : integer_objective_) {
        tmp_cols_.push_back(col);
        tmp_coeffs_.push_back(coeff);
      }
      tmp_scattered_vector_.AddLinearExpressionMultiple<
          /*check_overflow=*/false>(obj_scale, tmp_cols_, tmp_coeffs_,
                                    objective_infinity_norm_);
    }
    rc_ub_128 -= absl::int128(obj_scale.value()) *
                 absl::int128(integer_objective_offset_.value());

    // This will need to be added to the final constraint.
    extra_term = {objective_cp_, -obj_scale};

    // Corner case if extra_term is actually already in the LP !
    //
    // This needs to be fixed otherwise the logic of AdjustNewLinearConstraint()
    // is just wrong. Even if ConvertToLinearConstraint() properly handles the
    // case of having objective_cp_ already in the rest of the constraint.
    if (PositiveVariable(objective_cp_) < mirror_lp_variable_.size()) {
      const ColIndex col = mirror_lp_variable_[PositiveVariable(objective_cp_)];
      if (col != glop::kInvalidCol && col < integer_variables_.size() &&
          integer_variables_[col.value()] == PositiveVariable(objective_cp_)) {
        extra_term = std::nullopt;

        const IntegerValue coeff =
            VariableIsPositive(objective_cp_) ? -obj_scale : obj_scale;
        if (!tmp_scattered_vector_.Add(col, coeff)) {
          return true;  // Overflow: abort.
        }
      }
    }
  }

  glop::ColIndex fixed_obj_col = glop::kInvalidCol;
  if (extra_term == std::nullopt &&
      PositiveVariable(objective_cp_) < mirror_lp_variable_.size()) {
    const ColIndex col = mirror_lp_variable_[PositiveVariable(objective_cp_)];
    if (col != glop::kInvalidCol && col < integer_variables_.size() &&
        integer_variables_[col.value()] == PositiveVariable(objective_cp_)) {
      fixed_obj_col = col;
    }
  }
  AdjustNewLinearConstraint(tmp_integer_multipliers_, &tmp_scattered_vector_,
                            &rc_ub_128, fixed_obj_col);

  // Create the LinearLE128 that will allow to propagate the objective and
  // more generally do the reduced cost fixing.
  LinearLE128 explanation;
  {
    DeterministicTimer<{.scale = 8.0e-09, .offset = 2.8e-07}> timer(
        time_limit_, tmp_scattered_vector_.num_non_zeros());
    explanation = tmp_scattered_vector_.ConvertToLinearLE128(
        extended_integer_variables_, rc_ub_128, extra_term);
  }

  // Corner case where prevent overflow removed all terms.
  if (explanation.num_terms == 0) {
    trail_->MutableConflict()->clear();
    return explanation.ub >= 0;
  }

  constraint_manager_.SetReducedCostsAsLinearConstraint(explanation);
  return PropagateLpConstraint(std::move(explanation));
}

bool LinearProgrammingConstraint::PropagateExactDualRay() {
  const glop::DenseColumn ray = simplex_.GetDualRay();
  DCHECK_EQ(ray.size(), integer_lp_.size());
  tmp_lp_multipliers_.clear();
  for (RowIndex row(0); row < ray.size(); ++row) {
    const double value = ray[row];
    if (std::abs(value) < kZeroTolerance) continue;

    // This is the same as UnscaleLeftSolveValue(). Note that we don't need to
    // scale by the objective factor here like we do in UnscaleDualValue().
    tmp_lp_multipliers_.push_back({row, row_factors_[row.value()] * value});
  }
  IgnoreTrivialConstraintMultipliers(&tmp_lp_multipliers_);
  ScaleMultipliers(tmp_lp_multipliers_, /*take_objective_into_account=*/false,
                   &tmp_integer_multipliers_);
  if (tmp_integer_multipliers_.empty()) {
    ++num_exact_dual_ray_reason_aborts_;
    VLOG(2) << "Issue while computing the exact dual ray reason. Aborting.";
    return true;
  }

  absl::int128 new_constraint_ub_128;
  ComputeNewLinearConstraint</*check_overflow=*/false>(
      tmp_integer_multipliers_, &tmp_scattered_vector_, &new_constraint_ub_128);

  AdjustNewLinearConstraint(tmp_integer_multipliers_, &tmp_scattered_vector_,
                            &new_constraint_ub_128);

  LinearLE128 explanation;
  {
    DeterministicTimer<{.scale = 5.7e-09, .offset = 1.0e-09}> timer(
        time_limit_, tmp_scattered_vector_.num_non_zeros());
    explanation = tmp_scattered_vector_.ConvertToLinearLE128(
        extended_integer_variables_, new_constraint_ub_128);
  }

  // Unlike PropagateExactLpReason(), a dual ray has no objective term anchoring
  // its scale: if exact slack is positive (e.g. due to floating-point simplex
  // tolerances), minimizing ub - ImpliedLB can scale all multipliers to zero
  // and erase all unfixed variables instead of propagating bounds.
  if (explanation.ub >= GetImpliedLowerBound(explanation)) {
    bool has_unfixed_var = false;
    for (int i = 0; i < explanation.num_terms; ++i) {
      if (!integer_trail_->IsFixed(explanation.vars[i])) {
        has_unfixed_var = true;
        break;
      }
    }
    if (!has_unfixed_var) {
      ComputeNewLinearConstraint</*check_overflow=*/false>(
          tmp_integer_multipliers_, &tmp_scattered_vector_,
          &new_constraint_ub_128);
      explanation = tmp_scattered_vector_.ConvertToLinearLE128(
          extended_integer_variables_, new_constraint_ub_128);
    }
  }

  std::string message;
  if (VLOG_IS_ON(2)) {
    // Unfortunately, we need to set this up before we std::move() it.
    message = absl::StrCat("LP exact dual ray not infeasible,",
                           " implied_lb: ", GetImpliedLowerBound(explanation),
                           " ub: ", explanation.ub);
  }

  // This should result in a conflict if the precision is good enough.
  if (!PropagateLpConstraint(std::move(explanation))) {
    return false;
  }

  ++num_exact_dual_ray_not_infeasible_;
  VLOG(2) << message;
  return true;
}

int64_t LinearProgrammingConstraint::CalculateDegeneracy(int64_t* num_cols) {
  int64_t num_non_basic = 0;
  int64_t num_non_basic_with_zero_rc = 0;
  const auto reduced_costs = simplex_.GetReducedCosts().const_view();
  const auto statuses = simplex_.GetVariableStatuses().const_view();
  int num_checked = 0;
  {
    DeterministicTimer<{.scale = 7.3e-09, .offset = 5.2e-07}> timer(
        time_limit_);
    for (const glop::ColIndex i : simplex_.GetNotBasicBitRow()) {
      ++num_checked;
      if (statuses[i] == glop::VariableStatus::FIXED_VALUE) {
        continue;
      }
      ++num_non_basic;
      if (reduced_costs[i] == 0.0) {
        ++num_non_basic_with_zero_rc;
      }
    }
    timer.Advance(num_checked);
  }
  const int64_t active_cols =
      num_non_basic + simplex_.GetProblemNumRows().value();
  if (num_cols != nullptr) *num_cols = active_cols;
  is_degenerate_ = num_non_basic_with_zero_rc >= 0.3 * active_cols;
  return num_non_basic_with_zero_rc;
}

void LinearProgrammingConstraint::ReducedCostStrengtheningDeductions(
    double cp_objective_delta) {
  deductions_.clear();

  const double lp_objective_delta = cp_objective_delta *
                                    scaler_.ObjectiveScalingFactor() *
                                    scaler_.BoundsScalingFactor();
  const int num_vars = integer_variables_.size();
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable cp_var = integer_variables_[i];
    const glop::ColIndex lp_var = glop::ColIndex(i);
    const double rc = simplex_.GetReducedCost(lp_var);
    const double value = simplex_.GetVariableValue(lp_var);

    if (rc == 0.0) continue;
    const double lp_other_bound = value + lp_objective_delta / rc;
    const double cp_other_bound =
        scaler_.UnscaleVariableValue(lp_var, lp_other_bound);

    if (rc > kLpEpsilon) {
      const double ub = ToDouble(integer_trail_->UpperBound(cp_var));
      const double new_ub = std::floor(cp_other_bound + kCpEpsilon);
      if (new_ub < ub) {
        // TODO(user): Because rc > kLpEpsilon, the lower_bound of cp_var
        // will be part of the reason returned by FillReducedCostsReason(), but
        // we actually do not need it here. Same below.
        const IntegerValue new_ub_int(static_cast<int64_t>(new_ub));
        deductions_.push_back(IntegerLiteral::LowerOrEqual(cp_var, new_ub_int));
      }
    } else if (rc < -kLpEpsilon) {
      const double lb = ToDouble(integer_trail_->LowerBound(cp_var));
      const double new_lb = std::ceil(cp_other_bound - kCpEpsilon);
      if (new_lb > lb) {
        const IntegerValue new_lb_int(static_cast<int64_t>(new_lb));
        deductions_.push_back(
            IntegerLiteral::GreaterOrEqual(cp_var, new_lb_int));
      }
    }
  }
}

void LinearProgrammingConstraint::UpdateAverageReducedCosts() {
  const int num_vars = integer_variables_.size();
  if (sum_cost_down_.size() < num_vars) {
    sum_cost_down_.resize(num_vars, 0.0);
    num_cost_down_.resize(num_vars, 0);
    sum_cost_up_.resize(num_vars, 0.0);
    num_cost_up_.resize(num_vars, 0);
    rc_scores_.resize(num_vars, 0.0);
  }

  // Decay averages.
  num_calls_since_reduced_cost_averages_reset_++;
  if (num_calls_since_reduced_cost_averages_reset_ == 10000) {
    for (int i = 0; i < num_vars; i++) {
      sum_cost_up_[i] /= 2;
      num_cost_up_[i] /= 2;
      sum_cost_down_[i] /= 2;
      num_cost_down_[i] /= 2;
    }
    num_calls_since_reduced_cost_averages_reset_ = 0;
  }

  // Accumulate reduced costs of all unassigned variables.
  {
    DeterministicTimer<{.scale = 6.9e-09, .offset = 3.4e-07}> timer(time_limit_,
                                                                    num_vars);
    for (int i = 0; i < num_vars; i++) {
      const IntegerVariable var = integer_variables_[i];

      // Skip fixed variables.
      if (integer_trail_->IsFixed(var)) continue;

      // Skip reduced costs that are zero or close.
      const double rc = lp_reduced_cost_[i];
      if (std::abs(rc) < kCpEpsilon) continue;

      if (rc < 0.0) {
        sum_cost_down_[i] -= rc;
        num_cost_down_[i]++;
      } else {
        sum_cost_up_[i] += rc;
        num_cost_up_[i]++;
      }
    }
  }

  // Tricky, we artificially reset the rc_rev_int_repository_ to level zero
  // so that the rev_rc_start_ is zero.
  rc_rev_int_repository_.SetLevel(0);
  rc_rev_int_repository_.SetLevel(trail_->CurrentDecisionLevel());
  rev_rc_start_ = 0;

  // Cache the new score (higher is better) using the average reduced costs
  // as a signal.
  positions_by_decreasing_rc_score_.clear();
  {
    DeterministicTimer<{.scale = 1.3e-08, .offset = 9.3e-07}> timer(time_limit_,
                                                                    num_vars);
    for (int i = 0; i < num_vars; i++) {
      // If only one direction exists, we take its value divided by 2, so that
      // such variable should have a smaller cost than the min of the two sides
      // except if one direction has a really high reduced cost.
      const double a_up =
          num_cost_up_[i] > 0 ? sum_cost_up_[i] / num_cost_up_[i] : 0.0;
      const double a_down =
          num_cost_down_[i] > 0 ? sum_cost_down_[i] / num_cost_down_[i] : 0.0;
      if (num_cost_down_[i] > 0 && num_cost_up_[i] > 0) {
        rc_scores_[i] = std::min(a_up, a_down);
      } else {
        rc_scores_[i] = 0.5 * (a_down + a_up);
      }

      // We ignore scores of zero (i.e. no data) and will follow the default
      // search heuristic if all variables are like this.
      if (rc_scores_[i] > 0.0) {
        positions_by_decreasing_rc_score_.push_back({-rc_scores_[i], i});
      }
    }
  }
  {
    const size_t n = positions_by_decreasing_rc_score_.size();
    DeterministicTimer<{.scale = 6.7e-09, .offset = 1.6e-07}> timer(
        time_limit_, n * absl::bit_width(n));
    std::sort(positions_by_decreasing_rc_score_.begin(),
              positions_by_decreasing_rc_score_.end());
  }
}

std::function<IntegerLiteral()>
LinearProgrammingConstraint::HeuristicLpReducedCostAverageBranching() {
  return [this]() { return this->LPReducedCostAverageDecision(); };
}

IntegerLiteral LinearProgrammingConstraint::LPReducedCostAverageDecision() {
  // Select non-instantiated variable with highest positive average reduced
  // cost.
  int selected_index = -1;
  const int size = positions_by_decreasing_rc_score_.size();
  rc_rev_int_repository_.SaveState(&rev_rc_start_);
  for (int i = rev_rc_start_; i < size; ++i) {
    const int index = positions_by_decreasing_rc_score_[i].second;
    const IntegerVariable var = integer_variables_[index];
    if (integer_trail_->IsFixed(var)) continue;
    if (index < is_continuous_col_.size() && is_continuous_col_[index]) {
      continue;
    }
    selected_index = index;
    rev_rc_start_ = i;
    break;
  }

  if (selected_index == -1) return IntegerLiteral();
  const IntegerVariable var = integer_variables_[selected_index];

  // If ceil(value) is current upper bound, try var == upper bound first.
  // Guarding with >= prevents numerical problems.
  // With 0/1 variables, this will tend to try setting to 1 first,
  // which produces more shallow trees.
  const IntegerValue ub = integer_trail_->UpperBound(var);
  const IntegerValue value_ceil(static_cast<int64_t>(
      std::ceil(this->GetSolutionValue(var) - kCpEpsilon)));
  if (value_ceil >= ub) {
    return IntegerLiteral::GreaterOrEqual(var, ub);
  }

  // If floor(value) is current lower bound, try var == lower bound first.
  // Guarding with <= prevents numerical problems.
  const IntegerValue lb = integer_trail_->LowerBound(var);
  const IntegerValue value_floor(static_cast<int64_t>(
      std::floor(this->GetSolutionValue(var) + kCpEpsilon)));
  if (value_floor <= lb) {
    return IntegerLiteral::LowerOrEqual(var, lb);
  }

  // Here lb < value_floor <= value_ceil < ub.
  // Try the most promising split between var <= floor or var >= ceil.
  const double a_up =
      num_cost_up_[selected_index] > 0
          ? sum_cost_up_[selected_index] / num_cost_up_[selected_index]
          : 0.0;
  const double a_down =
      num_cost_down_[selected_index] > 0
          ? sum_cost_down_[selected_index] / num_cost_down_[selected_index]
          : 0.0;
  if (a_down < a_up) {
    return IntegerLiteral::LowerOrEqual(var, value_floor);
  } else {
    return IntegerLiteral::GreaterOrEqual(var, value_ceil);
  }
}

absl::Span<const glop::ColIndex> LinearProgrammingConstraint::IntegerLpRowCols(
    glop::RowIndex row) const {
  const int start = integer_lp_[row].start_in_buffer;
  const size_t num_terms = static_cast<size_t>(integer_lp_[row].num_terms);
  return {integer_lp_cols_.data() + start, num_terms};
}

absl::Span<const IntegerValue> LinearProgrammingConstraint::IntegerLpRowCoeffs(
    glop::RowIndex row) const {
  const int start = integer_lp_[row].start_in_buffer;
  const size_t num_terms = static_cast<size_t>(integer_lp_[row].num_terms);
  return {integer_lp_coeffs_.data() + start, num_terms};
}

std::string LinearProgrammingConstraint::DimensionString() const {
  return absl::StrFormat("%d rows, %d columns, %d entries", integer_lp_.size(),
                         integer_variables_.size(), integer_lp_coeffs_.size());
}

}  // namespace sat
}  // namespace operations_research
