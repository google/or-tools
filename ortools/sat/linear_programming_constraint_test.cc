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

#include "ortools/sat/linear_programming_constraint.h"

#include <stdint.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/numeric/int128.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {
namespace {

TEST(ScatteredIntegerVectorTest, BasicDenseBehavior) {
  ScatteredIntegerVector v;
  v.ClearAndResize(10);
  v.AddLinearExpressionMultiple(IntegerValue(4), {glop::ColIndex(2)},
                                {IntegerValue(3)}, IntegerValue(3));
  v.AddLinearExpressionMultiple(IntegerValue(3), {glop::ColIndex(1)},
                                {IntegerValue(3)}, IntegerValue(3));
  v.AddLinearExpressionMultiple(IntegerValue(5), {glop::ColIndex(2)},
                                {IntegerValue(3)}, IntegerValue(3));
  const std::vector<std::pair<glop::ColIndex, IntegerValue>> expected{
      {glop::ColIndex(1), IntegerValue(3 * 3)},
      {glop::ColIndex(2), IntegerValue(3 * 4 + 5 * 3)}};
  EXPECT_FALSE(v.IsSparse());
  EXPECT_EQ(v.GetTerms(), expected);
}

TEST(ScatteredIntegerVectorTest, BasicSparseBehavior) {
  ScatteredIntegerVector v;
  v.ClearAndResize(100000);
  v.AddLinearExpressionMultiple(IntegerValue(4), {glop::ColIndex(2)},
                                {IntegerValue(3)}, IntegerValue(3));
  v.AddLinearExpressionMultiple(IntegerValue(3), {glop::ColIndex(1)},
                                {IntegerValue(3)}, IntegerValue(3));
  v.AddLinearExpressionMultiple(IntegerValue(5), {glop::ColIndex(2)},
                                {IntegerValue(3)}, IntegerValue(3));
  const std::vector<std::pair<glop::ColIndex, IntegerValue>> expected{
      {glop::ColIndex(1), IntegerValue(3 * 3)},
      {glop::ColIndex(2), IntegerValue(3 * 4 + 5 * 3)}};
  EXPECT_EQ(v.GetTerms(), expected);
  EXPECT_TRUE(v.IsSparse());
}

TEST(ScatteredIntegerVectorTest, OverflowChecks) {
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();

  ScatteredIntegerVector v;
  v.ClearAndResize(100);
  EXPECT_TRUE(v.Add(glop::ColIndex(0), IntegerValue(kMax - 1)));
  // Exact kint64max (2^63 - 1) is accepted, and kint64max + 1 overflows.
  EXPECT_TRUE(v.Add(glop::ColIndex(0), IntegerValue(1)));
  EXPECT_EQ(v[glop::ColIndex(0)], IntegerValue(kMax));
  EXPECT_FALSE(v.Add(glop::ColIndex(0), IntegerValue(1)));

  v.ClearAndResize(100);
  EXPECT_TRUE(v.Add(glop::ColIndex(1), IntegerValue(-(int64_t{1} << 62))));
  EXPECT_TRUE(v.Add(glop::ColIndex(1), IntegerValue(-(int64_t{1} << 62) + 1)));
  EXPECT_EQ(v[glop::ColIndex(1)], IntegerValue(-kMax));
  // Exact kint64min (-2^63) is rejected by AddTo().
  EXPECT_FALSE(v.Add(glop::ColIndex(1), IntegerValue(-1)));

  v.ClearAndResize(100);
  EXPECT_FALSE(
      v.AddLinearExpressionMultiple(IntegerValue(kMin), {glop::ColIndex(0)},
                                    {IntegerValue(1)}, IntegerValue(1)));
  EXPECT_TRUE(v.AddLinearExpressionMultiple(
      IntegerValue(7), {glop::ColIndex(0)}, {IntegerValue(kMax / 7)},
      IntegerValue(kMax / 7)));
  EXPECT_EQ(v[glop::ColIndex(0)], IntegerValue(kMax));
  v.ClearAndResize(100);
  EXPECT_TRUE(v.AddLinearExpressionMultiple(
      IntegerValue(-7), {glop::ColIndex(0)}, {IntegerValue(kMax / 7)},
      IntegerValue(kMax / 7)));
  EXPECT_EQ(v[glop::ColIndex(0)], IntegerValue(-kMax));
  EXPECT_FALSE(v.AddLinearExpressionMultiple(
      IntegerValue(int64_t{1} << 62), {glop::ColIndex(0)}, {IntegerValue(2)},
      IntegerValue(2)));
  v.ClearAndResize(100);
  EXPECT_TRUE(v.AddLinearExpressionMultiple(
      IntegerValue(-(int64_t{1} << 62)), {glop::ColIndex(0)}, {IntegerValue(1)},
      IntegerValue(1)));
  EXPECT_FALSE(v.AddLinearExpressionMultiple(
      IntegerValue(-(int64_t{1} << 62)), {glop::ColIndex(0)}, {IntegerValue(1)},
      IntegerValue(1)));
}

TEST(ScatteredIntegerVectorTest,
     ConvertToLinearConstraintWithInt128UpperBound) {
  const std::vector<IntegerVariable> vars = {IntegerVariable(0),
                                             IntegerVariable(2)};
  ScatteredIntegerVector v;
  v.ClearAndResize(2);
  ASSERT_TRUE(v.Add(glop::ColIndex(0), IntegerValue(6)));
  ASSERT_TRUE(v.Add(glop::ColIndex(1), IntegerValue(-6)));

  // 12 * 10^18 - 5 exceeds int64_t, while dividing by gcd(6, 6) = 6 yields
  // floor((12 * 10^18 - 5) / 6) = 2 * 10^18 - 1 in int64_t.
  const absl::int128 large_ub =
      absl::int128(12) * absl::int128(1'000'000'000'000'000'000LL) - 5;
  LinearConstraint ct;
  ASSERT_TRUE(v.ConvertToLinearConstraint(vars, large_ub, &ct));
  ASSERT_EQ(ct.num_terms, 2);
  EXPECT_EQ(ct.coeffs[0], IntegerValue(1));
  EXPECT_EQ(ct.coeffs[1], IntegerValue(-1));
  EXPECT_EQ(ct.ub, IntegerValue(2'000'000'000'000'000'000LL - 1));

  // Negative floor-division in int128: floor((-12 * 10^18 - 1) / 6) =
  // -2 * 10^18 - 1.
  const absl::int128 large_neg_ub =
      -absl::int128(12) * absl::int128(1'000'000'000'000'000'000LL) - 1;
  ASSERT_TRUE(v.ConvertToLinearConstraint(vars, large_neg_ub, &ct));
  EXPECT_EQ(ct.ub, IntegerValue(-2'000'000'000'000'000'000LL - 1));

  // Bounds that remain >= kMaxIntegerValue or <= kMinIntegerValue after GCD
  // reduction are rejected.
  EXPECT_FALSE(v.ConvertToLinearConstraint(
      vars, absl::int128(6) * absl::int128(kMaxIntegerValue.value()), &ct));
  EXPECT_FALSE(v.ConvertToLinearConstraint(
      vars, absl::int128(6) * absl::int128(kMinIntegerValue.value()), &ct));

  // Empty vectors preserve finite upper bounds (including negative infeasible
  // ones) and reject out-of-range bounds.
  v.ClearAndResize(2);
  ASSERT_TRUE(v.ConvertToLinearConstraint(vars, absl::int128(-5), &ct));
  EXPECT_EQ(ct.num_terms, 0);
  EXPECT_EQ(ct.ub, IntegerValue(-5));
  EXPECT_FALSE(v.ConvertToLinearConstraint(
      vars, absl::int128(kMaxIntegerValue.value()), &ct));

  // ConvertToLinearLE128 retains full 128-bit upper bounds after GCD reduction
  // even when they exceed kMaxIntegerValue.
  v.ClearAndResize(2);
  ASSERT_TRUE(v.Add(glop::ColIndex(0), IntegerValue(4)));
  const absl::int128 huge_ub =
      absl::int128(4) * absl::int128(kMaxIntegerValue.value()) + 101;
  const LinearLE128 le = v.ConvertToLinearLE128(
      vars, huge_ub, std::make_pair(IntegerVariable(2), IntegerValue(-4)));
  ASSERT_EQ(le.num_terms, 2);
  EXPECT_EQ(le.vars[0], IntegerVariable(0));
  EXPECT_EQ(le.coeffs[0], IntegerValue(1));
  EXPECT_EQ(le.vars[1], IntegerVariable(2));
  EXPECT_EQ(le.coeffs[1], IntegerValue(-1));
  EXPECT_EQ(le.ub, absl::int128(kMaxIntegerValue.value()) + 25);
}

// TODO(user): Check that SAT solutions respect linear equations.
struct LPProblem {
  const std::vector<IntegerValue> integer_lb;
  const std::vector<IntegerValue> integer_ub;
  const std::vector<IntegerValue> constraint_lb;
  const std::vector<IntegerValue> constraint_ub;
  const std::vector<std::vector<int>> constraint_integer_indices;
  const std::vector<std::vector<IntegerValue>> constraint_integer_coefs;
  const std::vector<int> objective_indices;

