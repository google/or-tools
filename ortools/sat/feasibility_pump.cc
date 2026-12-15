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

#include "ortools/sat/feasibility_pump.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/bits.h"
#include "absl/random/distributions.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/revised_simplex.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_data_utils.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_programming_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

using glop::ColIndex;
using glop::ConstraintStatus;
using glop::Fractional;
using glop::RowIndex;

const double FeasibilityPump::kCpEpsilon = 1e-4;

FeasibilityPump::FeasibilityPump(Model* model)
    : sat_parameters_(*(model->GetOrCreate<SatParameters>())),
      time_limit_(model->GetOrCreate<TimeLimit>()),
      integer_trail_(model->GetOrCreate<IntegerTrail>()),
      trail_(model->GetOrCreate<Trail>()),
      integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
      incomplete_solutions_(model->Mutable<SharedIncompleteSolutionManager>()),
      shared_response_manager_(model->Mutable<SharedResponseManager>()),
      near_feasible_(model->Mutable<SharedNearFeasibleSolutionRepository>()),
      sat_solver_(model->GetOrCreate<SatSolver>()),
      domains_(model->GetOrCreate<IntegerDomains>()),
      mapping_(model->Get<CpModelMapping>()),
      binary_implication_graph_(model->GetOrCreate<BinaryImplicationGraph>()),
      continuous_vars_(model->GetOrCreate<ContinuousVariables>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()) {
  // Tweak the default parameters to make the solve incremental.
  glop::GlopParameters parameters;
  // NOTE(user): Primal simplex does better here since we have a limit on
  // simplex iterations. So dual simplex sometimes fails to find an LP feasible
  // solution.
  parameters.set_use_dual_simplex(false);
  parameters.set_max_number_of_iterations(2000);
  simplex_.SetParameters(parameters);
  lp_data_.Clear();
  integer_lp_.clear();
}

FeasibilityPump::~FeasibilityPump() {
  VLOG(1) << "Feasibility Pump Total number of simplex iterations: "
          << total_num_simplex_iterations_;
}

void FeasibilityPump::AddLinearConstraint(const LinearConstraint& ct) {
  // We still create the mirror variable right away though.
  for (const IntegerVariable var : ct.VarsAsSpan()) {
    GetOrCreateMirrorVariable(PositiveVariable(var));
  }

  integer_lp_.push_back(LinearConstraintInternal());
  LinearConstraintInternal& new_ct = integer_lp_.back();
  new_ct.lb = ct.lb;
  new_ct.ub = ct.ub;
  CHECK_LE(ct.lb, ct.ub);
  for (int i = 0; i < ct.num_terms; ++i) {
    // We only use positive variable inside this class.
    IntegerVariable var = ct.vars[i];
    IntegerValue coeff = ct.coeffs[i];
    if (!VariableIsPositive(var)) {
      var = NegationOf(var);
      coeff = -coeff;
    }
    new_ct.terms.push_back({GetOrCreateMirrorVariable(var), coeff});
  }
  // Important to keep lp_data_ "clean".
  std::sort(new_ct.terms.begin(), new_ct.terms.end());
}

void FeasibilityPump::SetObjectiveCoefficient(IntegerVariable ivar,
                                              IntegerValue coeff) {
  objective_is_defined_ = true;
  const IntegerVariable pos_var =
      VariableIsPositive(ivar) ? ivar : NegationOf(ivar);
  if (ivar != pos_var) coeff = -coeff;

  const auto it = mirror_lp_variable_.find(pos_var);
  if (it == mirror_lp_variable_.end()) return;
  const ColIndex col = it->second;
  integer_objective_.push_back({col, coeff});
  objective_infinity_norm_ =
      std::max(objective_infinity_norm_, IntTypeAbs(coeff));
}

ColIndex FeasibilityPump::GetOrCreateMirrorVariable(
    IntegerVariable positive_variable) {
  DCHECK(VariableIsPositive(positive_variable));

  const auto it = mirror_lp_variable_.find(positive_variable);
  if (it == mirror_lp_variable_.end()) {
    const int model_var =
        mapping_->GetProtoVariableFromIntegerVariable(positive_variable);
    model_vars_size_ = std::max(model_vars_size_, model_var + 1);

    const ColIndex col(integer_variables_.size());
    mirror_lp_variable_[positive_variable] = col;
    integer_variables_.push_back(positive_variable);
    var_is_binary_.push_back(false);
    lp_solution_.push_back(std::numeric_limits<double>::infinity());
    integer_solution_.push_back(0);

    return col;
  }
  return it->second;
}

void FeasibilityPump::PrintStats() {
  if (lp_solution_is_set_) {
    VLOG(2) << "Fractionality: " << lp_solution_fractionality_;
  } else {
    VLOG(2) << "Fractionality: NA";
    VLOG(2) << "simplex status: " << simplex_.GetProblemStatus();
  }

  if (integer_solution_is_set_) {
    VLOG(2) << "#Infeasible const: " << num_infeasible_constraints_;
    VLOG(2) << "Infeasibility: " << integer_solution_infeasibility_;
  } else {
    VLOG(2) << "Infeasibility: NA";
  }
}

