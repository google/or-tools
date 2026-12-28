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

#include "ortools/sat/linear_constraint_manager.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/strong_vector.h"
#include "ortools/glop/variables_info.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::ElementsAre;
using ::testing::EndsWith;
using ::testing::StartsWith;
using ::testing::UnorderedElementsAre;
using ConstraintIndex = LinearConstraintManager::ConstraintIndex;

TEST(LinearConstraintSymmetrizerTest, BasicFolding) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable a = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable b = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable c = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable sum_xy = model.Add(NewIntegerVariable(-20, 20));
  const IntegerVariable sum_abc = model.Add(NewIntegerVariable(-30, 30));
  auto* symmetrizer = model.GetOrCreate<LinearConstraintSymmetrizer>();
  symmetrizer->AddSymmetryOrbit(sum_xy, {x, y});
  symmetrizer->AddSymmetryOrbit(sum_abc, {a, b, c});

  LinearConstraintBuilder builder(0, 10);
  builder.AddTerm(x, IntegerValue(2));
  builder.AddTerm(y, IntegerValue(1));
  builder.AddTerm(z, IntegerValue(3));
  builder.AddTerm(a, IntegerValue(2));
  builder.AddTerm(c, IntegerValue(5));
  LinearConstraint ct = builder.Build();
  symmetrizer->FoldLinearConstraint(&ct);

  // We will scale by 6 (one orbit of size 2 and one of size 3).
  builder.Clear();
  builder.AddTerm(z, IntegerValue(6 * 3));
  builder.AddTerm(sum_xy, IntegerValue(6 / 2 * (2 + 1)));
  builder.AddTerm(sum_abc, IntegerValue(6 / 3 * (2 + 5)));
  LinearConstraint expected = builder.BuildConstraint(0, 6 * 10);
  EXPECT_EQ(ct.DebugString(), expected.DebugString());
}

TEST(LinearConstraintSymmetrizerTest, FoldingWithSumVariableOriginallyPresent) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable sum_xy = model.Add(NewIntegerVariable(-20, 20));
  auto* symmetrizer = model.GetOrCreate<LinearConstraintSymmetrizer>();
  symmetrizer->AddSymmetryOrbit(sum_xy, {x, y});

  LinearConstraintBuilder builder(0, 10);
  builder.AddTerm(x, IntegerValue(2));
  builder.AddTerm(y, IntegerValue(1));
  builder.AddTerm(z, IntegerValue(3));
  builder.AddTerm(sum_xy, IntegerValue(7));
  LinearConstraint ct = builder.Build();
  symmetrizer->FoldLinearConstraint(&ct);

  // We will scale by 2 the original sum_xy, and by 1 the one coming from the
  // orbit with coeff (2 + 1) from x and y.
  builder.Clear();
  builder.AddTerm(z, IntegerValue(2 * 3));
  builder.AddTerm(sum_xy, IntegerValue(2 * 7 + 2 / 2 * (2 + 1)));
  LinearConstraint expected = builder.BuildConstraint(0, 2 * 10);
  EXPECT_EQ(ct.DebugString(), expected.DebugString());
}

TEST(LinearConstraintManagerTest, DuplicateDetection) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(10));
  ct_one.AddTerm(x, IntegerValue(2));
  manager.Add(ct_one.Build());

  LinearConstraintBuilder ct_two(IntegerValue(-4), IntegerValue(6));
  ct_two.AddTerm(NegationOf(x), IntegerValue(-2));
  manager.Add(ct_two.Build());

  EXPECT_EQ(manager.AllConstraints().size(), 1);
  EXPECT_EQ(manager.AllConstraints().front().constraint.DebugString(),
            "0 <= 1*I0 <= 3");
}

void SetLpValue(IntegerVariable v, double value, Model* model) {
  auto& values = *model->GetOrCreate<ModelLpValues>();
  const int needed_size = 1 + std::max(v.value(), NegationOf(v).value());
  if (needed_size > values.size()) values.resize(needed_size, 0.0);
  values[v] = value;
  values[NegationOf(v)] = -value;
}

