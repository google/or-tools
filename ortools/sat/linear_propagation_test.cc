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

#include "ortools/sat/linear_propagation.h"

#include <stdint.h>

#include <iterator>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/log/check.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// TEST copied from integer_expr test with a small modification to use the new
// propagator.
IntegerVariable AddWeightedSum(const absl::Span<const IntegerVariable> vars,
                               const absl::Span<const int> coeffs,
                               Model* model) {
  IntegerVariable sum = model->Add(NewIntegerVariable(-10000, 10000));
  std::vector<IntegerValue> c;
  std::vector<IntegerVariable> v;
  for (int i = 0; i < coeffs.size(); ++i) {
    c.push_back(IntegerValue(coeffs[i]));
    v.push_back(vars[i]);
  }
  c.push_back(IntegerValue(-1));
  v.push_back(sum);

  // <= sum
  auto* propag = model->GetOrCreate<LinearPropagator>();
  propag->AddConstraint({}, v, c, IntegerValue(0));

  // >= sum
  for (IntegerValue& ref : c) ref = -ref;
  propag->AddConstraint({}, v, c, IntegerValue(0));

  return sum;
}

void AddWeightedSumLowerOrEqual(const absl::Span<const IntegerVariable> vars,
                                const absl::Span<const int> coeffs, int64_t rhs,
                                Model* model) {
  std::vector<IntegerValue> c;
  std::vector<IntegerVariable> v;
  for (int i = 0; i < coeffs.size(); ++i) {
    c.push_back(IntegerValue(coeffs[i]));
    v.push_back(vars[i]);
  }
  auto* propag = model->GetOrCreate<LinearPropagator>();
  propag->AddConstraint({}, v, c, IntegerValue(rhs));
}

void AddWeightedSumLowerOrEqualReified(
    Literal equiv, const absl::Span<const IntegerVariable> vars,
    const absl::Span<const int> coeffs, int64_t rhs, Model* model) {
  std::vector<IntegerValue> c;
  std::vector<IntegerVariable> v;
  for (int i = 0; i < coeffs.size(); ++i) {
    c.push_back(IntegerValue(coeffs[i]));
    v.push_back(vars[i]);
  }
  auto* propag = model->GetOrCreate<LinearPropagator>();
  propag->AddConstraint({equiv}, v, c, IntegerValue(rhs));

  for (IntegerValue& ref : c) ref = -ref;
  propag->AddConstraint({equiv.Negated()}, v, c, IntegerValue(-rhs) - 1);
}

// A simple macro to make the code more readable.
#define EXPECT_BOUNDS_EQ(var, lb, ub)        \
  EXPECT_EQ(model.Get(LowerBound(var)), lb); \
  EXPECT_EQ(model.Get(UpperBound(var)), ub)

