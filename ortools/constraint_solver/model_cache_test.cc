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

#include "ortools/constraint_solver/model_cache.h"

#include <stddef.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/constraint_solver/constraint_solver.h"

namespace operations_research {

ModelCache* BuildModelCache(Solver* solver) {
  return new ModelCache(
      [solver]() { return solver->state() == Solver::OUTSIDE_SEARCH; });
}

namespace {
class FakeExpr : public IntExpr {
 public:
  explicit FakeExpr(Solver* s) : IntExpr(s) {}
  ~FakeExpr() override {}
  int64_t Min() const override { return 0; }
  void SetMin(int64_t) override {}
  int64_t Max() const override { return 0; }
  void SetMax(int64_t) override {}
  void WhenRange(Demon*) override {}
  IntVar* Var() override { return nullptr; }
};

IntExpr* MakeFakeExpression(Solver* solver) {
  return solver->RevAlloc(new FakeExpr(solver));
}

class FakeConstraintWithNested : public Constraint {
 public:
  FakeConstraintWithNested(Solver* solver, IntVar* var, int64_t constant,
                           IntExpr* expression, ModelCache* cache, bool* passed)
      : Constraint(solver),
        var_(var),
        constant_(constant),
        expression_(expression),
        cache_(cache),
        passed_(passed) {}

  ~FakeConstraintWithNested() override {}

  void Post() override {
    cache_->InsertExprConstantExpression(expression_, var_, constant_,
                                         ModelCache::EXPR_CONSTANT_PROD);
    EXPECT_FALSE(*passed_);
    *passed_ = true;
  }

  void InitialPropagate() override {}