  int num_integer_vars() const { return integer_lb.size(); }
  int num_constraints() const { return constraint_lb.size(); }
  int num_objectives() const { return objective_indices.size(); }
};

// Generates a problem that encodes a permutation as a bipartite matching
// from size 'left' nodes to size 'right' nodes.
// Decision variables are edges linking left nodes to right nodes.
// For a given node, only one adjacent edge can be present,
// which is encoded by one constraint per node.
LPProblem GeneratePermutationProblem(int size) {
  const std::vector<IntegerValue> edge_lb(size * size, IntegerValue(0));
  const std::vector<IntegerValue> edge_ub(size * size, IntegerValue(1));

  const std::vector<IntegerValue> node_lb(2 * size, IntegerValue(1));
  const std::vector<IntegerValue> node_ub(2 * size, IntegerValue(1));

  std::vector<std::vector<int>> node_constraint_indices;
  std::vector<std::vector<IntegerValue>> node_constraint_coefs;

  std::vector<int> randomized_left;
  std::vector<int> randomized_right;
  for (int i = 0; i < size; i++) {
    randomized_left.push_back(i);
    randomized_right.push_back(i);
  }
  std::shuffle(randomized_left.begin(), randomized_left.end(), absl::BitGen());
  std::shuffle(randomized_right.begin(), randomized_right.end(),
               absl::BitGen());

  // Left and right nodes are indexed by [0, size).
  // The edge (left, right) has number left * size + right.
  const std::vector<IntegerValue> ones(size, IntegerValue(1));
  for (const int left : randomized_left) {
    std::vector<int> indices;
    for (int right = 0; right < size; ++right) {
      indices.push_back(left * size + right);
    }
    node_constraint_indices.push_back(indices);
    node_constraint_coefs.push_back(ones);
  }

  for (const int right : randomized_right) {
    std::vector<int> indices;
    for (int left = 0; left < size; ++left) {
      indices.push_back(left * size + right);
    }
    node_constraint_indices.push_back(indices);
    node_constraint_coefs.push_back(ones);
  }

  return LPProblem{edge_lb,
                   edge_ub,
                   node_lb,
                   node_ub,
                   node_constraint_indices,
                   node_constraint_coefs,
                   {}};
}

int CountSolutionsOfLPProblemUsingSAT(const LPProblem& problem) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_add_lp_constraints_lazily(false);
  model.GetOrCreate<SatParameters>()->set_use_sat_inprocessing(false);
  model.GetOrCreate<SatParameters>()->set_linearization_level(10);

  std::vector<IntegerVariable> cp_variables;
  const int num_cp_vars = problem.num_integer_vars();
  for (int i = 0; i < num_cp_vars; i++) {
    IntegerVariable var = model.Add(NewIntegerVariable(
        problem.integer_lb[i].value(), problem.integer_ub[i].value()));
    cp_variables.push_back(var);
  }

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&model, cp_variables);
  model.TakeOwnership(lp);

  const int num_constraints = problem.num_constraints();
  for (int c = 0; c < num_constraints; c++) {
    LinearConstraint ct(problem.constraint_lb[c], problem.constraint_ub[c]);
    const int num_integer = problem.constraint_integer_indices[c].size();
    ct.resize(num_integer);
    for (int j = 0; j < num_integer; j++) {
      ct.vars[j] = cp_variables[problem.constraint_integer_indices[c][j]];
      ct.coeffs[j] = problem.constraint_integer_coefs[c][j];
    }
    lp->AddLinearConstraint(std::move(ct));
  }

  lp->RegisterWith(&model);

  int num_solutions = 0;
  while (SolveIntegerProblemWithLazyEncoding(&model) ==
         SatSolver::Status::FEASIBLE) {
    model.Add(ExcludeCurrentSolutionAndBacktrack());
    num_solutions++;
  }
  return num_solutions;
}

TEST(LinearProgrammingConstraintTest, CountPermutations) {
  int factorial_of_size = 1;
  for (int size = 2; size < 6; size++) {
    factorial_of_size *= size;
    LPProblem problem = GeneratePermutationProblem(size);
    ASSERT_EQ(CountSolutionsOfLPProblemUsingSAT(problem), factorial_of_size);
  }
}

TEST(LinearProgrammingConstraintTest, SimpleInfeasibility) {
  // The following flow is infeasible, LP should detect it.
  //
  //   source
  //   = 2/2        0/2
  // ---------> ---------> A
  //           |           |
  //           |           |
  //       0/2 |           | 0/2
  //           |           |
  //           V           V
  //           B ------->    ------->
  //                0/2       [3,4] = sink
  Model model;

  // We need this parameter at false to detect it on the first propagation.
  model.Add(NewSatParameters("add_lp_constraints_lazily:false"));

  // Variables for the source and sink demands, and flow amounts.
  const IntegerVariable source = model.Add(NewIntegerVariable(2, 2));
  const IntegerVariable source_a = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable source_b = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable a_sink = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable b_sink = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable sink = model.Add(NewIntegerVariable(3, 4));

  // LP Constraint and flow conservation equalities.
  LinearProgrammingConstraint* lp = new LinearProgrammingConstraint(
      &model, {source, source_a, source_b, a_sink, b_sink, sink});
  model.TakeOwnership(lp);

  LinearConstraintBuilder ct_source(IntegerValue(0), IntegerValue(0));
  ct_source.AddTerm(source, IntegerValue(1));
  ct_source.AddTerm(source_a, IntegerValue(-1));
  ct_source.AddTerm(source_b, IntegerValue(-1));
  lp->AddLinearConstraint(ct_source.Build());

  LinearConstraintBuilder ct_a(IntegerValue(0), IntegerValue(0));
  ct_a.AddTerm(source_a, IntegerValue(1));
  ct_a.AddTerm(a_sink, IntegerValue(-1));
  lp->AddLinearConstraint(ct_a.Build());

  LinearConstraintBuilder ct_b(IntegerValue(0), IntegerValue(0));
  ct_b.AddTerm(source_b, IntegerValue(1));
  ct_b.AddTerm(b_sink, IntegerValue(-1));
  lp->AddLinearConstraint(ct_b.Build());

  LinearConstraintBuilder ct_sink(IntegerValue(0), IntegerValue(0));
  ct_sink.AddTerm(a_sink, IntegerValue(1));
  ct_sink.AddTerm(b_sink, IntegerValue(1));
  ct_sink.AddTerm(sink, IntegerValue(-1));
  lp->AddLinearConstraint(ct_sink.Build());

  lp->RegisterWith(&model);

  ASSERT_FALSE(model.GetOrCreate<SatSolver>()->Propagate());
}

TEST(LinearProgrammingConstraintTest, EmptyLP) {
  Model model;
  model.Add(NewSatParameters("linearization_level:2"));

  LinearProgrammingConstraint* lp = new LinearProgrammingConstraint(&model, {});
  model.TakeOwnership(lp);
  lp->RegisterWith(&model);

  ASSERT_TRUE(model.GetOrCreate<SatSolver>()->Propagate());
}

// This tests that the scaling of reduced costs is done correctly,
// using the problem
// min 64 x s.t. 0 <= 27x <= 81, x in [0, 50]
// The reduced cost of x should be 64.
// This will be wrong if the reduced cost ignores the objective scaling.
TEST(LinearProgrammingConstraintTest, ReducedCostScalingObjective) {
  Model m;
  IntegerVariable x = m.Add(NewIntegerVariable(0, 50));
  LinearProgrammingConstraint* lp = new LinearProgrammingConstraint(&m, {x});
  m.TakeOwnership(lp);

  LinearConstraintBuilder ct(IntegerValue(0), IntegerValue(81));
  ct.AddTerm(x, IntegerValue(27));
  lp->AddLinearConstraint(ct.Build());

  IntegerVariable obj = m.Add(NewIntegerVariable(0, 64 * 50));
  lp->SetObjectiveCoefficient(x, IntegerValue(64));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  lp->Propagate();
  const auto& reduced_costs = *m.GetOrCreate<ModelReducedCosts>();
  CHECK_LE(std::abs(reduced_costs[x] - 64), 1e-6);
}

// This tests that the scaling of reduced costs is done correctly,
// using the problem
// min 64 x + 32 y s.t. 0 <= 27x + 9y <= 81, x in [0, 50], y in [0, 20]
// The reduced cost of x should be 64, y should be 20.
// This will be wrong if the reduced cost ignores the column scaling.
TEST(LinearProgrammingConstraintTest, ReducedCostScalingColumns) {
  Model m;
  IntegerVariable x = m.Add(NewIntegerVariable(0, 50));
  IntegerVariable y = m.Add(NewIntegerVariable(0, 20));
  LinearProgrammingConstraint* lp = new LinearProgrammingConstraint(&m, {x, y});
  m.TakeOwnership(lp);

  LinearConstraintBuilder ct(IntegerValue(0), IntegerValue(81));
  ct.AddTerm(x, IntegerValue(27));
  ct.AddTerm(y, IntegerValue(9));
  lp->AddLinearConstraint(ct.Build());

  IntegerVariable obj = m.Add(NewIntegerVariable(0, 64 * 50 + 32 * 20));
  lp->SetObjectiveCoefficient(x, IntegerValue(64));
  lp->SetObjectiveCoefficient(y, IntegerValue(32));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  lp->Propagate();
  const auto& reduced_costs = *m.GetOrCreate<ModelReducedCosts>();
  CHECK_LE(std::abs(reduced_costs[x] - 64), 1e-6);
  CHECK_LE(std::abs(reduced_costs[y] - 32), 1e-6);
}

