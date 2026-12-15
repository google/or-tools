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
#include "ortools/sat/precedences.h"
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

// Enforcing a constraint with a decision used to be mistaken for an aborted
// level-zero propagation, which re-queued all the constraints after each
// backtrack to level zero (making each probe O(num_constraints)).
TEST(AddWeightedSumLowerOrEqual,
     EnforcingDecisionDoesNotRequeueAllConstraints) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* time_limit = model.GetOrCreate<TimeLimit>();

  constexpr int kNumConstraints = 20000;
  for (int i = 0; i < kNumConstraints; ++i) {
    const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
    const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
    AddWeightedSumLowerOrEqual({y, x}, {1, -1}, 0, &model);
  }
  const Literal b(model.Add(NewBooleanVariable()), true);
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 10));
  model.GetOrCreate<LinearPropagator>()->AddConstraint(
      {b}, {z}, {IntegerValue(1)}, IntegerValue(5));
  ASSERT_TRUE(sat_solver->Propagate());

  const double start_dtime = time_limit->GetElapsedDeterministicTime();
  constexpr int kNumProbes = 100;
  for (int i = 0; i < kNumProbes; ++i) {
    ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(b),
              kUnsatTrailIndex);
    ASSERT_TRUE(sat_solver->ResetToLevelZero());
  }

  // Scanning all the constraints once costs about 2 * kNumConstraints * 1.1e-8
  // = 4.4e-4. All the probes together must cost less than that.
  EXPECT_LT(time_limit->GetElapsedDeterministicTime() - start_dtime, 4e-4);
}

TEST(AddWeightedSumLowerOrEqual, InfeasibleCycleDetectedQuickly) {
  Model model;
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1000000000000LL));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1000000000000LL));
  const IntegerVariable z = model.Add(NewIntegerVariable(0, 1000000000000LL));

  // Infeasible cycle: x <= y <= z <= x - 1. Without DisassembleSubtree() cycle
  // detection, bound propagation would hit the incomplete-propagation cap
  // instead of reporting conflict in a single Propagate() call.
  AddWeightedSumLowerOrEqual({x, y}, {1, -1}, 0, &model);
  AddWeightedSumLowerOrEqual({y, z}, {1, -1}, 0, &model);
  AddWeightedSumLowerOrEqual({z, x}, {1, -1}, -1, &model);

  EXPECT_FALSE(model.GetOrCreate<SatSolver>()->Propagate());
}

