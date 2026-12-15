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

#include "ortools/sat/feasibility_pump.h"

#include <cstdint>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

constexpr double kTolerance = 1e-6;

int AddVariable(int lb, int ub, CpModelProto* model) {
  const int index = model->variables_size();
  sat::IntegerVariableProto* var = model->add_variables();
  var->add_domain(lb);
  var->add_domain(ub);
  return index;
}

TEST(FPTest, SimpleTest) {
  Model model;
  CpModelProto model_proto;
  AddVariable(0, 50, &model_proto);
  AddVariable(0, 20, &model_proto);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, false, &model);
  IntegerVariable x = mapping->Integer(0);
  IntegerVariable y = mapping->Integer(1);
  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  fp->SetMaxFPIterations(3);

  LinearConstraintBuilder ct(IntegerValue(4), IntegerValue(8));
  ct.AddTerm(x, IntegerValue(2));
  ct.AddTerm(y, IntegerValue(1));
  fp->AddLinearConstraint(ct.Build());

  fp->SetObjectiveCoefficient(x, IntegerValue(6));
  fp->SetObjectiveCoefficient(y, IntegerValue(3));

  EXPECT_TRUE(fp->Solve());

  EXPECT_TRUE(fp->HasLPSolution());
  EXPECT_NEAR(12.0, fp->LPSolutionObjectiveValue(), kTolerance);
  EXPECT_TRUE(fp->LPSolutionIsInteger());
}

TEST(FPTest, InfeasibilityTest) {
  Model model;
  CpModelProto model_proto;
  model.GetOrCreate<SatParameters>()->set_fp_rounding(
      SatParameters::PROPAGATION_ASSISTED);
  AddVariable(0, 2, &model_proto);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, false, &model);
  IntegerVariable x = mapping->Integer(0);
  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  fp->SetMaxFPIterations(3);

  // NOTE(user): We don't rely on the imprecise LP to report infeasibility.
  model.GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
  // x = 1/4
  LinearConstraintBuilder ct(IntegerValue(1), IntegerValue(1));
  ct.AddTerm(x, IntegerValue(4));
  fp->AddLinearConstraint(ct.Build());

  fp->SetObjectiveCoefficient(x, IntegerValue(4));

  EXPECT_FALSE(fp->Solve());
}

// int x,y in [0,50]
// min -x -2y
// 2x + 3y <= 12
// 3x + 2y <= 12
// -x + y = 0
//
// LP solution: -7.2 (x = y = 2.4).
// Integer feasible solution: -6 (x = y = 2).
class FeasibilityPumpTest : public testing::Test {
 public:
  FeasibilityPumpTest() {
    AddVariable(0, 50, &model_proto_);
    AddVariable(0, 50, &model_proto_);
    auto* mapping = model_.GetOrCreate<CpModelMapping>();
    LoadVariables(model_proto_, false, &model_);
    IntegerVariable x_ = mapping->Integer(0);
    IntegerVariable y_ = mapping->Integer(1);
    fp_ = model_.Create<FeasibilityPump>();

    LinearConstraintBuilder ct(kMinIntegerValue, IntegerValue(12));
    ct.AddTerm(x_, IntegerValue(3));
    ct.AddTerm(y_, IntegerValue(2));
    fp_->AddLinearConstraint(ct.Build());

    LinearConstraintBuilder ct2(kMinIntegerValue, IntegerValue(12));
    ct2.AddTerm(x_, IntegerValue(2));
    ct2.AddTerm(y_, IntegerValue(3));
    fp_->AddLinearConstraint(ct2.Build());

    LinearConstraintBuilder ct3(IntegerValue(0), IntegerValue(0));
    ct3.AddTerm(x_, IntegerValue(-1));
    ct3.AddTerm(y_, IntegerValue(1));
    fp_->AddLinearConstraint(ct3.Build());

    fp_->SetObjectiveCoefficient(x_, IntegerValue(-1));
    fp_->SetObjectiveCoefficient(y_, IntegerValue(-2));
  }

