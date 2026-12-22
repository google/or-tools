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

#include "ortools/sat/ls/functional_dag.h"

#include <cstdint>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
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

TEST(FunctionalDagTest, ExtractsLinMaxLinearEqTardinessAndReifiedBool) {
  CpModelProto model;
  // v0: s0 in [0, 20] (primary)
  // v1: s1 in [0, 20] (primary)
  // v2: end0 = s0 + 5 (kLinearEq)
  // v3: tard0 >= end0 - 8, tard0 in [0, 30], obj coeff +3 (kPiecewiseMinObj)
  // v4: mk = max(end0, s1 + 4) (kLinMax)
  // v5: b in [0, 1] reifying s0 - s1 <= -5 vs s0 - s1 >= 4 (OpenShop gap bool)
  AddVar(&model, 0, 20);
  AddVar(&model, 0, 20);
  AddVar(&model, 0, 30);
  AddVar(&model, 0, 30);
  AddVar(&model, 0, 40);
  AddVar(&model, 0, 1);

  model.mutable_objective()->add_vars(3);
  model.mutable_objective()->add_coeffs(3);

  // ct 0: end0 - s0 == 5.
  {
    auto* lin = model.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(1);
    lin->add_vars(0);
    lin->add_coeffs(-1);
    lin->add_domain(5);
    lin->add_domain(5);
  }
  // ct 1: tard0 - end0 >= -8.
  {
    auto* lin = model.add_constraints()->mutable_linear();
    lin->add_vars(3);
    lin->add_coeffs(1);
    lin->add_vars(2);
    lin->add_coeffs(-1);
    lin->add_domain(-8);
    lin->add_domain(kint64max);
  }
  // ct 2: mk = max(end0, s1 + 4).
  {
    auto* lm = model.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(4);
    lm->mutable_target()->add_coeffs(1);
    auto* e0 = lm->add_exprs();
    e0->add_vars(2);
    e0->add_coeffs(1);
    auto* e1 = lm->add_exprs();
    e1->add_vars(1);
    e1->add_coeffs(1);
    e1->set_offset(4);
  }
  // ct 3: +b => s0 - s1 <= -5.
  {
    auto* ct = model.add_constraints();
    ct->add_enforcement_literal(5);
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(kint64min);
    lin->add_domain(-5);
  }
  // ct 4: ~b => s0 - s1 >= 4.
  {
    auto* ct = model.add_constraints();
    ct->add_enforcement_literal(NegatedRef(5));
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(4);
    lin->add_domain(kint64max);
  }

  // Primary vars s0, s1 are forbidden as derived targets.
  std::vector<bool> forbidden(6, false);
  forbidden[0] = true;
  forbidden[1] = true;
  std::vector<bool> skip(5, false);

  FunctionalDag dag;
  dag.Build(model, forbidden, skip, /*allow_gap_reified_bools=*/true);

  EXPECT_TRUE(dag.IsDerivedVar(2));
  EXPECT_TRUE(dag.IsDerivedVar(3));
  EXPECT_TRUE(dag.IsDerivedVar(4));
  EXPECT_TRUE(dag.IsDerivedVar(5));
  for (int c = 0; c < 5; ++c) {
    EXPECT_TRUE(dag.IsConsumedConstraint(c)) << "ct " << c;
  }

  // Propagate from s0=6, s1=12 -> end0=11, tard0=3, mk=16, b=1 (6-12=-6 <= -5).
  std::vector<int64_t> vals = {6, 12, 0, 0, 0, 0};
  ASSERT_TRUE(dag.PropagateAll(absl::MakeSpan(vals)));
  EXPECT_EQ(vals[2], 11);
  EXPECT_EQ(vals[3], 3);
  EXPECT_EQ(vals[4], 16);
  EXPECT_EQ(vals[5], 1);
  EXPECT_TRUE(SolutionIsFeasible(model, vals));

  // Incremental delta propagation when s0 moves from 6 -> 16 (s0-s1 = 4 ->
  // b=0).
  std::vector<VarDelta> out_deltas;
  ASSERT_TRUE(
      dag.PropagateDeltas(vals, {{.var = 0, .new_value = 16}}, &out_deltas));
  for (const VarDelta& d : out_deltas) {
    vals[d.var] = d.new_value;
  }
  EXPECT_EQ(vals[0], 16);
  EXPECT_EQ(vals[2], 21);
  EXPECT_EQ(vals[3], 13);
  EXPECT_EQ(vals[4], 21);
  EXPECT_EQ(vals[5], 0);
  EXPECT_TRUE(SolutionIsFeasible(model, vals));
}

TEST(FunctionalDagTest, ExtractsAffineAndNegatedLinMaxTarget) {
  CpModelProto model;
  // v0: x in [0, 30] (primary)
  // v1: y in [0, 30] (primary)
  // v2: m = min(x, y) encoded as -m = max(-x, -y)
  // v3: z = max(x, y) - 5 encoded as z + 5 = max(x, y)
  AddVar(&model, 0, 30);
  AddVar(&model, 0, 30);
  AddVar(&model, 0, 30);
  AddVar(&model, -10, 30);

  // ct 0: -v2 = max(-v0, -v1)  <=>  v2 = min(v0, v1).
  {
    auto* lm = model.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(2);
    lm->mutable_target()->add_coeffs(-1);
    auto* e0 = lm->add_exprs();
    e0->add_vars(0);
    e0->add_coeffs(-1);
    auto* e1 = lm->add_exprs();
    e1->add_vars(1);
    e1->add_coeffs(-1);
  }
  // ct 1: v3 + 5 = max(v0, v1)  <=>  v3 = max(v0, v1) - 5.
  {
    auto* lm = model.add_constraints()->mutable_lin_max();
    lm->mutable_target()->add_vars(3);
    lm->mutable_target()->add_coeffs(1);
    lm->mutable_target()->set_offset(5);
    auto* e0 = lm->add_exprs();
    e0->add_vars(0);
    e0->add_coeffs(1);
    auto* e1 = lm->add_exprs();
    e1->add_vars(1);
    e1->add_coeffs(1);
  }

  std::vector<bool> forbidden = {true, true, false, false};
  std::vector<bool> skip = {false, false};
  FunctionalDag dag;
  dag.Build(model, forbidden, skip, /*allow_gap_reified_bools=*/false);

  EXPECT_TRUE(dag.IsDerivedVar(2));
  EXPECT_TRUE(dag.IsDerivedVar(3));
  EXPECT_TRUE(dag.IsConsumedConstraint(0));
  EXPECT_TRUE(dag.IsConsumedConstraint(1));

  std::vector<int64_t> vals = {12, 7, 0, 0};
  ASSERT_TRUE(dag.PropagateAll(absl::MakeSpan(vals)));
  EXPECT_EQ(vals[2], 7);
  EXPECT_EQ(vals[3], 7);
  EXPECT_TRUE(SolutionIsFeasible(model, vals));

  std::vector<VarDelta> out_deltas;
  ASSERT_TRUE(
      dag.PropagateDeltas(vals, {{.var = 1, .new_value = 20}}, &out_deltas));
  for (const VarDelta& d : out_deltas) vals[d.var] = d.new_value;
  EXPECT_EQ(vals[2], 12);
  EXPECT_EQ(vals[3], 15);
  EXPECT_TRUE(SolutionIsFeasible(model, vals));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