TEST(LinearConstraintManagerTest, DuplicateDetectionCuts) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
  SetLpValue(x, -4.0, &model);

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(10));
  ct_one.AddTerm(x, IntegerValue(2));
  manager.AddCut(ct_one.Build(), "Cut");

  LinearConstraintBuilder ct_two(IntegerValue(-4), IntegerValue(6));
  ct_two.AddTerm(NegationOf(x), IntegerValue(-2));
  manager.AddCut(ct_two.Build(), "Cut");

  // The second cut is more restrictive so it counts.
  EXPECT_EQ(manager.num_cuts(), 2);

  EXPECT_EQ(manager.AllConstraints().size(), 1);
  EXPECT_EQ(manager.AllConstraints().front().constraint.DebugString(),
            "0 <= 1*I0 <= 3");
}

TEST(LinearConstraintManagerTest, BooleanEquivalenceSubstitution) {
  Model model;
  LinearConstraintManager manager(&model);
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const Literal c(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &model);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &model);
  const IntegerVariable z = CreateNewIntegerVariableFromLiteral(c, &model);
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 10));

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(5));
  ct_one.AddTerm(x, IntegerValue(1));
  ct_one.AddTerm(y, IntegerValue(1));
  ct_one.AddTerm(z, IntegerValue(1));
  ct_one.AddTerm(w, IntegerValue(1));
  manager.Add(ct_one.Build());

  LinearConstraintBuilder ct_two(IntegerValue(0), IntegerValue(1));
  ct_two.AddTerm(x, IntegerValue(1));
  ct_two.AddTerm(z, IntegerValue(1));
  manager.Add(ct_two.Build());
  manager.AddAllConstraintsToLp();
  ASSERT_EQ(manager.LpConstraints().size(), 2);

  // Nothing to do yet.
  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(2));
  EXPECT_FALSE(manager.ChangeLp(&state));
  EXPECT_TRUE(manager.SubstitutedVariables().empty());

  // Now a <=> b and b <=> not(c).
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b);
  graph->AddImplication(b, a);
  graph->AddImplication(b, c.Negated());
  graph->AddImplication(c.Negated(), b);
  ASSERT_TRUE(graph->DetectEquivalences());

  // y == x and z == 1 - x.
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.SubstitutedVariables(), ElementsAre(y, z));
  AffineExpression expr;
  EXPECT_FALSE(manager.GetSubstitution(x, &expr));
  ASSERT_TRUE(manager.GetSubstitution(y, &expr));
  EXPECT_EQ(expr, AffineExpression(x, IntegerValue(1), IntegerValue(0)));
  ASSERT_TRUE(manager.GetSubstitution(z, &expr));
  EXPECT_EQ(expr,
            AffineExpression(NegationOf(x), IntegerValue(1), IntegerValue(1)));

  // x + y + z + w <= 5 becomes x + x + (1 - x) + w <= 5, i.e. x + w <= 4.
  LinearConstraintBuilder expected(IntegerValue(0), IntegerValue(4));
  expected.AddTerm(x, IntegerValue(1));
  expected.AddTerm(w, IntegerValue(1));
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(0)].constraint.DebugString(),
      expected.Build().DebugString());

  // x + z <= 1 becomes 1 <= 1 which is always true. The constraint is cleared
  // and removed from the LP.
  EXPECT_EQ(manager.AllConstraints()[ConstraintIndex(1)].constraint.num_terms,
            0);
  EXPECT_THAT(manager.LpConstraints(), ElementsAre(ConstraintIndex(0)));

  // A new constraint 2y + z + w <= 3 is directly rewritten as x + w <= 2,
  // which is then merged with the first constraint.
  LinearConstraintBuilder ct_three(IntegerValue(0), IntegerValue(3));
  ct_three.AddTerm(y, IntegerValue(2));
  ct_three.AddTerm(z, IntegerValue(1));
  ct_three.AddTerm(w, IntegerValue(1));
  manager.Add(ct_three.Build());
  EXPECT_EQ(manager.AllConstraints().size(), 2);
  expected.Clear();
  expected.AddTerm(x, IntegerValue(1));
  expected.AddTerm(w, IntegerValue(1));
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(0)].constraint.DebugString(),
      expected.BuildConstraint(IntegerValue(0), IntegerValue(2)).DebugString());
}

