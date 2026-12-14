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

#include "ortools/sat/integer_search.h"

#include <random>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_programming_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/random_engine.h"

namespace operations_research {
namespace sat {
namespace {

// We generate a simple assignment problem for which the LP should give us the
// optimal, thus we expect no conflict.
TEST(ExploitLpSolution, LpIsOptimal) {
  CpModelProto problem;
  const int n = 10;

  // n^2 Boolean arc variables.
  std::vector<std::vector<int>> graph(n, std::vector<int>(n));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      graph[i][j] = problem.variables_size();
      sat::IntegerVariableProto* var = problem.add_variables();
      var->add_domain(0);
      var->add_domain(1);
    }
  }
  // Exactly one incoming and one outgoing.
  for (int i = 0; i < n; ++i) {
    auto* ct = problem.add_constraints()->mutable_linear();
    ct->add_domain(1);
    ct->add_domain(1);
    for (int j = 0; j < n; ++j) {
      ct->add_coeffs(1);
      ct->add_vars(graph[i][j]);
    }
  }
  for (int i = 0; i < n; ++i) {
    auto* ct = problem.add_constraints()->mutable_linear();
    ct->add_domain(1);
    ct->add_domain(1);
    for (int j = 0; j < n; ++j) {
      ct->add_coeffs(1);
      ct->add_vars(graph[j][i]);
    }
  }
  // Some cost.
  random_engine_t random;
  std::uniform_int_distribution<int> dist(10, 100);
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      problem.mutable_objective()->add_coeffs(dist(random));
      problem.mutable_objective()->add_vars(graph[i][j]);
    }
  }

  for (const bool exploit_integer_lp_solution : {true, false}) {
    Model model;
    SatParameters parameters;
    parameters.set_cp_model_presolve(false);
    parameters.set_exploit_integer_lp_solution(exploit_integer_lp_solution);
    parameters.set_exploit_all_lp_solution(false);
    parameters.set_linearization_level(2);
    parameters.set_num_workers(1);
    model.Add(NewSatParameters(parameters));
    const CpSolverResponse response = SolveCpModel(problem, &model);
    LOG(INFO) << CpSolverResponseStats(response);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    if (exploit_integer_lp_solution) {
      EXPECT_EQ(response.num_conflicts(), 0);
    } else {
      EXPECT_GT(response.num_conflicts(), 0);
    }
  }
}

TEST(ValueSelectionTest, AtMinValue) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(5, 10));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(5)),
            AtMinValue(x, model.GetOrCreate<IntegerTrail>()));
}

TEST(ValueSelectionTest, GreaterOrEqualToMiddleValue) {
  Model model;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable x = model.Add(NewIntegerVariable(6, 10));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(x, IntegerValue(8)),
            GreaterOrEqualToMiddleValue(x, integer_trail));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(8)),
            GreaterOrEqualToMiddleValue(NegationOf(x), integer_trail));
}

TEST(ValueSelectionTest, SplitAroundGivenValue) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(6, 10));

  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(x, IntegerValue(10)),
            SplitAroundGivenValue(x, IntegerValue(10), &model));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(6)),
            SplitAroundGivenValue(x, IntegerValue(6), &model));
  EXPECT_EQ(IntegerLiteral(),
            SplitAroundGivenValue(x, IntegerValue(5), &model));
}

TEST(ValueSelectionTest, SplitAroundGivenValueObjectiveDirection) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(6, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(6, 10));
  model.GetOrCreate<ObjectiveDefinition>()
      ->objective_impacting_variables.insert(x);
  model.GetOrCreate<ObjectiveDefinition>()
      ->objective_impacting_variables.insert(NegationOf(y));

  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(8)),
            SplitAroundGivenValue(x, IntegerValue(8), &model));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(y, IntegerValue(8)),
            SplitAroundGivenValue(y, IntegerValue(8), &model));
  EXPECT_EQ(IntegerLiteral(),
            SplitAroundGivenValue(x, IntegerValue(5), &model));
}

