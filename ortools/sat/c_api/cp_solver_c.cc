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

#include "ortools/sat/c_api/cp_solver_c.h"

#include <cstddef>
#include <cstdlib>
#include <limits>
#include <string>

#include "absl/log/check.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/logging.h"

namespace operations_research::sat {
namespace {

struct CpSatEnv {
  CpSatEnv() : shared_time_limit(model.GetOrCreate<ModelSharedTimeLimit>()) {}
  void StopSearch() { shared_time_limit->Stop(); }

  Model model;
  ModelSharedTimeLimit* shared_time_limit;
};

}  // namespace
}  // namespace operations_research::sat

extern "C" {

void SolveCpModelWithParameters(const void* creq, int creq_len,
                                const void* cparams, int cparams_len,
                                void** cres, int* cres_len) {
  operations_research::sat::CpSatEnv env;
  SolveCpInterruptible(&env, creq, creq_len, cparams, cparams_len, cres,
                       cres_len);
}

void* SolveCpNewEnv() { return new operations_research::sat::CpSatEnv(); }

void SolveCpDestroyEnv(void* const cenv) {
  delete static_cast<operations_research::sat::CpSatEnv*>(cenv);
}

void SolveCpStopSearch(void* cenv) {
  static_cast<operations_research::sat::CpSatEnv*>(cenv)->StopSearch();
}

void SolveCpSetLogCallback(void* cenv, SolveCpLogCallback callback,
                           void* user_data) {
  operations_research::sat::CpSatEnv* env =
      static_cast<operations_research::sat::CpSatEnv*>(cenv);
  operations_research::SolverLogger* logger =
      env->model.GetOrCreate<operations_research::SolverLogger>();
  logger->ClearInfoLoggingCallbacks();
  if (callback == nullptr) return;
  logger->AddInfoLoggingCallback(
      [callback, user_data](const std::string& message) {
        const size_t size = message.size();
        CHECK_LE(size, std::numeric_limits<int>::max());
        callback(user_data, message.data(), static_cast<int>(size));
      });
}

void SolveCpInterruptible(void* const cenv, const void* creq, int creq_len,
                          const void* cparams, int cparams_len, void** cres,
                          int* cres_len) {
  operations_research::sat::CpModelProto req;
  CHECK(req.ParseFromArray(creq, creq_len));

  operations_research::sat::SatParameters params;
  CHECK(params.ParseFromArray(cparams, cparams_len));

  operations_research::sat::CpSatEnv* env =
      static_cast<operations_research::sat::CpSatEnv*>(cenv);

  env->model.Add(NewSatParameters(params));
  operations_research::sat::CpSolverResponse res =
      SolveCpModel(req, &env->model);

  const size_t res_size = res.ByteSizeLong();
  CHECK_LE(res_size, std::numeric_limits<int>::max());
  *cres_len = static_cast<int>(res_size);
  *cres = malloc(*cres_len);
  CHECK(*cres != nullptr);
  CHECK(res.SerializeToArray(*cres, *cres_len));
}

}  // extern "C"
