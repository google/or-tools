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

#include "ortools/math_opt/solvers/glop_solver.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/log/log.h"
#include "absl/memory/memory.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/time/time.h"
#include "ortools/base/protoutil.h"
#include "ortools/base/status_builder.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/math_opt/callback.pb.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/core/lp_model_proto.h"
#include "ortools/math_opt/core/math_opt_proto_utils.h"
#include "ortools/math_opt/core/solver_interface.h"
#include "ortools/math_opt/infeasible_subsystem.pb.h"
#include "ortools/math_opt/model.pb.h"
#include "ortools/math_opt/model_parameters.pb.h"
#include "ortools/math_opt/model_update.pb.h"
#include "ortools/math_opt/parameters.pb.h"
#include "ortools/math_opt/result.pb.h"
#include "ortools/math_opt/solvers/glop_bridge.h"
#include "ortools/math_opt/validators/callback_validator.h"
#include "ortools/util/solve_interrupter.h"

namespace operations_research {
namespace math_opt {

GlopSolver::GlopSolver(const LpModelView& model) : bridge_(model) {}

absl::StatusOr<glop::GlopParameters> GlopSolver::MergeSolveParameters(
    const SolveParametersProto& solve_parameters, const bool is_maximization) {
  // Validate first the user specific Glop parameters.
  ABSL_RETURN_IF_ERROR(ValidateGlopParameters(solve_parameters.glop()))
      << "invalid SolveParametersProto.glop value";

  glop::GlopParameters result = solve_parameters.glop();
  std::vector<std::string> warnings;
  if (!result.has_max_time_in_seconds() && solve_parameters.has_time_limit()) {
    const absl::Duration time_limit =
        util_time::DecodeGoogleApiProto(solve_parameters.time_limit()).value();
    result.set_max_time_in_seconds(absl::ToDoubleSeconds(time_limit));
  }
  // Note that GlopBridge::Solve() enables logging (and disables logging to
  // stdout) when there is a message callback.
  if (!result.has_log_search_progress()) {
    result.set_log_search_progress(solve_parameters.enable_output());
  }
  if (!result.has_num_omp_threads() && solve_parameters.has_threads()) {
    result.set_num_omp_threads(solve_parameters.threads());
  }
  if (!result.has_random_seed() && solve_parameters.has_random_seed()) {
    const int random_seed = std::max(0, solve_parameters.random_seed());
    result.set_random_seed(random_seed);
  }
  if (!result.has_max_number_of_iterations() &&
      solve_parameters.iteration_limit()) {
    result.set_max_number_of_iterations(solve_parameters.iteration_limit());
  }
  if (solve_parameters.has_node_limit()) {
    warnings.emplace_back("GLOP does snot support 'node_limit' parameter");
  }
  if (!result.has_use_dual_simplex() &&
      solve_parameters.lp_algorithm() != LP_ALGORITHM_UNSPECIFIED) {
    switch (solve_parameters.lp_algorithm()) {
      case LP_ALGORITHM_PRIMAL_SIMPLEX:
        result.set_use_dual_simplex(false);
        break;
      case LP_ALGORITHM_DUAL_SIMPLEX:
        result.set_use_dual_simplex(true);
        break;
      default:
        warnings.emplace_back(absl::StrCat(
            "GLOP does not support the 'lp_algorithm' parameter value: ",
            LPAlgorithmProto_Name(solve_parameters.lp_algorithm())));
    }
  }
  if (!result.has_use_scaling() && !result.has_scaling_method() &&
      solve_parameters.scaling() != EMPHASIS_UNSPECIFIED) {
    switch (solve_parameters.scaling()) {
      case EMPHASIS_OFF:
        result.set_use_scaling(false);
        break;
      case EMPHASIS_LOW:
      case EMPHASIS_MEDIUM:
      case EMPHASIS_HIGH:
      case EMPHASIS_VERY_HIGH:
        result.set_use_scaling(true);
        result.set_scaling_method(glop::GlopParameters::EQUILIBRATION);
        break;
      default:
        LOG(FATAL) << "Scaling emphasis: "
                   << EmphasisProto_Name(solve_parameters.scaling())
                   << " unknown, error setting GLOP parameters";
    }
  }
  // Note that GlopBridge::Solve() disables preprocessing when there is an
  // initial basis.
  if (!result.has_use_preprocessing() &&
      solve_parameters.presolve() != EMPHASIS_UNSPECIFIED) {
    switch (solve_parameters.presolve()) {
      case EMPHASIS_OFF:
        result.set_use_preprocessing(false);
        break;
      case EMPHASIS_LOW:
      case EMPHASIS_MEDIUM:
      case EMPHASIS_HIGH:
      case EMPHASIS_VERY_HIGH:
        result.set_use_preprocessing(true);
        break;
      default:
        LOG(FATAL) << "Presolve emphasis: "
                   << EmphasisProto_Name(solve_parameters.presolve())
                   << " unknown, error setting GLOP parameters";
    }
  }
  if (solve_parameters.cuts() != EMPHASIS_UNSPECIFIED) {
    warnings.push_back(absl::StrCat(
        "GLOP does not support 'cuts' parameters, but cuts was set to: ",
        EmphasisProto_Name(solve_parameters.cuts())));
  }
  if (solve_parameters.heuristics() != EMPHASIS_UNSPECIFIED) {
    warnings.push_back(
        absl::StrCat("GLOP does not support 'heuristics' parameter, but "
                     "heuristics was set to: ",
                     EmphasisProto_Name(solve_parameters.heuristics())));
  }
  if (solve_parameters.has_cutoff_limit()) {
    warnings.push_back("GLOP does not support 'cutoff_limit' parameter");
  }
  // Solver stops once optimal objective is proven strictly greater than limit.
  // limit.
  const auto set_upper_limit_if_missing = [&result](const double limit) {
    if (!result.has_objective_upper_limit()) {
      result.set_objective_upper_limit(limit);
    }
  };
  // Solver stops once optimal objective is proven strictly less than limit.
  const auto set_lower_limit_if_missing = [&result](const double limit) {
    if (!result.has_objective_lower_limit()) {
      result.set_objective_lower_limit(limit);
    }
  };
  if (solve_parameters.has_objective_limit()) {
    if (is_maximization) {
      set_upper_limit_if_missing(solve_parameters.objective_limit());
    } else {
      set_lower_limit_if_missing(solve_parameters.objective_limit());
    }
  }
  if (solve_parameters.has_best_bound_limit()) {
    if (is_maximization) {
      set_lower_limit_if_missing(solve_parameters.best_bound_limit());
    } else {
      set_upper_limit_if_missing(solve_parameters.best_bound_limit());
    }
  }
  if (solve_parameters.has_solution_limit()) {
    warnings.push_back("GLOP does not support 'solution_limit' parameter");
  }
  if (!warnings.empty()) {
    return absl::InvalidArgumentError(absl::StrJoin(warnings, "; "));
  }

  // Validate the result of the merge. If the parameters are not valid, this is
  // an internal error from MathOpt as user specified Glop parameters have been
  // validated at the beginning of this function. Thus the invalid values are
  // values translated from solve_parameters and this code should not produce
  // invalid parameters.
  ABSL_RETURN_IF_ERROR(ValidateGlopParameters(result))
      << "invalid GlopParameters generated from SolveParametersProto";

  return result;
}

absl::StatusOr<SolveResultProto> GlopSolver::Solve(
    const SolveParametersProto& parameters,
    const ModelSolveParametersProto& model_parameters,
    const MessageCallback message_cb,
    const CallbackRegistrationProto& callback_registration, const Callback,
    const SolveInterrupter* absl_nullable const interrupter) {
  ABSL_RETURN_IF_ERROR(ModelSolveParametersAreSupported(
      model_parameters, kGlopSupportedStructures, "Glop"));
  ABSL_RETURN_IF_ERROR(CheckRegisteredCallbackEvents(callback_registration,
                                                     /*supported_events=*/{}));

  ABSL_ASSIGN_OR_RETURN(
      const glop::GlopParameters glop_parameters,
      MergeSolveParameters(parameters, bridge_.is_maximization()));
  return bridge_.Solve(glop_parameters, model_parameters, message_cb,
                       interrupter);
}

absl::StatusOr<std::unique_ptr<SolverInterface>> GlopSolver::New(
    const ModelProto& model, const InitArgs&) {
  ABSL_RETURN_IF_ERROR(
      ModelIsSupported(model, kGlopSupportedStructures, "Glop"));
  return absl::WrapUnique(new GlopSolver(LpModelProtoView(model).view()));
}

absl::StatusOr<bool> GlopSolver::Update(const ModelUpdateProto& model_update) {
  if (!UpdateIsSupported(model_update, kGlopSupportedStructures)) {
    return false;
  }
  bridge_.Update(model_update);
  return true;
}

absl::StatusOr<ComputeInfeasibleSubsystemResultProto>
GlopSolver::ComputeInfeasibleSubsystem(const SolveParametersProto&,
                                       MessageCallback,
                                       const SolveInterrupter* absl_nullable) {
  return absl::UnimplementedError(
      "GLOP does not implement a method to compute an infeasible subsystem");
}

MATH_OPT_REGISTER_SOLVER(SOLVER_TYPE_GLOP, GlopSolver::New)

}  // namespace math_opt
}  // namespace operations_research