TEST(ValueSelectionTest, SplitAroundLpValueFractionalDirection) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_exploit_all_lp_solution(true);
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  // The domains below have 1001 values, so we do not split them in halves.
  params->set_lp_branching_halving_min_domain_size(1002);

  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable obj = model.Add(NewIntegerVariable(-1000000, 1000000));
  auto* obj_def = model.GetOrCreate<ObjectiveDefinition>();
  obj_def->objective_impacting_variables.insert(NegationOf(x));
  obj_def->objective_impacting_variables.insert(y);
  obj_def->objective_impacting_variables.insert(NegationOf(z));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&model, {x, y, z, w});
  model.TakeOwnership(lp);
  // 4*x - 4000*w <= 3 with obj -x + 10000*w => w = 0, lp(x) = 0.75.
  LinearConstraintBuilder ct_x(kMinIntegerValue, IntegerValue(3));
  ct_x.AddTerm(x, IntegerValue(4));
  ct_x.AddTerm(w, IntegerValue(-4000));
  lp->AddLinearConstraint(ct_x.Build());
  // 4*y + 4000*w >= 3997 with obj +y + 10000*w => w = 0, lp(y) = 999.25.
  LinearConstraintBuilder ct_y(IntegerValue(3997), kMaxIntegerValue);
  ct_y.AddTerm(y, IntegerValue(4));
  ct_y.AddTerm(w, IntegerValue(4000));
  lp->AddLinearConstraint(ct_y.Build());
  // z - 500*w <= 500 with obj -z + 10000*w => w = 0, lp(z) = 500.0.
  LinearConstraintBuilder ct_z(kMinIntegerValue, IntegerValue(500));
  ct_z.AddTerm(z, IntegerValue(1));
  ct_z.AddTerm(w, IntegerValue(-500));
  lp->AddLinearConstraint(ct_z.Build());

  lp->SetObjectiveCoefficient(x, IntegerValue(-1));
  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetObjectiveCoefficient(z, IntegerValue(-1));
  lp->SetObjectiveCoefficient(w, IntegerValue(10000));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&model);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(x), 0.75, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(y), 999.25, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(z), 500.0, 1e-6);

  // Fractional LP values keep the LP point inside the chosen branch first,
  // avoiding unit-stepping away from a bound on large domains.
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(1)),
            SplitAroundLpValue(x, &model));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(y, IntegerValue(999)),
            SplitAroundLpValue(y, &model));
  // Exact integer LP values still follow the objective direction.
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(z, IntegerValue(500)),
            SplitAroundLpValue(z, &model));
}

TEST(ValueSelectionTest, SplitAtLowerBoundWithGallopingRefutationChainIsShort) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1000000));
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();

  // The first decisions stay close to the bound: x <= 0, then x <= lb + 1,
  // x <= lb + 3, ... as long as they are refuted.
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(0)),
            SplitAtLowerBoundWithGalloping(x, &model));
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 1)));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(2)),
            SplitAtLowerBoundWithGalloping(x, &model));
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 3)));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(6)),
            SplitAtLowerBoundWithGalloping(x, &model));

  // If the last decision was not refuted, we start again from the bound.
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(3)),
            SplitAtLowerBoundWithGalloping(x, &model));

  // A chain of refuted decisions (as if the LP value always stays at the lower
  // bound) only takes O(log(domain size)) decisions to fix x.
  int num_decisions = 0;
  while (!integer_trail->IsFixed(x)) {
    const IntegerLiteral decision = SplitAtLowerBoundWithGalloping(x, &model);
    ASSERT_EQ(decision.var, NegationOf(x));
    const IntegerValue target = -decision.bound;
    ASSERT_LT(target, integer_trail->UpperBound(x));
    ASSERT_TRUE(
        integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, target + 1)));
    ++num_decisions;
  }
  EXPECT_LE(num_decisions, 2 * 20);
}

