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

#include "ortools/sat/shaving_search.h"

#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// Helper: IntegerLiteral::LowerOrEqual(v, b) is stored canonically as
// GreaterOrEqual(NegationOf(v), -b). Recover v.
IntegerVariable ShavedVar(const BooleanOrIntegerLiteral& d) {
  return NegationOf(d.integer_literal.var);
}

TEST(RoundRobinShavingSearchTest, AlternatesIntAndBoolAndFallsBackWhenEmpty) {
  CpModelBuilder builder;
  const IntVar x = builder.NewIntVar({0, 10});
  const BoolVar b = builder.NewBoolVar();
  builder.AddGreaterOrEqual(x, 1).OnlyEnforceIf(b);
  const CpModelProto proto = builder.Build();

  Model model;
  model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
  LoadCpModel(proto, &model);
  const CpModelMapping* const mapping = model.GetOrCreate<CpModelMapping>();
  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  IntegerTrail* const integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable x_var = mapping->Integer(x.index());
  const Literal b_lit = mapping->Literal(b.index());

  RoundRobinShavingSearch shaving(&model);

  // First pick is integer pool, second is Boolean pool.
  const BooleanOrIntegerLiteral d1 = shaving.NextDecision();
  ASSERT_TRUE(d1.HasValue());
  EXPECT_EQ(d1.boolean_literal_index, kNoLiteralIndex);
  EXPECT_EQ(PositiveVariable(ShavedVar(d1)), x_var);

  const BooleanOrIntegerLiteral d2 = shaving.NextDecision();
  ASSERT_TRUE(d2.HasValue());
  EXPECT_NE(d2.boolean_literal_index, kNoLiteralIndex);
  EXPECT_EQ(Literal(d2.boolean_literal_index).Variable(), b_lit.Variable());

  // Fix the Boolean at level 0; subsequent calls must keep returning integer
  // decisions without ever returning empty while x is unfixed.
  ASSERT_TRUE(sat_solver->AddUnitClause(b_lit));
  ASSERT_TRUE(sat_solver->FinishPropagation());

  for (int i = 0; i < 4; ++i) {
    const BooleanOrIntegerLiteral d = shaving.NextDecision();
    ASSERT_TRUE(d.HasValue());
    EXPECT_EQ(d.boolean_literal_index, kNoLiteralIndex);
    EXPECT_EQ(PositiveVariable(ShavedVar(d)), x_var);
  }

  // Fix x too; now NextDecision must return empty and HasCandidates must turn
  // false.
  ASSERT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(x_var, IntegerValue(1)), {}, {}));
  ASSERT_TRUE(sat_solver->FinishPropagation());
  EXPECT_FALSE(shaving.NextDecision().HasValue());
  EXPECT_FALSE(shaving.HasCandidates());
}

TEST(RoundRobinShavingSearchTest, SkipsSymmetricAndFixedVarsAtConstruction) {
  // Fully fixed model: HasCandidates() must be false right away.
  {
    CpModelBuilder builder;
    const IntVar x = builder.NewIntVar({3, 3});
    builder.Minimize(2 * x);
    const CpModelProto proto = builder.Build();

    Model model;
    model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
    LoadCpModel(proto, &model);
    RoundRobinShavingSearch shaving(&model);
    EXPECT_FALSE(shaving.HasCandidates());
    EXPECT_FALSE(shaving.NextDecision().HasValue());
  }

  // Symmetric model with orbit {x, y}: only one orbit representative should be
  // shaved, never both x and y.
  {
    CpModelBuilder builder;
    const IntVar x = builder.NewIntVar({0, 10});
    const IntVar y = builder.NewIntVar({0, 10});
    builder.AddGreaterOrEqual(x + y, 5);
    builder.Minimize(x + y);
    CpModelProto proto = builder.Build();
    SparsePermutationProto* const perm =
        proto.mutable_symmetry()->add_permutations();
    perm->add_support(x.index());
    perm->add_support(y.index());
    perm->add_cycle_sizes(2);

    Model model;
    model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
    LoadCpModel(proto, &model);
    const CpModelMapping* const mapping = model.GetOrCreate<CpModelMapping>();
    const IntegerVariable x_var = mapping->Integer(x.index());
    const IntegerVariable y_var = mapping->Integer(y.index());

    RoundRobinShavingSearch shaving(&model);
    ASSERT_TRUE(shaving.HasCandidates());
    bool saw_x = false;
    bool saw_y = false;
    for (int i = 0; i < 10; ++i) {
      const BooleanOrIntegerLiteral d = shaving.NextDecision();
      ASSERT_TRUE(d.HasValue());
      const IntegerVariable pos = PositiveVariable(ShavedVar(d));
      if (pos == x_var) saw_x = true;
      if (pos == y_var) saw_y = true;
    }
    EXPECT_NE(saw_x, saw_y);
  }
}