bool FeasibilityPump::Solve() {
  if (time_limit_->LimitReached()) return true;
  const bool had_feasible_solution =
      shared_response_manager_ != nullptr &&
      shared_response_manager_->HasFeasibleSolution();
  if ((had_feasible_solution &&
       dtime_after_feasible_ >= kMaxDtimeAfterFeasible) ||
      (!had_feasible_solution &&
       dtime_before_feasible_ >= kMaxDtimeBeforeFeasible)) {
    is_done_ = true;
    return true;
  }
  if (!sat_solver_->ResetToLevelZero()) return false;

  const double chunk_dtime_start = time_limit_->GetElapsedDeterministicTime();
  const double chunk_dtime_budget =
      had_feasible_solution
          ? std::min(kMaxChunkDeterministicTime,
                     kMaxDtimeAfterFeasible - dtime_after_feasible_)
          : std::min(kMaxChunkDeterministicTime,
                     kMaxDtimeBeforeFeasible - dtime_before_feasible_);
  const double chunk_dtime_end = chunk_dtime_start + chunk_dtime_budget;

  const bool lp_was_initialized = lp_data_.num_variables() > 0;
  if (!lp_was_initialized) {
    InitializeWorkingLP();
  }
  const bool lp_bounds_changed = UpdateBoundsOfLpVariables();
  if (lp_bounds_changed) {
    simplex_has_feasible_basis_ = false;
  }
  const int64_t saved_num_failures = sat_solver_->num_failures();
  const int saved_trail_index = trail_->Index();
  const int saved_integer_trail_index = integer_trail_->Index();

  const bool start_fresh =
      !lp_was_initialized || lp_bounds_changed || !has_previous_unsolved_state_;
  if (start_fresh) {
    lp_solution_is_set_ = false;
    lp_solution_is_integer_ = false;
    integer_solution_is_set_ = false;
    integer_solution_is_feasible_ = false;
    mixing_factor_ = objective_is_defined_ ? 1.0 : 0.0;
    seen_rounded_hashes_.clear();
    num_consecutive_cycles_ = 0;
  }

  // When continuing an unsolved pump with unchanged bounds, resume directly
  // from the current integer_solution_ and mixing_factor_ so progress across
  // max_fp_iterations_ chunks is preserved; cycling is handled inside the loop.
  bool iter_zero_lp_optimal = false;
  int num_iterations_run = 0;
  bool made_progress = false;
  double min_chunk_fractionality = std::numeric_limits<double>::infinity();
  for (int i = 0; i < max_fp_iterations_; ++i) {
    const double remaining_dtime =
        chunk_dtime_end - time_limit_->GetElapsedDeterministicTime();
    if (time_limit_->LimitReached() || remaining_dtime <= 0.0) break;
    ++num_iterations_run;
    L1DistanceMinimize();
    if (!SolveLp(remaining_dtime)) break;
    if (lp_solution_is_set_ &&
        simplex_.GetProblemStatus() != glop::ProblemStatus::DUAL_FEASIBLE) {
      min_chunk_fractionality =
          std::min(min_chunk_fractionality, lp_solution_fractionality_);
    }
    VLOG(3) << "FP iter " << i << " alpha=" << mixing_factor_
            << " max_frac=" << lp_solution_fractionality_
            << " status=" << simplex_.GetProblemStatus();
    if (start_fresh && i == 0) {
      iter_zero_lp_optimal =
          simplex_.GetProblemStatus() == glop::ProblemStatus::OPTIMAL;
    }
    // Decay mixing_factor_ only after SolveLp() produces a usable iterate.
    // TODO(user): Tune this or expose as parameter.
    mixing_factor_ *= 0.8;
    if (mixing_factor_ < 0.05) mixing_factor_ = 0.0;
    if (lp_solution_is_integer_) break;
    if (time_limit_->LimitReached() ||
        (i > 0 &&
         time_limit_->GetElapsedDeterministicTime() >= chunk_dtime_end)) {
      break;
    }
    const double round_dtime_end =
        i == 0 ? std::max(chunk_dtime_end,
                          time_limit_->GetElapsedDeterministicTime() + 1.0)
               : chunk_dtime_end;
    if (!Round(round_dtime_end)) break;

    // Check for cycling on the discrete rounded solution. While mixing_factor_
    // is still positive, a repeat simply means the original objective still
    // dominates the L1 term, so accelerate decay instead of perturbing.
    const size_t rounded_hash = HashDiscreteIntegerSolution();
    if (!seen_rounded_hashes_.insert(rounded_hash).second) {
      if (mixing_factor_ > 0.0) {
        mixing_factor_ *= 0.5;
        if (mixing_factor_ < 0.1) mixing_factor_ = 0.0;
      } else if (!integer_solution_is_feasible_) {
        ++num_consecutive_cycles_;
        PerturbIntegerSolution(
            /*strong_perturbation=*/num_consecutive_cycles_ >= 3);
        FillIntegerSolutionStats();
        seen_rounded_hashes_.insert(HashDiscreteIntegerSolution());
      }
    } else {
      num_consecutive_cycles_ = 0;
    }

    // We don't end this loop if the integer solution is feasible in hope to
    // get a better solution.
    if (integer_solution_is_set_) {
      if (integer_solution_is_feasible_) {
        made_progress |= MaybePushToRepo();
      } else if (lp_data_.IntegerVariablesList().size() <
                 integer_variables_.size()) {
        std::vector<double> discrete_vals(integer_solution_.begin(),
                                          integer_solution_.end());
        if (TryCompleteContinuousLpSolution(discrete_vals)) {
          made_progress = true;
        }
      }
    }
  }

  has_previous_unsolved_state_ =
      !lp_solution_is_integer_ && integer_solution_is_set_;

  if (!sat_solver_->ResetToLevelZero()) return false;

  PrintStats();
  made_progress |= MaybePushToRepo();

  const double chunk_elapsed =
      time_limit_->GetElapsedDeterministicTime() - chunk_dtime_start;
  if (had_feasible_solution) {
    dtime_after_feasible_ += chunk_elapsed;
  } else {
    dtime_before_feasible_ += chunk_elapsed;
  }

  if (!time_limit_->LimitReached()) {
    const bool bounds_changed =
        lp_bounds_changed || trail_->Index() > saved_trail_index ||
        integer_trail_->Index() > saved_integer_trail_index;
    const bool learned_conflict =
        sat_solver_->num_failures() > saved_num_failures;
    bool fractionality_improved = false;
    if (min_chunk_fractionality < best_fractionality_ - 1e-4) {
      best_fractionality_ = min_chunk_fractionality;
      fractionality_improved = true;
    }
    if ((had_feasible_solution &&
         dtime_after_feasible_ >= kMaxDtimeAfterFeasible) ||
        (!had_feasible_solution &&
         dtime_before_feasible_ >= kMaxDtimeBeforeFeasible)) {
      is_done_ = true;
    } else if (start_fresh && num_iterations_run == 1 &&
               lp_solution_is_integer_ &&
               (iter_zero_lp_optimal || !made_progress) && !bounds_changed &&
               !learned_conflict) {
      // Iter 0 returned an integer LP point (either the original LP optimum or
      // without making progress) and exited without modifying SAT/CP state;
      // subsequent calls would repeat identically.
      is_done_ = true;
    } else if (made_progress || bounds_changed || fractionality_improved) {
      num_stalled_calls_ = 0;
      is_done_ = false;
    } else if (++num_stalled_calls_ >= 20 &&
               (had_feasible_solution || dtime_before_feasible_ >= 30.0)) {
      is_done_ = true;
    }
  }
  return true;
}

std::vector<int64_t> FeasibilityPump::BuildProtoSolution(
    absl::Span<const int64_t> col_values) const {
  if (mapping_->ModelProto() == nullptr) return {};
  const int num_proto_vars = mapping_->NumProtoVariables();
  std::vector<int64_t> solution(num_proto_vars, 0);
  for (int p = 0; p < num_proto_vars; ++p) {
    if (mapping_->IsInteger(p)) {
      const IntegerVariable var = mapping_->Integer(p);
      if (integer_trail_->IsFixed(var)) {
        solution[p] = integer_trail_->LowerBound(var).value();
      } else {
        const auto it = mirror_lp_variable_.find(PositiveVariable(var));
        if (it != mirror_lp_variable_.end()) {
          const int64_t raw = col_values[it->second.value()];
          solution[p] = VariableIsPositive(var) ? raw : -raw;
        } else {
          solution[p] = integer_trail_->LowerBound(var).value();
        }
      }
    } else if (mapping_->IsBoolean(p)) {
      const Literal lit = mapping_->Literal(p);
      if (trail_->Assignment().VariableIsAssigned(lit.Variable())) {
        solution[p] = trail_->Assignment().LiteralIsTrue(lit) ? 1 : 0;
      }
    }
  }
  return solution;
}

bool FeasibilityPump::CheckAndReportSolution(
    absl::Span<const int64_t> proto_solution, absl::string_view source_info) {
  if (shared_response_manager_ == nullptr ||
      sat_parameters_.enumerate_all_solutions() ||
      mapping_->ModelProto() == nullptr || proto_solution.empty()) {
    return false;
  }
  if (!SolutionIsFeasible(*mapping_->ModelProto(), proto_solution)) {
    return false;
  }
  shared_response_manager_->NewSolution(proto_solution, source_info,
                                        /*model=*/nullptr);
  return true;
}