  FeasibilityPump* fp_;
  Model model_;
  CpModelProto model_proto_;
  IntegerVariable x_;
  IntegerVariable y_;
};

TEST_F(FeasibilityPumpTest, SimpleRounding) {
  fp_->SetMaxFPIterations(1);
  EXPECT_TRUE(fp_->Solve());

  EXPECT_TRUE(fp_->HasLPSolution());
  EXPECT_NEAR(-7.2, fp_->LPSolutionObjectiveValue(), kTolerance);
  EXPECT_FALSE(fp_->LPSolutionIsInteger());
  EXPECT_NEAR(0.4, fp_->LPSolutionFractionality(), kTolerance);
  EXPECT_FALSE(fp_->IsDone());

  EXPECT_TRUE(fp_->HasIntegerSolution());
  EXPECT_EQ(-6, fp_->IntegerSolutionObjectiveValue());
  EXPECT_TRUE(fp_->IntegerSolutionIsFeasible());
}

TEST_F(FeasibilityPumpTest, MultipleIterations) {
  fp_->SetMaxFPIterations(5);
  EXPECT_TRUE(fp_->Solve());

  EXPECT_TRUE(fp_->HasLPSolution());
  EXPECT_NEAR(-6, fp_->LPSolutionObjectiveValue(), kTolerance);
  EXPECT_TRUE(fp_->LPSolutionIsInteger());

  EXPECT_TRUE(fp_->HasIntegerSolution());
  EXPECT_EQ(-6, fp_->IntegerSolutionObjectiveValue());
  EXPECT_TRUE(fp_->IntegerSolutionIsFeasible());
}

TEST_F(FeasibilityPumpTest, MultipleCalls) {
  EXPECT_TRUE(fp_->Solve());

  EXPECT_TRUE(fp_->HasLPSolution());
  EXPECT_NEAR(-6, fp_->LPSolutionObjectiveValue(), kTolerance);
  EXPECT_TRUE(fp_->LPSolutionIsInteger());

  EXPECT_TRUE(fp_->HasIntegerSolution());
  EXPECT_EQ(-6, fp_->IntegerSolutionObjectiveValue());
  EXPECT_TRUE(fp_->IntegerSolutionIsFeasible());

  // Change bounds.
  auto* integer_trail = model_.GetOrCreate<IntegerTrail>();
  ASSERT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(x_, IntegerValue(1)), {}, {}));
  EXPECT_TRUE(fp_->Solve());

  EXPECT_TRUE(fp_->HasLPSolution());
  EXPECT_NEAR(-3, fp_->LPSolutionObjectiveValue(), kTolerance);
  EXPECT_TRUE(fp_->LPSolutionIsInteger());
}

TEST(FPTest, ContinuousVariableAllowsFractionalLpAndObjectiveNormalization) {
  Model model;
  CpModelProto model_proto;
  AddVariable(0, 1, &model_proto);
  AddVariable(0, 10000, &model_proto);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x_cont = mapping->Integer(1);
  model.GetOrCreate<ContinuousVariables>()->MarkContinuous(x_cont);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  fp->SetMaxFPIterations(5);

  // 2*y >= 1 forces y = 0.5 in the initial LP and y = 1 after pumping.
  LinearConstraintBuilder ct1(IntegerValue(1), kMaxIntegerValue);
  ct1.AddTerm(y, IntegerValue(2));
  fp->AddLinearConstraint(ct1.Build());

  // 2*x_cont - y >= 2 forces x_cont = 1.5 when y = 1.
  LinearConstraintBuilder ct2(IntegerValue(2), kMaxIntegerValue);
  ct2.AddTerm(x_cont, IntegerValue(2));
  ct2.AddTerm(y, IntegerValue(-1));
  fp->AddLinearConstraint(ct2.Build());

  // Objective is carried solely by the continuous variable.
  fp->SetObjectiveCoefficient(x_cont, IntegerValue(1));

  EXPECT_TRUE(fp->Solve());
  EXPECT_TRUE(fp->HasLPSolution());
  EXPECT_TRUE(fp->LPSolutionIsInteger());
  EXPECT_NEAR(1.0, fp->GetLPSolutionValue(y), kTolerance);
  EXPECT_NEAR(1.5, fp->GetLPSolutionValue(x_cont), kTolerance);
}

