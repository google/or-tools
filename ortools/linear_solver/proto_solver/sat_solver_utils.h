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

#ifndef ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SAT_SOLVER_UTILS_H_
#define ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SAT_SOLVER_UTILS_H_

#include <memory>
#include <vector>

#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/util/logging.h"

namespace operations_research {

// Applies presolve steps to improve the MIP -> IP imperfect conversion. The
// stricter the domain of the variables, the more room we have for scaling the
// constraint to integers and prevent overflow. Similarly if we can remove
// singleton continuous variables, it is just good to do so.
//
// Returns the presolve status which can currently be:
// - INIT for most cases were nothing was proven during this step.
// - PRIMAL_INFEASIBLE if the model was proven infeasible.
// - INFEASIBLE_OR_UNBOUNDED if the presolve couldn't distinguish between these
//   two statuses.
// - ABNORMAL if an error occurred.
//
// The presolve is skipped if the model has a solution hint, any enforced
// constraint, or any non-integer variable with a maximum_distance_to_integer
// smaller than 0.5. When presolve runs, `*model` is cleared before running the
// Glop preprocessors to reduce peak memory; if a status other than INIT is
// returned, `*model` is left empty. In all cases, `num_presolved_constraints`
// is set to the number of constraints expected by the `for_postsolve`
// preprocessors when recovering a solution.
glop::ProblemStatus ApplyMipPresolveSteps(
    const glop::GlopParameters& glop_params, sat::MPModelProtoWrapper* model,
    std::vector<std::unique_ptr<glop::Preprocessor>>* for_postsolve,
    int* num_presolved_constraints, SolverLogger* logger);

}  // namespace operations_research
#endif  // ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_SAT_SOLVER_UTILS_H_