TEST(LinearProgrammingConstraintTest,
     SubstitutedSingleVariableObjectiveDirectEquivalence) {
  Model m;
  m.GetOrCreate<SatParameters>()->set_add_lp_constraints_lazily(false);
  auto* sat_solver = m.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &m);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &m);
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 3));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z});
  m.TakeOwnership(lp);

  // Register x first so y is substituted by x when a <=> b.
  LinearConstraintBuilder ct1(IntegerValue(3), IntegerValue(6));
  ct1.AddTerm(x, IntegerValue(3));
  ct1.AddTerm(z, IntegerValue(1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(0), IntegerValue(3));
  ct2.AddTerm(y, IntegerValue(3));
  ct2.AddTerm(z, IntegerValue(-1));
  lp->AddLinearConstraint(ct2.Build());

  // Single-variable objective y (which is part of the LP).
  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetMainObjectiveVariable(y);

  auto* graph = m.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b);
  graph->AddImplication(b, a);
  ASSERT_TRUE(graph->DetectEquivalences());

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_NEAR(lp->GetSolutionValue(y), 0.5, 1e-6);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(y), IntegerValue(1));
}

TEST(LinearProgrammingConstraintTest,
     SubstitutedSingleVariableObjectiveNegatedEquivalence) {
  Model m;
  m.GetOrCreate<SatParameters>()->set_add_lp_constraints_lazily(false);
  auto* sat_solver = m.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &m);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &m);
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 3));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z});
  m.TakeOwnership(lp);

  // Register x first so y is substituted by 1 - x when a <=> not(b).
  LinearConstraintBuilder ct1(IntegerValue(0), IntegerValue(3));
  ct1.AddTerm(x, IntegerValue(-3));
  ct1.AddTerm(z, IntegerValue(1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(0), IntegerValue(3));
  ct2.AddTerm(y, IntegerValue(3));
  ct2.AddTerm(z, IntegerValue(-1));
  lp->AddLinearConstraint(ct2.Build());

  // Single-variable objective y (which is part of the LP).
  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetMainObjectiveVariable(y);

  auto* graph = m.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b.Negated());
  graph->AddImplication(b.Negated(), a);
  ASSERT_TRUE(graph->DetectEquivalences());

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_NEAR(lp->GetSolutionValue(y), 0.5, 1e-6);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(y), IntegerValue(1));
}

TEST(LinearProgrammingConstraintTest,
     SubstitutedSingleVariableNegatedObjective) {
  Model m;
  m.GetOrCreate<SatParameters>()->set_add_lp_constraints_lazily(false);
  auto* sat_solver = m.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &m);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &m);
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 3));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z});
  m.TakeOwnership(lp);

  // Register x first so y is substituted by x when a <=> b.
  // 3x - z <= 0 and 3y + z <= 3 => 6x <= 3 => x <= 0.5 => -y >= -0.5 => y <= 0.
  LinearConstraintBuilder ct1(IntegerValue(-3), IntegerValue(0));
  ct1.AddTerm(x, IntegerValue(3));
  ct1.AddTerm(z, IntegerValue(-1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(0), IntegerValue(3));
  ct2.AddTerm(y, IntegerValue(3));
  ct2.AddTerm(z, IntegerValue(1));
  lp->AddLinearConstraint(ct2.Build());

  // Single-variable objective -y.
  lp->SetObjectiveCoefficient(y, IntegerValue(-1));
  lp->SetMainObjectiveVariable(NegationOf(y));

  auto* graph = m.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b);
  graph->AddImplication(b, a);
  ASSERT_TRUE(graph->DetectEquivalences());

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_NEAR(lp->GetSolutionValue(y), 0.5, 1e-6);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->UpperBound(y), IntegerValue(0));
}

TEST(LinearProgrammingConstraintTest,
     SubstitutedSingleVariableNegatedObjectiveNegatedEquivalence) {
  Model m;
  m.GetOrCreate<SatParameters>()->set_add_lp_constraints_lazily(false);
  auto* sat_solver = m.GetOrCreate<SatSolver>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);
  const IntegerVariable x = CreateNewIntegerVariableFromLiteral(a, &m);
  const IntegerVariable y = CreateNewIntegerVariableFromLiteral(b, &m);
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 3));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z});
  m.TakeOwnership(lp);

  // Register x first so y is substituted by 1 - x when a <=> not(b).
  // -3x - z <= -3 and 3y + z <= 3 (with y = 1 - x => -3x + z <= 0)
  // => -6x <= -3 => x >= 0.5 => y <= 0.5 => -y >= -0.5 => y <= 0.
  LinearConstraintBuilder ct1(IntegerValue(-6), IntegerValue(-3));
  ct1.AddTerm(x, IntegerValue(-3));
  ct1.AddTerm(z, IntegerValue(-1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(0), IntegerValue(3));
  ct2.AddTerm(y, IntegerValue(3));
  ct2.AddTerm(z, IntegerValue(1));
  lp->AddLinearConstraint(ct2.Build());

  // Single-variable objective -y.
  lp->SetObjectiveCoefficient(y, IntegerValue(-1));
  lp->SetMainObjectiveVariable(NegationOf(y));

  auto* graph = m.GetOrCreate<BinaryImplicationGraph>();
  graph->AddImplication(a, b.Negated());
  graph->AddImplication(b.Negated(), a);
  ASSERT_TRUE(graph->DetectEquivalences());

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_NEAR(lp->GetSolutionValue(y), 0.5, 1e-6);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->UpperBound(y), IntegerValue(0));
}

TEST(LinearProgrammingConstraintTest,
     AdjustTightensSubCoefficientRoundingResidualAcrossZero) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable x = m.Add(NewIntegerVariable(-10'000, 10'000));
  const IntegerVariable y = m.Add(NewIntegerVariable(0, 100));
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 100));
  const IntegerVariable w = m.Add(NewIntegerVariable(0, 100));
  const IntegerVariable u1 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u2 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u3 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 330));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z, w, u1, u2, u3});
  m.TakeOwnership(lp);

  // Optimal dual multipliers are (-1/3, -1/8, -1/8). Power-of-two rounding in
  // ScaleMultipliers() leaves a residual |c_x| = 2e7 on basic variable x, which
  // is smaller than Row 2's |coeff(x)| = 3e7 and requires crossing zero to
  // tighten from |c_x| = 2e7 to |c_x| = 1e7 and recover obj >= 30.
  constexpr IntegerValue kTrivialUb(100'000'000'000'000LL);
  LinearConstraintBuilder ct0(IntegerValue(30), kTrivialUb);
  ct0.AddTerm(x, IntegerValue(60'000'000));
  ct0.AddTerm(y, IntegerValue(3));
  ct0.AddTerm(u1, IntegerValue(-1));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(IntegerValue(80), kTrivialUb);
  ct1.AddTerm(x, IntegerValue(-130'000'000));
  ct1.AddTerm(z, IntegerValue(8));
  ct1.AddTerm(u2, IntegerValue(-1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(80), kTrivialUb);
  ct2.AddTerm(x, IntegerValue(-30'000'000));
  ct2.AddTerm(w, IntegerValue(8));
  ct2.AddTerm(u3, IntegerValue(-1));
  lp->AddLinearConstraint(ct2.Build());

  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetObjectiveCoefficient(z, IntegerValue(1));
  lp->SetObjectiveCoefficient(w, IntegerValue(1));
  lp->SetObjectiveCoefficient(u1, IntegerValue(10));
  lp->SetObjectiveCoefficient(u2, IntegerValue(10));
  lp->SetObjectiveCoefficient(u3, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(lp->num_adjusts(), 1);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(obj), IntegerValue(30));
}

TEST(LinearProgrammingConstraintTest,
     AdjustTightensSingleVariableObjectiveInLp) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable x = m.Add(NewIntegerVariable(-20'000, 20'000));
  const IntegerVariable y = m.Add(NewIntegerVariable(0, 100));
  const IntegerVariable z1 = m.Add(NewIntegerVariable(10, 100));
  const IntegerVariable z2 = m.Add(NewIntegerVariable(10, 100));
  const IntegerVariable u1 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u2 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u3 = m.Add(NewIntegerVariable(0, 1));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z1, z2, u1, u2, u3});
  m.TakeOwnership(lp);

  // Single-variable objective y is part of the LP: Row 0 touches y and must be
  // kept fixed so y is not cancelled out, while Row 2 adjusts across zero on x
  // to recover the tight lower bound y >= 10.
  constexpr IntegerValue kTrivialUb(100'000'000'000'000LL);
  LinearConstraintBuilder ct0(IntegerValue(31), kTrivialUb);
  ct0.AddTerm(x, IntegerValue(60'000'000));
  ct0.AddTerm(y, IntegerValue(3));
  ct0.AddTerm(u1, IntegerValue(1));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(IntegerValue(-79), kTrivialUb);
  ct1.AddTerm(x, IntegerValue(-130'000'000));
  ct1.AddTerm(z1, IntegerValue(-8));
  ct1.AddTerm(u2, IntegerValue(1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(IntegerValue(-79), kTrivialUb);
  ct2.AddTerm(x, IntegerValue(-30'000'000));
  ct2.AddTerm(z2, IntegerValue(-8));
  ct2.AddTerm(u3, IntegerValue(1));
  lp->AddLinearConstraint(ct2.Build());

  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetMainObjectiveVariable(y);

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(lp->num_adjusts(), 1);
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(y), IntegerValue(10));
}