bool FeasibilityPump::TryCompleteContinuousLpSolution(
    absl::Span<const double> discrete_values) {
  const int num_cols = integer_variables_.size();
  if (shared_response_manager_ == nullptr ||
      sat_parameters_.enumerate_all_solutions() ||
      mapping_->ModelProto() == nullptr || time_limit_->LimitReached() ||
      num_cols == 0 || num_cols >= 50'000 || integer_lp_.size() >= 50'000) {
    return false;
  }

  std::vector<bool> is_continuous(num_cols, false);
  for (int c = 0; c < num_cols; ++c) {
    is_continuous[c] = !lp_data_.IsVariableInteger(ColIndex(c));
  }

  ContinuousLpCompleter completer;
  if (!completer.Init(integer_variables_, is_continuous, discrete_values,
                      *integer_trail_, last_completion_discrete_hash_)) {
    return false;
  }

  for (const LinearConstraintInternal& ct : integer_lp_) {
    if (!completer.AddConstraint(ct.lb, ct.ub, ct.lb <= kMinIntegerValue,
                                 ct.ub >= kMaxIntegerValue, ct.terms)) {
      return false;
    }
  }

  std::vector<int64_t> col_values;
  bool solved = false;
  {
    NestedTimeLimit nested_limit(time_limit_,
                                 std::numeric_limits<double>::infinity(),
                                 kMaxChunkDeterministicTime);
    solved =
        completer.Solve(integer_objective_, &nested_limit.GetTimeLimit(),
                        random_, &col_values, &total_num_simplex_iterations_);
  }
  if (!solved) {
    VLOG(2) << "FeasibilityPump continuous completion LP failed"
            << " (cont_cols=" << completer.num_continuous_cols()
            << ", rows=" << completer.num_lp_constraints() << ")";
    return false;
  }

  std::vector<int64_t> proto_solution = BuildProtoSolution(col_values);
  const bool feasible =
      CheckAndReportSolution(proto_solution, "feasibility_pump (lp_complete)");
  const int num_violated_rows =
      feasible ? 0
               : AddToNearFeasibleRepo(col_values, std::move(proto_solution));
  VLOG(2) << "FeasibilityPump continuous completion feasible=" << feasible
          << " (cont_cols=" << completer.num_continuous_cols()
          << ", rows=" << completer.num_lp_constraints()
          << ", violated_rows=" << num_violated_rows << ")";
  return feasible;
}

int FeasibilityPump::AddToNearFeasibleRepo(
    absl::Span<const int64_t> col_values, std::vector<int64_t> proto_solution) {
  if (near_feasible_ == nullptr || proto_solution.empty() ||
      shared_response_manager_ == nullptr ||
      shared_response_manager_->HasFeasibleSolution()) {
    return 0;
  }
  int num_violated_rows = 0;
  for (const LinearConstraintInternal& ct : integer_lp_) {
    IntegerValue activity(0);
    for (const auto& [col, coeff] : ct.terms) {
      activity += coeff * IntegerValue(col_values[col.value()]);
    }
    if (activity < ct.lb || activity > ct.ub) ++num_violated_rows;
  }
  near_feasible_->AddSolution(std::move(proto_solution), num_violated_rows,
                              "feasibility_pump");
  return num_violated_rows;
}

bool FeasibilityPump::MaybePushToRepo() {
  const double kInfinity = std::numeric_limits<double>::infinity();
  bool pushed_new = false;
  const bool has_continuous_vars =
      lp_data_.IntegerVariablesList().size() < integer_variables_.size();
  const auto maybe_push_incomplete = [&]() {
    if (num_pushed_incomplete_solutions_ >= 100) return;

    // Avoid flooding RINS/RENS with discrete-only incomplete solutions once a
    // feasible solution already exists, since rins_lp handles continuous vars.
    if (has_continuous_vars && shared_response_manager_ != nullptr &&
        shared_response_manager_->HasFeasibleSolution()) {
      return;
    }
    const size_t hash = absl::HashOf(tmp_solution_);
    if (hash != last_incomplete_solution_hash_) {
      last_incomplete_solution_hash_ = hash;
      ++num_pushed_incomplete_solutions_;
      incomplete_solutions_->AddSolution(tmp_solution_);
      pushed_new = true;
    }
  };

  // Note: lp_solution_is_integer_ only checks non-continuous variables (marked
  // INTEGER in InitializeWorkingLP()).
  // TODO(user): Consider adding solutions that have low fractionality.
  if (lp_solution_is_set_ && lp_solution_is_integer_) {
    std::vector<int64_t> rounded_cols(integer_variables_.size(), 0);
    for (int c = 0; c < integer_variables_.size(); ++c) {
      const IntegerVariable var = integer_variables_[c];
      rounded_cols[c] =
          std::clamp<int64_t>(SafeDoubleToInt64(std::round(lp_solution_[c])),
                              integer_trail_->LowerBound(var).value(),
                              integer_trail_->UpperBound(var).value());
    }
    const bool had_solution = shared_response_manager_ != nullptr &&
                              shared_response_manager_->HasFeasibleSolution();
    const IntegerValue prev_ub =
        shared_response_manager_ != nullptr
            ? shared_response_manager_->GetInnerObjectiveUpperBound()
            : kMaxIntegerValue;
    std::vector<int64_t> proto_solution = BuildProtoSolution(rounded_cols);
    bool directly_feasible =
        CheckAndReportSolution(proto_solution, "feasibility_pump");
    if (!directly_feasible && has_continuous_vars) {
      directly_feasible = TryCompleteContinuousLpSolution(lp_solution_);
    } else if (!directly_feasible) {
      AddToNearFeasibleRepo(rounded_cols, std::move(proto_solution));
    }
    if (directly_feasible && shared_response_manager_ != nullptr) {
      if (!had_solution ||
          shared_response_manager_->GetInnerObjectiveUpperBound() < prev_ub) {
        pushed_new = true;
      }
    }

    if (!directly_feasible && incomplete_solutions_ != nullptr) {
      // Fill the solution using LP solution values, skipping continuous-like
      // variables so RINS/RENS leaves them free for LNS completion.
      tmp_solution_.assign(model_vars_size_, kInfinity);
      for (int i = 0; i < integer_variables_.size(); ++i) {
        if (!lp_data_.IsVariableInteger(ColIndex(i))) continue;
        const IntegerVariable positive_var = integer_variables_[i];
        const int model_var =
            mapping_->GetProtoVariableFromIntegerVariable(positive_var);
        if (model_var >= 0 && model_var < model_vars_size_) {
          tmp_solution_[model_var] = lp_solution_[i];
        }
      }
      maybe_push_incomplete();
    }
  }

  if (integer_solution_is_set_ && integer_solution_is_feasible_) {
    const bool had_solution = shared_response_manager_ != nullptr &&
                              shared_response_manager_->HasFeasibleSolution();
    const IntegerValue prev_ub =
        shared_response_manager_ != nullptr
            ? shared_response_manager_->GetInnerObjectiveUpperBound()
            : kMaxIntegerValue;
    std::vector<int64_t> proto_solution = BuildProtoSolution(integer_solution_);
    if (CheckAndReportSolution(proto_solution, "feasibility_pump") &&
        shared_response_manager_ != nullptr &&
        (!had_solution ||
         shared_response_manager_->GetInnerObjectiveUpperBound() < prev_ub)) {
      pushed_new = true;
    }
    if (incomplete_solutions_ != nullptr) {
      // Fill the solution using Integer solution values.
      tmp_solution_.assign(model_vars_size_, kInfinity);
      for (int i = 0; i < integer_variables_.size(); ++i) {
        if (!lp_data_.IsVariableInteger(ColIndex(i))) continue;
        const IntegerVariable positive_var = integer_variables_[i];
        const int model_var =
            mapping_->GetProtoVariableFromIntegerVariable(positive_var);
        if (model_var >= 0 && model_var < model_vars_size_) {
          tmp_solution_[model_var] = integer_solution_[i];
        }
      }
      maybe_push_incomplete();
    }
  }
  return pushed_new;
}