TEST(LinearConstraintManagerTest, BooleanEquivalenceCancelsObjective) {
  Model model;
  LinearConstraintManager manager(&model);
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &model);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &model);
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 0.0, &model);
  SetLpValue(y, 0.0, &model);
  SetLpValue(w, 0.0, &model);

  // The objective x - y will be empty once y == x.
  manager.SetObjectiveCoefficient(x, IntegerValue(1));
  manager.SetObjectiveCoefficient(y, IntegerValue(-1));

  LinearConstraintBuilder ct(IntegerValue(1), kMaxIntegerValue);
  ct.AddTerm(x, IntegerValue(1));
  ct.AddTerm(y, IntegerValue(1));
  ct.AddTerm(w, IntegerValue(1));
  manager.Add(ct.Build());

  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b);
  graph->AddImplication(b, a);
  ASSERT_TRUE(graph->DetectEquivalences());

  // The constraint is violated by the LP solution, so ChangeLp() will score
  // it using the (now empty) objective. This used to crash.
  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(0));
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(), ElementsAre(ConstraintIndex(0)));

  // x + y + w >= 1 becomes 2x + w >= 1 which is strengthened to x + w >= 1.
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(0)].constraint.DebugString(),
      "1 <= 1*I0 1*I2 <= 11");
}

TEST(LinearConstraintManagerTest, SplitRangedConstraintForStrengthening) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 1));

  // 3 <= 20x + 3y + 3z <= 22. The thresholds are 3 for the lower bound and 4
  // for the upper bound, and the coefficient 20 can be reduced to 3 or 4
  // depending on the side, so this is split in two.
  LinearConstraintBuilder ct(IntegerValue(3), IntegerValue(22));
  ct.AddTerm(x, IntegerValue(20));
  ct.AddTerm(y, IntegerValue(3));
  ct.AddTerm(z, IntegerValue(3));
  manager.Add(ct.Build());
  ASSERT_EQ(manager.AllConstraints().size(), 2);
  EXPECT_EQ(manager.num_split_constraints(), 1);

  // Upper bound part: 20x + 3y + 3z <= 22 is strengthened to 4x + 2y + 2z <= 4
  // and divided by its gcd.
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(1)].constraint.DebugString(),
      "0 <= 2*I0 1*I1 1*I2 <= 2");

  // Lower bound part: 20x + 3y + 3z >= 3 is strengthened to 3x + 3y + 3z >= 3.
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(0)].constraint.DebugString(),
      "1 <= 1*I0 1*I1 1*I2 <= 3");
}

TEST(LinearConstraintManagerTest, DuplicateDetectionCauseLpChange) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
  SetLpValue(x, 0.0, &model);

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(10));
  ct_one.AddTerm(x, IntegerValue(2));
  manager.Add(ct_one.Build());

  manager.AddAllConstraintsToLp();
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0)));
  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(1));
  EXPECT_FALSE(manager.ChangeLp(&state));

  // Adding the second constraint will cause a bound change, so ChangeLp() will
  // returns true even if the constraint is satisfied.
  LinearConstraintBuilder ct_two(IntegerValue(-4), IntegerValue(6));
  ct_two.AddTerm(x, IntegerValue(2));
  manager.Add(ct_two.Build());
  EXPECT_TRUE(manager.ChangeLp(&state));

  EXPECT_EQ(manager.AllConstraints().size(), 1);
  EXPECT_EQ(manager.AllConstraints().front().constraint.DebugString(),
            "0 <= 1*I0 <= 3");
}