TEST(FPTest, StopsAtIterZeroFixedPointAndDeduplicatesIncompleteSolutions) {
  Model model;
  CpModelProto model_proto;
  AddVariable(1, 1, &model_proto);      // y = 1 (discrete)
  AddVariable(0, 10000, &model_proto);  // x1_cont
  AddVariable(0, 10000, &model_proto);  // x2_cont
  // 2*y + 2*x1 - 2*x2 == 5 has LP optimum (1, 1.5, 0) but no integer solution
  // (parity), so continuous completion cannot repair the rounded point.
  auto* lin = model_proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(2);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_vars(2);
  lin->add_coeffs(-2);
  lin->add_domain(5);
  lin->add_domain(5);
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(2);
  model_proto.mutable_objective()->add_vars(2);
  model_proto.mutable_objective()->add_coeffs(10);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  auto* incomplete_solutions =
      model.GetOrCreate<SharedIncompleteSolutionManager>();
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  auto* continuous = model.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(5));
  ct.AddTerm(y, IntegerValue(2));
  ct.AddTerm(x1, IntegerValue(2));
  ct.AddTerm(x2, IntegerValue(-2));
  fp->AddLinearConstraint(ct.Build());
  fp->SetObjectiveCoefficient(x1, IntegerValue(2));
  fp->SetObjectiveCoefficient(x2, IntegerValue(10));

  EXPECT_TRUE(fp->Solve());
  EXPECT_TRUE(fp->LPSolutionIsInteger());
  EXPECT_TRUE(fp->IsDone());
  ASSERT_TRUE(incomplete_solutions->HasSolution());
  (void)incomplete_solutions->PopLast();

  // Calling Solve() again with unchanged state does not push a duplicate.
  EXPECT_TRUE(fp->Solve());
  EXPECT_FALSE(incomplete_solutions->HasSolution());
}

TEST(FPTest, FailedContinuousCompletionIsPostedToNearFeasiblePool) {
  Model model;
  CpModelProto model_proto;
  AddVariable(1, 1, &model_proto);      // y = 1 (discrete)
  AddVariable(0, 10000, &model_proto);  // x1 (continuous)
  AddVariable(0, 10000, &model_proto);  // x2 (continuous)
  // 2*y + 2*x1 - 2*x2 == 5 -> the LP gives x1 = 1.5, x2 = 0. Rounding gives
  // (1, 2, 0) with activity 6, and parity prevents any integer repair.
  auto* lin = model_proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(2);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_vars(2);
  lin->add_coeffs(-2);
  lin->add_domain(5);
  lin->add_domain(5);
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(2);
  model_proto.mutable_objective()->add_vars(2);
  model_proto.mutable_objective()->add_coeffs(10);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  auto* near_feasible =
      model.GetOrCreate<SharedNearFeasibleSolutionRepository>();
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  auto* continuous = model.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(5));
  ct.AddTerm(y, IntegerValue(2));
  ct.AddTerm(x1, IntegerValue(2));
  ct.AddTerm(x2, IntegerValue(-2));
  fp->AddLinearConstraint(ct.Build());
  fp->SetObjectiveCoefficient(x1, IntegerValue(2));
  fp->SetObjectiveCoefficient(x2, IntegerValue(10));

  EXPECT_TRUE(fp->Solve());
  EXPECT_TRUE(fp->LPSolutionIsInteger());
  EXPECT_FALSE(response_manager->HasFeasibleSolution());

  near_feasible->Synchronize();
  ASSERT_EQ(near_feasible->NumSolutions(), 1);
  const auto candidate = near_feasible->GetSolution(0);
  ASSERT_NE(candidate, nullptr);
  EXPECT_EQ(candidate->rank, 1);  // One violated row.
  EXPECT_EQ(candidate->info, "feasibility_pump");
  EXPECT_EQ(candidate->variable_values, std::vector<int64_t>({1, 2, 0}));
}

