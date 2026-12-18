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

#include "ortools/sat/cp_constraints.h"

#include <stdint.h>

#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/model.h"
#include "ortools/sat/old_precedences_propagator.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"

namespace operations_research {
namespace sat {
namespace {

TEST(LiteralXorIsTest, OneVariable) {
  Model model;
  const BooleanVariable a = model.Add(NewBooleanVariable());
  const BooleanVariable b = model.Add(NewBooleanVariable());
  AddLiteralXorIs({}, {Literal(a, true)}, true, &model);
  AddLiteralXorIs({}, {Literal(b, true)}, false, &model);
  SatSolver* solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(solver->Propagate());
  EXPECT_TRUE(solver->Assignment().LiteralIsTrue(Literal(a, true)));
  EXPECT_TRUE(solver->Assignment().LiteralIsFalse(Literal(b, true)));
}

TEST(LiteralXorIsTest, OneEnforcedVariable) {
  Model model;
  const BooleanVariable e = model.Add(NewBooleanVariable());
  const BooleanVariable f = model.Add(NewBooleanVariable());
  AddLiteralXorIs({Literal(e, true)}, {}, true, &model);
  AddLiteralXorIs({Literal(f, false)}, {}, true, &model);
  SatSolver* solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(solver->Propagate());
  EXPECT_TRUE(solver->Assignment().LiteralIsFalse(Literal(e, true)));
  EXPECT_TRUE(solver->Assignment().LiteralIsFalse(Literal(f, false)));
}

// A simple macro to make the code more readable.
#define EXPECT_BOUNDS_EQ(var, lb, ub)        \
  EXPECT_EQ(model.Get(LowerBound(var)), lb); \
  EXPECT_EQ(model.Get(UpperBound(var)), ub)

TEST(PartialIsOneOfVarTest, MinMaxPropagation) {
  Model model;
  const IntegerVariable target_var = model.Add(NewIntegerVariable(-10, 20));
  std::vector<IntegerVariable> vars;
  std::vector<Literal> selectors;
  for (int i = 0; i < 10; ++i) {
    vars.push_back(model.Add(ConstantIntegerVariable(i)));
    selectors.push_back(Literal(model.Add(NewBooleanVariable()), true));
  }
  AddPartialIsOneOfVar(target_var, vars, selectors, &model);

  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_BOUNDS_EQ(target_var, 0, 9);

  AddClauseConstraint({selectors[0].Negated()}, &model);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_BOUNDS_EQ(target_var, 1, 9);

  AddClauseConstraint({selectors[8].Negated()}, &model);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_BOUNDS_EQ(target_var, 1, 9);

  AddClauseConstraint({selectors[9].Negated()}, &model);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_BOUNDS_EQ(target_var, 1, 7);
}

TEST(GreaterThanAtLeastOneOfPropagatorTest, BasicTest) {
  for (int i = 0; i < 2; ++i) {
    Model model;

    // We create a simple model with 3 variables and 2 conditional precedences.
    // We only add the GreaterThanAtLeastOneOfPropagator() for i == 1.
    const IntegerVariable a = model.Add(NewIntegerVariable(0, 3));
    const IntegerVariable b = model.Add(NewIntegerVariable(0, 3));
    const IntegerVariable c = model.Add(NewIntegerVariable(0, 3));
    const Literal ac = Literal(model.Add(NewBooleanVariable()), true);
    const Literal bc = Literal(model.Add(NewBooleanVariable()), true);
    AddConditionalLowerOrEqualWithOffset(a, c, 3, ac, &model);
    AddConditionalLowerOrEqualWithOffset(b, c, 2, bc, &model);
    AddClauseConstraint({ac, bc}, &model);
    if (i == 1) {
      AddGreaterThanAtLeastOneOf(c, {a, b}, {IntegerValue(3), IntegerValue(2)},
                                 {ac, bc}, {}, &model);
    }

    // Test that we do propagate more with the extra propagator.
    EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
    EXPECT_EQ(model.Get(LowerBound(c)), i == 0 ? 0 : 2);

    // Test that we find all solutions.
    int num_solutions = 0;
    while (true) {
      const auto status = SolveIntegerProblemWithLazyEncoding(&model);
      if (status != SatSolver::Status::FEASIBLE) break;
      ++num_solutions;
      VLOG(1) << model.Get(Value(a)) << " " << model.Get(Value(b)) << " "
              << model.Get(Value(c));
      model.Add(ExcludeCurrentSolutionAndBacktrack());
    }
    EXPECT_EQ(num_solutions, 18);
  }
}

TEST(GreaterThanAtLeastOneOfPropagatorTest, EnforcedPropagationAndBacktrack) {
  Model model;
  const IntegerVariable a = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable b = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable c = model.Add(NewIntegerVariable(0, 5));
  const Literal ac = Literal(model.Add(NewBooleanVariable()), true);
  const Literal bc = Literal(model.Add(NewBooleanVariable()), true);
  const Literal e1 = Literal(model.Add(NewBooleanVariable()), true);
  const Literal e2 = Literal(model.Add(NewBooleanVariable()), true);

  AddGreaterThanAtLeastOneOf(c, {a, b}, {IntegerValue(3), IntegerValue(2)},
                             {ac, bc}, {e1, e2}, &model);

  SatSolver* solver = model.GetOrCreate<SatSolver>();
  // Not enforced yet: must not propagate even when selectors/bounds change.
  EXPECT_TRUE(solver->Propagate());
  EXPECT_EQ(model.Get(LowerBound(c)), 0);

  // Enqueue e1 only (still not enforced).
  EXPECT_NE(solver->EnqueueDecisionAndBackjumpOnConflict(e1), kUnsatTrailIndex);
  EXPECT_EQ(solver->CurrentDecisionLevel(), 1);
  EXPECT_EQ(model.Get(LowerBound(c)), 0);

  // Enqueue e2: now enforced, must propagate c >= min(0+3, 0+2) = 2.
  EXPECT_NE(solver->EnqueueDecisionAndBackjumpOnConflict(e2), kUnsatTrailIndex);
  EXPECT_EQ(solver->CurrentDecisionLevel(), 2);
  EXPECT_EQ(model.Get(LowerBound(c)), 2);

  // While enforced, making bc false must trigger lazy watches and push c >= 3.
  EXPECT_NE(solver->EnqueueDecisionAndBackjumpOnConflict(bc.Negated()),
            kUnsatTrailIndex);
  EXPECT_EQ(solver->CurrentDecisionLevel(), 3);
  EXPECT_EQ(model.Get(LowerBound(c)), 3);

  // Backtrack to level 1 (unenforced again): making bc false must NOT propagate
  // c >= 3 while unenforced.
  solver->Backtrack(1);
  EXPECT_EQ(model.Get(LowerBound(c)), 0);
  EXPECT_NE(solver->EnqueueDecisionAndBackjumpOnConflict(bc.Negated()),
            kUnsatTrailIndex);
  EXPECT_EQ(solver->CurrentDecisionLevel(), 2);
  EXPECT_EQ(model.Get(LowerBound(c)), 0);

  // Re-enforcing with e2 while bc is already false must immediately propagate
  // c >= 3.
  EXPECT_NE(solver->EnqueueDecisionAndBackjumpOnConflict(e2), kUnsatTrailIndex);
  EXPECT_EQ(solver->CurrentDecisionLevel(), 3);
  EXPECT_EQ(model.Get(LowerBound(c)), 3);
}

TEST(GreaterThanAtLeastOneOfPropagatorTest, EnforcedAlreadyTrueAtLevelZero) {
  Model model;
  const IntegerVariable a = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable b = model.Add(NewIntegerVariable(0, 5));
  const IntegerVariable c = model.Add(NewIntegerVariable(0, 5));
  const Literal ac = Literal(model.Add(NewBooleanVariable()), true);
  const Literal bc = Literal(model.Add(NewBooleanVariable()), true);
  const Literal e = Literal(model.Add(NewBooleanVariable()), true);

  SatSolver* solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(solver->AddUnitClause(e));
  EXPECT_TRUE(solver->Propagate());

  AddGreaterThanAtLeastOneOf(c, {a, b}, {IntegerValue(3), IntegerValue(2)},
                             {ac, bc}, {e}, &model);
  EXPECT_TRUE(solver->Propagate());
  EXPECT_EQ(model.Get(LowerBound(c)), 2);
}

#undef EXPECT_BOUNDS_EQ

}  // namespace
}  // namespace sat
}  // namespace operations_research