// ----------------------------------------------------------------
// -------------------LPSolving------------------------------------
// ----------------------------------------------------------------

void FeasibilityPump::InitializeWorkingLP() {
  lp_data_.Clear();
  simplex_.ClearStateForNextSolve();
  simplex_state_is_clean_ = true;
  simplex_has_feasible_basis_ = false;
  bool has_discrete_vars = false;
  for (int i = 0; i < integer_variables_.size(); ++i) {
    if (continuous_vars_ == nullptr ||
        !continuous_vars_->IsContinuous(integer_variables_[i])) {
      has_discrete_vars = true;
      break;
    }
  }
  // Create variables.
  for (int i = 0; i < integer_variables_.size(); ++i) {
    CHECK_EQ(ColIndex(i), lp_data_.CreateNewVariable());
    if (!has_discrete_vars || continuous_vars_ == nullptr ||
        !continuous_vars_->IsContinuous(integer_variables_[i])) {
      lp_data_.SetVariableType(ColIndex(i),
                               glop::LinearProgram::VariableType::INTEGER);
    }
  }

  // Add constraints.
  for (const LinearConstraintInternal& ct : integer_lp_) {
    const ConstraintIndex row = lp_data_.CreateNewConstraint();
    lp_data_.SetConstraintBounds(row, ToDouble(ct.lb), ToDouble(ct.ub));
    for (const auto& term : ct.terms) {
      lp_data_.SetCoefficient(row, term.first, ToDouble(term.second));
    }
  }

  // Add objective.
  for (const auto& term : integer_objective_) {
    lp_data_.SetObjectiveCoefficient(term.first, ToDouble(term.second));
  }

  const int num_vars = integer_variables_.size();
  const ColIndex num_cols = lp_data_.num_variables();
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable cp_var = integer_variables_[i];
    const double lb = ToDouble(integer_trail_->LevelZeroLowerBound(cp_var));
    const double ub = ToDouble(integer_trail_->LevelZeroUpperBound(cp_var));
    lp_data_.SetVariableBounds(ColIndex(i), lb, ub);
  }

  norm_variables_.assign(num_cols, ColIndex(-1));
  norm_lhs_constraints_.assign(num_cols, RowIndex(-1));
  norm_rhs_constraints_.assign(num_cols, RowIndex(-1));
  has_norm_var_.resize(num_vars, false);

  for (ColIndex col : lp_data_.IntegerVariablesList()) {
    var_is_binary_[col.value()] = lp_data_.IsVariableBinary(col);
    if (!var_is_binary_[col.value()] && has_norm_var_[col.value()]) {
      const ColIndex norm_variable = lp_data_.CreateNewVariable();
      norm_variables_[col] = norm_variable;
      lp_data_.SetVariableBounds(norm_variable, 0.0, glop::kInfinity);
      const RowIndex row_a = lp_data_.CreateNewConstraint();
      norm_lhs_constraints_[col] = row_a;
      lp_data_.SetCoefficient(row_a, norm_variable, 1.0);
      lp_data_.SetCoefficient(row_a, col, -1.0);
      const RowIndex row_b = lp_data_.CreateNewConstraint();
      norm_rhs_constraints_[col] = row_b;
      lp_data_.SetCoefficient(row_b, norm_variable, 1.0);
      lp_data_.SetCoefficient(row_b, col, 1.0);
    }
  }
  CHECK_GT(lp_data_.IntegerVariablesList().size(), 0);

  scaler_.Scale(&lp_data_);

  // Save the unit-L2-normalized scaled original objective so L1DistanceMinimize
  // can cleanly convex-combine it with the L1 objective without corrupting
  // scaling or accumulating stale L1 terms across iterations.
  scaled_original_objective_.assign(num_cols.value(), 0.0);
  double orig_norm_sq = 0.0;
  for (ColIndex col(0); col < num_cols; ++col) {
    const double c = lp_data_.objective_coefficients()[col];
    scaled_original_objective_[col.value()] = c;
    orig_norm_sq += c * c;
  }
  if (orig_norm_sq > 0.0) {
    const double inv_norm = 1.0 / std::sqrt(orig_norm_sq);
    for (double& c : scaled_original_objective_) {
      c *= inv_norm;
    }
  }

  lp_data_.AddSlackVariablesWhereNecessary(
      /*detect_integer_constraints=*/false);
}