TEST(LinearConstraintManagerTest, OnlyAddInfeasibleConstraints) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(-10, 10));
  SetLpValue(x, 0.0, &model);
  SetLpValue(y, 0.0, &model);

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(10));
  ct_one.AddTerm(x, IntegerValue(2));
  ct_one.AddTerm(y, IntegerValue(3));
  manager.Add(ct_one.Build());

  LinearConstraintBuilder ct_two(IntegerValue(-4), IntegerValue(6));
  ct_two.AddTerm(x, IntegerValue(3));
  ct_one.AddTerm(y, IntegerValue(2));
  manager.Add(ct_two.Build());

  EXPECT_TRUE(manager.LpConstraints().empty());
  EXPECT_EQ(manager.AllConstraints().size(), 2);

  // All constraints satisfy this, so no change.
  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(2));  // Content is not relevant.
  EXPECT_FALSE(manager.ChangeLp(&state));
  EXPECT_FALSE(manager.ChangeLp(&state));

  SetLpValue(x, -1.0, &model);
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0)));
  EXPECT_EQ(state.statuses.size(), glop::ColIndex(3));  // State was resized.
  EXPECT_EQ(state.statuses[glop::ColIndex(2)], glop::VariableStatus::BASIC);

  // Note that we keep the first constraint even if the value of 4.0 make it
  // satisfied.
  SetLpValue(x, 4.0, &model);
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0), ConstraintIndex(1)));
  EXPECT_EQ(state.statuses.size(), glop::ColIndex(4));  // State was resized.
  EXPECT_EQ(state.statuses[glop::ColIndex(3)], glop::VariableStatus::BASIC);
}

// When the time limit is reached in the middle of the constraint addition
// loop, the constraints already added to the LP must still be reflected in
// the solution state and in the number of new constraints.
TEST(LinearConstraintManagerTest, TimeLimitDuringAdditionKeepsStateConsistent) {
  Model model;
  LinearConstraintManager manager(&model);

  // Many violated and pairwise orthogonal constraints x_i >= 1, so that the
  // addition loop does enough iterations for the time limit to be checked.
  const int num_vars = 300;
  for (int i = 0; i < num_vars; ++i) {
    const IntegerVariable x = model.Add(NewIntegerVariable(-10, 10));
    SetLpValue(x, 0.0, &model);
    LinearConstraintBuilder ct(IntegerValue(1), IntegerValue(10));
    ct.AddTerm(x, IntegerValue(1));
    manager.Add(ct.Build());
  }
  ASSERT_TRUE(manager.LpConstraints().empty());

  auto* time_limit = model.GetOrCreate<TimeLimit>();
  time_limit->ChangeDeterministicLimit(0.0);
  time_limit->AdvanceDeterministicTime(1.0);

  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(num_vars));  // Content is not relevant.
  int num_added = -1;
  EXPECT_TRUE(manager.ChangeLp(&state, &num_added));
  const int num_rows = manager.LpConstraints().size();
  EXPECT_GT(num_rows, 0);
  EXPECT_LT(num_rows, num_vars);
  EXPECT_EQ(num_added, num_rows);
  EXPECT_EQ(state.statuses.size(), glop::ColIndex(num_vars + num_rows));
}

TEST(LinearConstraintManagerTest, OnlyAddOrthogonalConstraints) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_min_orthogonality_for_lp_constraints(
      0.8);
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 1.0, &model);
  SetLpValue(y, 1.0, &model);
  SetLpValue(z, 1.0, &model);

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(11));
  ct_one.AddTerm(x, IntegerValue(3));
  ct_one.AddTerm(y, IntegerValue(-4));
  manager.Add(ct_one.Build());

  LinearConstraintBuilder ct_two(IntegerValue(-4), IntegerValue(2));
  ct_two.AddTerm(z, IntegerValue(-5));
  manager.Add(ct_two.Build());

  LinearConstraintBuilder ct_three(IntegerValue(0), IntegerValue(14));
  ct_three.AddTerm(x, IntegerValue(5));
  ct_three.AddTerm(y, IntegerValue(5));
  ct_three.AddTerm(z, IntegerValue(5));
  manager.Add(ct_three.Build());

  EXPECT_TRUE(manager.LpConstraints().empty());
  EXPECT_EQ(manager.AllConstraints().size(), 3);

  // First Call. Last constraint does not satisfy the orthogonality criteria.
  glop::BasisState state;
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0), ConstraintIndex(1)));

  // Second Call. Only the last constraint is considered. The other two
  // constraints are already added.
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0), ConstraintIndex(1),
                                   ConstraintIndex(2)));
}