TEST(LinearProgrammingConstraintTest,
     AdjustPreservesExactPrecisionAboveDoubleMantissa) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable x = m.Add(
      NewIntegerVariable(10'000'000'000'000'001LL, 10'000'000'000'000'010LL));
  const IntegerVariable y = m.Add(NewIntegerVariable(0, 10));
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 10));
  const IntegerVariable u1 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 7));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x, y, z, u1});
  m.TakeOwnership(lp);

  // Bounds exceed 2^53 (~9.0e15), where IEEE-754 double loses unit precision:
  // 5y >= 5x - u1 - 49'999'999'999'999'979 >= 5*(10^16 + 1) - 1 - (5*10^16-21)
  //     = 25 => y >= 5, and z >= 2 => obj = y + z >= 7.
  // Using 5 (where IEEE-754 double(1/5) rounds up) keeps a negative residual
  // coefficient on y so both obj >= 7 and y >= 5 are propagated.
  LinearConstraintBuilder ct0(IntegerValue(-49'999'999'999'999'979LL),
                              IntegerValue(100));
  ct0.AddTerm(x, IntegerValue(-5));
  ct0.AddTerm(y, IntegerValue(5));
  ct0.AddTerm(u1, IntegerValue(1));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(IntegerValue(2), IntegerValue(100));
  ct1.AddTerm(z, IntegerValue(1));
  lp->AddLinearConstraint(ct1.Build());

  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetObjectiveCoefficient(z, IntegerValue(1));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(obj), IntegerValue(7));
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(y), IntegerValue(5));
}

TEST(LinearProgrammingConstraintTest,
     PropagateExactDualRayProvesConflictAcrossZero) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable x1 = m.Add(NewIntegerVariable(-600, 600));
  const IntegerVariable x2 = m.Add(NewIntegerVariable(-10, 10));
  const IntegerVariable y = m.Add(NewIntegerVariable(1, 10));
  const IntegerVariable z = m.Add(NewIntegerVariable(1, 10));
  const IntegerVariable w = m.Add(NewIntegerVariable(1, 10));
  const IntegerVariable u1 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u2 = m.Add(NewIntegerVariable(0, 1));
  const IntegerVariable u3 = m.Add(NewIntegerVariable(0, 1));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x1, x2, y, z, w, u1, u2, u3});
  m.TakeOwnership(lp);

  // Any two constraints are feasible in R^2, while (1/3)*ct0 + (1/8)*ct1 +
  // (1/8)*ct2 gives y + z + w + (1/3)u1 + (1/8)u2 + (1/8)u3 <= 2.75, which is
  // infeasible for y, z, w >= 1. Power-of-two dual ray scaling leaves |c_x1| =
  // 2e7 on x1 in [-600, 600] (losing 1.2e10 > 0.25*S of slack without
  // adjustment); crossing zero on ct2 reduces |c_x1| to 1e7 (6e9 < 0.25*S) and
  // proves exact infeasibility.
  constexpr IntegerValue kTrivialLb(-100'000'000'000'000LL);
  LinearConstraintBuilder ct0(kTrivialLb, IntegerValue(3));
  ct0.AddTerm(x1, IntegerValue(60'000'000));
  ct0.AddTerm(x2, IntegerValue(60'000'000));
  ct0.AddTerm(y, IntegerValue(3));
  ct0.AddTerm(u1, IntegerValue(1));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(kTrivialLb, IntegerValue(7));
  ct1.AddTerm(x1, IntegerValue(-130'000'000));
  ct1.AddTerm(x2, IntegerValue(-160'000'000));
  ct1.AddTerm(z, IntegerValue(8));
  ct1.AddTerm(u2, IntegerValue(1));
  lp->AddLinearConstraint(ct1.Build());

  LinearConstraintBuilder ct2(kTrivialLb, IntegerValue(7));
  ct2.AddTerm(x1, IntegerValue(-30'000'000));
  ct2.AddTerm(w, IntegerValue(8));
  ct2.AddTerm(u3, IntegerValue(1));
  lp->AddLinearConstraint(ct2.Build());

  lp->RegisterWith(&m);
  EXPECT_FALSE(lp->Propagate());
  EXPECT_EQ(lp->num_adjusts(), 1);
}

TEST(LinearProgrammingConstraintTest,
     AdjustClampsMultiplierStepToAvoidInt64Overflow) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable x = m.Add(NewIntegerVariable(1, 2));
  const IntegerVariable z = m.Add(NewIntegerVariable(-100, 100));

  LinearProgrammingConstraint* lp = new LinearProgrammingConstraint(&m, {x, z});
  m.TakeOwnership(lp);

  // Neither constraint alone is infeasible on x in [1, 2], z in [-100, 100],
  // while 3 * ct0 + 1 * ct1 gives 2 * x <= -10 (infeasible). Power-of-two
  // scaling of the [1, 1/3] dual ray gives large coprime multipliers (m0, m1)
  // with current[x] = m0 - m1 < m0 and row_bound(ct0) = 0; clamping pos_limit
  // by kMaxWantedCoeff - m0 prevents m0 + to_add from overflowing int64_t.
  constexpr IntegerValue kTrivialLb(-100'000'000'000'000LL);
  LinearConstraintBuilder ct0(kTrivialLb, IntegerValue(0));
  ct0.AddTerm(x, IntegerValue(1));
  ct0.AddTerm(z, IntegerValue(-1));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(kTrivialLb, IntegerValue(-10));
  ct1.AddTerm(x, IntegerValue(-1));
  ct1.AddTerm(z, IntegerValue(3));
  lp->AddLinearConstraint(ct1.Build());

  lp->RegisterWith(&m);
  EXPECT_FALSE(lp->Propagate());
}

TEST(LinearProgrammingConstraintTest, MirCutWithImpliedBoundsAndLpSlack) {
  auto solve_root_lb = [](int cut_level, bool use_implied_bounds = true) {
    Model m;
    auto* params = m.GetOrCreate<SatParameters>();
    params->set_add_lp_constraints_lazily(false);
    params->set_linearization_level(10);
    params->set_cut_level(cut_level);
    params->set_max_cut_rounds_at_level_zero(5);
    params->set_use_implied_bounds(use_implied_bounds);
    params->set_max_all_diff_cut_size(0);

    auto* sat_solver = m.GetOrCreate<SatSolver>();
    auto* implied_bounds = m.GetOrCreate<ImpliedBounds>();

    std::vector<IntegerVariable> x_vars;
    std::vector<IntegerVariable> z_vars;
    for (int i = 0; i < 3; ++i) {
      const BooleanVariable b = sat_solver->NewBooleanVariable();
      const IntegerVariable z =
          CreateNewIntegerVariableFromLiteral(Literal(b, true), &m);
      const IntegerVariable x = m.Add(NewIntegerVariable(0, 500000));
      implied_bounds->Add(Literal(b, true), IntegerLiteral::GreaterOrEqual(
                                                x, IntegerValue(25000)));
      implied_bounds->Add(Literal(b, false), IntegerLiteral::LowerOrEqual(
                                                 x, IntegerValue(100000)));
      x_vars.push_back(x);
      z_vars.push_back(z);
    }
    const IntegerVariable s = m.Add(NewIntegerVariable(0, 500000));
    const IntegerVariable obj = m.Add(NewIntegerVariable(0, 300));

    std::vector<IntegerVariable> lp_vars = {x_vars[0], x_vars[1], x_vars[2], s,
                                            z_vars[0], z_vars[1], z_vars[2]};
    std::sort(lp_vars.begin(), lp_vars.end());
    LinearProgrammingConstraint* lp =
        new LinearProgrammingConstraint(&m, lp_vars);
    m.TakeOwnership(lp);

    // Minimize 100*(z0 + z1 + z2) subject to x_i <= 100000 + 400000*z_i and
    // the ranged demand constraint 850000 <= x0 + x1 + x2 - s <= 1500000.
    // The LP relaxation sets x = (500000, 250000, 100000), z = (1, 0.375, 0),
    // s = 0 with objective 137.5, whereas at least two z_i must be 1 in any
    // integer solution (objective 200).
    for (int i = 0; i < 3; ++i) {
      LinearConstraintBuilder ub_ct(kMinIntegerValue, IntegerValue(100000));
      ub_ct.AddTerm(x_vars[i], IntegerValue(1));
      ub_ct.AddTerm(z_vars[i], IntegerValue(-400000));
      lp->AddLinearConstraint(ub_ct.Build());
    }
    LinearConstraintBuilder demand_ct(IntegerValue(850000),
                                      IntegerValue(1500000));
    demand_ct.AddTerm(x_vars[0], IntegerValue(1));
    demand_ct.AddTerm(x_vars[1], IntegerValue(1));
    demand_ct.AddTerm(x_vars[2], IntegerValue(1));
    demand_ct.AddTerm(s, IntegerValue(-1));
    lp->AddLinearConstraint(demand_ct.Build());

    for (int i = 0; i < 3; ++i) {
      lp->SetObjectiveCoefficient(z_vars[i], IntegerValue(100));
    }
    lp->SetMainObjectiveVariable(obj);

    lp->RegisterWith(&m);
    for (int round = 0; round < 5; ++round) {
      CHECK(sat_solver->Propagate());
    }
    return m.GetOrCreate<IntegerTrail>()->LowerBound(obj);
  };

  EXPECT_EQ(solve_root_lb(/*cut_level=*/0), IntegerValue(138));
  EXPECT_EQ(solve_root_lb(/*cut_level=*/1, /*use_implied_bounds=*/false),
            IntegerValue(200));
  EXPECT_EQ(solve_root_lb(/*cut_level=*/1, /*use_implied_bounds=*/true),
            IntegerValue(200));
}