TEST(ValueSelectionTest, SplitAroundLpValueOnLargeDomains) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_exploit_all_lp_solution(true);
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  // The domains below have 1001 values, so we do not branch around the LP
  // values.
  params->set_lp_branching_halving_min_domain_size(1001);

  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable u = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable v = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable at_lb = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable at_ub = model.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable obj = model.Add(NewIntegerVariable(-1000000, 1000000));
  // Without halving, the objective direction would give u >= 2 and v <= 998.
  auto* obj_def = model.GetOrCreate<ObjectiveDefinition>();
  obj_def->objective_impacting_variables.insert(NegationOf(u));
  obj_def->objective_impacting_variables.insert(v);

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&model, {x, y, u, v, at_lb, at_ub, w});
  model.TakeOwnership(lp);
  // 4*x - 4000*w <= 3 with obj -x + 10000*w => w = 0, lp(x) = 0.75.
  LinearConstraintBuilder ct_x(kMinIntegerValue, IntegerValue(3));
  ct_x.AddTerm(x, IntegerValue(4));
  ct_x.AddTerm(w, IntegerValue(-4000));
  lp->AddLinearConstraint(ct_x.Build());
  // 4*y + 4000*w >= 3997 with obj +y + 10000*w => w = 0, lp(y) = 999.25.
  LinearConstraintBuilder ct_y(IntegerValue(3997), kMaxIntegerValue);
  ct_y.AddTerm(y, IntegerValue(4));
  ct_y.AddTerm(w, IntegerValue(4000));
  lp->AddLinearConstraint(ct_y.Build());
  // u <= 2 with obj -u => lp(u) = 2.0.
  LinearConstraintBuilder ct_u(kMinIntegerValue, IntegerValue(2));
  ct_u.AddTerm(u, IntegerValue(1));
  lp->AddLinearConstraint(ct_u.Build());
  // v >= 998 with obj +v => lp(v) = 998.0.
  LinearConstraintBuilder ct_v(IntegerValue(998), kMaxIntegerValue);
  ct_v.AddTerm(v, IntegerValue(1));
  lp->AddLinearConstraint(ct_v.Build());

  lp->SetObjectiveCoefficient(x, IntegerValue(-1));
  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetObjectiveCoefficient(u, IntegerValue(-1));
  lp->SetObjectiveCoefficient(v, IntegerValue(1));
  // With no constraint, lp(at_lb) = 0 and lp(at_ub) = 1000.
  lp->SetObjectiveCoefficient(at_lb, IntegerValue(1));
  lp->SetObjectiveCoefficient(at_ub, IntegerValue(-1));
  lp->SetObjectiveCoefficient(w, IntegerValue(10000));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&model);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(x), 0.75, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(y), 999.25, 1e-6);
  // Exact integer values, so that we test this case.
  EXPECT_EQ(lp->GetSolutionValue(u), 2.0);
  EXPECT_EQ(lp->GetSolutionValue(v), 998.0);
  EXPECT_EQ(lp->GetSolutionValue(at_lb), 0.0);
  EXPECT_EQ(lp->GetSolutionValue(at_ub), 1000.0);

  // We take the half [0, 500] or [501, 1000] containing the LP value.
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(x, IntegerValue(500)),
            SplitAroundLpValue(x, &model));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(y, IntegerValue(501)),
            SplitAroundLpValue(y, &model));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(u, IntegerValue(500)),
            SplitAroundLpValue(u, &model));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(v, IntegerValue(501)),
            SplitAroundLpValue(v, &model));

  // If the LP value is at a bound, we branch on that bound.
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(at_lb, IntegerValue(0)),
            SplitAroundLpValue(at_lb, &model));
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(at_ub, IntegerValue(1000)),
            SplitAroundLpValue(at_ub, &model));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