TEST(WeightedSumTest, LevelZeroPropagation) {
  Model model;
  std::vector<IntegerVariable> vars{model.Add(NewIntegerVariable(4, 9)),
                                    model.Add(NewIntegerVariable(-7, -2)),
                                    model.Add(NewIntegerVariable(3, 8))};

  const IntegerVariable sum = AddWeightedSum(vars, {1, -2, 3}, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_EQ(model.Get(LowerBound(sum)), 4 + 2 * 2 + 3 * 3);
  EXPECT_EQ(model.Get(UpperBound(sum)), 9 + 2 * 7 + 3 * 8);

  // Setting this leaves only a slack of 2.
  AddLowerOrEqual(sum, 19, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_BOUNDS_EQ(vars[0], 4, 6);    // coeff = 1, slack = 2
  EXPECT_BOUNDS_EQ(vars[1], -3, -2);  // coeff = 2, slack = 1
  EXPECT_BOUNDS_EQ(vars[2], 3, 3);    // coeff = 3, slack = 0
}

// This one used to fail before CL 139204507.
TEST(WeightedSumTest, LevelZeroPropagationWithNegativeNumbers) {
  Model model;
  std::vector<IntegerVariable> vars{model.Add(NewIntegerVariable(-5, 0)),
                                    model.Add(NewIntegerVariable(-6, 0)),
                                    model.Add(NewIntegerVariable(-4, 0))};

  const IntegerVariable sum = AddWeightedSum(vars, {3, 3, 3}, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_EQ(model.Get(LowerBound(sum)), -15 * 3);
  EXPECT_EQ(model.Get(UpperBound(sum)), 0);

  // Setting this leaves only a slack of 5 which is not an exact multiple of 3.
  AddLowerOrEqual(sum, -40, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_BOUNDS_EQ(vars[0], -5, -4);
  EXPECT_BOUNDS_EQ(vars[1], -6, -5);
  EXPECT_BOUNDS_EQ(vars[2], -4, -3);
}

TEST(WeightedSumLowerOrEqualTest, UnaryRounding) {
  Model model;
  IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  const std::vector<int> coeffs = {-100};
  AddWeightedSumLowerOrEqual({var}, coeffs, -320, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_EQ(model.Get(LowerBound(var)), 4);
}

TEST(ReifiedWeightedSumLeTest, ReifToBoundPropagation) {
  Model model;
  const Literal r = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var = model.Add(NewIntegerVariable(4, 9));
  AddWeightedSumLowerOrEqualReified(r, {var}, {1}, 6, &model);
  EXPECT_EQ(
      SatSolver::FEASIBLE,
      model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions({r}));
  EXPECT_BOUNDS_EQ(var, 4, 6);
  EXPECT_EQ(SatSolver::FEASIBLE,
            model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions(
                {r.Negated()}));
  EXPECT_BOUNDS_EQ(var, 7, 9);  // The associated literal (x <= 6) is false.
}

TEST(ReifiedWeightedSumLeTest, ReifToBoundPropagationWithNegatedCoeff) {
  Model model;
  const Literal r = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var = model.Add(NewIntegerVariable(-9, 9));
  AddWeightedSumLowerOrEqualReified(r, {var}, {-3}, 7, &model);
  EXPECT_EQ(
      SatSolver::FEASIBLE,
      model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions({r}));
  EXPECT_BOUNDS_EQ(var, -2, 9);
  EXPECT_EQ(SatSolver::FEASIBLE,
            model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions(
                {r.Negated()}));
  EXPECT_BOUNDS_EQ(var, -9, -3);  // The associated literal (x >= -2) is false.
}

TEST(ReifiedWeightedSumGeTest, ReifToBoundPropagation) {
  Model model;
  const Literal r = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var = model.Add(NewIntegerVariable(4, 9));
  AddWeightedSumLowerOrEqualReified(r, {var}, {-1}, -6, &model);
  EXPECT_EQ(
      SatSolver::FEASIBLE,
      model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions({r}));
  EXPECT_BOUNDS_EQ(var, 6, 9);
  EXPECT_EQ(SatSolver::FEASIBLE,
            model.GetOrCreate<SatSolver>()->ResetAndSolveWithGivenAssumptions(
                {r.Negated()}));
  EXPECT_BOUNDS_EQ(var, 4, 5);
}

TEST(ReifiedWeightedSumTest, BoundToReifTrueLe) {
  Model model;
  const Literal r = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var = model.Add(NewIntegerVariable(4, 9));
  AddWeightedSumLowerOrEqualReified(r, {var}, {1}, 9, &model);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_TRUE(model.Get(Value(r)));
}

TEST(ReifiedWeightedSumTest, BoundToReifFalseLe) {
  Model model;
  const Literal r = Literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var = model.Add(NewIntegerVariable(4, 9));
  AddWeightedSumLowerOrEqualReified(r, {var}, {1}, 3, &model);
  EXPECT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_FALSE(model.Get(Value(r)));
}

TEST(AddWeightedSumLowerOrEqual, RandomTest) {
  const int kNumTests = 10000;
  absl::BitGen random;
  for (int test = 0; test < kNumTests; ++test) {
    const int num_variables = absl::Uniform(random, 1, 20);
    std::vector<int> solution(num_variables, 0);
    for (int i = 0; i < num_variables; ++i) {
      solution[i] = absl::Uniform(random, 0, 100);
    }
    Model model;
    std::vector<IntegerVariable> all_variables(num_variables);
    std::vector<int> all_variables_idx(num_variables);
    for (int i = 0; i < num_variables; ++i) {
      all_variables_idx[i] = i;
      all_variables[i] = model.Add(
          NewIntegerVariable(solution[i] - absl::Uniform(random, 0, 100),
                             solution[i] + absl::Uniform(random, 0, 100)));
    }
    const int num_constraints = absl::Uniform(random, 1, 100);
    for (int j = 0; j < num_constraints; ++j) {
      const int num_vars = absl::Uniform(random, 1, num_variables);
      std::vector<int> var_idx;
      absl::c_sample(all_variables_idx, std::back_inserter(var_idx), num_vars,
                     random);
      std::vector<IntegerVariable> vars(num_vars);
      for (int k = 0; k < num_vars; ++k) {
        vars[k] = all_variables[var_idx[k]];
      }
      std::vector<int> coeffs(num_vars);
      int64_t activity = 0;
      for (int k = 0; k < num_vars; ++k) {
        coeffs[k] = absl::Uniform(random, -10, 9);
        if (coeffs[k] == 0) coeffs[k]++;
        activity += coeffs[k] * solution[var_idx[k]];
      }
      CHECK_EQ(coeffs.size(), vars.size());
      AddWeightedSumLowerOrEqual(
          vars, coeffs, activity + absl::Uniform(random, 0, 40), &model);
      if (absl::Bernoulli(random, 0.1)) {
        CHECK(model.GetOrCreate<SatSolver>()->Propagate());
      }
      if (absl::Bernoulli(random, 0.1)) {
        CHECK(model.GetOrCreate<LinearPropagator>()->Propagate());
      }
      if (absl::Bernoulli(random, 0.1)) {
        IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
        const int var_idx = absl::Uniform(random, 0, num_variables);
        const IntegerVariable var = all_variables[var_idx];
        if (absl::Bernoulli(random, 0.5)) {
          if (integer_trail->UpperBound(var) > solution[var_idx]) {
            CHECK(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(
                var, integer_trail->UpperBound(var) - 1)));
          }
        } else {
          if (integer_trail->LowerBound(var) < solution[var_idx]) {
            CHECK(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(
                var, integer_trail->LowerBound(var) + 1)));
          }
        }
      }
      CHECK(!model.GetOrCreate<SatSolver>()->ModelIsUnsat());
    }
  }
}

TEST(AddWeightedSumLowerOrEqual, ContractiveCycleAtLevelZeroTerminatesQuickly) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1000000000000LL));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1000000000000LL));
  const Literal b(model.Add(NewBooleanVariable()), true);

  // Feasible contractive cycle ((x, y) = (0, 0) is feasible) that would
  // otherwise require > 27 million level-zero bound pushes to converge.
  AddWeightedSumLowerOrEqual({x, y}, {1000000, -999999}, 0, &model);
  AddWeightedSumLowerOrEqual({y, x}, {1000000, -999999}, 0, &model);

  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_LT(integer_trail->num_level_zero_enqueues(), 20000);
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
  EXPECT_TRUE(integer_trail->CurrentBranchHadAnIncompletePropagation());

  // Subsequent level-1 probing decision and backtrack to level 0 succeed
  // cleanly without leaking or overflowing lazy reason indices.
  EXPECT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(b),
            kUnsatTrailIndex);
  EXPECT_TRUE(sat_solver->ResetToLevelZero());
  EXPECT_EQ(integer_trail->NumLazyReasons(), 0);
}