 private:
  IntVar* const var_;
  const int64_t constant_;
  IntExpr* const expression_;
  ModelCache* const cache_;
  bool* const passed_;
};

Constraint* MakeFakeConstraintWithNested(Solver* solver, IntVar* var,
                                         int64_t constant, IntExpr* expression,
                                         ModelCache* cache, bool* passed) {
  return solver->RevAlloc(new FakeConstraintWithNested(
      solver, var, constant, expression, cache, passed));
}

class NullDecisionBuilder : public DecisionBuilder {
 public:
  Decision* Next(Solver*) override { return nullptr; }
};

DecisionBuilder* MakeNullDecisionBuilder(Solver* solver) {
  return solver->RevAlloc(new NullDecisionBuilder);
}

TEST(ModelCacheTest, VerifyNoInsertionDuringRootNode) {
  Solver solver("ModelCacheTest::VerifyNoInsertionDuringRootNode");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  IntExpr* const fake_expression = MakeFakeExpression(&solver);
  const int64_t kConstant = 123;
  IntVar* const var = solver.MakeIntVar(0, 10, "var");
  bool passed = false;
  Constraint* const primary = MakeFakeConstraintWithNested(
      &solver, var, kConstant, fake_expression, cache.get(), &passed);
  EXPECT_FALSE(cache->FindExprConstantExpression(
      var, kConstant, ModelCache::EXPR_CONSTANT_PROD));
  solver.AddConstraint(primary);
  EXPECT_TRUE(solver.Solve(MakeNullDecisionBuilder(&solver)));
  EXPECT_FALSE(cache->FindExprConstantExpression(
      var, kConstant, ModelCache::EXPR_CONSTANT_PROD));
  EXPECT_TRUE(passed);
}

TEST(ModelCacheTest, VarExpression) {
  Solver solver("ModelCacheTest::TestVarExpression");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  IntExpr* const fake_expression = MakeFakeExpression(&solver);
  IntVar* const var = solver.MakeIntVar(0, 10, "var");
  IntVar* const other = solver.MakeIntVar(0, 10, "other");

  EXPECT_FALSE(cache->FindExprExpression(var, ModelCache::EXPR_ABS));
  cache->InsertExprExpression(fake_expression, var, ModelCache::EXPR_ABS);
  EXPECT_EQ(fake_expression,
            cache->FindExprExpression(var, ModelCache::EXPR_ABS));
  EXPECT_FALSE(cache->FindExprExpression(other, ModelCache::EXPR_ABS));
  EXPECT_FALSE(cache->FindExprExpression(var, ModelCache::EXPR_OPPOSITE));
}

TEST(ModelCacheTest, VarConstantExpression) {
  Solver solver("ModelCacheTest::TestVarConstantExpression");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  IntExpr* const fake_expression = MakeFakeExpression(&solver);
  IntVar* const var = solver.MakeIntVar(0, 10, "var");
  IntVar* const other = solver.MakeIntVar(0, 10, "other");
  const int kConstant = 123;

  EXPECT_FALSE(cache->FindExprConstantExpression(
      var, kConstant, ModelCache::EXPR_CONSTANT_PROD));
  cache->InsertExprConstantExpression(fake_expression, var, kConstant,
                                      ModelCache::EXPR_CONSTANT_PROD);
  EXPECT_EQ(fake_expression,
            cache->FindExprConstantExpression(var, kConstant,
                                              ModelCache::EXPR_CONSTANT_PROD));
  EXPECT_FALSE(cache->FindExprConstantExpression(
      other, kConstant, ModelCache::EXPR_CONSTANT_PROD));
  EXPECT_FALSE(cache->FindExprConstantExpression(
      var, kConstant + 1, ModelCache::EXPR_CONSTANT_PROD));

  EXPECT_FALSE(cache->FindExprConstantExpression(
      var, kConstant, ModelCache::EXPR_CONSTANT_SUM));
}

TEST(ModelCacheTest, ExprExprConstantExpression) {
  Solver solver("ModelCacheTest::ExprExprConstantExpression");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  IntExpr* const fake_expression = MakeFakeExpression(&solver);
  IntVar* const var = solver.MakeIntVar(0, 10, "var");
  IntVar* const other = solver.MakeIntVar(0, 10, "other");
  const int kConstant = 123;

  EXPECT_FALSE(cache->FindExprExprConstantExpression(
      var, other, kConstant, ModelCache::EXPR_EXPR_CONSTANT_CONDITIONAL));
  cache->InsertExprExprConstantExpression(
      fake_expression, var, other, kConstant,
      ModelCache::EXPR_EXPR_CONSTANT_CONDITIONAL);
  EXPECT_EQ(fake_expression, cache->FindExprExprConstantExpression(
                                 var, other, kConstant,
                                 ModelCache::EXPR_EXPR_CONSTANT_CONDITIONAL));
  EXPECT_FALSE(cache->FindExprExprConstantExpression(
      other, var, kConstant, ModelCache::EXPR_EXPR_CONSTANT_CONDITIONAL));
  EXPECT_FALSE(cache->FindExprExprConstantExpression(
      var, other, kConstant + 1, ModelCache::EXPR_EXPR_CONSTANT_CONDITIONAL));
}

TEST(ModelCacheTest, VarArrayExpression) {
  Solver solver("ModelCacheTest::TestVarArrayExpression");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  std::vector<IntVar*> vars;
  solver.MakeIntVarArray(10, 0, 100, "vars", &vars);
  std::vector<IntVar*> vars2;
  solver.MakeIntVarArray(10, 0, 100, "vars", &vars2);

  EXPECT_FALSE(cache->FindVarArrayExpression(vars, ModelCache::VAR_ARRAY_SUM));
  IntExpr* const fake_sum = MakeFakeExpression(&solver);
  cache->InsertVarArrayExpression(fake_sum, vars, ModelCache::VAR_ARRAY_SUM);
  EXPECT_EQ(fake_sum,
            cache->FindVarArrayExpression(vars, ModelCache::VAR_ARRAY_SUM));
  EXPECT_TRUE(nullptr ==
              cache->FindVarArrayExpression(vars2, ModelCache::VAR_ARRAY_SUM));
  EXPECT_FALSE(cache->FindVarArrayExpression(vars, ModelCache::VAR_ARRAY_MIN));
}

TEST(ModelCacheTest, Growth) {
  const int kSize = 100000;
  Solver solver("ModelCacheTest::Growth");
  std::unique_ptr<ModelCache> cache(BuildModelCache(&solver));
  std::vector<IntExpr*> expressions(kSize);
  IntVar* const var = solver.MakeIntVar(0, 10, "var");
  for (int i = 0; i < kSize; ++i) {
    EXPECT_FALSE(cache->FindExprConstantExpression(
        var, i, ModelCache::EXPR_CONSTANT_PROD));
    IntExpr* const fake_expression = MakeFakeExpression(&solver);
    cache->InsertExprConstantExpression(fake_expression, var, i,
                                        ModelCache::EXPR_CONSTANT_PROD);
    expressions[i] = fake_expression;
  }
  for (int i = 0; i < kSize; ++i) {
    EXPECT_EQ(cache->FindExprConstantExpression(var, i,
                                                ModelCache::EXPR_CONSTANT_PROD),
              expressions[i]);
  }
}
}  // namespace
}  // namespace operations_research