TEST(LinearConstraintManagerTest, RemoveIneffectiveCuts) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_max_consecutive_inactive_count(0);

  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 1.0, &model);
  SetLpValue(y, 1.0, &model);

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(11));
  ct_one.AddTerm(x, IntegerValue(3));
  ct_one.AddTerm(y, IntegerValue(-4));
  manager.AddCut(ct_one.Build(), "Cut");

  EXPECT_TRUE(manager.LpConstraints().empty());
  EXPECT_EQ(manager.AllConstraints().size(), 1);

  // First Call. The constraint is added to LP.
  glop::BasisState state;
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(0)));

  // Second Call. Constraint is inactive and hence removed.
  state.statuses.resize(glop::ColIndex(2 + manager.LpConstraints().size()));
  state.statuses[glop::ColIndex(2)] = glop::VariableStatus::BASIC;
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_TRUE(manager.LpConstraints().empty());
  EXPECT_EQ(state.statuses.size(), glop::ColIndex(2));
}

TEST(LinearConstraintManagerTest, ObjectiveParallelism) {
  Model model;
  LinearConstraintManager manager(&model);
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 1.0, &model);
  SetLpValue(y, 1.0, &model);
  SetLpValue(z, 1.0, &model);

  manager.SetObjectiveCoefficient(x, IntegerValue(1));
  manager.SetObjectiveCoefficient(y, IntegerValue(1));

  LinearConstraintBuilder ct_one(IntegerValue(0), IntegerValue(0));
  ct_one.AddTerm(z, IntegerValue(-1));
  manager.Add(ct_one.Build());

  LinearConstraintBuilder ct_two(IntegerValue(0), IntegerValue(2));
  ct_two.AddTerm(x, IntegerValue(1));
  ct_two.AddTerm(y, IntegerValue(1));
  ct_two.AddTerm(z, IntegerValue(1));
  manager.Add(ct_two.Build());

  EXPECT_TRUE(manager.LpConstraints().empty());
  EXPECT_EQ(manager.AllConstraints().size(), 2);

  // Last constraint is more parallel to the objective.
  glop::BasisState state;
  EXPECT_TRUE(manager.ChangeLp(&state));
  // scores: efficacy, orthogonality, obj_para, total
  // ct_one:        1,             1,        0,     2
  // ct_two:   0.5774,             1,   0.8165, 2.394

  EXPECT_THAT(manager.LpConstraints(),
              ElementsAre(ConstraintIndex(1), ConstraintIndex(0)));
}

TEST(LinearConstraintManagerTest, SimplificationRemoveFixedVariable) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 0.0, &model);
  SetLpValue(y, 0.0, &model);
  SetLpValue(z, 0.0, &model);

  LinearConstraintManager manager(&model);

  {
    LinearConstraintBuilder ct(IntegerValue(0), IntegerValue(11));
    ct.AddTerm(x, IntegerValue(3));
    ct.AddTerm(y, IntegerValue(-4));
    ct.AddTerm(z, IntegerValue(7));
    manager.Add(ct.Build());
  }

  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ("0 <= 3*I0 -4*I1 7*I2 <= 11",
            manager.AllConstraints()[index].constraint.DebugString());

  // ChangeLp will trigger the simplification.
  EXPECT_TRUE(model.GetOrCreate<IntegerTrail>()->Enqueue(
      IntegerLiteral::GreaterOrEqual(y, IntegerValue(5)), {}, {}));
  glop::BasisState state;
  EXPECT_TRUE(manager.ChangeLp(&state));
  EXPECT_EQ(1, manager.num_shortened_constraints());
  EXPECT_EQ("20 <= 3*I0 7*I2 <= 31",
            manager.AllConstraints()[index].constraint.DebugString());

  // We also test that the constraint equivalence work with the change.
  // Adding a constraint equiv to the new one is detected.
  {
    LinearConstraintBuilder ct(IntegerValue(0), IntegerValue(21));
    ct.AddTerm(x, IntegerValue(3));
    ct.AddTerm(z, IntegerValue(7));
    manager.Add(ct.Build());
  }
  EXPECT_EQ(manager.AllConstraints().size(), 1);
  EXPECT_EQ("20 <= 3*I0 7*I2 <= 21",
            manager.AllConstraints()[index].constraint.DebugString());
}

