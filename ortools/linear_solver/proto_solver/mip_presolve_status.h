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

#ifndef ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_MIP_PRESOLVE_STATUS_H_
#define ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_MIP_PRESOLVE_STATUS_H_

namespace operations_research {

// Result of an in-place MIP presolve pass on `sat::MipModelProtoWrapper`.
enum class MipPresolveStatus {
  // Model was left unchanged (no presolve reductions were performed).
  kUnchanged,
  // Model was reduced in-place.
  kReduced,
  // The inner feasible region of `model` was proven empty; `model` is left in
  // an unspecified state.
  kInfeasible,
  // The model was proven either inner-infeasible or outer-unbounded below;
  // `model` is left in an unspecified state.
  kInfeasibleOrUnbounded,
};

// Returns whether `status` indicates the model was proven infeasible or
// unbounded.
constexpr bool StatusIsClosed(const MipPresolveStatus status) {
  return status == MipPresolveStatus::kInfeasible ||
         status == MipPresolveStatus::kInfeasibleOrUnbounded;
}

// Returns the "most restrictive" status of two MipPresolveStatus values. In
// other terms, the resulting status of two presolves.
constexpr MipPresolveStatus ChainStatus(const MipPresolveStatus a,
                                        const MipPresolveStatus b) {
  if (a == MipPresolveStatus::kInfeasible ||
      b == MipPresolveStatus::kInfeasible) {
    return MipPresolveStatus::kInfeasible;
  }
  if (a == MipPresolveStatus::kInfeasibleOrUnbounded ||
      b == MipPresolveStatus::kInfeasibleOrUnbounded) {
    return MipPresolveStatus::kInfeasibleOrUnbounded;
  }
  if (a == MipPresolveStatus::kReduced || b == MipPresolveStatus::kReduced) {
    return MipPresolveStatus::kReduced;
  }
  return MipPresolveStatus::kUnchanged;
}

}  // namespace operations_research

#endif  // ORTOOLS_LINEAR_SOLVER_PROTO_SOLVER_MIP_PRESOLVE_STATUS_H_