TEST(AddWeightedSumLowerOrEqual,
     TimeLimitAbortAtLevelZeroDoesNotDropPropagations) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* time_limit = model.GetOrCreate<TimeLimit>();

  // Create > 3000 linear constraints so LinearPropagator::Propagate() hits its
  // TimeLimitCheckEveryNCalls(1000, ...) check across multiple Propagate()
  // calls during level-zero propagation and assumption application.
  constexpr int kNumConstraints = 3500;
  std::vector<IntegerVariable> xs;
  std::vector<IntegerVariable> ys;
  xs.reserve(kNumConstraints);
  ys.reserve(kNumConstraints);
  for (int i = 0; i < kNumConstraints; ++i) {
    const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
    const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
    xs.push_back(x);
    ys.push_back(y);
    // y <= x.
    AddWeightedSumLowerOrEqual({y, x}, {1, -1}, 0, &model);
  }
  const Literal assumption(model.Add(NewBooleanVariable()), true);

  // Initial propagation at level 0 with full budget.
  ASSERT_TRUE(sat_solver->Propagate());

  // Fix all x_i = 0 at level 0, then trigger propagation while the
  // deterministic limit is already reached (mimicking ShaveLiteral lowering
  // the deterministic limit around level-0 bound import + propagation).
  for (const IntegerVariable x : xs) {
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(x, 0)));
  }
  const double saved_dlimit = time_limit->GetDeterministicLimit();
  time_limit->ChangeDeterministicLimit(0.0);
  ASSERT_TRUE(sat_solver->Propagate());

  // Move to level 1 and then restore the time limit and reset to level 0
  // (as ShaveLiteral does when ResetAndSolveIntegerProblem hits LIMIT_REACHED).
  ASSERT_TRUE(sat_solver->ResetWithGivenAssumptions({assumption}));
  time_limit->ChangeDeterministicLimit(saved_dlimit);
  ASSERT_TRUE(sat_solver->ResetToLevelZero());

  // Every y_i must have been propagated to 0 after resuming at level 0.
  for (int i = 0; i < kNumConstraints; ++i) {
    EXPECT_EQ(integer_trail->UpperBound(ys[i]), 0) << "at index " << i;
  }
}

TEST(AddWeightedSumLowerOrEqual,
     TimeLimitAbortAtLevelZeroResumesWithoutBacktrack) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* time_limit = model.GetOrCreate<TimeLimit>();

  constexpr int kNumConstraints = 1500;
  std::vector<IntegerVariable> xs;
  std::vector<IntegerVariable> ys;
  xs.reserve(kNumConstraints);
  ys.reserve(kNumConstraints);
  for (int i = 0; i < kNumConstraints; ++i) {
    const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
    const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
    xs.push_back(x);
    ys.push_back(y);
    AddWeightedSumLowerOrEqual({y, x}, {1, -1}, 0, &model);
  }

  ASSERT_TRUE(sat_solver->Propagate());

  for (const IntegerVariable x : xs) {
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(x, 0)));
  }
  const double saved_dlimit = time_limit->GetDeterministicLimit();
  time_limit->ChangeDeterministicLimit(0.0);
  ASSERT_TRUE(sat_solver->Propagate());

  // Restore time limit while staying at level 0 and finish propagation.
  time_limit->ChangeDeterministicLimit(saved_dlimit);
  ASSERT_TRUE(sat_solver->ResetToLevelZero());

  for (int i = 0; i < kNumConstraints; ++i) {
    EXPECT_EQ(integer_trail->UpperBound(ys[i]), 0) << "at index " << i;
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