TEST(LinearProgrammingConstraintTest,
     ExactLpReasonAbortsCleanlyWhenObjectiveMergeOverflows) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  const IntegerVariable y = m.Add(NewIntegerVariable(0, 10'000));
  const IntegerVariable w = m.Add(NewIntegerVariable(0, 10'000));
  const IntegerVariable u = m.Add(NewIntegerVariable(0, 1));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {y, w, u});
  m.TakeOwnership(lp);

  // Optimal LP solution for min(w) s.t. -10752*y + 3072*w + u >= 2 is u = 1,
  // y = 0, w = 1/3072 with dual 1/3072 = (1/3) * 2^-10. At obj_scale = 2^61,
  // col y has scaled coefficient 10752 / 3072 = 3.5, so sv[y] ≈ 3.5 * 2^61
  // fits below kMaxIntegerValue, while merging +obj_scale = 2^61 on y (from
  // NegationOf(y)) into sv[y] gives ~4.5 * 2^61 > kMaxIntegerValue,
  // overflowing int64_t and aborting cleanly (returning true without
  // propagating the conflict w <= -y).
  constexpr IntegerValue kTrivialUb(100'000'000'000'000LL);
  LinearConstraintBuilder ct0(IntegerValue(2), kTrivialUb);
  ct0.AddTerm(y, IntegerValue(-10752));
  ct0.AddTerm(w, IntegerValue(3072));
  ct0.AddTerm(u, IntegerValue(1));
  lp->AddLinearConstraint(ct0.Build());

  lp->SetObjectiveCoefficient(w, IntegerValue(1));
  lp->SetMainObjectiveVariable(NegationOf(y));

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(NegationOf(y)),
            IntegerValue(-10'000));
}

TEST(LinearProgrammingConstraintTest,
     CutSucceedsWhenAggregatedRowRhsExceedsInt64) {
  struct RootResult {
    IntegerValue lower_bound;
    int64_t num_cut_overflows = 0;
  };
  auto solve_root_lb = [](int cut_level) -> RootResult {
    Model m;
    auto* params = m.GetOrCreate<SatParameters>();
    params->set_add_lp_constraints_lazily(false);
    params->set_linearization_level(10);
    params->set_cut_level(cut_level);
    params->set_max_cut_rounds_at_level_zero(5);

    constexpr int64_t kShift = int64_t{1} << 48;
    constexpr int64_t kUnit = int64_t{1} << 12;
    constexpr int64_t kBigCoeff = 5 * kUnit;  // kBigCoeff * kShift = 5 * 2^60.
    constexpr int64_t kSlackCoeff = 3 * kUnit + 1;  // Odd so row GCD is 1.
    const IntegerVariable x0 = m.Add(NewIntegerVariable(kShift, kShift + 1));
    const IntegerVariable x1 = m.Add(NewIntegerVariable(kShift, kShift + 1));
    const IntegerVariable z0 = m.Add(NewIntegerVariable(0, 1));
    const IntegerVariable z1 = m.Add(NewIntegerVariable(0, 1));
    const IntegerVariable z2 = m.Add(NewIntegerVariable(0, 1));
    const IntegerVariable s = m.Add(NewIntegerVariable(0, 10));
    const IntegerVariable obj = m.Add(NewIntegerVariable(0, 300));

    LinearProgrammingConstraint* lp =
        new LinearProgrammingConstraint(&m, {x0, x1, z0, z1, z2, s});
    m.TakeOwnership(lp);

    // Minimize 100*(z0 + z1 + z2). At the LP optimum x0 = x1 = 2^48,
    // z0 + z1 + z2 = 11/8 (objective 137.5), and s = 45056 / 12289. Any
    // positive integer combination of both rows has RHS >= 10 * 2^60 - 11 *
    // 2^12 > kint64max. Keeping the RHS in absl::int128 lets exact LP
    // propagation prove ceil(137.5) = 138 without cuts, and lets MIR rounding
    // derive the cut z0 + z1 + z2 >= 2, raising the root bound to 200 with zero
    // cut overflows.
    LinearConstraintBuilder ct0(kMinIntegerValue,
                                IntegerValue(kBigCoeff * kShift));
    ct0.AddTerm(x0, IntegerValue(kBigCoeff));
    ct0.AddTerm(z0, IntegerValue(-8 * kUnit));
    ct0.AddTerm(z1, IntegerValue(-8 * kUnit));
    ct0.AddTerm(s, IntegerValue(kSlackCoeff));
    lp->AddLinearConstraint(ct0.Build());

    LinearConstraintBuilder ct1(kMinIntegerValue,
                                IntegerValue(kBigCoeff * kShift - 11 * kUnit));
    ct1.AddTerm(x1, IntegerValue(kBigCoeff));
    ct1.AddTerm(z2, IntegerValue(-8 * kUnit));
    ct1.AddTerm(s, IntegerValue(-kSlackCoeff));
    lp->AddLinearConstraint(ct1.Build());

    lp->SetObjectiveCoefficient(z0, IntegerValue(100));
    lp->SetObjectiveCoefficient(z1, IntegerValue(100));
    lp->SetObjectiveCoefficient(z2, IntegerValue(100));
    lp->SetMainObjectiveVariable(obj);

    lp->RegisterWith(&m);
    auto* sat_solver = m.GetOrCreate<SatSolver>();
    for (int round = 0; round < 5; ++round) {
      CHECK(sat_solver->Propagate());
      CHECK(lp->Propagate());
    }
    return {.lower_bound = m.GetOrCreate<IntegerTrail>()->LowerBound(obj),
            .num_cut_overflows = lp->num_cut_overflows()};
  };

  const RootResult no_cuts = solve_root_lb(/*cut_level=*/0);
  EXPECT_EQ(no_cuts.lower_bound, IntegerValue(138));
  EXPECT_EQ(no_cuts.num_cut_overflows, 0);

  const RootResult with_cuts = solve_root_lb(/*cut_level=*/1);
  EXPECT_EQ(with_cuts.lower_bound, IntegerValue(200));
  EXPECT_EQ(with_cuts.num_cut_overflows, 0);
}

TEST(LinearProgrammingConstraintTest, ExactLpReasonHandlesInt128Rhs) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  constexpr int64_t kBigShift = 100'000'000'000'000'000LL;  // 10^17.
  const IntegerVariable x0 =
      m.Add(NewIntegerVariable(kBigShift, kBigShift + 10));
  const IntegerVariable y = m.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable z = m.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable w = m.Add(NewIntegerVariable(-1000, 1000));
  const IntegerVariable obj =
      m.Add(NewIntegerVariable(-30 * kBigShift, 30 * kBigShift));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, {x0, y, z, w});
  m.TakeOwnership(lp);

  // Optimal duals are (1/11, 1/13) with x0 = kBigShift + 10 and obj =
  // -20*x0 + y + z >= -20*(kBigShift + 10) + 210 = -20*kBigShift + 10.
  // The unscaled RHS is ~10^17 so any obj_scale > ~90 makes the final signed
  // RHS exceed int64_t; keeping the RHS in absl::int128 allows high scaling
  // precision so the residual on w does not degrade the bound.
  LinearConstraintBuilder ct0(IntegerValue(-11 * kBigShift + 1100),
                              kMaxIntegerValue);
  ct0.AddTerm(x0, IntegerValue(-11));
  ct0.AddTerm(y, IntegerValue(11));
  ct0.AddTerm(w, IntegerValue(1'100'000));
  lp->AddLinearConstraint(ct0.Build());

  LinearConstraintBuilder ct1(IntegerValue(1300), kMaxIntegerValue);
  ct1.AddTerm(z, IntegerValue(13));
  ct1.AddTerm(w, IntegerValue(-1'300'000));
  lp->AddLinearConstraint(ct1.Build());

  lp->SetObjectiveCoefficient(x0, IntegerValue(-20));
  lp->SetObjectiveCoefficient(y, IntegerValue(1));
  lp->SetObjectiveCoefficient(z, IntegerValue(1));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(obj),
            IntegerValue(-20 * kBigShift + 10));
}