TEST(FPTest,
     ContinuousLpCompletionFindsFeasibleSolutionWhenNaiveRoundingFails) {
  Model model;
  CpModelProto model_proto;
  AddVariable(0, 1, &model_proto);     // y (discrete)
  AddVariable(0, 1000, &model_proto);  // x1 (continuous)
  AddVariable(0, 1000, &model_proto);  // x2 (continuous)
  // 2*y >= 1 -> pumps y from 0.5 to 1.
  {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(2);
    lin->add_domain(1);
    lin->add_domain(1000);
  }
  // y + 2*x1 >= 4 -> with y = 1, LP gives x1 = 1.5.
  {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_domain(4);
    lin->add_domain(100000);
  }
  // 3*x2 - 2*x1 >= -3 -> at x1 = 1.5, x2 = 0; naive rounding (1, 2, 0) fails
  // (-4 < -3), while inward-margin completion finds (1, 2, 1).
  {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(3);
    lin->add_vars(1);
    lin->add_coeffs(-2);
    lin->add_domain(-3);
    lin->add_domain(100000);
  }
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(1);
  model_proto.mutable_objective()->add_vars(2);
  model_proto.mutable_objective()->add_coeffs(10);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  auto* continuous = model.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  fp->SetMaxFPIterations(5);
  {
    LinearConstraintBuilder ct(IntegerValue(1), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(2));
    fp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(4), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(1));
    ct.AddTerm(x1, IntegerValue(2));
    fp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(-3), kMaxIntegerValue);
    ct.AddTerm(x2, IntegerValue(3));
    ct.AddTerm(x1, IntegerValue(-2));
    fp->AddLinearConstraint(ct.Build());
  }
  fp->SetObjectiveCoefficient(x1, IntegerValue(1));
  fp->SetObjectiveCoefficient(x2, IntegerValue(10));

  EXPECT_TRUE(fp->Solve());
  EXPECT_TRUE(fp->LPSolutionIsInteger());
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(FPTest, SkipsNearFeasiblePoolAndStopsAfterFeasibleBudget) {
  Model model;
  CpModelProto model_proto;
  AddVariable(1, 1, &model_proto);      // y = 1 (discrete)
  AddVariable(0, 10000, &model_proto);  // x1 (continuous)
  AddVariable(0, 10000, &model_proto);  // x2 (continuous)
  auto* lin = model_proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(2);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_vars(2);
  lin->add_coeffs(-1);
  lin->add_domain(5);
  lin->add_domain(5);
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(2);
  model_proto.mutable_objective()->add_vars(2);
  model_proto.mutable_objective()->add_coeffs(10);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  response_manager->SetSynchronizationMode(/*always_synchronize=*/true);
  response_manager->NewSolution({1, 2, 1}, "external");
  ASSERT_TRUE(response_manager->HasFeasibleSolution());

  auto* near_feasible =
      model.GetOrCreate<SharedNearFeasibleSolutionRepository>();
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  auto* continuous = model.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(5));
  ct.AddTerm(y, IntegerValue(2));
  ct.AddTerm(x1, IntegerValue(2));
  ct.AddTerm(x2, IntegerValue(-1));
  fp->AddLinearConstraint(ct.Build());
  fp->SetObjectiveCoefficient(x1, IntegerValue(2));
  fp->SetObjectiveCoefficient(x2, IntegerValue(10));

  EXPECT_TRUE(fp->Solve());
  near_feasible->Synchronize();
  EXPECT_EQ(near_feasible->NumSolutions(), 0);

  // Even if bounds keep changing, FP stops once its post-feasible dtime budget
  // is spent.
  auto* time_limit = model.GetOrCreate<TimeLimit>();
  for (int i = 0; i < 20 && !fp->IsDone(); ++i) {
    time_limit->AdvanceDeterministicTime(1.0);
    EXPECT_TRUE(fp->Solve());
  }
  EXPECT_TRUE(fp->IsDone());
}

