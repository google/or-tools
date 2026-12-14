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

#ifndef ORTOOLS_MATH_OPT_SOLVERS_GLOP_BRIDGE_H_
#define ORTOOLS_MATH_OPT_SOLVERS_GLOP_BRIDGE_H_

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "ortools/glop/lp_solver.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/math_opt/core/inverted_bounds.h"
#include "ortools/math_opt/core/lp_model.h"
#include "ortools/math_opt/core/math_opt_proto_utils.h"
#include "ortools/math_opt/model_parameters.pb.h"
#include "ortools/math_opt/model_update.pb.h"
#include "ortools/math_opt/result.pb.h"
#include "ortools/math_opt/solution.pb.h"
#include "ortools/util/solve_interrupter.h"

namespace operations_research::math_opt {

// The problem structures supported by GLOP (only LPs).
inline constexpr SupportedProblemStructures kGlopSupportedStructures = {};

// Returns an InvalidArgumentError if the provided parameters are invalid (see
// glop::ValidateParameters()).
absl::Status ValidateGlopParameters(const glop::GlopParameters& parameters);

// Owns a GLOP linear program and solver, and translates GLOP's results to a
// SolveResultProto.
//
// The purpose of this class to allow binary size sensitive users to Solve a
// MathOpt model without depending on the full mathopt stack and get better
// stripping of unused functions, without forking the most complex part of the
// code (building a SolveResult).
//
// Generally the caller is responsible for input validation, details below.
class GlopBridge {
 public:
  using MessageCallback = std::function<void(const std::vector<std::string>&)>;

  // Loads the model. The view is not retained (the data is copied into the GLOP
  // model).
  //
  // The model must be valid (see ValidateLpModelView()); invalid models can
  // lead to crashes.
  explicit GlopBridge(const LpModelView& model);

  // Not copyable or movable (users hold it by value or on the stack).
  GlopBridge(const GlopBridge&) = delete;
  GlopBridge& operator=(const GlopBridge&) = delete;

  // Applies an update to the model. The update must be valid and only use
  // features in kGlopSupportedStructures (see UpdateIsSupported()).
  void Update(const ModelUpdateProto& model_update);

  // Returns true if the current model is a maximization problem.
  bool is_maximization() const {
    return linear_program_.IsMaximizationProblem();
  }

  // Solves the current model.
  //
  // Returns an InvalidArgumentError, without modifying the solver, when the
  // `parameters` are invalid (see ValidateGlopParameters()) or when some
  // variables or linear constraints have inverted bounds.
  //
  // The `parameters` are used as is, except that:
  //  * preprocessing is disabled when an initial basis is provided (as it
  //    would discard the basis);
  //  * when `message_cb` is not null, log_search_progress is enabled (to get
  //    any messages) and log_to_stdout is disabled (as the messages are
  //    redirected to the callback).
  //
  // The `model_parameters` must be valid for the current model and only use
  // features in kGlopSupportedStructures (see
  // ModelSolveParametersAreSupported()). GLOP ignores the solution hints,
  // branching priorities and lazy linear constraints.
  //
  // The GLOP solver state is kept between calls, so that subsequent solves
  // after Update() are warm-started.
  absl::StatusOr<SolveResultProto> Solve(
      const glop::GlopParameters& parameters,
      const ModelSolveParametersProto& model_parameters,
      const MessageCallback& message_cb,
      const SolveInterrupter* absl_nullable interrupter);

 private:
  void AddVariables(const LpVariablesView& variables);
  void AddLinearConstraints(const LpLinearConstraintsView& linear_constraints);

  void DeleteVariables(absl::Span<const int64_t> ids_to_delete);
  void DeleteLinearConstraints(absl::Span<const int64_t> ids_to_delete);

  void SetOrUpdateObjectiveCoefficients(
      const LpSparseDoubleVectorView& linear_objective_coefficients);
  void SetOrUpdateConstraintMatrix(
      const LpSparseDoubleMatrixView& linear_constraint_matrix);

  void UpdateVariableBounds(const VariableUpdatesProto& variable_updates);
  void UpdateLinearConstraintBounds(
      const LinearConstraintUpdatesProto& linear_constraint_updates);

  // Returns the ids of variables and linear constraints with inverted bounds.
  InvertedBounds ListInvertedBounds() const;

  void FillSolution(const glop::SolveStatus& status,
                    const ModelSolveParametersProto& model_parameters,
                    SolveResultProto& solve_result);
  absl::StatusOr<SolveResultProto> MakeSolveResult(
      const glop::SolveStatus& status,
      const ModelSolveParametersProto& model_parameters,
      absl::Duration solve_time);

  absl::Status FillSolveStats(absl::Duration solve_time,
                              SolveStatsProto& solve_stats);

  void SetGlopBasis(const BasisProto& basis);

  glop::LinearProgram linear_program_;
  glop::LPSolver lp_solver_;

  absl::flat_hash_map<int64_t, glop::ColIndex> variables_;
  absl::flat_hash_map<int64_t, glop::RowIndex> linear_constraints_;
};

}  // namespace operations_research::math_opt

#endif  // ORTOOLS_MATH_OPT_SOLVERS_GLOP_BRIDGE_H_