TEST(RoundRobinShavingSearchTest,
     ShouldRestartRespectsLevelZeroAndPerAttemptDtimeBudget) {
  CpModelBuilder builder;
  const BoolVar a = builder.NewBoolVar();
  const BoolVar b = builder.NewBoolVar();
  builder.AddBoolOr({a, b});
  const CpModelProto proto = builder.Build();

  Model model;
  model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
  LoadCpModel(proto, &model);
  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
  RoundRobinShavingSearch shaving(&model);

  const BooleanOrIntegerLiteral d = shaving.NextDecision();
  ASSERT_TRUE(d.HasValue());
  ASSERT_NE(d.boolean_literal_index, kNoLiteralIndex);

  // Never triggers at decision level 0 even when limits are tiny.
  time_limit->AdvanceDeterministicTime(1.0);
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/1, /*dtime_limit=*/0.1));

  // Starting a fresh attempt resets the dtime baseline; at level 1 it triggers
  // only once the new attempt accumulates >= dtime_limit.
  const BooleanOrIntegerLiteral d2 = shaving.NextDecision();
  ASSERT_TRUE(d2.HasValue());
  ASSERT_NE(d2.boolean_literal_index, kNoLiteralIndex);
  ASSERT_GT(sat_solver->EnqueueDecisionAndBackjumpOnConflict(
                Literal(d2.boolean_literal_index)),
            0);
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
  time_limit->AdvanceDeterministicTime(0.6);
  EXPECT_TRUE(shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
  // Returning true resets the counters so a subsequent decision without a
  // level-0 NextDecision() call does not trigger an immediate restart loop.
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
  time_limit->AdvanceDeterministicTime(0.6);
  EXPECT_TRUE(shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
}

TEST(RoundRobinShavingSearchTest,
     ShouldRestartAccumulatesDtimeAcrossTimeLimitReset) {
  CpModelBuilder builder;
  const BoolVar a = builder.NewBoolVar();
  const BoolVar b = builder.NewBoolVar();
  builder.AddBoolOr({a, b});
  const CpModelProto proto = builder.Build();

  Model model;
  model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
  LoadCpModel(proto, &model);
  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
  RoundRobinShavingSearch shaving(&model);

  // Start an attempt late in chunk 1 (at elapsed dtime 2.8) and accumulate 0.2.
  time_limit->AdvanceDeterministicTime(2.8);
  const BooleanOrIntegerLiteral d = shaving.NextDecision();
  ASSERT_TRUE(d.HasValue());
  ASSERT_NE(d.boolean_literal_index, kNoLiteralIndex);
  ASSERT_GT(sat_solver->EnqueueDecisionAndBackjumpOnConflict(
                Literal(d.boolean_literal_index)),
            0);
  time_limit->AdvanceDeterministicTime(0.2);
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));

  // Simulate FullProblemSolver resetting TimeLimit at the start of chunk 2
  // (elapsed deterministic time jumps back from 3.0 to 0.0).
  SatParameters chunk_params;
  chunk_params.set_max_deterministic_time(3.0);
  time_limit->ResetLimitFromParameters(chunk_params);

  // 0.2 from chunk 1 + 0.2 in chunk 2 is still below 0.5.
  time_limit->AdvanceDeterministicTime(0.2);
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));

  // Another 0.15 in chunk 2 reaches 0.55 >= 0.5 and must trigger a restart.
  time_limit->AdvanceDeterministicTime(0.15);
  EXPECT_TRUE(shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
}