TEST(FPTest, ReportsFeasibleRoundedIntegerSolutionDirectly) {
  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_fp_rounding(SatParameters::NEAREST_INTEGER);

  // Minimize x + y subject to 2x + 2y >= 1, x, y in [0, 1].
  // Iter-0 LP optimum has a fractional coordinate (e.g. (0.5, 0) or (0, 0.5)),
  // whose nearest-integer rounding (1, 0) or (0, 1) is immediately feasible.
  CpModelProto model_proto;
  AddVariable(0, 1, &model_proto);
  AddVariable(0, 1, &model_proto);
  auto* lin = model_proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(2);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_domain(1);
  lin->add_domain(4);
  model_proto.mutable_objective()->add_vars(0);
  model_proto.mutable_objective()->add_coeffs(1);
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(1);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  response_manager->SetSynchronizationMode(/*always_synchronize=*/true);

  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable x = mapping->Integer(0);
  const IntegerVariable y = mapping->Integer(1);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  LinearConstraintBuilder ct(IntegerValue(1), IntegerValue(4));
  ct.AddTerm(x, IntegerValue(2));
  ct.AddTerm(y, IntegerValue(2));
  fp->AddLinearConstraint(ct.Build());
  fp->SetObjectiveCoefficient(x, IntegerValue(1));
  fp->SetObjectiveCoefficient(y, IntegerValue(1));

  EXPECT_TRUE(fp->Solve());
  EXPECT_TRUE(fp->IntegerSolutionIsFeasible());
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(FPTest, ContinuousCompletionRepairsEquality) {
  Model model;
  CpModelProto model_proto;
  AddVariable(1, 1, &model_proto);      // y = 1 (discrete)
  AddVariable(0, 10000, &model_proto);  // x1 (continuous)
  AddVariable(0, 10000, &model_proto);  // x2 (continuous)
  // 2*y + 2*x1 - x2 == 5: LP optimum is (1, 1.5, 0); naive rounding (1, 2, 0)
  // violates the equality by 1, and rounding repair fixes x2 = 1 -> (1, 2, 1).
  {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(2);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_vars(2);
    lin->add_coeffs(-1);
    lin->add_domain(5);
    lin->add_domain(5);
  }
  model_proto.mutable_objective()->add_vars(1);
  model_proto.mutable_objective()->add_coeffs(2);
  model_proto.mutable_objective()->add_vars(2);
  model_proto.mutable_objective()->add_coeffs(10);

  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_proto);
  response_manager->SetSynchronizationMode(/*always_synchronize=*/true);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/true, &model);
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  auto* continuous = model.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  FeasibilityPump* fp = model.Create<FeasibilityPump>();
  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(5));
  ct.AddTerm(y, IntegerValue(2));
  ct.AddTerm(x1, IntegerValue(2));
  ct.AddTerm(x2, IntegerValue(-1));
  fp->AddLinearConstraint(ct.Build());
  fp->SetObjectiveCoefficient(x1, IntegerValue(2));
  fp->SetObjectiveCoefficient(x2, IntegerValue(10));

  EXPECT_TRUE(fp->Solve());
  ASSERT_TRUE(response_manager->HasFeasibleSolution());
  const CpSolverResponse response = response_manager->GetResponse();
  ASSERT_EQ(response.solution_size(), 3);
  EXPECT_EQ(response.solution(0), 1);
  EXPECT_EQ(response.solution(1), 2);
  EXPECT_EQ(response.solution(2), 1);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