TEST(LinearConstraintManagerTest,
     ChangeLpSimplificationMergingEarlierCandidateIntoInLpConstraint) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 10));
  SetLpValue(x, 0.0, &model);
  SetLpValue(y, 0.0, &model);
  SetLpValue(z, 2.0, &model);
  SetLpValue(w, 0.0, &model);

  LinearConstraintManager manager(&model);

  // Constraint 0 (not in LP): x + w <= 8, initially satisfied.
  {
    LinearConstraintBuilder ct(kMinIntegerValue, IntegerValue(8));
    ct.AddTerm(x, IntegerValue(1));
    ct.AddTerm(w, IntegerValue(1));
    ASSERT_EQ(manager.Add(ct.Build()), ConstraintIndex(0));
  }
  // Constraint 1 (not in LP): z >= 2, initially satisfied.
  {
    LinearConstraintBuilder ct(IntegerValue(2), kMaxIntegerValue);
    ct.AddTerm(z, IntegerValue(1));
    ASSERT_EQ(manager.Add(ct.Build()), ConstraintIndex(1));
  }
  // Constraint 2: x + y + w >= 5, initially violated so only it enters the LP.
  {
    LinearConstraintBuilder ct(IntegerValue(5), kMaxIntegerValue);
    ct.AddTerm(x, IntegerValue(1));
    ct.AddTerm(y, IntegerValue(1));
    ct.AddTerm(w, IntegerValue(1));
    ASSERT_EQ(manager.Add(ct.Build()), ConstraintIndex(2));
  }

  glop::BasisState state;
  state.statuses.resize(glop::ColIndex(4));
  ASSERT_TRUE(manager.ChangeLp(&state));
  ASSERT_THAT(manager.LpConstraints(), ElementsAre(ConstraintIndex(2)));

  // Fix y = 0 so Constraint 2 simplifies to x + w >= 5 and merges with
  // Constraint 0 (keeping Constraint 2 in the LP and clearing Constraint 0).
  ASSERT_TRUE(model.GetOrCreate<IntegerTrail>()->Enqueue(
      IntegerLiteral::LowerOrEqual(y, IntegerValue(0)), {}, {}));
  // Make both Constraint 0 (before merge) and Constraint 1 violated so the
  // orthogonality loop compares them if Constraint 0 is scored before merging.
  SetLpValue(x, 10.0, &model);
  SetLpValue(z, 0.0, &model);

  int num_added = -1;
  EXPECT_TRUE(manager.ChangeLp(&state, &num_added));
  EXPECT_EQ(num_added, 1);
  EXPECT_EQ(manager.AllConstraints()[ConstraintIndex(0)].constraint.num_terms,
            0);
  EXPECT_THAT(manager.LpConstraints(),
              UnorderedElementsAre(ConstraintIndex(1), ConstraintIndex(2)));
  EXPECT_EQ(
      manager.AllConstraints()[ConstraintIndex(2)].constraint.DebugString(),
      "5 <= 1*I0 1*I3 <= 8");
}

TEST(LinearConstraintManagerTest, SimplificationStrenghtenUb) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  LinearConstraintBuilder ct(IntegerValue(-100), IntegerValue(30 + 70 - 5));
  ct.AddTerm(x, IntegerValue(3));
  ct.AddTerm(y, IntegerValue(-8));
  ct.AddTerm(z, IntegerValue(7));
  manager.Add(ct.Build());

  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ(2, manager.num_coeff_strenghtening());
  EXPECT_THAT(manager.AllConstraints()[index].constraint.DebugString(),
              EndsWith("3*I0 -5*I1 5*I2 <= 75"));
}

TEST(LinearConstraintManagerTest, SimplificationStrenghtenLb) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  LinearConstraintBuilder ct(IntegerValue(-75), IntegerValue(1000));
  ct.AddTerm(x, IntegerValue(3));
  ct.AddTerm(y, IntegerValue(-8));
  ct.AddTerm(z, IntegerValue(7));
  manager.Add(ct.Build());

  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ(2, manager.num_coeff_strenghtening());
  EXPECT_THAT(manager.AllConstraints()[index].constraint.DebugString(),
              StartsWith("-45 <= 3*I0 -5*I1 5*I2"));
}

