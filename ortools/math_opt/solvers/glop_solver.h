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

#ifndef ORTOOLS_MATH_OPT_SOLVERS_GLOP_SOLVER_H_
#define ORTOOLS_MATH_OPT_SOLVERS_GLOP_SOLVER_H_

#include <memory>

#include "absl/base/nullability.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/math_opt/callback.pb.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/core/solver_interface.h"
#include "ortools/math_opt/infeasible_subsystem.pb.h"
#include "ortools/math_opt/model.pb.h"
#include "ortools/math_opt/model_parameters.pb.h"
#include "ortools/math_opt/model_update.pb.h"
#include "ortools/math_opt/parameters.pb.h"
#include "ortools/math_opt/result.pb.h"
#include "ortools/math_opt/solvers/glop_bridge.h"
#include "ortools/util/solve_interrupter.h"

namespace operations_research {
namespace math_opt {

class GlopSolver : public SolverInterface {
 public:
  static absl::StatusOr<std::unique_ptr<SolverInterface>> New(
      const ModelProto& model, const InitArgs& init_args);

  absl::StatusOr<SolveResultProto> Solve(
      const SolveParametersProto& parameters,
      const ModelSolveParametersProto& model_parameters,
      MessageCallback message_cb,
      const CallbackRegistrationProto& callback_registration, Callback cb,
      const SolveInterrupter* absl_nullable interrupter) override;
  absl::StatusOr<bool> Update(const ModelUpdateProto& model_update) override;
  absl::StatusOr<ComputeInfeasibleSubsystemResultProto>
  ComputeInfeasibleSubsystem(
      const SolveParametersProto& parameters, MessageCallback message_cb,
      const SolveInterrupter* absl_nullable interrupter) override;

  // Returns the merged parameters and a list of warnings from any parameter
  // settings that are invalid for this solver.
  //
  // This does everything that depends on SolveParametersProto. Everything else
  // (disabling preprocessing when an initial basis is set, and logging when a
  // message callback is set) is done in GlopBridge::Solve(). That way, the only
  // behavior difference between the regular solve and a lite solve using
  // GlopBridge directly is related to SolveParametersProto: the regular solve
  // uses it, the lite solve does not.
  static absl::StatusOr<glop::GlopParameters> MergeSolveParameters(
      const SolveParametersProto& solve_parameters, bool is_maximization);

 private:
  explicit GlopSolver(const LpModelView& model);

  // The GLOP model and solver, and the translation to/from MathOpt protos.
  GlopBridge bridge_;
};

}  // namespace math_opt
}  // namespace operations_research

#endif  // ORTOOLS_MATH_OPT_SOLVERS_GLOP_SOLVER_H_