TEST(LinearProgrammingConstraintTest, ScaleMultipliersUsesPerColumnBound) {
  Model m;
  m.Add(NewSatParameters("add_lp_constraints_lazily:false,cut_level:0"));

  constexpr int kNumDisjoint = 500;
  constexpr int64_t kBigCoeff = 100'000'000'000'000LL;  // 10^14.
  std::vector<IntegerVariable> lp_vars;
  std::vector<IntegerVariable> a_vars;
  std::vector<IntegerVariable> y_vars;
  for (int i = 0; i < kNumDisjoint; ++i) {
    a_vars.push_back(m.Add(NewIntegerVariable(0, 1)));
    y_vars.push_back(m.Add(NewIntegerVariable(0, 10)));
    lp_vars.push_back(a_vars.back());
    lp_vars.push_back(y_vars.back());
  }
  const IntegerVariable y_w = m.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable z_w = m.Add(NewIntegerVariable(0, 1000));
  const IntegerVariable w = m.Add(NewIntegerVariable(-100, 100));
  lp_vars.push_back(y_w);
  lp_vars.push_back(z_w);
  lp_vars.push_back(w);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 10'000));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);

  // Each of the 500 active rows puts kBigCoeff on a disjoint variable a_i,
  // forcing a_i = 0, y_i = 1 with dual 1/11. A global row-norm sum would cap
  // obj_scale <= 2^10 (losing ~97 points to the residual on w), whereas the
  // per-column bound allows obj_scale ~ 2^19 and recovers the exact bound 700.
  for (int i = 0; i < kNumDisjoint; ++i) {
    LinearConstraintBuilder ct(IntegerValue(11), kMaxIntegerValue);
    ct.AddTerm(a_vars[i], IntegerValue(-kBigCoeff));
    ct.AddTerm(y_vars[i], IntegerValue(11));
    lp->AddLinearConstraint(ct.Build());
    lp->SetObjectiveCoefficient(y_vars[i], IntegerValue(1));
  }

  LinearConstraintBuilder ct_w0(IntegerValue(1100), kMaxIntegerValue);
  ct_w0.AddTerm(y_w, IntegerValue(11));
  ct_w0.AddTerm(w, IntegerValue(11'000));
  lp->AddLinearConstraint(ct_w0.Build());

  LinearConstraintBuilder ct_w1(IntegerValue(1300), kMaxIntegerValue);
  ct_w1.AddTerm(z_w, IntegerValue(13));
  ct_w1.AddTerm(w, IntegerValue(-13'000));
  lp->AddLinearConstraint(ct_w1.Build());

  lp->SetObjectiveCoefficient(y_w, IntegerValue(1));
  lp->SetObjectiveCoefficient(z_w, IntegerValue(1));
  lp->SetMainObjectiveVariable(obj);

  lp->RegisterWith(&m);
  EXPECT_TRUE(lp->Propagate());
  EXPECT_EQ(m.GetOrCreate<IntegerTrail>()->LowerBound(obj),
            IntegerValue(kNumDisjoint + 200));
}

TEST(LinearProgrammingConstraintTest,
     ContinuousVariableAllowsRoundedSolutionExploitation) {
  CpModelProto proto;
  auto* y_proto = proto.add_variables();
  y_proto->add_domain(0);
  y_proto->add_domain(1);
  auto* x_proto = proto.add_variables();
  x_proto->add_domain(0);
  x_proto->add_domain(10000);
  auto* lin = proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(1);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_domain(4);
  lin->add_domain(7);
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(2);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x_cont = mapping->Integer(1);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 20000));
  m.GetOrCreate<ContinuousVariables>()->MarkContinuous(x_cont);

  std::vector<IntegerVariable> lp_vars = {y, x_cont};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  LinearConstraintBuilder ct(IntegerValue(4), IntegerValue(7));
  ct.AddTerm(y, IntegerValue(1));
  ct.AddTerm(x_cont, IntegerValue(2));
  lp->AddLinearConstraint(ct.Build());
  lp->SetObjectiveCoefficient(x_cont, IntegerValue(2));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  EXPECT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(y), 1.0, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x_cont), 1.5, 1e-6);
  EXPECT_TRUE(lp->SolutionIsInteger());
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousVariableInfeasibleRoundingPushesIncompleteSolution) {
  CpModelProto proto;
  auto* y_proto = proto.add_variables();
  y_proto->add_domain(0);
  y_proto->add_domain(1);
  auto* x1_proto = proto.add_variables();
  x1_proto->add_domain(0);
  x1_proto->add_domain(10000);
  auto* x2_proto = proto.add_variables();
  x2_proto->add_domain(0);
  x2_proto->add_domain(10000);
  // 3*y + 2*x1 - 2*x2 == 5 with min 100*y + 2*x1 + 10*x2 has LP optimum
  // (0, 2.5, 0) where y is integer but 2*x1 - 2*x2 == 5 has no integer
  // completion by parity (whereas (1, 1, 0) is feasible).
  auto* lin = proto.add_constraints()->mutable_linear();
  lin->add_vars(0);
  lin->add_coeffs(3);
  lin->add_vars(1);
  lin->add_coeffs(2);
  lin->add_vars(2);
  lin->add_coeffs(-2);
  lin->add_domain(5);
  lin->add_domain(5);
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(100);
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(2);
  proto.mutable_objective()->add_vars(2);
  proto.mutable_objective()->add_coeffs(10);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  auto* incomplete_solutions = m.GetOrCreate<SharedIncompleteSolutionManager>();
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1_cont = mapping->Integer(1);
  const IntegerVariable x2_cont = mapping->Integer(2);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 1000000));
  auto* continuous = m.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1_cont);
  continuous->MarkContinuous(x2_cont);

  std::vector<IntegerVariable> lp_vars = {y, x1_cont, x2_cont};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  LinearConstraintBuilder ct(IntegerValue(5), IntegerValue(5));
  ct.AddTerm(y, IntegerValue(3));
  ct.AddTerm(x1_cont, IntegerValue(2));
  ct.AddTerm(x2_cont, IntegerValue(-2));
  lp->AddLinearConstraint(ct.Build());
  lp->SetObjectiveCoefficient(y, IntegerValue(100));
  lp->SetObjectiveCoefficient(x1_cont, IntegerValue(2));
  lp->SetObjectiveCoefficient(x2_cont, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  EXPECT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(y), 0.0, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x1_cont), 2.5, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x2_cont), 0.0, 1e-6);
  EXPECT_TRUE(lp->SolutionIsInteger());
  EXPECT_FALSE(response_manager->HasFeasibleSolution());
  ASSERT_TRUE(incomplete_solutions->HasSolution());
  const std::vector<double> incomplete = incomplete_solutions->PopLast();
  ASSERT_EQ(incomplete.size(), 3);
  EXPECT_DOUBLE_EQ(incomplete[0], 0.0);
  EXPECT_TRUE(std::isinf(incomplete[1]));
  EXPECT_TRUE(std::isinf(incomplete[2]));

  // Once a feasible solution already exists, discrete-only incomplete solutions
  // should no longer be pushed into SharedIncompleteSolutionManager.
  response_manager->NewSolution({1, 1, 0}, "init", /*model=*/nullptr);
  ASSERT_TRUE(response_manager->HasFeasibleSolution());
  ASSERT_TRUE(lp->Propagate());
  EXPECT_FALSE(incomplete_solutions->HasSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousLpCompletionTightensInequalityAndFindsSolution) {
  CpModelProto proto;
  auto* y_proto = proto.add_variables();
  y_proto->add_domain(0);
  y_proto->add_domain(1);
  auto* x1_proto = proto.add_variables();
  x1_proto->add_domain(0);
  x1_proto->add_domain(1000);
  auto* x2_proto = proto.add_variables();
  x2_proto->add_domain(0);
  x2_proto->add_domain(1000);
  // y + 2*x1 >= 4 (coprime coeffs) -> with y = 1, LP gives x1 = 1.5.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_domain(4);
    lin->add_domain(100000);
  }
  // 3*x2 - 2*x1 >= -3 (coprime coeffs) -> at x1 = 1.5, x2 = 0; basic rounding
  // (x1=2, x2=0) gives -4 < -3 (infeasible). Inward margin pushes x1 >= 2 and
  // 3*x2 - 2*x1 >= -0.5, yielding a feasible completion (y=1, x1=2, x2=1).
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(3);
    lin->add_vars(1);
    lin->add_coeffs(-2);
    lin->add_domain(-3);
    lin->add_domain(100000);
  }
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_vars(2);
  proto.mutable_objective()->add_coeffs(10);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 100000));
  auto* continuous = m.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  std::vector<IntegerVariable> lp_vars = {y, x1, x2};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  {
    LinearConstraintBuilder ct(IntegerValue(4), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(1));
    ct.AddTerm(x1, IntegerValue(2));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(-3), kMaxIntegerValue);
    ct.AddTerm(x2, IntegerValue(3));
    ct.AddTerm(x1, IntegerValue(-2));
    lp->AddLinearConstraint(ct.Build());
  }
  lp->SetObjectiveCoefficient(x1, IntegerValue(1));
  lp->SetObjectiveCoefficient(x2, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(y), 1.0, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x1), 1.5, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x2), 0.0, 1e-6);
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousLpCompletionFallsBackAndRestoresStateOnDualUnbounded) {
  CpModelProto proto;
  auto* y_proto = proto.add_variables();
  y_proto->add_domain(0);
  y_proto->add_domain(1);
  auto* x1_proto = proto.add_variables();
  x1_proto->add_domain(0);
  x1_proto->add_domain(100);
  auto* x2_proto = proto.add_variables();
  x2_proto->add_domain(0);
  x2_proto->add_domain(100);
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_domain(4);
    lin->add_domain(1000);
  }
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(3);
    lin->add_vars(1);
    lin->add_coeffs(-2);
    lin->add_domain(-3);
    lin->add_domain(1000);
  }
  // 2*x1 + x2 <= 5 -> inward margin 1.5 tightens to 2*x1 + x2 <= 3.5, which
  // conflicts with 1-term tightened x1 >= 2 and triggers Pass 1 infeasibility
  // -> Pass 2 retry without touching main LP state.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_vars(2);
    lin->add_coeffs(1);
    lin->add_domain(-1000);
    lin->add_domain(5);
  }
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_vars(2);
  proto.mutable_objective()->add_coeffs(10);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 10000));
  auto* continuous = m.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  std::vector<IntegerVariable> lp_vars = {y, x1, x2};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  {
    LinearConstraintBuilder ct(IntegerValue(4), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(1));
    ct.AddTerm(x1, IntegerValue(2));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(-3), kMaxIntegerValue);
    ct.AddTerm(x2, IntegerValue(3));
    ct.AddTerm(x1, IntegerValue(-2));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(kMinIntegerValue, IntegerValue(5));
    ct.AddTerm(x1, IntegerValue(2));
    ct.AddTerm(x2, IntegerValue(1));
    lp->AddLinearConstraint(ct.Build());
  }
  lp->SetObjectiveCoefficient(x1, IntegerValue(1));
  lp->SetObjectiveCoefficient(x2, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(x1), 1.5, 1e-6);
  // Pass 2 restores exact bounds after Pass 1 hits DUAL_UNBOUNDED, and
  // rounding repair fixes (2, 0) -> (2, 1) without mutating main LP state.
  EXPECT_TRUE(response_manager->HasFeasibleSolution());

  auto* integer_trail = m.GetOrCreate<IntegerTrail>();
  ASSERT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(x1, IntegerValue(2)), {}, {}));
  ASSERT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(x2, IntegerValue(1)), {}, {}));
  ASSERT_TRUE(lp->Propagate());
  EXPECT_NEAR(lp->GetSolutionValue(x1), 2.0, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x2), 1.0, 1e-6);
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousLpCompletionWorksWhenAllLpVarsAreContinuous) {
  CpModelProto proto;
  auto* x1_proto = proto.add_variables();
  x1_proto->add_domain(0);
  x1_proto->add_domain(1000);
  auto* x2_proto = proto.add_variables();
  x2_proto->add_domain(0);
  x2_proto->add_domain(1000);
  // 2*x1 - x2 >= 3 (coprime coeffs) -> LP gives x1 = 1.5, x2 = 0.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(2);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(3);
    lin->add_domain(100000);
  }
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(1);
    lin->add_coeffs(3);
    lin->add_vars(0);
    lin->add_coeffs(-2);
    lin->add_domain(-3);
    lin->add_domain(100000);
  }
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(10);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(false);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable x1 = mapping->Integer(0);
  const IntegerVariable x2 = mapping->Integer(1);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 100000));
  auto* continuous = m.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  std::vector<IntegerVariable> lp_vars = {x1, x2};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  {
    LinearConstraintBuilder ct(IntegerValue(3), kMaxIntegerValue);
    ct.AddTerm(x1, IntegerValue(2));
    ct.AddTerm(x2, IntegerValue(-1));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(-3), kMaxIntegerValue);
    ct.AddTerm(x2, IntegerValue(3));
    ct.AddTerm(x1, IntegerValue(-2));
    lp->AddLinearConstraint(ct.Build());
  }
  lp->SetObjectiveCoefficient(x1, IntegerValue(1));
  lp->SetObjectiveCoefficient(x2, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_NEAR(lp->GetSolutionValue(x1), 1.5, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x2), 0.0, 1e-6);
  EXPECT_FALSE(lp->SolutionIsInteger());
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousLpCompletionUsesLazyNonDeletableConstraintsInManager) {
  CpModelProto proto;
  auto* y_proto = proto.add_variables();
  y_proto->add_domain(0);
  y_proto->add_domain(1);
  auto* x1_proto = proto.add_variables();
  x1_proto->add_domain(0);
  x1_proto->add_domain(1000);
  auto* x2_proto = proto.add_variables();
  x2_proto->add_domain(0);
  x2_proto->add_domain(1000);
  // Constraint 0: y + 2*x1 >= 4 (violated at 0 -> added to LP on round 1).
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(2);
    lin->add_domain(4);
    lin->add_domain(100000);
  }
  // Constraint 1: x2 - x1 >= -1 (satisfied at 0 -> stays lazy in
  // constraint_manager_ during round 1; basic rounding (y=1, x1=2, x2=0)
  // violates it, while lp_complete includes all non-deletable constraints).
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(2);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(-1);
    lin->add_domain(100000);
  }
  proto.mutable_objective()->add_vars(1);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_vars(2);
  proto.mutable_objective()->add_coeffs(10);

  Model m;
  auto* params = m.GetOrCreate<SatParameters>();
  params->set_linearization_level(2);
  params->set_add_lp_constraints_lazily(true);
  params->set_max_cut_rounds_at_level_zero(1);
  params->set_cut_level(0);
  auto* response_manager = m.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &m);
  const auto* mapping = m.Get<CpModelMapping>();
  const IntegerVariable y = mapping->Integer(0);
  const IntegerVariable x1 = mapping->Integer(1);
  const IntegerVariable x2 = mapping->Integer(2);
  const IntegerVariable obj = m.Add(NewIntegerVariable(0, 100000));
  auto* continuous = m.GetOrCreate<ContinuousVariables>();
  continuous->MarkContinuous(x1);
  continuous->MarkContinuous(x2);

  std::vector<IntegerVariable> lp_vars = {y, x1, x2};
  std::sort(lp_vars.begin(), lp_vars.end());
  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&m, lp_vars);
  m.TakeOwnership(lp);
  {
    LinearConstraintBuilder ct(IntegerValue(4), kMaxIntegerValue);
    ct.AddTerm(y, IntegerValue(1));
    ct.AddTerm(x1, IntegerValue(2));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(-1), kMaxIntegerValue);
    ct.AddTerm(x2, IntegerValue(1));
    ct.AddTerm(x1, IntegerValue(-1));
    lp->AddLinearConstraint(ct.Build());
  }
  lp->SetObjectiveCoefficient(x1, IntegerValue(1));
  lp->SetObjectiveCoefficient(x2, IntegerValue(10));
  lp->SetMainObjectiveVariable(obj);
  lp->RegisterWith(&m);

  ASSERT_TRUE(lp->Propagate());
  ASSERT_TRUE(lp->HasSolution());
  EXPECT_EQ(lp->constraint_manager().LpConstraints().size(), 1);
  EXPECT_EQ(lp->constraint_manager().AllConstraints().size(), 2);
  EXPECT_NEAR(lp->GetSolutionValue(x1), 1.5, 1e-6);
  EXPECT_NEAR(lp->GetSolutionValue(x2), 0.0, 1e-6);
  EXPECT_TRUE(response_manager->HasFeasibleSolution());
}