TEST(AddWeightedSumLowerOrEqual, PushAffineUbForUnenforcedLinear3Only) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* propag = model.GetOrCreate<LinearPropagator>();
  auto* lin2_indices = model.GetOrCreate<Linear2Indices>();
  auto* root_bounds = model.GetOrCreate<RootLevelLinear2Bounds>();
  auto* lin3_bounds = model.GetOrCreate<Linear2BoundsFromLinear3>();
  propag->SetPushAffineUbForBinaryRelation();

  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = model.Add(NewIntegerVariable(2, 10));
  const IntegerVariable w = model.Add(NewIntegerVariable(0, 10));
  const Literal enf(model.Add(NewBooleanVariable()), true);
  const Literal fixed_true(model.Add(NewBooleanVariable()), true);
  ASSERT_TRUE(sat_solver->AddUnitClause(fixed_true));

  // Add non-linear3 constraints first so constraint ids diverge from dense
  // lin2_cache_ indices.
  AddWeightedSumLowerOrEqual({x, y}, {1, 1}, 15, &model);
  AddWeightedSumLowerOrEqual({x, y, z, w}, {1, 1, 1, 1}, 30, &model);

  // Enforced linear3 must not populate Linear2BoundsFromLinear3 even once
  // enforced at a positive decision level.
  propag->AddConstraint({enf}, {x, y, w},
                        {IntegerValue(1), IntegerValue(1), IntegerValue(1)},
                        IntegerValue(5));

  // Unenforced linear3: x + y + z <= 10 => x + y <= 10 - z <= 8.
  AddWeightedSumLowerOrEqual({x, y, z}, {1, 1, 1}, 10, &model);

  // Linear3 whose enforcement literal is already fixed true at level 0 becomes
  // unenforced (enf_id == -1): x + w + z <= 9 => x + w <= 9 - z <= 7.
  propag->AddConstraint({fixed_true}, {x, w, z},
                        {IntegerValue(1), IntegerValue(1), IntegerValue(1)},
                        IntegerValue(9));

  ASSERT_TRUE(sat_solver->Propagate());

  auto get_index = [lin2_indices](IntegerVariable a, IntegerVariable b) {
    LinearExpression2 expr(a, b, IntegerValue(1), IntegerValue(1));
    expr.SimpleCanonicalization();
    expr.DivideByGcd();
    return lin2_indices->AddOrGet(expr);
  };
  const LinearExpression2Index xy_index = get_index(x, y);
  const LinearExpression2Index xw_index = get_index(x, w);
  EXPECT_EQ(root_bounds->LevelZeroUpperBound(xy_index), 8);
  EXPECT_EQ(root_bounds->LevelZeroUpperBound(xw_index), 7);

  // Deciding `enf` true activates the enforced linear3 (x + y + w <= 5),
  // which must not tighten the Linear2BoundsFromLinear3 bound on x + y.
  // Tightening z >= 3 at level 1 pushes both unenforced linear3 affine bounds.
  ASSERT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(enf),
            kUnsatTrailIndex);
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(z, 3)));
  ASSERT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(lin3_bounds->GetUpperBoundFromLinear3(xy_index), 7);
  EXPECT_EQ(lin3_bounds->GetUpperBoundFromLinear3(xw_index), 6);
}

TEST(ConstraintPropagationOrderTest, SelectsMinDegreeAndSmallestSize) {
  absl::BitGen random;
  TimeLimit time_limit;
  ConstraintPropagationOrder order(random, &time_limit);
  order.Resize(/*num_vars=*/10, /*num_ids=*/4);

  const IntegerVariable v0(0);
  const IntegerVariable v1(2);
  const IntegerVariable v2(4);
  const IntegerVariable v3(6);
  const IntegerVariable v4(8);

  // Register pending bounds on v0, v1, v2.
  order.Register(/*id=*/0, v0, IntegerValue(1));
  order.Register(/*id=*/1, v1, IntegerValue(1));
  order.Register(/*id=*/2, v2, IntegerValue(1));
  order.Register(/*id=*/3, v3, IntegerValue(1));

  // Constraint 0: degree 2 (v1, v2), size 4.
  // Constraint 1: degree 1 (v0), size 3.
  // Constraint 2: degree 1 (v0), size 2  <-- should win (smaller size).
  // Constraint 3: degree 2 (v0, v1), size 2.
  std::vector<std::vector<IntegerVariable>> id_to_vars = {
      {v1, v2, v4, NegationOf(v0)},
      {v0, v4, NegationOf(v1)},
      {v0, NegationOf(v2)},
      {v0, v1},
  };
  auto get_vars = [&](int id) { return absl::MakeConstSpan(id_to_vars[id]); };

  EXPECT_EQ(order.NextId(get_vars), 2);
  // Updating v0 clears its pending entry, making constraints 1 and 3 degree 0
  // / degree 1 respectively.
  order.UpdateBound(v0, IntegerValue(1));
  EXPECT_EQ(order.NextId(get_vars), 1);
  // Only constraints 3 and 0 remain; updating v1 leaves 3 with degree 0.
  order.UpdateBound(v1, IntegerValue(1));
  EXPECT_EQ(order.NextId(get_vars), 3);
  // Single remaining element fast path.
  EXPECT_EQ(order.NextId(get_vars), 0);
  EXPECT_EQ(order.NextId(get_vars), -1);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