TEST(LinearConstraintManagerTest, AdvancedStrenghtening1) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  LinearConstraintBuilder ct(IntegerValue(16), IntegerValue(1000));
  ct.AddTerm(x, IntegerValue(15));
  ct.AddTerm(y, IntegerValue(9));
  ct.AddTerm(z, IntegerValue(14));
  manager.Add(ct.Build());

  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ(3, manager.num_coeff_strenghtening());
  EXPECT_THAT(manager.AllConstraints()[index].constraint.DebugString(),
              StartsWith("2 <= 1*I0 1*I1 1*I2"));
}

TEST(LinearConstraintManagerTest, AdvancedStrenghtening2) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  LinearConstraintBuilder ct(IntegerValue(16), IntegerValue(1000));
  ct.AddTerm(x, IntegerValue(15));
  ct.AddTerm(y, IntegerValue(7));
  ct.AddTerm(z, IntegerValue(14));
  manager.Add(ct.Build());

  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ(2, manager.num_coeff_strenghtening());
  EXPECT_THAT(manager.AllConstraints()[index].constraint.DebugString(),
              StartsWith("16 <= 9*I0 7*I1 9*I2"));
}

TEST(LinearConstraintManagerTest, AdvancedStrenghtening3) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(1000));
  ct.AddTerm(x, IntegerValue(5));
  ct.AddTerm(y, IntegerValue(5));
  ct.AddTerm(z, IntegerValue(4));
  manager.Add(ct.Build());

  // TODO(user): Technically, because the 5 are "enforcement" the inner
  // constraint is 4*I2 >= 5 which can be rewriten and I2 >= 2, and we could
  // instead have 2I0 + 2I1 + I2 >= 2 which should be tighter.
  const LinearConstraintManager::ConstraintIndex index(0);
  EXPECT_EQ(1, manager.num_coeff_strenghtening());
  EXPECT_THAT(manager.AllConstraints()[index].constraint.DebugString(),
              StartsWith("5 <= 5*I0 5*I1 3*I2"));
}

TEST(LinearConstraintManagerTest, LargeDomainsDoNotCrashOnThresholdOverflow) {
  Model model;
  const int64_t kLarge = int64_t{5'000'000'000'000'000'000};
  const IntegerVariable x = model.Add(NewIntegerVariable(0, kLarge));
  const IntegerVariable y = model.Add(NewIntegerVariable(-kLarge, 0));
  LinearConstraintManager manager(&model);

  // 1. Constraint where max_activity - min_activity overflows int64_t:
  // rejected by PossibleOverflow() in Add().
  {
    LinearConstraintBuilder ct(IntegerValue(kLarge), kMaxIntegerValue);
    ct.AddTerm(x, IntegerValue(1));
    ct.AddTerm(y, IntegerValue(1));
    bool added = true;
    EXPECT_EQ(manager.Add(ct.Build(), &added), ConstraintIndex(-1));
    EXPECT_FALSE(added);
    EXPECT_TRUE(manager.AllConstraints().empty());
  }

  // 2. Constraint that passes PossibleOverflow() (activity in [-kLarge, 0]),
  // but is infeasible at level zero (lb = kLarge) so lb - min_sum = 2 * kLarge
  // would overflow int64_t in SimplifyConstraint().
  {
    LinearConstraintBuilder ct(IntegerValue(kLarge), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(1));
    bool added = false;
    EXPECT_EQ(manager.Add(ct.Build(), &added), ConstraintIndex(0));
    EXPECT_TRUE(added);
    EXPECT_EQ(manager.AllConstraints().size(), 1);
  }
}