void FeasibilityPump::L1DistanceMinimize() {
  const bool apply_l1 = mixing_factor_ < 1.0 && integer_solution_is_set_;
  if (apply_l1) {
    // Lazily add norm variables and rows only for general integers whose
    // rounded target lies strictly inside (lb, ub); boundary targets have an
    // exact linear L1 term without extra rows.
    bool need_rebuild = false;
    for (const ColIndex col : lp_data_.IntegerVariablesList()) {
      if (var_is_binary_[col.value()] || has_norm_var_[col.value()]) continue;
      const IntegerVariable cp_var = integer_variables_[col.value()];
      const int64_t lb = integer_trail_->LevelZeroLowerBound(cp_var).value();
      const int64_t ub = integer_trail_->LevelZeroUpperBound(cp_var).value();
      const int64_t target = integer_solution_[col.value()];
      if (target > lb && target < ub) {
        has_norm_var_[col.value()] = true;
        need_rebuild = true;
      }
    }
    if (need_rebuild) {
      InitializeWorkingLP();
      UpdateBoundsOfLpVariables();
    }
  }

  const int total_cols = lp_data_.num_variables().value();
  std::vector<double> new_obj_coeffs(total_cols, 0.0);

  const int orig_cols = scaled_original_objective_.size();
  for (int c = 0; c < orig_cols; ++c) {
    new_obj_coeffs[c] = mixing_factor_ * scaled_original_objective_[c];
  }

  if (!apply_l1) {
    // On iter 0 (pure original objective), relax any created norm constraints.
    for (const ColIndex col : lp_data_.IntegerVariablesList()) {
      if (var_is_binary_[col.value()] || norm_variables_[col] == ColIndex(-1)) {
        continue;
      }
      lp_data_.SetVariableBounds(
          lp_data_.GetSlackVariable(norm_lhs_constraints_[col]),
          -glop::kInfinity, glop::kInfinity);
      lp_data_.SetVariableBounds(
          lp_data_.GetSlackVariable(norm_rhs_constraints_[col]),
          -glop::kInfinity, glop::kInfinity);
    }
  } else {
    // Build the L1 objective vector in lp_data_'s scaled variable space, where
    // unscaled_var = scaled_var / VariableScalingFactor(col), then normalize to
    // unit L2 norm to match scaled_original_objective_.
    std::vector<std::pair<int, double>> l1_terms;
    l1_terms.reserve(lp_data_.IntegerVariablesList().size());
    double l1_norm_sq = 0.0;
    bool modified_norm_bounds = false;
    for (const ColIndex col : lp_data_.IntegerVariablesList()) {
      const double scale = scaler_.VariableScalingFactor(col);
      DCHECK_GT(scale, 0.0);
      if (var_is_binary_[col.value()]) {
        // Binary variable in {0, 1}: |x - target| is linear in x (+x when
        // target == 0, -x when target == 1, up to a constant), so add
        // (1 - 2 * target) directly in scaled variable space.
        const double coeff =
            (1.0 - 2.0 * integer_solution_[col.value()]) / scale;
        l1_terms.push_back({col.value(), coeff});
        l1_norm_sq += coeff * coeff;
      } else {
        const IntegerVariable cp_var = integer_variables_[col.value()];
        const int64_t lb = integer_trail_->LevelZeroLowerBound(cp_var).value();
        const int64_t ub = integer_trail_->LevelZeroUpperBound(cp_var).value();
        const int64_t target = integer_solution_[col.value()];
        if (target <= lb || target >= ub) {
          // General integer at a domain bound: |x - target| is linear in x
          // (+x when target <= lb, -x when target >= ub), so no auxiliary norm
          // variable is needed. Relax any previously created norm rows so they
          // cannot constrain the LP.
          const double coeff = (target <= lb ? 1.0 : -1.0) / scale;
          l1_terms.push_back({col.value(), coeff});
          l1_norm_sq += coeff * coeff;
          if (norm_variables_[col] != ColIndex(-1)) {
            lp_data_.SetVariableBounds(
                lp_data_.GetSlackVariable(norm_lhs_constraints_[col]),
                -glop::kInfinity, glop::kInfinity);
            lp_data_.SetVariableBounds(
                lp_data_.GetSlackVariable(norm_rhs_constraints_[col]),
                -glop::kInfinity, glop::kInfinity);
            modified_norm_bounds = true;
          }
        } else {
          // General integer with a strictly interior target (lb < target < ub):
          // minimize the auxiliary variable d >= |x - target| enforced by the
          // two rows (d - x + s_lhs = 0 with s_lhs <= target, and
          // d + x + s_rhs = 0 with s_rhs <= -target) in scaled space.
          const ColIndex norm_var = norm_variables_[col];
          DCHECK_NE(norm_var, ColIndex(-1));
          const double norm_scale = scaler_.VariableScalingFactor(norm_var);
          DCHECK_GT(norm_scale, 0.0);
          const double coeff = 1.0 / norm_scale;
          l1_terms.push_back({norm_var.value(), coeff});
          l1_norm_sq += coeff * coeff;

          const ColIndex norm_lhs_slack_variable =
              lp_data_.GetSlackVariable(norm_lhs_constraints_[col]);
          const double lhs_scaling_factor =
              scaler_.VariableScalingFactorWithSlack(norm_lhs_slack_variable);
          lp_data_.SetVariableBounds(
              norm_lhs_slack_variable, -glop::kInfinity,
              lhs_scaling_factor * static_cast<double>(target));
          const ColIndex norm_rhs_slack_variable =
              lp_data_.GetSlackVariable(norm_rhs_constraints_[col]);
          const double rhs_scaling_factor =
              scaler_.VariableScalingFactorWithSlack(norm_rhs_slack_variable);
          lp_data_.SetVariableBounds(
              norm_rhs_slack_variable, -glop::kInfinity,
              -rhs_scaling_factor * static_cast<double>(target));
          modified_norm_bounds = true;
        }
      }
    }
    if (modified_norm_bounds) {
      simplex_has_feasible_basis_ = false;
    }
    if (l1_norm_sq > 0.0) {
      const double l1_scale = (1.0 - mixing_factor_) / std::sqrt(l1_norm_sq);
      for (const auto [col_idx, coeff] : l1_terms) {
        new_obj_coeffs[col_idx] += l1_scale * coeff;
      }
    }
  }

  for (ColIndex col(0); col < lp_data_.num_variables(); ++col) {
    lp_data_.SetObjectiveCoefficient(col, new_obj_coeffs[col.value()]);
  }
}