TEST(LinearProgrammingConstraintTest,
     ContinuousLpCompletionHandlesSymmetryOrbits) {
  // End-to-end solve with symmetric discrete variables (folded by LpSymmetrizer
  // so mirror_lp_variable_ assigns orbit columns >= integer_variables_.size())
  // and continuous variables.
  CpModelProto proto;
  for (int i = 0; i < 4; ++i) {
    auto* b = proto.add_variables();
    b->add_domain(0);
    b->add_domain(1);
  }
  for (int i = 0; i < 2; ++i) {
    auto* x = proto.add_variables();
    x->add_domain(0);
    x->add_domain(10000);
  }
  // b0 + b1 + b2 + b3 >= 2.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    for (int i = 0; i < 4; ++i) {
      lin->add_vars(i);
      lin->add_coeffs(1);
    }
    lin->add_domain(2);
    lin->add_domain(4);
  }
  // 2*x0 + 2*x1 + sum(b_i) >= 7.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    for (int i = 0; i < 4; ++i) {
      lin->add_vars(i);
      lin->add_coeffs(1);
    }
    lin->add_vars(4);
    lin->add_coeffs(2);
    lin->add_vars(5);
    lin->add_coeffs(2);
    lin->add_domain(7);
    lin->add_domain(100000);
  }
  // Enforced constraints on each symmetric boolean b_i => x0 + x1 >= 10.
  for (int i = 0; i < 4; ++i) {
    auto* ct = proto.add_constraints();
    ct->add_enforcement_literal(i);
    auto* lin = ct->mutable_linear();
    lin->add_vars(4);
    lin->add_coeffs(1);
    lin->add_vars(5);
    lin->add_coeffs(1);
    lin->add_domain(10);
    lin->add_domain(100000);
  }
  proto.mutable_objective()->add_vars(4);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_vars(5);
  proto.mutable_objective()->add_coeffs(1);

  SatParameters params;
  params.set_num_workers(1);
  params.set_linearization_level(2);
  params.set_cp_model_presolve(false);
  params.set_symmetry_level(2);
  params.set_use_symmetry_in_lp(true);
  const CpSolverResponse response = SolveWithParameters(proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_DOUBLE_EQ(response.objective_value(), 10.0);
}