TEST(LinearConstraintManagerTest, SkipOrTightenExisting) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  // Add x + y <= 5 as a non-deletable constraint.
  LinearConstraintBuilder ct(kMinIntegerValue, IntegerValue(5));
  ct.AddTerm(x, IntegerValue(1));
  ct.AddTerm(y, IntegerValue(1));
  const ConstraintIndex idx = manager.Add(ct.Build());

  // Unseen LHS (x <= 4) returns false and does not modify the manager.
  LinearConstraintBuilder unseen(kMinIntegerValue, IntegerValue(4));
  unseen.AddTerm(x, IntegerValue(1));
  EXPECT_FALSE(manager.SkipOrTightenExisting(unseen.Build()));

  // Identical and looser bounds return true without changing bounds.
  EXPECT_TRUE(manager.SkipOrTightenExisting(ct.Build()));
  LinearConstraintBuilder looser(kMinIntegerValue, IntegerValue(6));
  looser.AddTerm(x, IntegerValue(1));
  looser.AddTerm(y, IntegerValue(1));
  EXPECT_TRUE(manager.SkipOrTightenExisting(looser.Build()));
  EXPECT_EQ(manager.AllConstraints()[idx].constraint.ub, IntegerValue(5));

  // Tighter bound (x + y <= 4) returns true and tightens ub in place.
  LinearConstraintBuilder tighter(kMinIntegerValue, IntegerValue(4));
  tighter.AddTerm(x, IntegerValue(1));
  tighter.AddTerm(y, IntegerValue(1));
  EXPECT_TRUE(manager.SkipOrTightenExisting(tighter.Build()));
  EXPECT_EQ(manager.AllConstraints()[idx].constraint.ub, IntegerValue(4));
  EXPECT_FALSE(manager.AllConstraints()[idx].is_deletable);

  // Negated looser equivalent (-x - y >= -5) leaves ub at 4.
  LinearConstraintBuilder negated(IntegerValue(-5), kMaxIntegerValue);
  negated.AddTerm(x, IntegerValue(-1));
  negated.AddTerm(y, IntegerValue(-1));
  EXPECT_TRUE(manager.SkipOrTightenExisting(negated.Build()));
  EXPECT_EQ(manager.AllConstraints()[idx].constraint.ub, IntegerValue(4));

  // Tighter negated equivalent (-x - y >= -3, i.e. x + y <= 3) tightens ub.
  LinearConstraintBuilder tighter_negated(IntegerValue(-3), kMaxIntegerValue);
  tighter_negated.AddTerm(x, IntegerValue(-1));
  tighter_negated.AddTerm(y, IntegerValue(-1));
  EXPECT_TRUE(manager.SkipOrTightenExisting(tighter_negated.Build()));
  EXPECT_EQ(manager.AllConstraints()[idx].constraint.ub, IntegerValue(3));
  EXPECT_EQ(manager.AllConstraints().size(), 1);
}

TEST(TopNCutsTest, DeduplicatesSameLhsAndRejectsLowEfficacy) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  LinearConstraintManager manager(&model);

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.resize(std::max(NegationOf(x), NegationOf(y)).value() + 1, 0.0);
  lp_values[x] = 3.0;
  lp_values[NegationOf(x)] = -3.0;
  lp_values[y] = 3.0;
  lp_values[NegationOf(y)] = -3.0;

  TopNCuts pool(2);

  // Unviolated / low-efficacy cut is rejected.
  LinearConstraintBuilder unviolated(kMinIntegerValue, IntegerValue(6));
  unviolated.AddTerm(x, IntegerValue(1));
  unviolated.AddTerm(y, IntegerValue(1));
  EXPECT_FALSE(pool.AddCut(unviolated.Build(), "TEST", lp_values));

  // Violated cut x + y <= 5 is accepted; duplicate (and unscaled 2x + 2y <= 10)
  // is rejected so it does not consume a slot.
  LinearConstraintBuilder cut1(kMinIntegerValue, IntegerValue(5));
  cut1.AddTerm(x, IntegerValue(1));
  cut1.AddTerm(y, IntegerValue(1));
  EXPECT_TRUE(pool.AddCut(cut1.Build(), "TEST", lp_values));
  EXPECT_FALSE(pool.AddCut(cut1.Build(), "TEST", lp_values));

  LinearConstraintBuilder scaled_dup(kMinIntegerValue, IntegerValue(10));
  scaled_dup.AddTerm(x, IntegerValue(2));
  scaled_dup.AddTerm(y, IntegerValue(2));
  EXPECT_FALSE(pool.AddCut(scaled_dup.Build(), "TEST", lp_values));

  // A distinct violated cut x <= 2 gets the second slot.
  LinearConstraintBuilder cut2(kMinIntegerValue, IntegerValue(2));
  cut2.AddTerm(x, IntegerValue(1));
  EXPECT_TRUE(pool.AddCut(cut2.Build(), "TEST", lp_values));

  pool.TransferToManager(&manager);
  EXPECT_EQ(manager.num_cuts(), 2);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