bool FeasibilityPump::SolveLp(double dtime_limit) {
  lp_solution_is_set_ = false;
  lp_solution_is_integer_ = false;
  lp_solution_fractionality_ = 0.0;
  const int num_vars = integer_variables_.size();
  VLOG(3) << "LP relaxation: " << lp_data_.GetDimensionString() << ".";
  NestedTimeLimit nested_limit(
      time_limit_, std::numeric_limits<double>::infinity(), dtime_limit);

  // Use dual simplex when starting from scratch or after bound changes (much
  // faster at finding the initial root optimum), and primal simplex once we
  // have a primal-feasible basis and only the objective changes.
  auto solve_once = [&](bool use_dual, int max_iters) {
    glop::GlopParameters params;
    params.set_use_dual_simplex(use_dual);
    params.set_max_number_of_iterations(max_iters);
    params.set_change_status_to_imprecise(false);
    simplex_.SetParameters(params);
    simplex_state_is_clean_ = false;
    const auto st = simplex_.Solve(lp_data_, nested_limit.GetTimeLimit());
    total_num_simplex_iterations_ += simplex_.GetNumberOfIterations();
    return st;
  };

  const bool was_clean = simplex_state_is_clean_;
  const bool tried_dual = !simplex_has_feasible_basis_;
  auto status =
      solve_once(/*use_dual=*/tried_dual,
                 /*max_iters=*/simplex_has_feasible_basis_ ? 2000 : 20000);
  if (!was_clean && !nested_limit.GetTimeLimit().LimitReached() &&
      (status.Is<glop::SolveStatus::Abnormal>() ||
       status.Is<glop::SolveStatus::Imprecise>())) {
    VLOG(2) << "The LP solver returned " << status
            << ", resolving from scratch.";
    simplex_.ClearStateForNextSolve();
    simplex_state_is_clean_ = true;
    simplex_has_feasible_basis_ = false;
    status = solve_once(/*use_dual=*/true, /*max_iters=*/20000);
  }
  if (tried_dual && !nested_limit.GetTimeLimit().LimitReached() &&
      (status.Is<glop::SolveStatus::Imprecise>() ||
       status.Is<glop::SolveStatus::DualUnbounded>())) {
    VLOG(2) << "Dual simplex returned " << status
            << ", retrying with primal simplex.";
    simplex_.ClearStateForNextSolve();
    simplex_state_is_clean_ = true;
    simplex_has_feasible_basis_ = false;
    status = solve_once(/*use_dual=*/false, /*max_iters=*/20000);
  }
  if (status.Is<glop::SolveStatus::Abnormal>()) {
    VLOG(2) << "The LP solver encountered an error: " << status;
    simplex_.ClearStateForNextSolve();
    simplex_state_is_clean_ = true;
    simplex_has_feasible_basis_ = false;
    return false;
  }

  // TODO(user): This shouldn't really happen except if the problem is UNSAT.
  // But we can't just rely on a potentially imprecise LP to close the problem.
  // The rest of the solver should do that with exact precision.
  VLOG(3) << "simplex status: " << status;
  if (status.Is<glop::SolveStatus::PrimalInfeasible>()) {
    simplex_has_feasible_basis_ = false;
    return false;
  }

  if (status.Is<glop::SolveStatus::Optimal>() ||
      status.Is<glop::SolveStatus::PrimalFeasible>()) {
    simplex_has_feasible_basis_ = true;
  } else {
    simplex_has_feasible_basis_ = false;
    if (status.Is<glop::SolveStatus::Imprecise>()) {
      simplex_.ClearStateForNextSolve();
      simplex_state_is_clean_ = true;
    } else if (!status.Is<glop::SolveStatus::DualFeasible>()) {
      return false;
    }
  }

  // Keep DUAL_FEASIBLE iterates for rounding even though a dual-simplex
  // iterate has no guarantee of being primal-feasible: on large LPs that hit
  // the iteration limit (e.g., neos-738098, neos6, pizza27i, neos-1067731,
  // neos-4408804-prosna), PropagationRounding() can often repair them easily
  // into a feasible solution. Never mark a DUAL_FEASIBLE iterate as
  // lp_solution_is_integer_, however, because non-basic discrete variables sit
  // at their bounds and can falsely look integer, which would skip rounding,
  // push an invalid LP point, and prematurely mark the pump done.
  lp_solution_is_set_ = true;
  for (int i = 0; i < num_vars; i++) {
    const double value = GetVariableValueAtCpScale(ColIndex(i));
    lp_solution_[i] = value;
    if (lp_data_.IsVariableInteger(ColIndex(i))) {
      lp_solution_fractionality_ = std::max(
          lp_solution_fractionality_, std::abs(value - std::round(value)));
    }
  }

  // Compute the objective value.
  lp_objective_ = 0;
  for (const auto& term : integer_objective_) {
    lp_objective_ += lp_solution_[term.first.value()] * term.second.value();
  }
  lp_solution_is_integer_ = !status.Is<glop::SolveStatus::DualFeasible>() &&
                            lp_solution_fractionality_ < kCpEpsilon;
  return true;
}

bool FeasibilityPump::UpdateBoundsOfLpVariables() {
  const int num_vars = integer_variables_.size();
  DeterministicTimer<{.scale = 4.9e-08}> timer(time_limit_, num_vars);
  bool changed = false;
  for (int i = 0; i < num_vars; i++) {
    const IntegerVariable cp_var = integer_variables_[i];
    const double lb = ToDouble(integer_trail_->LevelZeroLowerBound(cp_var));
    const double ub = ToDouble(integer_trail_->LevelZeroUpperBound(cp_var));
    const double factor = scaler_.VariableScalingFactor(ColIndex(i));
    const double scaled_lb = lb * factor;
    const double scaled_ub = ub * factor;
    if (lp_data_.variable_lower_bounds()[ColIndex(i)] != scaled_lb ||
        lp_data_.variable_upper_bounds()[ColIndex(i)] != scaled_ub) {
      lp_data_.SetVariableBounds(ColIndex(i), scaled_lb, scaled_ub);
      changed = true;
    }
  }
  return changed;
}

size_t FeasibilityPump::HashDiscreteIntegerSolution() const {
  size_t h = 0;
  for (const ColIndex col : lp_data_.IntegerVariablesList()) {
    h = absl::HashOf(h, col.value(), integer_solution_[col.value()]);
  }
  return h;
}

void FeasibilityPump::PerturbIntegerSolution(bool strong_perturbation) {
  std::vector<std::pair<double, int>> candidates;
  candidates.reserve(lp_data_.IntegerVariablesList().size());
  for (const ColIndex col : lp_data_.IntegerVariablesList()) {
    const int i = col.value();
    const IntegerVariable var = integer_variables_[i];
    const IntegerValue lb = integer_trail_->LevelZeroLowerBound(var);
    const IntegerValue ub = integer_trail_->LevelZeroUpperBound(var);
    if (lb >= ub) continue;
    const double diff = lp_solution_is_set_
                            ? std::abs(lp_solution_[i] - integer_solution_[i])
                            : 0.0;
    const double jitter = absl::Uniform(random_, 0.0, 0.05);
    candidates.push_back({-(diff + jitter), i});
  }
  if (candidates.empty()) return;

  if (strong_perturbation) {
    // Flip a random subset of discrete variables (~20%, at least 1, capped at
    // 50) prioritizing variables with larger fractionality.
    std::sort(candidates.begin(), candidates.end());
    const int pool_size = std::min<int>(
        candidates.size(), std::max<int>(10, candidates.size() / 2));
    int num_flips = 0;
    for (int k = 0; k < pool_size && num_flips < 50; ++k) {
      if (num_flips > 0 && !absl::Bernoulli(random_, 0.25)) continue;
      const int i = candidates[k].second;
      const IntegerVariable var = integer_variables_[i];
      const int64_t lb = integer_trail_->LevelZeroLowerBound(var).value();
      const int64_t ub = integer_trail_->LevelZeroUpperBound(var).value();
      if (var_is_binary_[i]) {
        integer_solution_[i] = integer_solution_[i] <= 0 ? 1 : 0;
      } else if (integer_solution_[i] > lb && (integer_solution_[i] == ub ||
                                               absl::Bernoulli(random_, 0.5))) {
        integer_solution_[i] -= 1;
      } else if (integer_solution_[i] < ub) {
        integer_solution_[i] += 1;
      }
      ++num_flips;
    }
    return;
  }

  // Standard FP cycle-breaking perturbation: flip T most-fractional discrete
  // variables.
  std::sort(candidates.begin(), candidates.end());
  const int max_t = std::min<int>(candidates.size(), 30);
  const int min_t = std::min<int>(max_t, 5);
  const int num_flips =
      min_t == max_t ? min_t : absl::Uniform(random_, min_t, max_t + 1);
  for (int k = 0; k < num_flips; ++k) {
    const int i = candidates[k].second;
    const IntegerVariable var = integer_variables_[i];
    const int64_t lb = integer_trail_->LevelZeroLowerBound(var).value();
    const int64_t ub = integer_trail_->LevelZeroUpperBound(var).value();
    if (var_is_binary_[i]) {
      integer_solution_[i] = integer_solution_[i] <= 0 ? 1 : 0;
    } else if (lp_solution_is_set_ && lp_solution_[i] > integer_solution_[i] &&
               integer_solution_[i] < ub) {
      integer_solution_[i] += 1;
    } else if (integer_solution_[i] > lb) {
      integer_solution_[i] -= 1;
    } else if (integer_solution_[i] < ub) {
      integer_solution_[i] += 1;
    }
  }
}

