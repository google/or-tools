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

#include "ortools/linear_solver/proto_solver/sat_solver_utils.h"

#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/sparse.h"
#include "ortools/lp_data/sparse_column.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {

#define ADD_LP_PREPROCESSOR(name, ...) \
  names.push_back(#name);              \
  lp_preprocessors.push_back(          \
      std::make_unique<name>(&glop_params __VA_OPT__(, ) __VA_ARGS__));

namespace {

// Converts `model`, which must not have any enforced constraint, to `lp`. The
// objective is expressed in its original direction, so that converting `lp`
// back with LinearProgramToWrappedModel() preserves the objective scaling.
void WrappedModelToLinearProgram(const sat::MPModelProtoWrapper& model,
                                 glop::LinearProgram* lp) {
  const double scaling = model.objective_scaling();
  CHECK(scaling == 1.0 || scaling == -1.0);
  lp->Clear();
  lp->SetName(model.name());
  lp->SetMaximizationProblem(scaling < 0.0);
  lp->SetObjectiveOffset(scaling * model.objective_offset());
  for (int v = 0; v < model.num_variables(); ++v) {
    const sat::MipVariableProto& var = model.variables(v);
    const glop::ColIndex col = lp->CreateNewVariable();
    if (!var.name().empty()) lp->SetVariableName(col, var.name());
    lp->SetVariableBounds(col, var.lower_bound(), var.upper_bound());
    lp->SetObjectiveCoefficient(col, scaling * var.objective_coefficient());
    if (var.is_integer()) {
      lp->SetVariableType(col, glop::LinearProgram::VariableType::INTEGER);
    }
  }
  for (int c = 0; c < model.num_constraints(); ++c) {
    const sat::EnforcedLinearConstraintProto& ct = model.constraints(c);
    CHECK(ct.enforcement_vars().empty());
    const glop::RowIndex row = lp->CreateNewConstraint();
    if (!ct.name().empty()) lp->SetConstraintName(row, ct.name());
    lp->SetConstraintBounds(row, ct.lower_bound(), ct.upper_bound());
    for (int i = 0; i < ct.vars().size(); ++i) {
      lp->SetCoefficient(row, glop::ColIndex(ct.vars(i)), ct.coeffs(i));
    }
  }
  lp->CleanUp();
}

// Converts `lp` directly to an `MPModelProtoWrapper` without an intermediate
// `MPModelProto`, freeing `lp` before allocating the output constraints.
sat::MPModelProtoWrapper LinearProgramToWrappedModel(
    std::unique_ptr<glop::LinearProgram> lp, int* num_presolved_constraints) {
  constexpr double kInfinity = std::numeric_limits<double>::infinity();
  sat::MipModelProto mip_model;
  if (!lp->name().empty()) mip_model.set_name(lp->name());

  const bool maximize = lp->IsMaximizationProblem();
  mip_model.set_objective_scaling(maximize ? -1.0 : 1.0);
  if (lp->objective_offset() != 0.0) {
    mip_model.set_objective_offset(maximize ? -lp->objective_offset()
                                            : lp->objective_offset());
  }

  const int num_vars = lp->num_variables().value();
  mip_model.mutable_variables()->Reserve(num_vars);
  for (glop::ColIndex col(0); col < lp->num_variables(); ++col) {
    sat::MipVariableProto* var = mip_model.add_variables();
    var->set_lower_bound(lp->variable_lower_bounds()[col]);
    var->set_upper_bound(lp->variable_upper_bounds()[col]);
    const double coeff = lp->objective_coefficients()[col];
    if (coeff != 0.0) {
      var->set_objective_coefficient(maximize ? -coeff : coeff);
    }
    if (lp->IsVariableInteger(col)) var->set_is_integer(true);
    const std::string& name = lp->GetVariableName(col);
    if (!name.empty()) var->set_name(name);
  }

  const int num_rows = lp->num_constraints().value();
  *num_presolved_constraints = num_rows;

  // Release any stale transpose left in `lp` by the preprocessors before
  // building the row-wise transpose we need for the output constraints.
  lp->ClearTransposeMatrix();
  glop::SparseMatrix transpose;
  transpose.PopulateFromTranspose(lp->GetSparseMatrix());

  std::vector<double> row_lbs(num_rows);
  std::vector<double> row_ubs(num_rows);
  std::vector<std::pair<int, std::string>> row_names;
  int num_kept_rows = 0;
  for (glop::RowIndex row(0); row < lp->num_constraints(); ++row) {
    const double lb = lp->constraint_lower_bounds()[row];
    const double ub = lp->constraint_upper_bounds()[row];
    row_lbs[row.value()] = lb;
    row_ubs[row.value()] = ub;
    if (lb == -kInfinity && ub == kInfinity) continue;
    ++num_kept_rows;
    const std::string& name = lp->GetConstraintName(row);
    if (!name.empty()) row_names.emplace_back(row.value(), name);
  }

  // Free `lp` (column-major matrix, variable/constraint arrays and names)
  // before allocating the protobuf constraints.
  lp.reset();

  mip_model.mutable_constraints()->Reserve(num_kept_rows);
  int next_name_idx = 0;
  for (int row = 0; row < num_rows; ++row) {
    if (row_lbs[row] == -kInfinity && row_ubs[row] == kInfinity) continue;
    sat::EnforcedLinearConstraintProto* ct = mip_model.add_constraints();
    ct->set_lower_bound(row_lbs[row]);
    ct->set_upper_bound(row_ubs[row]);
    if (next_name_idx < row_names.size() &&
        row_names[next_name_idx].first == row) {
      ct->set_name(std::move(row_names[next_name_idx].second));
      ++next_name_idx;
    }
    const glop::SparseColumn& col =
        transpose.column(glop::RowToColIndex(glop::RowIndex(row)));
    const int num_entries = col.num_entries().value();
    ct->mutable_vars()->Reserve(num_entries);
    ct->mutable_coeffs()->Reserve(num_entries);
    for (const glop::SparseColumn::Entry e : col) {
      ct->add_vars(e.row().value());
      ct->add_coeffs(e.coefficient());
    }
  }

  return sat::MPModelProtoWrapper::FromMipModelProto(std::move(mip_model));
}

}  // namespace

glop::ProblemStatus ApplyMipPresolveSteps(
    const glop::GlopParameters& glop_params, sat::MPModelProtoWrapper* model,
    std::vector<std::unique_ptr<glop::Preprocessor>>* for_postsolve,
    int* num_presolved_constraints, SolverLogger* logger) {
  CHECK(model != nullptr);
  CHECK(num_presolved_constraints != nullptr);
  *num_presolved_constraints = model->num_constraints();

  // TODO(user): Enforced constraints are currently not supported.
  for (int c = 0; c < model->num_constraints(); ++c) {
    if (!model->constraints(c).enforcement_vars().empty()) {
      return glop::ProblemStatus::INIT;
    }
  }

  // These presolve might change the problem size.
  //
  // TODO(user): transform the hint instead of disabling presolve.
  if (model->has_solution_hint()) {
    return glop::ProblemStatus::INIT;
  }

  // The integrality restrictions of the non-integer variables cannot be
  // expressed in a glop::LinearProgram, so they would be lost.
  for (int v = 0; v < model->num_variables(); ++v) {
    const sat::MipVariableProto& var = model->variables(v);
    if (!var.is_integer() && var.maximum_distance_to_integer() < 0.5) {
      return glop::ProblemStatus::INIT;
    }
  }

  std::unique_ptr<TimeLimit> time_limit =
      TimeLimit::FromParameters(glop_params);

  // TODO(user): Remove this back and forth conversion. We could convert
  // the LinearProgram directly to a CpModelProto, or we could have a custom
  // implementation of these presolve steps.
  auto lp = std::make_unique<glop::LinearProgram>();
  WrappedModelToLinearProgram(*model, lp.get());
  // Free the input model before running Glop preprocessors so both
  // representations are not live simultaneously.
  model->Clear();

  std::vector<std::string> names;
  std::vector<std::unique_ptr<glop::Preprocessor>> lp_preprocessors;
  const std::string header =
      "Running basic LP presolve, initial problem dimensions: ";
  SOLVER_LOG(logger, "");
  SOLVER_LOG(logger, header, lp->GetDimensionString());
  ADD_LP_PREPROCESSOR(glop::FixedVariablePreprocessor);
  ADD_LP_PREPROCESSOR(glop::SingletonPreprocessor);
  ADD_LP_PREPROCESSOR(glop::ForcingAndImpliedFreeConstraintPreprocessor);
  const int free_constraint_index = lp_preprocessors.size();
  ADD_LP_PREPROCESSOR(glop::FreeConstraintPreprocessor);

  // The SingletonPreprocessor can make a row free without removing it, in which
  // case it does not see the columns that become singleton once the row is
  // gone. This typically happens when the objective is defined through a chain
  // of equalities like obj = sum_k z_k and z_k = sum_i w_i * s_i: obj is
  // substituted but the z_k are kept. Substituting them as well moves the
  // costs onto the s_i, which is important to bound them by dual reasoning
  // instead of clamping them. So we run it a second time, but only if some
  // free rows were removed.
  const int second_singleton_index = lp_preprocessors.size();
  ADD_LP_PREPROCESSOR(glop::SingletonPreprocessor);

  // TODO(user): Usually it is good to run the ImpliedFreePreprocessor before
  // this one. However this seems to cause problem on atm20-100.mps. Moreover,
  // for the conversion, it is better to have tight bounds even if the bound
  // propagator is supposed to undo what this presolve would have done.
  ADD_LP_PREPROCESSOR(glop::UnconstrainedVariablePreprocessor);

  bool removed_free_rows = false;
  for (int i = 0; i < lp_preprocessors.size(); ++i) {
    if (time_limit->LimitReached()) break;
    if (i == second_singleton_index && !removed_free_rows) continue;
    auto& preprocessor = lp_preprocessors[i];
    preprocessor->SetTimeLimit(time_limit.get());
    preprocessor->UseInMipContext();
    const glop::Preprocessor::Result result = preprocessor->Run(lp.get());
    names[i].resize(header.size(), ' ');  // padding.
    SOLVER_LOG(logger, names[i], lp->GetDimensionString());
    if (result.solve_status.has_value()) {
      return result.solve_status->problem_status();
    }
    // The FreeConstraintPreprocessor needs a postsolve iff it removed rows.
    if (i == free_constraint_index) {
      removed_free_rows = result.postsolve_is_needed;
    }
    if (result.postsolve_is_needed) {
      for_postsolve->push_back(std::move(preprocessor));
    } else {
      preprocessor.reset();
    }
  }

  *model =
      LinearProgramToWrappedModel(std::move(lp), num_presolved_constraints);
  return glop::ProblemStatus::INIT;
}

#undef ADD_LP_PREPROCESSOR

}  // namespace operations_research
