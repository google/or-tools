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

#include "ortools/sat/diffn.h"

#include <string>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_join.h"
#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"

namespace operations_research {
namespace sat {
namespace {

// Counts how many ways we can put two squares of minimal size 1 in an n x n
// square.
//
// For n = 1, infeasible.
// For n = 2, should be 4 * 3.
// For n = 3:
//  - 9 * 8 for two size 1.
//  - 4 * 5 for size 2 + size 1. Times 2 for the permutation.
int CountAllTwoBoxesSolutions(int n) {
  Model model;
  std::vector<IntervalVariable> x;
  std::vector<IntervalVariable> y;
  for (int i = 0; i < 2; ++i) {
    // Create a square shaped box of minimum size 1.
    const IntegerVariable size = model.Add(NewIntegerVariable(1, n));
    x.push_back(
        model.Add(NewInterval(model.Add(NewIntegerVariable(0, n)),
                              model.Add(NewIntegerVariable(0, n)), size)));
    y.push_back(
        model.Add(NewInterval(model.Add(NewIntegerVariable(0, n)),
                              model.Add(NewIntegerVariable(0, n)), size)));
  }

  // The cumulative relaxation adds extra variables that are not completely
  // fixed. So to not count too many solutions with our code here, we disable
  // that. Note that alternatively, we could have used the cp_model.proto API
  // to do the same, and that should work even with this on.
  AddNonOverlappingRectangles(/*enforcement_literals=*/{}, x, y, &model);

  int num_solutions_found = 0;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* repository = model.GetOrCreate<IntervalsRepository>();
  auto start_value = [repository, integer_trail](IntervalVariable i) {
    return integer_trail->LowerBound(repository->Start(i)).value();
  };
  auto end_value = [repository, integer_trail](IntervalVariable i) {
    return integer_trail->LowerBound(repository->End(i)).value();
  };
  auto rectangle = [&start_value, &end_value, x, y](int r) {
    return Rectangle{.x_min = start_value(x[r]),
                     .x_max = end_value(x[r]),
                     .y_min = start_value(y[r]),
                     .y_max = end_value(y[r])};
  };
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Display the first few solutions.
    if (num_solutions_found < 30) {
      LOG(INFO) << "R1: " << rectangle(0) << " R2: " << rectangle(1);
    }

    num_solutions_found++;
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }
  return num_solutions_found;
}

TEST(NonOverlappingRectanglesTest, SimpleCounting) {
  EXPECT_EQ(CountAllTwoBoxesSolutions(1), 0);
  EXPECT_EQ(CountAllTwoBoxesSolutions(2), 3 * 4);
  EXPECT_EQ(CountAllTwoBoxesSolutions(3), 9 * 8 + 4 * 5 * 2);
  EXPECT_EQ(CountAllTwoBoxesSolutions(4),
            /*2 1x1 square*/ 16 * 15 +
                /*2 2x2 square*/ 2 * (5 + 3 + 4 + 4) +
                /*3x3 and 1x1*/ 2 * 4 * 7 +
                /*2x2 and 1x1*/ 2 * 9 * 12);
}

TEST(NonOverlappingRectanglesTest, SimpleCountingWithOptional) {
  Model model;
  IntervalsRepository* interval_repository =
      model.GetOrCreate<IntervalsRepository>();
  std::vector<IntervalVariable> x;
  std::vector<IntervalVariable> y;
  const Literal l1(model.Add(NewBooleanVariable()), true);
  x.push_back(interval_repository->CreateInterval(
      IntegerValue(0), IntegerValue(5), IntegerValue(5), l1.Index(), false));
  y.push_back(interval_repository->CreateInterval(
      IntegerValue(0), IntegerValue(2), IntegerValue(2), l1.Index(), false));

  const Literal l2(model.Add(NewBooleanVariable()), true);
  x.push_back(interval_repository->CreateInterval(
      IntegerValue(4), IntegerValue(6), IntegerValue(2), l2.Index(), false));
  y.push_back(interval_repository->CreateInterval(
      IntegerValue(3), IntegerValue(4), IntegerValue(1), l2.Index(), false));

  // The cumulative relaxation adds extra variables that are not completely
  // fixed. So to not count too many solutions with our code here, we disable
  // that. Note that alternatively, we could have used the cp_model.proto API
  // to do the same, and that should work even with this on.
  // TODO(user): Fix and run with add_cumulative_relaxation = true.
  AddNonOverlappingRectangles(/*enforcement_literals=*/{}, x, y, &model);

  int num_solutions_found = 0;
  while (true) {
    const SatSolver::Status status =
        SolveIntegerProblemWithLazyEncoding(&model);
    if (status != SatSolver::Status::FEASIBLE) break;

    // Display the first few solutions.
    if (num_solutions_found < 30) {
      LOG(INFO) << "R1: " << interval_repository->IsPresent(x[0]) << " "
                << " R2: " << interval_repository->IsPresent(x[1]) << " ";
    }

    num_solutions_found++;
    model.Add(ExcludeCurrentSolutionAndBacktrack());
  }
  EXPECT_EQ(4, num_solutions_found);
}

TEST(NonOverlappingRectanglesTest, CountSolutionsWithZeroAreaBoxes) {
  CpModelBuilder cp_model;
  IntVar v1 = cp_model.NewIntVar({1, 2});
  IntVar v2 = cp_model.NewIntVar({0, 1});
  IntervalVar x1 = cp_model.NewIntervalVar(2, v2, 2 + v2);
  IntervalVar x2 = cp_model.NewFixedSizeIntervalVar(1, 2);
  IntervalVar y1 = cp_model.NewIntervalVar(1, v1, v1 + 1);
  IntervalVar y2 = cp_model.NewFixedSizeIntervalVar(2, 0);
  NoOverlap2DConstraint diffn = cp_model.AddNoOverlap2D();
  diffn.AddRectangle(x1, y1);
  diffn.AddRectangle(x2, y2);

  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_enumerate_all_solutions(true);
  params->set_keep_all_feasible_solutions_in_presolve(true);
  int count = 0;
  model.Add(
      NewFeasibleSolutionObserver([&count](const CpSolverResponse& response) {
        LOG(INFO) << absl::StrJoin(response.solution(), " ");
        ++count;
      }));
  const CpSolverResponse response = SolveCpModel(cp_model.Build(), &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(count, 2);
}

TEST(NonOverlappingRectanglesTest, ResetFixedBoxIndexOutOfBounds) {
  CpModelProto model_proto;
  {
    auto* b = model_proto.add_variables();
    b->set_name("b");
    b->add_domain(0);
    b->add_domain(1);
    auto* z = model_proto.add_variables();
    z->set_name("z");
    z->add_domain(-1);
    z->add_domain(0);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(0);
    auto* interval = ct->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(-1);
    auto* interval = ct->mutable_interval();
    interval->mutable_start()->add_vars(1);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_start()->set_offset(1);
    interval->mutable_end()->add_vars(1);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_size()->add_vars(1);
    interval->mutable_size()->add_coeffs(1);
  }
  {
    auto* interval = model_proto.add_constraints()->mutable_interval();
    interval->mutable_start();
    interval->mutable_end()->set_offset(1);
    interval->mutable_size()->set_offset(1);
  }
  {
    auto* diffn = model_proto.add_constraints()->mutable_no_overlap_2d();
    diffn->add_x_intervals(0);
    diffn->add_x_intervals(2);
    diffn->add_x_intervals(1);
    diffn->add_y_intervals(1);
    diffn->add_y_intervals(3);
    diffn->add_y_intervals(1);
  }

  Model model;
  const CpSolverResponse response = SolveCpModel(model_proto, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE)
      << response.solution_info();
}

TEST(NonOverlappingRectanglesTest, EnergyCutGeneratorEmitsCuts) {
  CpModelBuilder cp_model;
  NoOverlap2DConstraint diffn = cp_model.AddNoOverlap2D();
  LinearExpr obj;
  for (int i = 0; i < 4; ++i) {
    const BoolVar p = cp_model.NewBoolVar();
    const IntVar x = cp_model.NewIntVar({0, 1});
    const IntVar y = cp_model.NewIntVar({0, 1});
    diffn.AddRectangle(cp_model.NewOptionalFixedSizeIntervalVar(x, 2, p),
                       cp_model.NewOptionalFixedSizeIntervalVar(y, 2, p));
    obj += (5 + i) * p;
  }
  for (int i = 0; i < 3; ++i) {
    const BoolVar p = cp_model.NewBoolVar();
    const IntVar x = cp_model.NewIntVar({0, 6});
    const IntVar y = cp_model.NewIntVar({0, 2});
    diffn.AddRectangle(cp_model.NewOptionalFixedSizeIntervalVar(x, 2, p),
                       cp_model.NewOptionalFixedSizeIntervalVar(y, 2, p));
    obj += 3 * p;
  }
  cp_model.Maximize(obj);

  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_num_workers(1);
  params->set_linearization_level(2);
  params->set_cp_model_presolve(false);
  params->set_log_search_progress(true);
  params->set_log_to_stdout(false);
  params->set_log_to_response(true);
  const CpSolverResponse response = SolveCpModel(cp_model.Build(), &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 17);
  EXPECT_NE(response.solve_log().find("NoOverlap2dXEnergy"), std::string::npos)
      << response.solve_log();
}

TEST(NonOverlappingRectanglesTest,
     NoOverlap2dRelaxationWithCrossComponentDecomposedProduct) {
  CpModelBuilder cp_model;
  // Component 0: b0, b1 in an ExactlyOne and a linear constraint with z, so
  // b0 and b1 belong to LP component 0.
  const BoolVar b0 = cp_model.NewBoolVar();
  const BoolVar b1 = cp_model.NewBoolVar();
  const IntVar z = cp_model.NewIntVar({0, 10});
  cp_model.AddExactlyOne({b0, b1});
  cp_model.AddLessOrEqual(b0 + 2 * b1 + z, 5);

  // x_size and y_size are linked to b0, b1 only via enforced equality
  // constraints, so with presolve off they are not in LP component 0, even
  // though ProductDecomposer decomposes x_size * y_size into {b0, b1}.
  const IntVar x_size = cp_model.NewIntVar({2, 3});
  const IntVar y_size = cp_model.NewIntVar({4, 5});
  cp_model.AddEquality(x_size, 2).OnlyEnforceIf(b0);
  cp_model.AddEquality(y_size, 4).OnlyEnforceIf(b0);
  cp_model.AddEquality(x_size, 3).OnlyEnforceIf(b1);
  cp_model.AddEquality(y_size, 5).OnlyEnforceIf(b1);

  // Component 1: NoOverlap2D with a variable-sized box (x_size, y_size) and an
  // optional box, plus a linear constraint on x_start, y_start so component 1
  // has its own LP.
  const IntVar x1 = cp_model.NewIntVar({0, 8});
  const IntVar y1 = cp_model.NewIntVar({0, 8});
  const IntVar x1_end = cp_model.NewIntVar({2, 10});
  const IntVar y1_end = cp_model.NewIntVar({4, 10});
  cp_model.AddLessOrEqual(x1 + x_size, x1_end);
  cp_model.AddLessOrEqual(y1 + y_size, y1_end);

  const BoolVar p2 = cp_model.NewBoolVar();
  const IntVar x2 = cp_model.NewIntVar({0, 2});
  const IntVar y2 = cp_model.NewIntVar({0, 2});

  NoOverlap2DConstraint diffn = cp_model.AddNoOverlap2D();
  diffn.AddRectangle(cp_model.NewIntervalVar(x1, x_size, x1_end),
                     cp_model.NewIntervalVar(y1, y_size, y1_end));
  diffn.AddRectangle(cp_model.NewOptionalFixedSizeIntervalVar(x2, 8, p2),
                     cp_model.NewOptionalFixedSizeIntervalVar(y2, 8, p2));

  cp_model.Maximize(x_size + 10 * p2 + z);

  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_num_workers(1);
  params->set_cp_model_presolve(false);
  const CpSolverResponse response = SolveCpModel(cp_model.Build(), &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 16);
}

TEST(NonOverlappingRectanglesTest,
     NoOverlap2dRelaxationUsesQuadraticLowerBoundWhenNotDecomposed) {
  CpModelBuilder cp_model;
  const IntVar x_size = cp_model.NewIntVar({2, 5});
  const IntVar y_size = cp_model.NewIntVar({2, 5});
  const IntVar x1 = cp_model.NewIntVar({0, 3});
  const IntVar y1 = cp_model.NewIntVar({0, 3});
  const IntVar x1_end = cp_model.NewIntVar({2, 5});
  const IntVar y1_end = cp_model.NewIntVar({2, 5});
  cp_model.AddLessOrEqual(x1 + x_size, x1_end);
  cp_model.AddLessOrEqual(y1 + y_size, y1_end);
  cp_model.AddGreaterOrEqual(x_size + y_size, 7);

  const IntVar x2 = cp_model.NewIntVar({0, 1});
  const IntVar y2 = cp_model.NewIntVar({0, 1});
  NoOverlap2DConstraint diffn = cp_model.AddNoOverlap2D();
  diffn.AddRectangle(cp_model.NewIntervalVar(x1, x_size, x1_end),
                     cp_model.NewIntervalVar(y1, y_size, y1_end));
  diffn.AddRectangle(cp_model.NewFixedSizeIntervalVar(x2, 4),
                     cp_model.NewFixedSizeIntervalVar(y2, 4));

  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_num_workers(1);
  params->set_cp_model_presolve(false);
  params->set_linearization_level(1);
  const CpSolverResponse response = SolveCpModel(cp_model.Build(), &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
  EXPECT_EQ(response.num_branches(), 0);
}

TEST(NonOverlappingRectanglesTest,
     NoOverlap2DLazyNotLastWithExtraExplanationAndResetFromSubset) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();
  auto* intervals_repo = model.GetOrCreate<IntervalsRepository>();

  // Subset 1 on X: triggers DisjunctiveNotLast when y_overlap_lit forces box 2
  // (y2_start <= 1, mandatory part [1, 2)) to overlap boxes 0 and 1 on Y.
  // Subset 2 on X: separate component far away on X so diffn calls
  // ResetFromSubset across multiple subsets and dimensions.
  const std::vector<IntervalVariable> x = {
      model.Add(NewInterval(4, 10, 3)),    model.Add(NewInterval(4, 10, 3)),
      model.Add(NewInterval(0, 13, 4)),    model.Add(NewInterval(100, 106, 3)),
      model.Add(NewInterval(100, 106, 3)), model.Add(NewInterval(96, 109, 4)),
  };
  const std::vector<IntervalVariable> y = {
      model.Add(NewInterval(0, 2, 2)), model.Add(NewInterval(0, 2, 2)),
      model.Add(NewInterval(0, 4, 2)), model.Add(NewInterval(0, 2, 2)),
      model.Add(NewInterval(0, 2, 2)), model.Add(NewInterval(0, 2, 2)),
  };
  const IntegerVariable x2_start = intervals_repo->Start(x[2]).var;
  const AffineExpression x2_end = intervals_repo->End(x[2]);
  const IntegerVariable y2_start = intervals_repo->Start(y[2]).var;
  const Literal y_overlap_lit = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(y2_start, 1));
  AddNonOverlappingRectangles(/*enforcement_literals=*/{}, x, y, &model);

  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(y_overlap_lit),
            kUnsatTrailIndex);
  EXPECT_LE(integer_trail->UpperBound(x2_end), 7);

  // The reason for x2_end <= 7 must be non-empty (from the 2D extra
  // explanation callback on Y) and survive ResetFromSubset across subsets/dims.
  const std::vector<Literal> reason =
      integer_trail->ReasonFor(x2_end.LowerOrEqual(7));
  EXPECT_FALSE(reason.empty());
  for (const Literal l : reason) {
    EXPECT_TRUE(sat_solver->Assignment().LiteralIsFalse(l));
  }
  EXPECT_FALSE(integer_trail->Enqueue(
      AffineExpression(x2_start).GreaterOrEqual(4), {}, {}));

  // Verify x2_start >= 4 is indeed feasible when y_overlap_lit = false.
  sat_solver->Backtrack(0);
  const Literal x2_ge_4 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(x2_start, 4));
  ASSERT_TRUE(sat_solver->AddUnitClause(x2_ge_4));
  const SatSolver::Status status = SolveIntegerProblemWithLazyEncoding(&model);
  EXPECT_EQ(status, SatSolver::Status::FEASIBLE);
  EXPECT_FALSE(sat_solver->Assignment().LiteralIsTrue(y_overlap_lit));
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