double FeasibilityPump::GetLPSolutionValue(IntegerVariable variable) const {
  return lp_solution_[mirror_lp_variable_.at(variable).value()];
}

double FeasibilityPump::GetVariableValueAtCpScale(ColIndex var) {
  return scaler_.UnscaleVariableValue(var, simplex_.GetVariableValue(var));
}

// ----------------------------------------------------------------
// -------------------Rounding-------------------------------------
// ----------------------------------------------------------------

int64_t FeasibilityPump::GetIntegerSolutionValue(
    IntegerVariable variable) const {
  return integer_solution_[mirror_lp_variable_.at(variable).value()];
}

bool FeasibilityPump::Round(double chunk_dtime_end) {
  bool rounding_successful = true;
  if (sat_parameters_.fp_rounding() == SatParameters::NEAREST_INTEGER) {
    rounding_successful = NearestIntegerRounding();
  } else if (sat_parameters_.fp_rounding() == SatParameters::LOCK_BASED) {
    rounding_successful = LockBasedRounding();
  } else if (sat_parameters_.fp_rounding() ==
             SatParameters::ACTIVE_LOCK_BASED) {
    rounding_successful = ActiveLockBasedRounding();
  } else if (sat_parameters_.fp_rounding() ==
             SatParameters::PROPAGATION_ASSISTED) {
    rounding_successful = PropagationRounding(chunk_dtime_end);
  }
  if (!rounding_successful) return false;
  FillIntegerSolutionStats();
  return true;
}

bool FeasibilityPump::NearestIntegerRounding() {
  if (!lp_solution_is_set_) return false;
  for (int i = 0; i < lp_solution_.size(); ++i) {
    integer_solution_[i] = SafeDoubleToInt64(std::round(lp_solution_[i]));
  }
  integer_solution_is_set_ = true;
  return true;
}

bool FeasibilityPump::LockBasedRounding() {
  if (!lp_solution_is_set_) return false;
  const int num_vars = integer_variables_.size();

  // We compute the number of locks based on variable coefficient in constraints
  // and constraint bounds. This doesn't change over time so we cache it.
  if (var_up_locks_.empty()) {
    var_up_locks_.resize(num_vars, 0);
    var_down_locks_.resize(num_vars, 0);
    for (int i = 0; i < num_vars; ++i) {
      for (const auto entry : lp_data_.GetSparseColumn(ColIndex(i))) {
        ColIndex slack = lp_data_.GetSlackVariable(entry.row());
        const bool constraint_upper_bounded =
            lp_data_.variable_lower_bounds()[slack] > -glop::kInfinity;

        const bool constraint_lower_bounded =
            lp_data_.variable_upper_bounds()[slack] < glop::kInfinity;

        if (entry.coefficient() > 0) {
          var_up_locks_[i] += constraint_upper_bounded;
          var_down_locks_[i] += constraint_lower_bounded;
        } else {
          var_up_locks_[i] += constraint_lower_bounded;
          var_down_locks_[i] += constraint_upper_bounded;
        }
      }
    }
  }

  for (int i = 0; i < lp_solution_.size(); ++i) {
    if (!lp_data_.IsVariableInteger(ColIndex(i))) {
      integer_solution_[i] = SafeDoubleToInt64(std::round(lp_solution_[i]));
      continue;
    }
    if (std::abs(lp_solution_[i] - std::round(lp_solution_[i])) < 0.1 ||
        var_up_locks_[i] == var_down_locks_[i]) {
      integer_solution_[i] = static_cast<int64_t>(std::round(lp_solution_[i]));
    } else if (var_up_locks_[i] > var_down_locks_[i]) {
      integer_solution_[i] = static_cast<int64_t>(std::floor(lp_solution_[i]));
    } else {
      integer_solution_[i] = static_cast<int64_t>(std::ceil(lp_solution_[i]));
    }
  }
  integer_solution_is_set_ = true;
  return true;
}

bool FeasibilityPump::ActiveLockBasedRounding() {
  if (!lp_solution_is_set_) return false;
  const int num_vars = integer_variables_.size();

  // We compute the number of locks based on variable coefficient in constraints
  // and constraint bounds of active constraints. We consider the bound of the
  // constraint that is tight for the current lp solution.
  for (int i = 0; i < num_vars; ++i) {
    if (!lp_data_.IsVariableInteger(ColIndex(i))) {
      integer_solution_[i] = SafeDoubleToInt64(std::round(lp_solution_[i]));
      continue;
    }
    if (std::abs(lp_solution_[i] - std::round(lp_solution_[i])) < 0.1) {
      integer_solution_[i] = static_cast<int64_t>(std::round(lp_solution_[i]));
    }

    int up_locks = 0;
    int down_locks = 0;
    for (const auto entry : lp_data_.GetSparseColumn(ColIndex(i))) {
      const ConstraintStatus row_status =
          simplex_.GetConstraintStatus(entry.row());
      if (row_status == ConstraintStatus::AT_LOWER_BOUND) {
        if (entry.coefficient() > 0) {
          down_locks++;
        } else {
          up_locks++;
        }
      } else if (row_status == ConstraintStatus::AT_UPPER_BOUND) {
        if (entry.coefficient() > 0) {
          up_locks++;
        } else {
          down_locks++;
        }
      }
    }
    if (up_locks == down_locks) {
      integer_solution_[i] = static_cast<int64_t>(std::round(lp_solution_[i]));
    } else if (up_locks > down_locks) {
      integer_solution_[i] = static_cast<int64_t>(std::floor(lp_solution_[i]));
    } else {
      integer_solution_[i] = static_cast<int64_t>(std::ceil(lp_solution_[i]));
    }
  }

  integer_solution_is_set_ = true;
  return true;
}

