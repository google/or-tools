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

#include "ortools/sat/ls/residual_evaluator.h"

#include <cstdint>
#include <vector>

#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

void AddVar(CpModelProto* model, int64_t lb, int64_t ub) {
  auto* v = model->add_variables();
  v->add_domain(lb);
  v->add_domain(ub);
}

TEST(ResidualEvaluatorTest, IncrementalLinearEnforcedAndGlobals) {
  CpModelProto model;
  // v0, v1, v2 in [0, 5]; v3, v4 in [0, 1] (booleans).
  AddVar(&model, 0, 5);
  AddVar(&model, 0, 5);
  AddVar(&model, 0, 5);
  AddVar(&model, 0, 1);
  AddVar(&model, 0, 1);

  // ct 0: v3 => v0 + 2*v1 <= 4.
  {
    auto* ct = model.add_constraints();
    ct->add_enforcement_literal(3);
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_domain(kint64min);
    lin->add_domain(4);
  }
  // ct 1: bool_or(v3, ~v4).
  {
    auto* bo = model.add_constraints()->mutable_bool_or();
    bo->add_literals(3);
    bo->add_literals(NegatedRef(4));
  }
  // ct 2: all_diff(v0, v1, v2).
  {
    auto* ad = model.add_constraints()->mutable_all_diff();
    for (int v : {0, 1, 2}) {
      auto* e = ad->add_exprs();
      e->add_vars(v);
      e->add_coeffs(1);
    }
  }
  // ct 3: lin_max(v2 = max(v0, v1)).
  {
    auto* lm = model.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(2);
    lm->mutable_target()->add_coeffs(1);
    for (int v : {0, 1}) {
      auto* e = lm->add_exprs();
      e->add_vars(v);
      e->add_coeffs(1);
    }
  }

  ResidualEvaluator eval;
  const std::vector<bool> is_res = {true, true, true, true};
  const std::vector<int64_t> obj = {2, 0, 3, 0, 0};
  eval.Build(model, is_res, obj);

  // Start at v0=3, v1=3, v2=3, v3=1, v4=1:
  // ct0: 3+6=9 > 4 (viol 5), ct1: ok (0), ct2: 3 duplicates -> viol 2,
  // ct3: |3 - max(3,3)| = 0 -> total viol = 7, obj = 2*3 + 3*3 = 15.
  eval.LoadAssignment({3, 3, 3, 1, 1});
  EXPECT_EQ(eval.total_violation(), 7);
  EXPECT_EQ(eval.residual_objective(), 15);
  EXPECT_EQ(eval.VerifyIncrementalState(), "");

  // Randomize 100 multi-variable delta trials and commits, asserting exact
  // incremental parity on every step.
  absl::BitGen rng;
  for (int step = 0; step < 100; ++step) {
    if (step % 15 == 0) eval.BumpViolatedWeights(1.5);
    if (step % 35 == 0) eval.DecayAllWeights(0.8);

    std::vector<VarDelta> deltas;
    const int k = absl::Uniform<int>(rng, 1, 4);
    for (int i = 0; i < k; ++i) {
      const int v = absl::Uniform<int>(rng, 0, 5);
      const int64_t val = (v < 3) ? absl::Uniform<int64_t>(rng, 0, 6)
                                  : absl::Uniform<int64_t>(rng, 0, 2);
      deltas.push_back({.var = v, .new_value = val});
    }

    const int64_t old_viol = eval.total_violation();
    const double old_wviol = eval.weighted_violation();
    const int64_t old_obj = eval.residual_objective();
    const ResidualEvaluation ev = eval.EvaluateDeltas(deltas);
    ASSERT_TRUE(ev.domains_valid);

    eval.CommitDeltas(deltas);
    EXPECT_EQ(eval.total_violation(), old_viol + ev.violation_delta);
    EXPECT_NEAR(eval.weighted_violation(),
                old_wviol + ev.weighted_violation_delta,
                1e-6 * (1.0 + eval.weighted_violation()));
    EXPECT_EQ(eval.residual_objective(), old_obj + ev.residual_obj_delta);
    ASSERT_EQ(eval.VerifyIncrementalState(), "");
  }
}

TEST(ResidualEvaluatorTest, EmptyResidualHasZeroOverhead) {
  CpModelProto model;
  AddVar(&model, 0, 10);
  ResidualEvaluator eval;
  eval.Build(model, {});
  EXPECT_TRUE(eval.empty());
  EXPECT_TRUE(eval.IsFeasible());
  const ResidualEvaluation ev =
      eval.EvaluateDeltas({{.var = 0, .new_value = 5}});
  EXPECT_TRUE(ev.domains_valid);
  EXPECT_EQ(ev.violation_delta, 0);
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