TEST(LinearProgrammingConstraintTest, DynamicVsFixedRootCutRounds) {
  auto count_rounds = [](int min_rounds, int max_rounds) {
    Model m;
    auto* params = m.GetOrCreate<SatParameters>();
    params->set_add_lp_constraints_lazily(false);
    params->set_linearization_level(10);
    params->set_cut_level(1);
    params->set_min_cut_rounds_at_level_zero(min_rounds);
    params->set_max_cut_rounds_at_level_zero(max_rounds);
    params->set_add_mir_cuts(false);
    params->set_add_cg_cuts(false);
    params->set_add_zero_half_cuts(false);
    params->set_add_flow_path_cuts(false);
    params->set_add_objective_cut(false);

    const IntegerVariable x = m.Add(NewIntegerVariable(0, 10));
    std::vector<IntegerVariable> lp_vars = {x};
    std::vector<IntegerVariable> ys;
    std::vector<IntegerVariable> zs;
    for (int i = 0; i < 10; ++i) {
      ys.push_back(m.Add(NewIntegerVariable(0, 10)));
      zs.push_back(m.Add(NewIntegerVariable(0, 10)));
      lp_vars.push_back(ys.back());
      lp_vars.push_back(zs.back());
    }
    const IntegerVariable obj = m.Add(NewIntegerVariable(0, 100));

    LinearProgrammingConstraint* lp =
        new LinearProgrammingConstraint(&m, lp_vars);
    m.TakeOwnership(lp);
    lp->SetObjectiveCoefficient(x, IntegerValue(1));
    lp->SetMainObjectiveVariable(obj);

    // Emit a new violated 2-variable cut each round that does not improve the
    // objective (min x = 0 stays unchanged).
    int num_calls = 0;
    CutGenerator generator;
    generator.vars = lp_vars;
    generator.generate_cuts = [&](LinearConstraintManager* manager) {
      const int idx = num_calls++;
      if (idx < ys.size()) {
        LinearConstraintBuilder ct(IntegerValue(1), kMaxIntegerValue);
        ct.AddTerm(ys[idx], IntegerValue(1));
        ct.AddTerm(zs[idx], IntegerValue(1));
        manager->AddCut(ct.Build(), "test_stall_cut");
      }
      return true;
    };
    lp->AddCutGenerator(std::move(generator));
    lp->RegisterWith(&m);

    EXPECT_TRUE(lp->Propagate());
    return num_calls;
  };

  // Fixed rounds (min == max): runs all 5 rounds despite zero objective gain.
  EXPECT_EQ(count_rounds(/*min_rounds=*/5, /*max_rounds=*/5), 5);
  // Fixed 1 round (min == max == 1): runs exactly 1 round.
  EXPECT_EQ(count_rounds(/*min_rounds=*/1, /*max_rounds=*/1), 1);
  // Dynamic rounds (min < max): stops early after 2 initial stall rounds.
  EXPECT_EQ(count_rounds(/*min_rounds=*/1, /*max_rounds=*/10), 2);
}

TEST(LinearProgrammingConstraintTest,
     PreprocessCutStopsWhenUpdateConstraintLbInvertsRow) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_add_lp_constraints_lazily(false);
  params->set_linearization_level(10);
  params->set_cut_level(1);
  params->set_add_cg_cuts(true);
  params->set_add_mir_cuts(false);
  params->set_add_zero_half_cuts(false);
  params->set_add_flow_path_cuts(false);
  params->set_add_objective_cut(false);

  const IntegerVariable z = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable y = model.Add(NewIntegerVariable(3, 4));
  const IntegerVariable a = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable c = model.Add(NewIntegerVariable(0, 1));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&model, {z, x, y, a, c});
  model.TakeOwnership(lp);

  // Unique LP optimum is (z, x, y, a, c) = (1, 0, 3, 2/3, 16/17), with row 0
  // tight at ub = 4. Variable `a` has a higher CG score than `c`, so its row
  // 2 * row0 - row1 runs first: 2*(1 - x) + 2*(y - 3) + 3*(1 - a) + 2*slack_0
  // == 3. PreprocessCut() fixes x >= 1 and y <= 3 via reachability and then
  // calls UpdateConstraintLb(0, 4), raising row 0's lower bound to 5 > 4 via
  // derived bounds. If AddCGCuts() fails to stop immediately, row 2's cut
  // row2 - 8 * row0 reads row 0 with lb = 5 > ub = 4 (yielding 17*c +
  // 8*slack_0 == 8) and tightens c <= 0.
  {
    LinearConstraintBuilder ct(IntegerValue(3), IntegerValue(4));
    ct.AddTerm(z, IntegerValue(1));
    ct.AddTerm(x, IntegerValue(2));
    ct.AddTerm(y, IntegerValue(1));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(4), IntegerValue(4));
    ct.AddTerm(z, IntegerValue(2));
    ct.AddTerm(x, IntegerValue(6));
    ct.AddTerm(a, IntegerValue(3));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(24), IntegerValue(24));
    ct.AddTerm(z, IntegerValue(8));
    ct.AddTerm(x, IntegerValue(16));
    ct.AddTerm(c, IntegerValue(17));
    lp->AddLinearConstraint(ct.Build());
  }
  const IntegerVariable obj = model.Add(NewIntegerVariable(-100, 100));
  lp->SetObjectiveCoefficient(z, IntegerValue(-1));
  lp->SetObjectiveCoefficient(x, IntegerValue(10));
  lp->SetObjectiveCoefficient(a, IntegerValue(1));
  lp->SetObjectiveCoefficient(c, IntegerValue(1));
  lp->SetMainObjectiveVariable(obj);

  int num_cut_generator_calls = 0;
  CutGenerator generator;
  generator.vars = {z, x, y, a, c};
  generator.generate_cuts = [&](LinearConstraintManager*) {
    ++num_cut_generator_calls;
    return true;
  };
  lp->AddCutGenerator(std::move(generator));
  lp->RegisterWith(&model);

  EXPECT_FALSE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_EQ(num_cut_generator_calls, 0);
  const auto* integer_trail = model.Get<IntegerTrail>();
  EXPECT_EQ(integer_trail->LevelZeroUpperBound(c), IntegerValue(1));
  const LinearConstraint& row0 =
      lp->constraint_manager()
          .AllConstraints()[lp->constraint_manager().LpConstraints()[0]]
          .constraint;
  EXPECT_EQ(row0.lb, IntegerValue(5));
  EXPECT_EQ(row0.ub, IntegerValue(4));
}

TEST(LinearProgrammingConstraintTest,
     PreprocessCutStopsWhenUpdateConstraintUbInvertsRow) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_add_lp_constraints_lazily(false);
  params->set_linearization_level(10);
  params->set_cut_level(1);
  params->set_add_cg_cuts(true);
  params->set_add_mir_cuts(false);
  params->set_add_zero_half_cuts(false);
  params->set_add_flow_path_cuts(false);
  params->set_add_objective_cut(false);

  const IntegerVariable z = model.Add(NewIntegerVariable(0, 2));
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable a = model.Add(NewIntegerVariable(0, 1));
  const IntegerVariable c = model.Add(NewIntegerVariable(0, 1));

  LinearProgrammingConstraint* lp =
      new LinearProgrammingConstraint(&model, {z, x, y, a, c});
  model.TakeOwnership(lp);

  // Mirror of the test above under complementation of every variable. The LP
  // optimum is (z, x, y, a, c) = (1, 1, 1, 1/3, 1/17) with row 0 tight at
  // lb = 4. The CG row -2 * row0 + row1 fixes x <= 0 and y >= 1 and calls
  // UpdateConstraintUb(0, 4), dropping row 0's upper bound to 3 < 4.
  {
    LinearConstraintBuilder ct(IntegerValue(4), IntegerValue(5));
    ct.AddTerm(z, IntegerValue(1));
    ct.AddTerm(x, IntegerValue(2));
    ct.AddTerm(y, IntegerValue(1));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(9), IntegerValue(9));
    ct.AddTerm(z, IntegerValue(2));
    ct.AddTerm(x, IntegerValue(6));
    ct.AddTerm(a, IntegerValue(3));
    lp->AddLinearConstraint(ct.Build());
  }
  {
    LinearConstraintBuilder ct(IntegerValue(25), IntegerValue(25));
    ct.AddTerm(z, IntegerValue(8));
    ct.AddTerm(x, IntegerValue(16));
    ct.AddTerm(c, IntegerValue(17));
    lp->AddLinearConstraint(ct.Build());
  }
  const IntegerVariable obj = model.Add(NewIntegerVariable(-100, 100));
  lp->SetObjectiveCoefficient(z, IntegerValue(1));
  lp->SetObjectiveCoefficient(x, IntegerValue(-10));
  lp->SetObjectiveCoefficient(a, IntegerValue(-1));
  lp->SetObjectiveCoefficient(c, IntegerValue(-1));
  lp->SetMainObjectiveVariable(obj);

  int num_cut_generator_calls = 0;
  CutGenerator generator;
  generator.vars = {z, x, y, a, c};
  generator.generate_cuts = [&](LinearConstraintManager*) {
    ++num_cut_generator_calls;
    return true;
  };
  lp->AddCutGenerator(std::move(generator));
  lp->RegisterWith(&model);

  EXPECT_FALSE(model.GetOrCreate<SatSolver>()->Propagate());
  EXPECT_EQ(num_cut_generator_calls, 0);
  const auto* integer_trail = model.Get<IntegerTrail>();
  EXPECT_EQ(integer_trail->LevelZeroLowerBound(c), IntegerValue(0));
  const LinearConstraint& row0 =
      lp->constraint_manager()
          .AllConstraints()[lp->constraint_manager().LpConstraints()[0]]
          .constraint;
  EXPECT_EQ(row0.lb, IntegerValue(4));
  EXPECT_EQ(row0.ub, IntegerValue(3));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