bool FeasibilityPump::PropagationRounding(double chunk_dtime_end) {
  if (!lp_solution_is_set_) return false;
  if (!sat_solver_->ResetToLevelZero()) return false;

  // Compute an order in which we will fix variables and do the propagation.
  std::vector<int> rounding_order;
  {
    std::vector<std::pair<double, int>> binary_fractionality_vars;
    std::vector<std::pair<double, int>> general_fractionality_vars;
    for (int i = 0; i < lp_solution_.size(); ++i) {
      if (!lp_data_.IsVariableInteger(ColIndex(i))) {
        integer_solution_[i] = SafeDoubleToInt64(std::round(lp_solution_[i]));
        continue;
      }
      const double fractionality =
          std::abs(std::round(lp_solution_[i]) - lp_solution_[i]);
      if (var_is_binary_[i]) {
        binary_fractionality_vars.push_back({fractionality, i});
      } else {
        general_fractionality_vars.push_back({fractionality, i});
      }
    }
    {
      const uint64_t n = binary_fractionality_vars.size();
      DeterministicTimer<{.scale = 4.5e-09, .offset = 4.8e-07}> timer(
          time_limit_, n * absl::bit_width(n));
      std::sort(binary_fractionality_vars.begin(),
                binary_fractionality_vars.end());
    }
    std::sort(general_fractionality_vars.begin(),
              general_fractionality_vars.end());

    for (int i = 0; i < binary_fractionality_vars.size(); ++i) {
      rounding_order.push_back(binary_fractionality_vars[i].second);
    }
    for (int i = 0; i < general_fractionality_vars.size(); ++i) {
      rounding_order.push_back(general_fractionality_vars[i].second);
    }
  }

  for (const int var_index : rounding_order) {
    if (time_limit_->LimitReached() ||
        time_limit_->GetElapsedDeterministicTime() >= chunk_dtime_end) {
      return false;
    }
    // Get the bounds of the variable.
    const IntegerVariable var = integer_variables_[var_index];
    CHECK(VariableIsPositive(var));
    const Domain& domain = (*domains_)[GetPositiveOnlyIndex(var)];

    if (!sat_solver_->FinishPropagation()) return false;

    const IntegerValue lb = integer_trail_->LowerBound(var);
    const IntegerValue ub = integer_trail_->UpperBound(var);
    if (lb == ub) {
      integer_solution_[var_index] = lb.value();
      continue;
    }

    const int64_t rounded_value =
        SafeDoubleToInt64(std::round(lp_solution_[var_index]));
    const int64_t floor_value =
        SafeDoubleToInt64(std::floor(lp_solution_[var_index]));
    const int64_t ceil_value =
        SafeDoubleToInt64(std::ceil(lp_solution_[var_index]));

    const bool floor_is_in_domain =
        (domain.Contains(floor_value) && lb.value() <= floor_value);
    const bool ceil_is_in_domain =
        (domain.Contains(ceil_value) && ub.value() >= ceil_value);
    if (domain.IsEmpty()) {
      integer_solution_[var_index] = rounded_value;
      sat_solver_->NotifyThatModelIsUnsat();
      return false;
    }

    if (ceil_value < lb.value()) {
      integer_solution_[var_index] = lb.value();
    } else if (floor_value > ub.value()) {
      integer_solution_[var_index] = ub.value();
    } else if (ceil_is_in_domain && floor_is_in_domain) {
      DCHECK(domain.Contains(rounded_value));
      integer_solution_[var_index] = rounded_value;
    } else if (ceil_is_in_domain) {
      integer_solution_[var_index] = ceil_value;
    } else if (floor_is_in_domain) {
      integer_solution_[var_index] = floor_value;
    } else {
      const std::pair<IntegerLiteral, IntegerLiteral> values_in_domain =
          integer_encoder_->Canonicalize(
              IntegerLiteral::GreaterOrEqual(var, IntegerValue(rounded_value)));
      const int64_t lower_value = values_in_domain.first.bound.value();
      const int64_t higher_value = -values_in_domain.second.bound.value();
      const int64_t distance_from_lower_value =
          std::abs(lower_value - rounded_value);
      const int64_t distance_from_higher_value =
          std::abs(higher_value - rounded_value);

      integer_solution_[var_index] =
          (distance_from_lower_value < distance_from_higher_value)
              ? lower_value
              : higher_value;
    }

    CHECK(domain.Contains(integer_solution_[var_index]));
    CHECK_GE(integer_solution_[var_index], lb);
    CHECK_LE(integer_solution_[var_index], ub);

    // Propagate the value.
    //
    // When we want to fix the variable at its lb or ub, we do not create an
    // equality literal to minimize the number of new literals we create. This
    // is because creating an "== value" literal will implicitly also create
    // a ">= value" and a "<= value" literal.
    Literal to_enqueue;
    const IntegerValue value(integer_solution_[var_index]);
    if (value == lb) {
      to_enqueue = integer_encoder_->GetOrCreateAssociatedLiteral(
          IntegerLiteral::LowerOrEqual(var, value));
    } else if (value == ub) {
      to_enqueue = integer_encoder_->GetOrCreateAssociatedLiteral(
          IntegerLiteral::GreaterOrEqual(var, value));
    } else {
      to_enqueue =
          integer_encoder_->GetOrCreateLiteralAssociatedToEquality(var, value);
    }

    if (sat_solver_->Assignment().LiteralIsTrue(to_enqueue)) {
      continue;
    }
    if (sat_solver_->Assignment().LiteralIsFalse(to_enqueue)) {
      // The chosen value is already forbidden by propagation; pick the
      // opposite endpoint instead of aborting rounding.
      integer_solution_[var_index] = (value == lb) ? ub.value() : lb.value();
      continue;
    }

    to_enqueue = binary_implication_graph_->RepresentativeOf(to_enqueue);
    DCHECK(!sat_solver_->Assignment().LiteralIsAssigned(to_enqueue));
    const SatSolver::Status decision_status =
        sat_solver_->EnqueueDecisionAndBacktrackOnConflict(to_enqueue);
    if (decision_status == SatSolver::Status::INFEASIBLE ||
        decision_status == SatSolver::Status::LIMIT_REACHED ||
        sat_solver_->ModelIsUnsat()) {
      return false;
    }
    if (decision_status == SatSolver::Status::ASSUMPTIONS_UNSAT &&
        integer_trail_->IsFixed(var)) {
      integer_solution_[var_index] = integer_trail_->LowerBound(var).value();
    }
  }
  for (const int var_index : rounding_order) {
    const IntegerVariable var = integer_variables_[var_index];
    if (integer_trail_->IsFixed(var)) {
      integer_solution_[var_index] = integer_trail_->LowerBound(var).value();
    }
  }
  integer_solution_is_set_ = true;
  return sat_solver_->ResetToLevelZero();
}

void FeasibilityPump::FillIntegerSolutionStats() {
  // Compute the objective value.
  integer_solution_objective_ = 0;
  for (const auto& term : integer_objective_) {
    integer_solution_objective_ +=
        integer_solution_[term.first.value()] * term.second.value();
  }

  integer_solution_is_feasible_ = true;
  num_infeasible_constraints_ = 0;
  integer_solution_infeasibility_ = 0;
  for (RowIndex i(0); i < integer_lp_.size(); ++i) {
    int64_t activity = 0;
    for (const auto& term : integer_lp_[i].terms) {
      const int64_t prod =
          CapProd(integer_solution_[term.first.value()], term.second.value());
      if (prod <= kint64min || prod >= kint64max) {
        activity = prod;
        break;
      }
      activity = CapAdd(activity, prod);
      if (activity <= kint64min || activity >= kint64max) break;
    }
    if (activity > integer_lp_[i].ub || activity < integer_lp_[i].lb) {
      integer_solution_is_feasible_ = false;
      num_infeasible_constraints_++;
      const int64_t ub_infeasibility =
          activity > integer_lp_[i].ub.value()
              ? activity - integer_lp_[i].ub.value()
              : 0;
      const int64_t lb_infeasibility =
          activity < integer_lp_[i].lb.value()
              ? integer_lp_[i].lb.value() - activity
              : 0;
      integer_solution_infeasibility_ =
          std::max(integer_solution_infeasibility_,
                   std::max(ub_infeasibility, lb_infeasibility));
    }
  }
}

}  // namespace sat
}  // namespace operations_research