TEST(RoundRobinShavingSearchTest, ShouldRestartRespectsAssumptionLevel) {
  CpModelBuilder builder;
  const BoolVar a = builder.NewBoolVar();
  const BoolVar b = builder.NewBoolVar();
  const BoolVar c = builder.NewBoolVar();
  builder.AddBoolOr({a, b, c});
  const CpModelProto proto = builder.Build();

  Model model;
  model.GetOrCreate<SharedResponseManager>()->InitializeObjective(proto);
  LoadCpModel(proto, &model);
  const CpModelMapping* const mapping = model.GetOrCreate<CpModelMapping>();
  SatSolver* const sat_solver = model.GetOrCreate<SatSolver>();
  TimeLimit* const time_limit = model.GetOrCreate<TimeLimit>();
  RoundRobinShavingSearch shaving(&model);

  // Set assumption level to 1 and push an assumption decision.
  ASSERT_GT(sat_solver->EnqueueDecisionAndBackjumpOnConflict(
                mapping->Literal(a.index())),
            0);
  sat_solver->SetAssumptionLevel(1);
  ASSERT_EQ(sat_solver->CurrentDecisionLevel(), 1);
  ASSERT_EQ(sat_solver->AssumptionLevel(), 1);

  // Even after exceeding the dtime budget, ShouldRestart must not fire at the
  // assumption level.
  time_limit->AdvanceDeterministicTime(1.0);
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));

  // Above the assumption level (without any level-0 NextDecision() call),
  // ShouldRestart triggers once and resets the counter.
  ASSERT_GT(sat_solver->EnqueueDecisionAndBackjumpOnConflict(
                mapping->Literal(b.index())),
            1);
  EXPECT_TRUE(shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
  EXPECT_FALSE(
      shaving.ShouldRestart(/*conflict_limit=*/0, /*dtime_limit=*/0.5));
}

TEST(RoundRobinShavingSearchTest, HandlesModelWithoutLoadedCpModelProto) {
  // No CpModelMapping registered at all.
  {
    Model model;
    RoundRobinShavingSearch shaving(&model);
    EXPECT_FALSE(shaving.HasCandidates());
    EXPECT_FALSE(shaving.NextDecision().HasValue());
  }

  // CpModelMapping registered, but ModelProto() is nullptr.
  {
    Model model;
    model.GetOrCreate<CpModelMapping>();
    RoundRobinShavingSearch shaving(&model);
    EXPECT_FALSE(shaving.HasCandidates());
    EXPECT_FALSE(shaving.NextDecision().HasValue());
  }
}

TEST(RoundRobinShavingSearchTest, SolvesEndToEndWithDefaultAndExplicitLimits) {
  CpModelBuilder builder;
  const int n = 8;
  std::vector<IntVar> vars;
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    vars.push_back(builder.NewIntVar({0, n - 1}));
    obj += (i + 1) * vars.back();
  }
  builder.AddAllDifferent(vars);
  builder.Minimize(obj);
  const CpModelProto proto = builder.Build();

  // Default restart limit (10 conflicts per attempt).
  {
    SatParameters params;
    params.set_num_workers(1);
    params.set_search_branching(SatParameters::ROUND_ROBIN_SHAVING_SEARCH);
    params.set_shaving_search_deterministic_time(0.0);
    const CpSolverResponse resp = SolveWithParameters(proto, params);
    EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    // Minimum dot product of (1..8) with permutation of (0..7) is
    // sum_{i=1..8} i*(8-i) = 84.
    EXPECT_EQ(resp.objective_value(), 84);
  }

  // SatSolverRestartPolicy when both conflict and dtime limits are 0.
  {
    SatParameters params;
    params.set_num_workers(1);
    params.set_search_branching(SatParameters::ROUND_ROBIN_SHAVING_SEARCH);
    params.set_shaving_search_restart_limit(0);
    params.set_shaving_search_deterministic_time(0.0);
    const CpSolverResponse resp = SolveWithParameters(proto, params);
    EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp.objective_value(), 84);
  }

  // Explicit hybrid conflict + deterministic-time limit.
  {
    SatParameters params;
    params.set_num_workers(1);
    params.set_search_branching(SatParameters::ROUND_ROBIN_SHAVING_SEARCH);
    params.set_shaving_search_restart_limit(10);
    params.set_shaving_search_deterministic_time(0.3);
    const CpSolverResponse resp = SolveWithParameters(proto, params);
    EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp.objective_value(), 84);
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
