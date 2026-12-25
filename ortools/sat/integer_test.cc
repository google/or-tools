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

#include "ortools/sat/integer.h"

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/types.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::ElementsAre;
using ::testing::UnorderedElementsAre;

TEST(AffineExpressionTest, Inequalities) {
  const IntegerVariable var(1);
  EXPECT_EQ(
      AffineExpression(var, IntegerValue(3)).LowerOrEqual(IntegerValue(8)),
      IntegerLiteral::LowerOrEqual(var, IntegerValue(2)));
  EXPECT_EQ(
      AffineExpression(var, IntegerValue(-3)).LowerOrEqual(IntegerValue(-1)),
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(1)));
  EXPECT_EQ(
      AffineExpression(var, IntegerValue(2)).GreaterOrEqual(IntegerValue(3)),
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)));
}

TEST(AffineExpressionTest, ValueAt) {
  const IntegerVariable var(1);
  EXPECT_EQ(AffineExpression(var, IntegerValue(3)).ValueAt(IntegerValue(8)),
            IntegerValue(3 * 8));
  EXPECT_EQ(AffineExpression(var, IntegerValue(3), IntegerValue(-2))
                .ValueAt(IntegerValue(5)),
            IntegerValue(3 * 5 - 2));
}

TEST(AffineExpressionTest, NegatedConstant) {
  const AffineExpression negated = AffineExpression(IntegerValue(3)).Negated();
  EXPECT_EQ(negated.var, kNoIntegerVariable);
  EXPECT_EQ(negated.coeff, 0);
  EXPECT_EQ(negated.constant, -3);
}

TEST(AffineExpressionTest, ApiWithoutVar) {
  const AffineExpression three(IntegerValue(3));
  EXPECT_TRUE(three.GreaterOrEqual(IntegerValue(2)).IsAlwaysTrue());
  EXPECT_TRUE(three.LowerOrEqual(IntegerValue(2)).IsAlwaysFalse());
}

TEST(ToDoubleTest, Infinities) {
  EXPECT_EQ(ToDouble(IntegerValue(100)), 100.0);

  const double kInfinity = std::numeric_limits<double>::infinity();
  EXPECT_EQ(ToDouble(kMaxIntegerValue), kInfinity);
  EXPECT_EQ(ToDouble(kMinIntegerValue), -kInfinity);

  EXPECT_LT(ToDouble(kMaxIntegerValue - IntegerValue(1)), kInfinity);
  EXPECT_GT(ToDouble(kMinIntegerValue + IntegerValue(1)), -kInfinity);
}

TEST(FloorRatioTest, AllSmallCases) {
  // Dividend can take any value.
  for (IntegerValue dividend(-100); dividend < 100; ++dividend) {
    // Divisor must be positive.
    for (IntegerValue divisor(1); divisor < 100; ++divisor) {
      const IntegerValue floor = FloorRatio(dividend, divisor);
      EXPECT_LE(floor * divisor, dividend);
      EXPECT_GT((floor + 1) * divisor, dividend);
    }
  }
}

TEST(PositiveRemainderTest, AllCasesForFixedDivisor) {
  IntegerValue divisor(17);
  for (IntegerValue dividend(-100); dividend < 100; ++dividend) {
    EXPECT_EQ(PositiveRemainder(dividend, divisor),
              dividend - divisor * FloorRatio(dividend, divisor));
  }
}

TEST(CeilRatioTest, AllSmallCases) {
  // Dividend can take any value.
  for (IntegerValue dividend(-100); dividend < 100; ++dividend) {
    // Divisor must be positive.
    for (IntegerValue divisor(1); divisor < 100; ++divisor) {
      const IntegerValue ceil = CeilRatio(dividend, divisor);
      EXPECT_GE(ceil * divisor, dividend);
      EXPECT_LT((ceil - 1) * divisor, dividend);
    }
  }
}

TEST(NegationOfTest, IsIdempotent) {
  for (int i = 0; i < 100; ++i) {
    const IntegerVariable var(i);
    EXPECT_EQ(NegationOf(NegationOf(var)), var);
  }
}

TEST(NegationOfTest, VectorArgument) {
  std::vector<IntegerVariable> vars{IntegerVariable(1), IntegerVariable(2)};
  std::vector<IntegerVariable> negated_vars = NegationOf(vars);
  EXPECT_EQ(negated_vars.size(), vars.size());
  for (int i = 0; i < vars.size(); ++i) {
    EXPECT_EQ(negated_vars[i], NegationOf(vars[i]));
  }
}

TEST(IntegerValue, NegatedCannotOverflow) {
  EXPECT_GT(kMinIntegerValue - 1, kint64min);
}

TEST(IntegerLiteral, OverflowValueAreCapped) {
  const IntegerVariable var(0);
  EXPECT_EQ(IntegerLiteral::GreaterOrEqual(var, kMaxIntegerValue + 1),
            IntegerLiteral::GreaterOrEqual(var, IntegerValue(kint64max)));
  EXPECT_EQ(IntegerLiteral::LowerOrEqual(var, kMinIntegerValue - 1),
            IntegerLiteral::LowerOrEqual(var, IntegerValue(kint64min)));
}

TEST(IntegerLiteral, NegatedIsIdempotent) {
  for (const IntegerValue value :
       {kMinIntegerValue, kMaxIntegerValue, kMaxIntegerValue + 1,
        IntegerValue(0), IntegerValue(1), IntegerValue(2)}) {
    const IntegerLiteral literal =
        IntegerLiteral::GreaterOrEqual(IntegerVariable(0), value);
    CHECK_EQ(literal, literal.Negated().Negated());
  }
}

// A bound difference of exactly kint64max is ok.
TEST(IntegerTrailDeathTest, LargeVariableDomain) {
  Model model;
  model.Add(NewIntegerVariable(-3, kint64max - 3));

  if (DEBUG_MODE) {
    // But one of kint64max + 1 causes a check failure in debug.
    EXPECT_DEATH(model.Add(NewIntegerVariable(-3, kint64max - 2)), "");
  }
}

TEST(IntegerTrailTest, ConstantIntegerVariableSharing) {
  Model model;
  const IntegerVariable a = model.Add(ConstantIntegerVariable(0));
  const IntegerVariable b = model.Add(ConstantIntegerVariable(7));
  const IntegerVariable c = model.Add(ConstantIntegerVariable(-7));
  const IntegerVariable d = model.Add(ConstantIntegerVariable(0));
  const IntegerVariable e = model.Add(ConstantIntegerVariable(3));
  EXPECT_EQ(a, d);
  EXPECT_EQ(b, NegationOf(c));
  EXPECT_NE(a, e);
  EXPECT_EQ(0, model.Get(Value(a)));
  EXPECT_EQ(7, model.Get(Value(b)));
  EXPECT_EQ(-7, model.Get(Value(c)));
  EXPECT_EQ(0, model.Get(Value(d)));
  EXPECT_EQ(3, model.Get(Value(e)));
}

TEST(IntegerTrailTest, VariableCreationAndBoundGetter) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = model.Add(NewIntegerVariable(0, 10));
  IntegerVariable b = model.Add(NewIntegerVariable(-10, 10));
  IntegerVariable c = model.Add(NewIntegerVariable(20, 30));

  // Indices are dense and contiguous, but two indices are created each time.
  // They start at zero.
  EXPECT_EQ(0, a.value());
  EXPECT_EQ(1, NegationOf(a).value());
  EXPECT_EQ(2, b.value());
  EXPECT_EQ(3, NegationOf(b).value());
  EXPECT_EQ(4, c.value());
  EXPECT_EQ(5, NegationOf(c).value());

  // Bounds match the ones we passed at creation.
  EXPECT_EQ(0, p->LowerBound(a));
  EXPECT_EQ(10, p->UpperBound(a));
  EXPECT_EQ(-10, p->LowerBound(b));
  EXPECT_EQ(10, p->UpperBound(b));
  EXPECT_EQ(20, p->LowerBound(c));
  EXPECT_EQ(30, p->UpperBound(c));

  // Test level-zero enqueue.
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::LowerOrEqual(a, IntegerValue(20)), {}, {}));
  EXPECT_EQ(10, p->UpperBound(a));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::LowerOrEqual(a, IntegerValue(7)), {}, {}));
  EXPECT_EQ(7, p->UpperBound(a));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(5)), {}, {}));
  EXPECT_EQ(5, p->LowerBound(a));
}

TEST(IntegerTrailTest, Untrail) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = p->AddIntegerVariable(IntegerValue(1), IntegerValue(10));
  IntegerVariable b = p->AddIntegerVariable(IntegerValue(2), IntegerValue(10));

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);

  // We need a reason for the Enqueue():
  const Literal r(model.Add(NewBooleanVariable()), true);
  const Literal dummy1(model.Add(NewBooleanVariable()), true);
  const Literal dummy2(model.Add(NewBooleanVariable()), true);
  trail->EnqueueWithUnitReason(r.Negated());

  // Enqueue.
  trail->EnqueueSearchDecision(dummy1);
  EXPECT_TRUE(p->Propagate(trail));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(5)), {r}, {}));
  EXPECT_EQ(5, p->LowerBound(a));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(b, IntegerValue(7)), {r}, {}));
  EXPECT_EQ(7, p->LowerBound(b));

  trail->EnqueueSearchDecision(dummy2);
  EXPECT_TRUE(p->Propagate(trail));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(b, IntegerValue(9)), {r}, {}));
  EXPECT_EQ(9, p->LowerBound(b));

  // Untrail.
  trail->Untrail(trail->PrepareBacktrack(1));
  p->Untrail(*trail, 0);
  EXPECT_EQ(7, p->LowerBound(b));

  trail->Untrail(trail->PrepareBacktrack(0));
  p->Untrail(*trail, 0);
  EXPECT_EQ(1, p->LowerBound(a));
  EXPECT_EQ(2, p->LowerBound(b));
}

TEST(IntegerTrailTest, BasicReason) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = p->AddIntegerVariable(IntegerValue(1), IntegerValue(10));

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);
  trail->EnqueueWithUnitReason(Literal(-1));
  trail->EnqueueWithUnitReason(Literal(-2));
  trail->EnqueueWithUnitReason(Literal(+3));
  trail->EnqueueSearchDecision(Literal(+4));
  EXPECT_TRUE(p->Propagate(trail));

  // Enqueue.
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)),
                         Literals({+1}), {}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(3)),
                         Literals({+2}), {}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(5)),
                         Literals({-3}), {}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(6)),
                         Literals({-4}), {}));

  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(6))),
              ElementsAre(Literal(-4)));
  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(5))),
              ElementsAre(Literal(-3)));
  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(4))),
              ElementsAre(Literal(-3)));
  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(3))),
              ElementsAre(Literal(+2)));
  EXPECT_TRUE(
      p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(0))).empty());
  EXPECT_TRUE(p->ReasonFor(IntegerLiteral::GreaterOrEqual(a, IntegerValue(-10)))
                  .empty());
}

struct LazyReasonForTest : public LazyReasonInterface {
  bool called = false;

  std::string LazyReasonName() const override { return "LazyReasonForTest"; }

  void Explain(int /*id*/, IntegerLiteral /*to_explain*/,
               IntegerReason* /*reason*/) final {
    called = true;
  }
};

TEST(IntegerTrailTest, LazyReason) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = p->AddIntegerVariable(IntegerValue(1), IntegerValue(10));

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);
  trail->EnqueueSearchDecision(Literal(+1));
  EXPECT_TRUE(p->Propagate(trail));

  LazyReasonForTest mock;

  // Enqueue.
  EXPECT_TRUE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)), 0, 0, &mock));
  EXPECT_TRUE(p->Propagate(trail));
  EXPECT_FALSE(mock.called);

  // Called if needed for the conflict.
  EXPECT_FALSE(
      p->Enqueue(IntegerLiteral::LowerOrEqual(a, IntegerValue(1)), {}, {}));
  EXPECT_TRUE(mock.called);
}

TEST(IntegerTrailTest, SameLazyLinearReason) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable a = p->AddIntegerVariable(0, 10);
  const IntegerVariable b = p->AddIntegerVariable(0, 10);
  const IntegerVariable c = p->AddIntegerVariable(0, 10);
  const IntegerVariable d = p->AddIntegerVariable(0, 10);

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);
  trail->EnqueueSearchDecision(Literal(+1));
  EXPECT_TRUE(p->Propagate(trail));

  LazyReasonForTest explainer1;
  LazyReasonForTest explainer2;
  const int start = p->Index();

  // Same explainer, id, and explicit trail_index_with_same_linear_reason.
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(a, 1),
                                       /*id=*/0, 0, &explainer1, start));
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(b, 1),
                                       /*id=*/0, 0, &explainer1, start));

  // Same explainer and id, but no trail_index_with_same_linear_reason.
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(c, 1),
                                       /*id=*/0, 0, &explainer1));
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(d, 1),
                                       /*id=*/0, 0, &explainer1));

  // Second propagation of explainer1/id=0 with a new start index.
  const int start2 = p->Index();
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(a, 2),
                                       /*id=*/0, 0, &explainer1, start2));
  // Different id with same start2.
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(b, 2),
                                       /*id=*/1, 0, &explainer1, start2));
  // Different explainer with same start2 and id.
  EXPECT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(c, 2),
                                       /*id=*/0, 0, &explainer2, start2));
  // Non-lazy reason.
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(d, 2), {Literal(-1)}, {}));
  ASSERT_EQ(p->Index(), start + 8);

  EXPECT_FALSE(p->SameLazyLinearReason(start, start));
  EXPECT_TRUE(p->SameLazyLinearReason(start, start + 1));
  EXPECT_TRUE(p->SameLazyLinearReason(start + 1, start));

  // Without explicit trail_index_with_same_linear_reason, never matches.
  EXPECT_FALSE(p->SameLazyLinearReason(start, start + 2));
  EXPECT_FALSE(p->SameLazyLinearReason(start + 2, start + 3));

  // Different propagation start index, id, explainer, or non-lazy reason.
  EXPECT_FALSE(p->SameLazyLinearReason(start, start + 4));
  EXPECT_FALSE(p->SameLazyLinearReason(start + 4, start + 5));
  EXPECT_FALSE(p->SameLazyLinearReason(start + 4, start + 6));
  EXPECT_FALSE(p->SameLazyLinearReason(start + 4, start + 7));
}

TEST(IntegerTrailTest, LazyReasonAtLevelZeroDoesNotLeak) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = p->AddIntegerVariable(IntegerValue(1), IntegerValue(100));
  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);

  LazyReasonForTest mock;

  // Redundant bound at level zero does not allocate a lazy reason.
  EXPECT_TRUE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(1)), 0, 0, &mock));
  EXPECT_EQ(p->NumLazyReasons(), 0);
  EXPECT_FALSE(mock.called);

  // Tightening bounds at level zero does not retain lazy reasons.
  for (int bound = 2; bound <= 50; ++bound) {
    EXPECT_TRUE(p->EnqueueWithLazyReason(
        IntegerLiteral::GreaterOrEqual(a, IntegerValue(bound)), 0, 0, &mock));
  }
  EXPECT_EQ(p->LowerBound(a), IntegerValue(50));
  EXPECT_EQ(p->NumLazyReasons(), 0);
  EXPECT_FALSE(mock.called);

  // Level-1 decision + lazy reason + redundant lazy reason + backtrack to 0.
  trail->EnqueueSearchDecision(Literal(+1));
  EXPECT_TRUE(p->Propagate(trail));
  EXPECT_TRUE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(60)), 0, 0, &mock));
  EXPECT_EQ(p->NumLazyReasons(), 1);
  EXPECT_TRUE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(55)), 0, 0, &mock));
  EXPECT_EQ(p->NumLazyReasons(), 1);

  trail->PrepareBacktrack(0);
  p->Untrail(*trail, 0);
  trail->Untrail(0);
  EXPECT_EQ(p->NumLazyReasons(), 0);
  EXPECT_EQ(p->LowerBound(a), IntegerValue(50));
}

TEST(IntegerTrailTest, LazyReasonConflictAtLevelZeroCallsExplainer) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = p->AddIntegerVariable(IntegerValue(1), IntegerValue(10));

  LazyReasonForTest mock;
  EXPECT_FALSE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(11)), 0, 0, &mock));
  EXPECT_TRUE(mock.called);
  EXPECT_EQ(p->NumLazyReasons(), 0);
}

TEST(IntegerTrailTest, LazyReasonNotAppendedOnConflictOrPropagationLoopAbort) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a =
      p->AddIntegerVariable(IntegerValue(0), IntegerValue(1'000'000));
  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);

  trail->EnqueueSearchDecision(Literal(+1));
  ASSERT_TRUE(p->Propagate(trail));

  // Conflict at a positive decision level explains without appending to
  // `lazy_reasons_`.
  LazyReasonForTest mock;
  EXPECT_FALSE(p->EnqueueWithLazyReason(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(1'000'001)), 0, 0, &mock));
  EXPECT_TRUE(mock.called);
  EXPECT_EQ(p->NumLazyReasons(), 0);

  // Trigger propagation-loop detection at level 1.
  for (int bound = 1; !p->InPropagationLoop(); ++bound) {
    ASSERT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, bound),
                           {Literal(-1)}, {}));
  }
  ASSERT_TRUE(p->InPropagationLoop());
  const IntegerValue lb_before = p->LowerBound(a);
  EXPECT_EQ(p->NumLazyReasons(), 0);

  // Small pushes are aborted by InPropagationLoop() and must not append to
  // `lazy_reasons_`.
  mock.called = false;
  for (int i = 1; i <= 100; ++i) {
    EXPECT_TRUE(p->EnqueueWithLazyReason(
        IntegerLiteral::GreaterOrEqual(a, lb_before + i), 0, 0, &mock));
  }
  EXPECT_EQ(p->LowerBound(a), lb_before);
  EXPECT_EQ(p->NumLazyReasons(), 0);
  EXPECT_FALSE(mock.called);
}

TEST(IntegerTrailTest,
     LazyReasonSharedBetweenAssociatedLiteralAndIntegerTrailEntry) {
  Model model;
  auto* p = model.GetOrCreate<IntegerTrail>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* trail = model.GetOrCreate<Trail>();

  const IntegerVariable a = p->AddIntegerVariable(0, 100);
  const Literal decision(model.Add(NewBooleanVariable()), true);
  const Literal ge_10 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(a, 10));
  ASSERT_TRUE(sat_solver->Propagate());

  EXPECT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(decision),
            kUnsatTrailIndex);

  // Pushing a >= 20 enqueues associated literal `ge_10` AND `a >= 20` on the
  // integer trail, sharing a single entry in `lazy_reasons_`.
  LazyReasonForTest mock;
  ASSERT_TRUE(p->EnqueueWithLazyReason(IntegerLiteral::GreaterOrEqual(a, 20), 0,
                                       0, &mock));
  EXPECT_TRUE(trail->Assignment().LiteralIsTrue(ge_10));
  EXPECT_EQ(p->LowerBound(a), IntegerValue(20));
  EXPECT_EQ(p->NumLazyReasons(), 1);
}

TEST(IntegerTrailTest, LiteralAndBoundReason) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  IntegerVariable a = model.Add(NewIntegerVariable(0, 10));
  IntegerVariable b = model.Add(NewIntegerVariable(0, 10));
  IntegerVariable c = model.Add(NewIntegerVariable(0, 10));

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);
  trail->EnqueueWithUnitReason(Literal(-1));
  trail->EnqueueWithUnitReason(Literal(-2));
  trail->EnqueueWithUnitReason(Literal(-3));
  trail->EnqueueSearchDecision(Literal(-4));
  EXPECT_TRUE(p->Propagate(trail));

  // Enqueue.
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(1)),
                         Literals({+1}), {}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)),
                         Literals({+2}), {}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(b, IntegerValue(3)),
                         Literals({+3}),
                         {IntegerLiteral::GreaterOrEqual(a, IntegerValue(1))}));
  EXPECT_TRUE(p->Enqueue(IntegerLiteral::GreaterOrEqual(c, IntegerValue(5)),
                         Literals({+4, +3}),
                         {IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)),
                          IntegerLiteral::GreaterOrEqual(b, IntegerValue(3))}));

  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(b, IntegerValue(2))),
              UnorderedElementsAre(Literal(+1), Literal(+3)));
  EXPECT_THAT(p->ReasonFor(IntegerLiteral::GreaterOrEqual(c, IntegerValue(3))),
              UnorderedElementsAre(Literal(+2), Literal(+3), Literal(+4)));
}

// A propagator can report a conflict whose highest level is below the current
// decision level. The literals of that level are then resolved one by one, so
// their reasons must be complete.
TEST(IntegerTrailTest, ReasonForConflictBelowCurrentLevel) {
  Model model;
  IntegerTrail* p = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable x = p->AddIntegerVariable(0, 10);

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);

  // Level 1: +1 => x >= 3 => +2 => x >= 5 => +3.
  trail->EnqueueSearchDecision(Literal(+1));
  EXPECT_TRUE(p->Propagate(trail));
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(x, 3), {Literal(-1)}, {}));
  p->EnqueueLiteral(Literal(+2), {}, {IntegerLiteral::GreaterOrEqual(x, 3)});
  EXPECT_TRUE(
      p->Enqueue(IntegerLiteral::GreaterOrEqual(x, 5), {Literal(-2)}, {}));
  p->EnqueueLiteral(Literal(+3), {}, {IntegerLiteral::GreaterOrEqual(x, 5)});
  EXPECT_TRUE(p->Propagate(trail));

  // Level 2.
  trail->EnqueueSearchDecision(Literal(+4));
  EXPECT_TRUE(p->Propagate(trail));

  // Expand a conflict that only involves level 1. The first call sees x >= 5.
  // The second one must still explain x >= 3 even if x >= 5 implies it, because
  // x >= 5 was itself deduced from +2.
  const int64_t conflict_id = 1;
  EXPECT_THAT(trail->Reason(Literal(+3).Variable(), conflict_id),
              ElementsAre(Literal(-2)));
  EXPECT_THAT(trail->Reason(Literal(+2).Variable(), conflict_id),
              ElementsAre(Literal(-1)));
}

TEST(IntegerTrailTest, LevelZeroBounds) {
  Model model;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  IntegerVariable x = model.Add(NewIntegerVariable(0, 10));

  Trail* trail = model.GetOrCreate<Trail>();
  trail->Resize(10);
  trail->EnqueueWithUnitReason(Literal(-1));
  trail->EnqueueSearchDecision(Literal(-2));
  EXPECT_TRUE(integer_trail->Propagate(trail));

  // Enqueue.
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(x, IntegerValue(1)), Literals({+1}), {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(x, IntegerValue(2)), Literals({+2}), {}));

  // TEST.
  EXPECT_EQ(integer_trail->LowerBound(x), IntegerValue(1));
  EXPECT_EQ(integer_trail->UpperBound(x), IntegerValue(2));
  EXPECT_EQ(integer_trail->LevelZeroLowerBound(x), IntegerValue(0));
  EXPECT_EQ(integer_trail->LevelZeroUpperBound(x), IntegerValue(10));
}

TEST(IntegerTrailTest, RelaxLinearReason) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable a = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable b = model.Add(NewIntegerVariable(0, 10));
  const Literal reason = Literal(model.Add(NewBooleanVariable()), true);

  auto* sat_solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(reason.Negated()));
  EXPECT_TRUE(sat_solver->Propagate());

  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(1)), {reason}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)), {reason}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(b, IntegerValue(1)), {reason}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(3)), {reason}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(b, IntegerValue(3)), {reason}, {}));

  std::vector<IntegerValue> coeffs(2, IntegerValue(1));
  std::vector<IntegerLiteral> reasons{
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(3)),
      IntegerLiteral::GreaterOrEqual(b, IntegerValue(3))};

  // No slack, nothing happens.
  integer_trail->RelaxLinearReason(IntegerValue(0), coeffs, &reasons);
  EXPECT_THAT(reasons,
              ElementsAre(IntegerLiteral::GreaterOrEqual(a, IntegerValue(3)),
                          IntegerLiteral::GreaterOrEqual(b, IntegerValue(3))));

  // Some slack, we find the "lowest" possible reason in terms of trail indices.
  integer_trail->RelaxLinearReason(IntegerValue(3), coeffs, &reasons);
  EXPECT_THAT(reasons,
              ElementsAre(IntegerLiteral::GreaterOrEqual(a, IntegerValue(2)),
                          IntegerLiteral::GreaterOrEqual(b, IntegerValue(1))));
}

TEST(IntegerTrailTest, LiteralIsTrueOrFalse) {
  Model model;
  const IntegerVariable a = model.Add(NewIntegerVariable(1, 9));

  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  EXPECT_TRUE(integer_trail->IntegerLiteralIsTrue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(0))));
  EXPECT_TRUE(integer_trail->IntegerLiteralIsTrue(
      IntegerLiteral::LowerOrEqual(a, IntegerValue(10))));

  EXPECT_TRUE(integer_trail->IntegerLiteralIsTrue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(1))));
  EXPECT_FALSE(integer_trail->IntegerLiteralIsFalse(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(1))));

  EXPECT_FALSE(integer_trail->IntegerLiteralIsTrue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(2))));
  EXPECT_FALSE(integer_trail->IntegerLiteralIsFalse(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(2))));

  EXPECT_FALSE(integer_trail->IntegerLiteralIsTrue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(10))));
  EXPECT_TRUE(integer_trail->IntegerLiteralIsFalse(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(10))));
}

TEST(IntegerTrailTest, VariableWithHole) {
  Model model;
  IntegerVariable a =
      model.Add(NewIntegerVariable(Domain::FromIntervals({{1, 3}, {6, 7}})));
  AddGreaterOrEqual(a, 4, &model);
  EXPECT_EQ(model.Get(LowerBound(a)), 6);
}

TEST(GenericLiteralWatcherTest, LevelZeroModifiedVariablesCallbackTest) {
  Model model;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* watcher = model.GetOrCreate<GenericLiteralWatcher>();
  IntegerVariable a = model.Add(NewIntegerVariable(0, 10));
  IntegerVariable b = model.Add(NewIntegerVariable(-10, 10));
  IntegerVariable c = model.Add(NewIntegerVariable(20, 30));

  std::vector<IntegerVariable> collector;
  watcher->RegisterLevelZeroModifiedVariablesCallback(
      [&collector](const std::vector<IntegerVariable>& modified_vars) {
        collector = modified_vars;
      });

  // No propagation.
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(0, collector.size());

  // Modify 1 variable.
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(c, IntegerValue(27)), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(1, collector.size());
  EXPECT_EQ(NegationOf(c), collector[0]);

  // Modify 2 variables.
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(a, IntegerValue(10)), {}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(b, IntegerValue(7)), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  ASSERT_EQ(2, collector.size());
  EXPECT_EQ(a, collector[0]);
  EXPECT_EQ(NegationOf(b), collector[1]);

  // Modify 1 variable at level 1.
  const Literal dummy1(model.Add(NewBooleanVariable()), true);
  model.GetOrCreate<Trail>()->EnqueueSearchDecision(dummy1);
  EXPECT_TRUE(sat_solver->Propagate());
  collector.clear();
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(b, IntegerValue(6)), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(collector.empty());
}

TEST(GenericLiteralWatcherTest, RevIsInDiveUpdate) {
  Model model;
  bool is_in_dive = false;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* watcher = model.GetOrCreate<GenericLiteralWatcher>();
  const Literal a(sat_solver->NewBooleanVariable(), true);
  const Literal b(sat_solver->NewBooleanVariable(), true);

  // First decision.
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(a));
  EXPECT_FALSE(is_in_dive);
  watcher->SetUntilNextBacktrack(&is_in_dive);

  // Second decision.
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b));
  EXPECT_TRUE(is_in_dive);
  watcher->SetUntilNextBacktrack(&is_in_dive);

  // If we backtrack, it should be set to false.
  EXPECT_TRUE(sat_solver->ResetToLevelZero());
  EXPECT_FALSE(is_in_dive);

  // We can redo the same.
  EXPECT_FALSE(is_in_dive);
  watcher->SetUntilNextBacktrack(&is_in_dive);

  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(a));
  EXPECT_TRUE(is_in_dive);
}

TEST(IntegerEncoderTest, AtOrAfter) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  const Literal l3 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3)));
  const Literal l7 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7)));
  const Literal l5 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(5)));

  for (IntegerValue v(0); v < 10; ++v) {
    IntegerValue lb_bound;
    const LiteralIndex lb_index = encoder->SearchForLiteralAtOrAfter(
        IntegerLiteral::GreaterOrEqual(var, v), &lb_bound);
    LOG(INFO) << "Testing " << IntegerLiteral::GreaterOrEqual(var, v);
    if (v <= 3) {
      EXPECT_EQ(lb_index, l3.Index()) << " >= " << lb_bound;
    } else if (v <= 5) {
      EXPECT_EQ(lb_index, l5.Index()) << " >= " << lb_bound;
    } else if (v <= 7) {
      EXPECT_EQ(lb_index, l7.Index()) << " >= " << lb_bound;
    } else {
      EXPECT_EQ(lb_index, kNoLiteralIndex) << " >= " << lb_bound;
    }

    IntegerValue ub_bound;
    const LiteralIndex ub_index = encoder->SearchForLiteralAtOrAfter(
        IntegerLiteral::LowerOrEqual(var, v), &ub_bound);
    LOG(INFO) << "Testing " << IntegerLiteral::LowerOrEqual(var, v);
    if (v < 2) {
      EXPECT_EQ(ub_index, kNoLiteralIndex) << " <= " << -ub_bound;
    } else if (v < 4) {
      EXPECT_EQ(ub_index, l3.NegatedIndex()) << " <= " << -ub_bound;
    } else if (v < 6) {
      EXPECT_EQ(ub_index, l5.NegatedIndex()) << " <= " << -ub_bound;
    } else {
      EXPECT_EQ(ub_index, l7.NegatedIndex()) << " <= " << -ub_bound;
    }
  }
}

TEST(IntegerEncoderTest, AtOrAfterWithHoles) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({0, 1, 2, 4, 5, 9})));
  const Literal l2 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)));
  const Literal l4 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(4)));
  const Literal l9 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(9)));

  for (IntegerValue v(0); v < 10; ++v) {
    IntegerValue lb_bound;
    const LiteralIndex lb_index = encoder->SearchForLiteralAtOrAfter(
        IntegerLiteral::GreaterOrEqual(var, v), &lb_bound);
    LOG(INFO) << "Testing " << IntegerLiteral::GreaterOrEqual(var, v);
    if (v <= 2) {
      EXPECT_EQ(lb_index, l2.Index()) << " >= " << lb_bound;
    } else if (v <= 4) {
      EXPECT_EQ(lb_index, l4.Index()) << " >= " << lb_bound;
    } else if (v <= 9) {
      EXPECT_EQ(lb_index, l9.Index()) << " >= " << lb_bound;
    } else {
      EXPECT_EQ(lb_index, kNoLiteralIndex) << " >= " << lb_bound;
    }

    if (v == 9) continue;  // X <= 9 is always true.
    IntegerValue ub_bound;
    const LiteralIndex ub_index = encoder->SearchForLiteralAtOrAfter(
        IntegerLiteral::LowerOrEqual(var, v), &ub_bound);
    LOG(INFO) << "Testing " << IntegerLiteral::LowerOrEqual(var, v);
    if (v < 1) {
      EXPECT_EQ(ub_index, kNoLiteralIndex) << " <= " << -ub_bound;
    } else if (v < 2) {
      EXPECT_EQ(ub_index, l2.NegatedIndex()) << " <= " << -ub_bound;
    } else if (v < 5) {
      EXPECT_EQ(ub_index, l4.NegatedIndex()) << " <= " << -ub_bound;
    } else {
      EXPECT_EQ(ub_index, l9.NegatedIndex()) << " <= " << -ub_bound;
    }
  }
}

TEST(IntegerEncoderTest, BasicInequalityEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  const Literal l3 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3)));
  const Literal l7 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7)));
  const Literal l5 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(5)));

  // Test SearchForLiteralAtOrBefore().
  for (IntegerValue v(0); v < 10; ++v) {
    IntegerValue unused;
    const LiteralIndex lb_index = encoder->SearchForLiteralAtOrBefore(
        IntegerLiteral::GreaterOrEqual(var, v), &unused);
    const LiteralIndex ub_index = encoder->SearchForLiteralAtOrBefore(
        IntegerLiteral::LowerOrEqual(var, v), &unused);
    if (v < 3) {
      EXPECT_EQ(lb_index, kNoLiteralIndex);
      EXPECT_EQ(ub_index, l3.NegatedIndex());
    } else if (v < 5) {
      EXPECT_EQ(lb_index, l3.Index());
      EXPECT_EQ(ub_index, l5.NegatedIndex());
    } else if (v < 7) {
      EXPECT_EQ(lb_index, l5.Index());
      EXPECT_EQ(ub_index, l7.NegatedIndex());
    } else {
      EXPECT_EQ(lb_index, l7.Index());
      EXPECT_EQ(ub_index, kNoLiteralIndex);
    }
  }

  // Test the propagation from the literal to the bounds.
  // By default the polarity of the literals is false.
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_FALSE(model.Get(Value(l3)));
  EXPECT_FALSE(model.Get(Value(l5)));
  EXPECT_FALSE(model.Get(Value(l7)));
  EXPECT_EQ(0, model.Get(LowerBound(var)));
  EXPECT_EQ(2, model.Get(UpperBound(var)));

  // Test the other way around.
  model.GetOrCreate<SatSolver>()->Backtrack(0);
  AddGreaterOrEqual(var, 4, &model);
  EXPECT_EQ(SatSolver::FEASIBLE, model.GetOrCreate<SatSolver>()->Solve());
  EXPECT_TRUE(model.Get(Value(l3)));
  EXPECT_FALSE(model.Get(Value(l5)));
  EXPECT_FALSE(model.Get(Value(l7)));
  EXPECT_EQ(4, model.Get(LowerBound(var)));
  EXPECT_EQ(4, model.Get(UpperBound(var)));
}

TEST(IntegerEncoderTest, GetOrCreateTrivialAssociatedLiteral) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  TrivialLiterals* trivial_literals = model.GetOrCreate<TrivialLiterals>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  EXPECT_EQ(trivial_literals->TrueLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(0))));
  EXPECT_EQ(trivial_literals->TrueLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(-1))));
  EXPECT_EQ(trivial_literals->TrueLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::LowerOrEqual(var, IntegerValue(10))));
  EXPECT_EQ(trivial_literals->FalseLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(11))));
  EXPECT_EQ(trivial_literals->FalseLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(12))));
  EXPECT_EQ(trivial_literals->FalseLiteral(),
            encoder->GetOrCreateAssociatedLiteral(
                IntegerLiteral::LowerOrEqual(var, IntegerValue(-1))));
}

TEST(IntegerEncoderTest, ShiftedBinary) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(1, 2));

  encoder->FullyEncodeVariable(var);
  EXPECT_EQ(encoder->FullDomainEncoding(var).size(), 2);
  const std::vector<ValueLiteralPair> var_encoding =
      encoder->FullDomainEncoding(var);

  const Literal g2 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)));
  const Literal l1 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, IntegerValue(1)));

  EXPECT_EQ(g2, var_encoding[1].literal);
  EXPECT_EQ(l1, var_encoding[0].literal);
  EXPECT_EQ(g2, l1.Negated());
}

TEST(IntegerEncoderTest, SizeTwoDomains) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({1, 3})));

  encoder->FullyEncodeVariable(var);
  EXPECT_EQ(encoder->FullDomainEncoding(var).size(), 2);
  const std::vector<ValueLiteralPair> var_encoding =
      encoder->FullDomainEncoding(var);

  const Literal g2 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)));
  const Literal g3 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3)));
  const Literal l1 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, IntegerValue(1)));
  const Literal l2 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, IntegerValue(2)));

  EXPECT_EQ(g3, var_encoding[1].literal);
  EXPECT_EQ(l1, var_encoding[0].literal);
  EXPECT_EQ(g3, l1.Negated());
  EXPECT_EQ(g2, g3);
  EXPECT_EQ(l1, l2);
}

TEST(IntegerEncoderDeathTest, NegatedIsNotCreatedTwice) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  const IntegerLiteral l = IntegerLiteral::GreaterOrEqual(var, IntegerValue(3));
  const Literal associated = encoder->GetOrCreateAssociatedLiteral(l);
  EXPECT_EQ(associated.Negated(),
            encoder->GetOrCreateAssociatedLiteral(l.Negated()));
}

TEST(IntegerEncoderTest, AutomaticallyDetectFullEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({3, -4, 0})));

  // Adding <= min should automatically also add == min.
  encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, IntegerValue(-4)));

  // We still miss one value.
  EXPECT_FALSE(encoder->VariableIsFullyEncoded(var));
  EXPECT_FALSE(encoder->VariableIsFullyEncoded(NegationOf(var)));

  // This is enough to fully encode, because not(<=0) is >=3 which is ==3, and
  // we do have all values.
  encoder->GetOrCreateLiteralAssociatedToEquality(var, IntegerValue(0));
  EXPECT_TRUE(encoder->VariableIsFullyEncoded(var));
  EXPECT_TRUE(encoder->VariableIsFullyEncoded(NegationOf(var)));

  std::vector<int64_t> values;
  for (const auto pair : encoder->FullDomainEncoding(var)) {
    values.push_back(pair.value.value());
  }
  EXPECT_THAT(values, ElementsAre(-4, 0, 3));
}

TEST(IntegerEncoderTest, BasicFullEqualityEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({3, -4, 0})));
  encoder->FullyEncodeVariable(var);

  // Normal var.
  {
    const auto& result = encoder->FullDomainEncoding(var);
    EXPECT_EQ(result.size(), 3);
    EXPECT_EQ(result[0], ValueLiteralPair({IntegerValue(-4),
                                           Literal(BooleanVariable(0), true)}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(0),
                                           Literal(BooleanVariable(1), true)}));
    EXPECT_EQ(result[2],
              ValueLiteralPair(
                  {IntegerValue(3), Literal(BooleanVariable(2), false)}));
  }

  // Its negation.
  {
    const auto& result = encoder->FullDomainEncoding(NegationOf(var));
    EXPECT_EQ(result.size(), 3);
    EXPECT_EQ(result[0],
              ValueLiteralPair(
                  {IntegerValue(-3), Literal(BooleanVariable(2), false)}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(0),
                                           Literal(BooleanVariable(1), true)}));
    EXPECT_EQ(result[2], ValueLiteralPair({IntegerValue(4),
                                           Literal(BooleanVariable(0), true)}));
  }
}

TEST(IntegerEncoderTest, PartialEncodingOfBinaryVarIsFull) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({0, 5})));
  const Literal lit(model.Add(NewBooleanVariable()), true);

  // Initially empty.
  EXPECT_TRUE(encoder->PartialDomainEncoding(var).empty());

  // Normal var.
  encoder->AssociateToIntegerEqualValue(lit, var, IntegerValue(0));
  {
    const auto& result = encoder->PartialDomainEncoding(var);
    EXPECT_EQ(result.size(), 2);
    EXPECT_EQ(result[0], ValueLiteralPair({IntegerValue(0), lit}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(5), lit.Negated()}));
  }

  // Its negation.
  {
    const auto& result = encoder->PartialDomainEncoding(NegationOf(var));
    EXPECT_EQ(result.size(), 2);
    EXPECT_EQ(result[0], ValueLiteralPair({IntegerValue(-5), lit.Negated()}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(0), lit}));
  }
}

TEST(IntegerEncoderTest, PartialEncodingOfLargeVar) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1e12));
  for (const int value : {50, 1000, 1}) {
    const Literal lit(model.Add(NewBooleanVariable()), true);
    encoder->AssociateToIntegerEqualValue(lit, var, IntegerValue(value));
  }
  const auto& result = encoder->PartialDomainEncoding(var);
  EXPECT_EQ(result.size(), 4);
  // Zero is created because encoding (== 1) requires (>= 1  and <= 1), but the
  // negation of (>= 1) is also (== 0).
  EXPECT_EQ(result[0].value, IntegerValue(0));
  EXPECT_EQ(result[1].value, IntegerValue(1));
  EXPECT_EQ(result[2].value, IntegerValue(50));
  EXPECT_EQ(result[3].value, IntegerValue(1000));
}

TEST(IntegerEncoderTest, UpdateInitialDomain) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({3, -4, 0})));
  encoder->FullyEncodeVariable(var);
  EXPECT_TRUE(model.GetOrCreate<IntegerTrail>()->UpdateInitialDomain(
      var, Domain::FromIntervals({{-4, -4}, {0, 0}, {5, 5}})));

  // Note that we return the filtered encoding.
  {
    const auto& result = encoder->FullDomainEncoding(var);
    EXPECT_EQ(result.size(), 2);
    EXPECT_EQ(result[0], ValueLiteralPair({IntegerValue(-4),
                                           Literal(BooleanVariable(0), true)}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(0),
                                           Literal(BooleanVariable(1), true)}));
  }
}

TEST(IntegerEncoderTest, Canonicalize) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromIntervals({{1, 4}, {7, 9}})));

  EXPECT_EQ(encoder->Canonicalize(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(2))),
            std::make_pair(IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)),
                           IntegerLiteral::LowerOrEqual(var, IntegerValue(1))));
  EXPECT_EQ(encoder->Canonicalize(
                IntegerLiteral::GreaterOrEqual(var, IntegerValue(4))),
            std::make_pair(IntegerLiteral::GreaterOrEqual(var, IntegerValue(4)),
                           IntegerLiteral::LowerOrEqual(var, IntegerValue(3))));
  EXPECT_EQ(
      encoder->Canonicalize(IntegerLiteral::LowerOrEqual(var, IntegerValue(4))),
      std::make_pair(IntegerLiteral::LowerOrEqual(var, IntegerValue(4)),
                     IntegerLiteral::GreaterOrEqual(var, IntegerValue(7))));
  EXPECT_EQ(
      encoder->Canonicalize(IntegerLiteral::LowerOrEqual(var, IntegerValue(6))),
      std::make_pair(IntegerLiteral::LowerOrEqual(var, IntegerValue(4)),
                     IntegerLiteral::GreaterOrEqual(var, IntegerValue(7))));
}

TEST(IntegerEncoderDeathTest, CanonicalizeDoNotAcceptTrivialLiterals) {
  if (!DEBUG_MODE) GTEST_SKIP() << "Moot in opt mode";

  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromIntervals({{1, 4}, {7, 9}})));

  EXPECT_DEATH(encoder->Canonicalize(
                   IntegerLiteral::GreaterOrEqual(var, IntegerValue(1))),
               "");
  EXPECT_DEATH(encoder->Canonicalize(
                   IntegerLiteral::GreaterOrEqual(var, IntegerValue(0))),
               "");
  EXPECT_DEATH(
      encoder->Canonicalize(IntegerLiteral::LowerOrEqual(var, IntegerValue(0))),
      "");
  EXPECT_DEATH(encoder->Canonicalize(
                   IntegerLiteral::GreaterOrEqual(var, IntegerValue(0))),
               "");

  EXPECT_DEATH(
      encoder->Canonicalize(IntegerLiteral::LowerOrEqual(var, IntegerValue(9))),
      "");
  EXPECT_DEATH(encoder->Canonicalize(
                   IntegerLiteral::LowerOrEqual(var, IntegerValue(15))),
               "");
}

TEST(IntegerEncoderTest, TrivialAssociation) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromIntervals({{1, 1}, {5, 5}})));

  {
    const Literal l(model.Add(NewBooleanVariable()), true);
    encoder->AssociateToIntegerLiteral(
        l, IntegerLiteral::GreaterOrEqual(var, IntegerValue(1)));
    EXPECT_EQ(model.Get(Value(l)), true);
  }
  {
    const Literal l(model.Add(NewBooleanVariable()), true);
    encoder->AssociateToIntegerLiteral(
        l, IntegerLiteral::GreaterOrEqual(var, IntegerValue(6)));
    EXPECT_EQ(model.Get(Value(l)), false);
  }
  {
    const Literal l(model.Add(NewBooleanVariable()), true);
    encoder->AssociateToIntegerEqualValue(l, var, IntegerValue(4));
    EXPECT_EQ(model.Get(Value(l)), false);
  }
}

TEST(IntegerEncoderTest, TrivialAssociationWithFixedVariable) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(Domain(1)));
  {
    const Literal l(model.Add(NewBooleanVariable()), true);
    encoder->AssociateToIntegerEqualValue(l, var, IntegerValue(1));
    EXPECT_EQ(model.Get(Value(l)), true);
  }
}

TEST(IntegerEncoderTest, FullEqualityEncodingForTwoValuesWithDuplicates) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({3, 5, 3})));
  encoder->FullyEncodeVariable(var);

  // Normal var.
  {
    const auto& result = encoder->FullDomainEncoding(var);
    EXPECT_EQ(result.size(), 2);
    EXPECT_EQ(result[0], ValueLiteralPair({IntegerValue(3),
                                           Literal(BooleanVariable(0), true)}));
    EXPECT_EQ(result[1],
              ValueLiteralPair(
                  {IntegerValue(5), Literal(BooleanVariable(0), false)}));
  }

  // Its negation.
  {
    const auto& result = encoder->FullDomainEncoding(NegationOf(var));
    EXPECT_EQ(result.size(), 2);
    EXPECT_EQ(result[0],
              ValueLiteralPair(
                  {IntegerValue(-5), Literal(BooleanVariable(0), false)}));
    EXPECT_EQ(result[1], ValueLiteralPair({IntegerValue(-3),
                                           Literal(BooleanVariable(0), true)}));
  }
}

#define EXPECT_BOUNDS_EQ(var, lb, ub)        \
  EXPECT_EQ(model.Get(LowerBound(var)), lb); \
  EXPECT_EQ(model.Get(UpperBound(var)), ub)

TEST(IntegerEncoderTest, IntegerTrailToEncodingPropagation) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  Trail* trail = model.GetOrCreate<Trail>();
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();

  const IntegerVariable var = model.Add(
      NewIntegerVariable(Domain::FromIntervals({{3, 4}, {7, 7}, {9, 9}})));
  model.Add(FullyEncodeVariable(var));

  // We copy this because Enqueue() might change it.
  const auto encoding = encoder->FullDomainEncoding(var);

  // Initial propagation is correct.
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 3, 9);

  // Note that the bounds snap to the possible values.
  const VariablesAssignment& assignment = trail->Assignment();
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::LowerOrEqual(var, IntegerValue(8)), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(assignment.LiteralIsFalse(encoding[3].literal));
  EXPECT_FALSE(assignment.VariableIsAssigned(encoding[0].literal.Variable()));
  EXPECT_FALSE(assignment.VariableIsAssigned(encoding[1].literal.Variable()));
  EXPECT_FALSE(assignment.VariableIsAssigned(encoding[2].literal.Variable()));
  EXPECT_BOUNDS_EQ(var, 3, 7);

  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(5)), {}, {}));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(assignment.LiteralIsFalse(encoding[0].literal));
  EXPECT_TRUE(assignment.LiteralIsFalse(encoding[1].literal));
  EXPECT_TRUE(assignment.LiteralIsTrue(encoding[2].literal));
  EXPECT_BOUNDS_EQ(var, 7, 7);

  // Encoding[2] will become true on the sat solver propagation.
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(assignment.LiteralIsTrue(encoding[2].literal));
}

TEST(IntegerEncoderTest, EncodingToIntegerTrailPropagation) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  Trail* trail = model.GetOrCreate<Trail>();
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable var = model.Add(
      NewIntegerVariable(Domain::FromIntervals({{3, 4}, {7, 7}, {9, 9}})));
  model.Add(FullyEncodeVariable(var));
  const auto& encoding = encoder->FullDomainEncoding(var);

  // Initial propagation is correct.
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 3, 9);

  // We remove the value 4, nothing happens.
  trail->EnqueueSearchDecision(encoding[1].literal.Negated());
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 3, 9);

  // When we remove 3, the lower bound changes though.
  trail->EnqueueSearchDecision(encoding[0].literal.Negated());
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 7, 9);

  // The reason for the lower bounds is that both encoding[0] and encoding[1]
  // are false. But it is captured by the literal associated with x >= 7.
  {
    const IntegerLiteral l = integer_trail->LowerBoundAsLiteral(var);
    EXPECT_EQ(integer_trail->ReasonFor(l),
              std::vector<Literal>{
                  Literal(encoder->GetAssociatedLiteral(l)).Negated()});
  }

  // Test the other direction.
  trail->EnqueueSearchDecision(encoding[3].literal.Negated());
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 7, 7);
  {
    const IntegerLiteral l = integer_trail->UpperBoundAsLiteral(var);
    EXPECT_EQ(integer_trail->ReasonFor(l),
              std::vector<Literal>{
                  Literal(encoder->GetAssociatedLiteral(l)).Negated()});
  }
}

TEST(IntegerEncoderTest, IsFixedOrHasAssociatedLiteral) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(
      NewIntegerVariable(Domain::FromIntervals({{3, 4}, {7, 7}, {9, 9}})));

  // Initial propagation is correct.
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_BOUNDS_EQ(var, 3, 9);

  // These are trivially true/false.
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 2)));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 3)));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 10)));

  // No other encoding currently.
  EXPECT_FALSE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 4)));
  EXPECT_FALSE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 9)));

  // Add one encoding and test.
  encoder->GetOrCreateAssociatedLiteral(IntegerLiteral::GreaterOrEqual(var, 7));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 5)));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(var, 7)));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, 6)));
  EXPECT_TRUE(encoder->IsFixedOrHasAssociatedLiteral(
      IntegerLiteral::LowerOrEqual(var, 4)));
}

TEST(IntegerEncoderTest, EncodingOfConstantVariableHasSizeOne) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(7, 7));
  model.Add(FullyEncodeVariable(var));
  const auto& encoding = encoder->FullDomainEncoding(var);
  EXPECT_EQ(encoding.size(), 1);
  EXPECT_TRUE(model.GetOrCreate<Trail>()->Assignment().LiteralIsTrue(
      encoding[0].literal));
}

TEST(IntegerEncoderTest, IntegerVariableOfAssignedLiteralIsFixed) {
  Model model;
  SatSolver* sat_solver = model.GetOrCreate<SatSolver>();

  {
    Literal literal_false = Literal(sat_solver->NewBooleanVariable(), true);
    CHECK(sat_solver->AddUnitClause(literal_false.Negated()));
    const IntegerVariable zero =
        model.Add(NewIntegerVariableFromLiteral(literal_false));
    EXPECT_EQ(model.Get(UpperBound(zero)), 0);
  }

  {
    Literal literal_true = Literal(sat_solver->NewBooleanVariable(), true);
    CHECK(sat_solver->AddUnitClause(literal_true));
    const IntegerVariable one =
        model.Add(NewIntegerVariableFromLiteral(literal_true));
    EXPECT_EQ(model.Get(LowerBound(one)), 1);
  }
}

TEST(IntegerEncoderTest, LiteralView1) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const Literal literal(model.Add(NewBooleanVariable()), true);
  encoder->AssociateToIntegerEqualValue(literal, var, IntegerValue(1));
  EXPECT_EQ(var, encoder->GetLiteralView(literal));
  EXPECT_EQ(kNoIntegerVariable, encoder->GetLiteralView(literal.Negated()));
}

TEST(IntegerEncoderTest, LiteralView2) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const Literal literal(model.Add(NewBooleanVariable()), true);
  encoder->AssociateToIntegerEqualValue(literal, var, IntegerValue(0));
  EXPECT_EQ(kNoIntegerVariable, encoder->GetLiteralView(literal));
  EXPECT_EQ(var, encoder->GetLiteralView(literal.Negated()));
}

TEST(IntegerEncoderTest, LiteralView3) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const Literal literal(model.Add(NewBooleanVariable()), true);
  encoder->AssociateToIntegerLiteral(
      literal, IntegerLiteral::GreaterOrEqual(var, IntegerValue(1)));
  EXPECT_EQ(var, encoder->GetLiteralView(literal));
  EXPECT_EQ(kNoIntegerVariable, encoder->GetLiteralView(literal.Negated()));
}

TEST(IntegerEncoderTest, LiteralView4) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const Literal literal(model.Add(NewBooleanVariable()), true);
  encoder->AssociateToIntegerLiteral(
      literal, IntegerLiteral::LowerOrEqual(var, IntegerValue(0)));
  EXPECT_EQ(kNoIntegerVariable, encoder->GetLiteralView(literal));
  EXPECT_EQ(var, encoder->GetLiteralView(literal.Negated()));
}

TEST(IntegerEncoderTest, IssueWhenNotFullyingPropagatingAtLoading) {
  Model model;
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  auto* trivial_literals = model.GetOrCreate<TrivialLiterals>();
  const IntegerVariable var =
      integer_trail->AddIntegerVariable(Domain::FromValues({0, 3, 7, 9}));
  const Literal false_literal = trivial_literals->FalseLiteral();
  integer_encoder->DisableImplicationBetweenLiteral();

  // This currently doesn't propagate the domain.
  integer_encoder->AssociateToIntegerLiteral(
      false_literal, IntegerLiteral::GreaterOrEqual(var, IntegerValue(5)));
  EXPECT_EQ(integer_trail->LowerBound(var), 0);
  EXPECT_EQ(integer_trail->UpperBound(var), 9);

  // And that used to fail because it does some domain propagation when it
  // detects that some value cannot be there and updates the domains of var
  // while iterating over it.
  integer_encoder->FullyEncodeVariable(var);
}

#undef EXPECT_BOUNDS_EQ

TEST(SolveIntegerProblemWithLazyEncodingTest, Sat) {
  static const int kNumVariables = 10;
  Model model;
  std::vector<IntegerVariable> integer_vars;
  for (int i = 0; i < kNumVariables; ++i) {
    integer_vars.push_back(model.Add(NewIntegerVariable(0, 10)));
  }
  model.GetOrCreate<SearchHeuristics>()->fixed_search =
      FirstUnassignedVarAtItsMinHeuristic(integer_vars, &model);
  ConfigureSearchHeuristics(&model);
  ASSERT_EQ(model.GetOrCreate<IntegerSearchHelper>()->SolveIntegerProblem(),
            SatSolver::Status::FEASIBLE);
  for (const IntegerVariable var : integer_vars) {
    EXPECT_EQ(model.Get(LowerBound(var)), model.Get(UpperBound(var)));
  }
}

TEST(SolveIntegerProblemWithLazyEncodingTest, Unsat) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(-100, 100));
  AddLowerOrEqual(var, -10, &model);
  AddGreaterOrEqual(var, 10, &model);
  model.GetOrCreate<SearchHeuristics>()->fixed_search =
      FirstUnassignedVarAtItsMinHeuristic({var}, &model);
  ConfigureSearchHeuristics(&model);
  EXPECT_EQ(model.GetOrCreate<IntegerSearchHelper>()->SolveIntegerProblem(),
            SatSolver::Status::INFEASIBLE);
}

TEST(IntegerTrailTest, LevelZeroDomainIsUpdated) {
  Model model;
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable var =
      integer_trail->AddIntegerVariable(IntegerValue(0), IntegerValue(1000));
  EXPECT_EQ(integer_trail->LevelZeroDomain(var), Domain(0, 1000));
  EXPECT_EQ(integer_trail->LevelZeroDomain(NegationOf(var)), Domain(-1000, 0));

  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7)), {}, {}));
  EXPECT_EQ(integer_trail->LevelZeroDomain(var), Domain(7, 1000));
  EXPECT_EQ(integer_trail->LevelZeroDomain(NegationOf(var)), Domain(-1000, -7));
}

TEST(IntegerTrailTest, AppendNewBounds) {
  Model model;
  const Literal l(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  // So that there is a decision.
  EXPECT_TRUE(
      model.GetOrCreate<SatSolver>()->EnqueueDecisionIfNotConflicting(l));

  // Enqueue a bunch of facts.
  IntegerTrail* integer_trail = model.GetOrCreate<IntegerTrail>();
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(4)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(8)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(9)), {l.Negated()}, {}));

  // Only the last bound should be present.
  std::vector<IntegerLiteral> bounds;
  integer_trail->AppendNewBounds(&bounds);
  EXPECT_THAT(bounds, ElementsAre(IntegerLiteral::GreaterOrEqual(
                          var, IntegerValue(9))));
}

class UpperBoundCopyPropagator : public PropagatorInterface {
 public:
  UpperBoundCopyPropagator(IntegerVariable src, IntegerVariable dst,
                           IntegerTrail* integer_trail)
      : src_(src), dst_(dst), integer_trail_(integer_trail) {}

  bool Propagate() final {
    const IntegerValue ub = integer_trail_->UpperBound(src_);
    if (ub < integer_trail_->UpperBound(dst_)) {
      return integer_trail_->Enqueue(IntegerLiteral::LowerOrEqual(dst_, ub), {},
                                     {});
    }
    return true;
  }

 private:
  IntegerVariable src_;
  IntegerVariable dst_;
  IntegerTrail* integer_trail_;
};

TEST(GenericLiteralWatcherTest,
     TimeLimitAbortAtLevelZeroDoesNotDropPropagators) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* watcher = model.GetOrCreate<GenericLiteralWatcher>();
  auto* time_limit = model.GetOrCreate<TimeLimit>();

  // Register > 100 propagators so GenericLiteralWatcher::Propagate() hits its
  // `test_limit > 100 && time_limit_->LimitReached()` check at level zero.
  constexpr int kNumPropagators = 250;
  const IntegerVariable trigger = model.Add(NewIntegerVariable(0, 1));
  std::vector<IntegerVariable> dsts;
  std::vector<UpperBoundCopyPropagator> propagators;
  dsts.reserve(kNumPropagators);
  propagators.reserve(kNumPropagators);
  for (int i = 0; i < kNumPropagators; ++i) {
    const IntegerVariable dst = model.Add(NewIntegerVariable(0, 10));
    dsts.push_back(dst);
    propagators.emplace_back(trigger, dst, integer_trail);
  }
  for (int i = 0; i < kNumPropagators; ++i) {
    const int id = watcher->Register(&propagators[i]);
    watcher->WatchUpperBound(trigger, id);
  }
  const Literal assumption(model.Add(NewBooleanVariable()), true);

  ASSERT_TRUE(sat_solver->Propagate());

  // Fix trigger = 0 at level 0 and propagate with time limit already reached.
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(trigger, 0)));
  const double saved_dlimit = time_limit->GetDeterministicLimit();
  time_limit->ChangeDeterministicLimit(0.0);
  ASSERT_TRUE(sat_solver->Propagate());

  // Transition to level 1, restore the time limit, and reset to level 0.
  ASSERT_TRUE(sat_solver->ResetWithGivenAssumptions({assumption}));
  time_limit->ChangeDeterministicLimit(saved_dlimit);
  ASSERT_TRUE(sat_solver->ResetToLevelZero());

  // All propagators must still run after resuming at level 0.
  for (int i = 0; i < kNumPropagators; ++i) {
    EXPECT_EQ(integer_trail->UpperBound(dsts[i]), 0) << "at index " << i;
  }
}

class RecordingIncrementalPropagator : public PropagatorInterface {
 public:
  bool Propagate() final {
    ++num_full_propagates_;
    return true;
  }

  bool IncrementalPropagate(absl::Span<const int> watch_indices) final {
    for (const int idx : watch_indices) {
      seen_watch_indices_.push_back(idx);
    }
    return true;
  }

  int num_full_propagates() const { return num_full_propagates_; }
  const std::vector<int>& seen_watch_indices() const {
    return seen_watch_indices_;
  }

 private:
  int num_full_propagates_ = 0;
  std::vector<int> seen_watch_indices_;
};

TEST(GenericLiteralWatcherTest,
     TimeLimitAbortAtLevelZeroPreservesIncrementalWatchIndices) {
  for (const bool with_untrail : {false, true}) {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* integer_trail = model.GetOrCreate<IntegerTrail>();
    auto* watcher = model.GetOrCreate<GenericLiteralWatcher>();
    auto* time_limit = model.GetOrCreate<TimeLimit>();

    // Register > 100 priority-0 propagators so GenericLiteralWatcher hits
    // `test_limit > 100 && time_limit_->LimitReached()` before reaching the
    // priority-1 incremental propagator.
    constexpr int kNumPriorityZeroPropagators = 150;
    const IntegerVariable trigger = model.Add(NewIntegerVariable(0, 1));
    std::vector<UpperBoundCopyPropagator> p0_propagators;
    p0_propagators.reserve(kNumPriorityZeroPropagators);
    for (int i = 0; i < kNumPriorityZeroPropagators; ++i) {
      const IntegerVariable dst = model.Add(NewIntegerVariable(0, 10));
      p0_propagators.emplace_back(trigger, dst, integer_trail);
    }
    for (int i = 0; i < kNumPriorityZeroPropagators; ++i) {
      const int id = watcher->Register(&p0_propagators[i]);
      watcher->SetPropagatorPriority(id, 0);
      watcher->WatchUpperBound(trigger, id);
    }

    RecordingIncrementalPropagator inc_propagator;
    const int inc_id = watcher->Register(&inc_propagator);
    watcher->SetPropagatorPriority(inc_id, 1);
    const Literal lit1(model.Add(NewBooleanVariable()), true);
    const Literal lit2(model.Add(NewBooleanVariable()), true);
    watcher->WatchLiteral(lit1, inc_id, /*watch_index=*/7);
    watcher->WatchLiteral(lit2, inc_id, /*watch_index=*/13);
    const Literal assumption(model.Add(NewBooleanVariable()), true);

    ASSERT_TRUE(sat_solver->Propagate());
    const int initial_full_calls = inc_propagator.num_full_propagates();

    // Fix trigger = 0 and lit1 = true at level 0, then abort on time limit.
    ASSERT_TRUE(
        integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(trigger, 0)));
    ASSERT_TRUE(sat_solver->AddUnitClause(lit1));
    const double saved_dlimit = time_limit->GetDeterministicLimit();
    time_limit->ChangeDeterministicLimit(0.0);
    ASSERT_TRUE(sat_solver->Propagate());

    if (with_untrail) {
      ASSERT_TRUE(sat_solver->ResetWithGivenAssumptions({assumption}));
    }

    // Restore time limit and add a second level-0 literal before resuming.
    time_limit->ChangeDeterministicLimit(saved_dlimit);
    ASSERT_TRUE(sat_solver->ResetToLevelZero());
    ASSERT_TRUE(sat_solver->AddUnitClause(lit2));
    ASSERT_TRUE(sat_solver->Propagate());

    EXPECT_EQ(inc_propagator.num_full_propagates(), initial_full_calls);
    EXPECT_THAT(inc_propagator.seen_watch_indices(), ElementsAre(7, 13));
  }
}

TEST(GenericLiteralWatcherTest,
     TimeLimitReachedSkipsPropagatorsAtPositiveLevel) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* watcher = model.GetOrCreate<GenericLiteralWatcher>();
  auto* time_limit = model.GetOrCreate<TimeLimit>();

  RecordingIncrementalPropagator inc_propagator;
  const int inc_id = watcher->Register(&inc_propagator);
  const Literal lit(model.Add(NewBooleanVariable()), true);
  watcher->WatchLiteral(lit, inc_id, /*watch_index=*/5);

  ASSERT_TRUE(sat_solver->Propagate());
  const int initial_full_calls = inc_propagator.num_full_propagates();

  time_limit->ChangeDeterministicLimit(0.0);
  EXPECT_NE(sat_solver->EnqueueDecisionAndBackjumpOnConflict(lit),
            kUnsatTrailIndex);
  EXPECT_TRUE(sat_solver->PropagationIsDone());
  EXPECT_TRUE(integer_trail->CurrentBranchHadAnIncompletePropagation());
  EXPECT_EQ(inc_propagator.num_full_propagates(), initial_full_calls);
  EXPECT_TRUE(inc_propagator.seen_watch_indices().empty());
}

TEST(IntegerTrailTest, LowerAndUpperBoundBeforeBasicAndAffine) {
  for (const bool use_new_resolution : {false, true}) {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* trail = model.GetOrCreate<Trail>();
    auto* integer_trail = model.GetOrCreate<IntegerTrail>();
    if (use_new_resolution) {
      integer_trail->UseNewConflictResolution();
    }

    const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
    const Literal b_dec1(model.Add(NewBooleanVariable()), true);
    const Literal b_dec2(model.Add(NewBooleanVariable()), true);
    ASSERT_TRUE(sat_solver->Propagate());

    // Enter decision level 1 and push x in [3, 8].
    ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b_dec1));
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 3),
                                       {b_dec1.Negated()}, {}));
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(x, 8),
                                       {b_dec1.Negated()}, {}));

    const GlobalTrailIndex mid_index{
        .level = trail->CurrentDecisionLevel(),
        .bool_index = trail->Index(),
        .integer_index = integer_trail->Index(),
    };

    // Enter decision level 2 and tighten x to [6, 7].
    ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b_dec2));
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 6),
                                       {b_dec2.Negated()}, {}));
    ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::LowerOrEqual(x, 7),
                                       {b_dec2.Negated()}, {}));

    const GlobalTrailIndex end_index{
        .level = trail->CurrentDecisionLevel(),
        .bool_index = trail->Index(),
        .integer_index = integer_trail->Index(),
    };

    EXPECT_EQ(integer_trail->LowerBoundBefore(x, mid_index), IntegerValue(3));
    EXPECT_EQ(integer_trail->UpperBoundBefore(x, mid_index), IntegerValue(8));
    EXPECT_EQ(integer_trail->LowerBoundBefore(x, end_index), IntegerValue(6));
    EXPECT_EQ(integer_trail->UpperBoundBefore(x, end_index), IntegerValue(7));

    // Constant, positive-coeff, and negative-coeff AffineExpression overloads.
    const AffineExpression kConstExpr(IntegerValue(42));
    const AffineExpression pos_expr(x, IntegerValue(2), IntegerValue(1));
    const AffineExpression neg_expr(x, IntegerValue(-2), IntegerValue(1));
    EXPECT_EQ(integer_trail->LowerBoundBefore(kConstExpr, mid_index),
              IntegerValue(42));
    EXPECT_EQ(integer_trail->UpperBoundBefore(kConstExpr, mid_index),
              IntegerValue(42));
    EXPECT_EQ(integer_trail->LowerBoundBefore(pos_expr, mid_index),
              IntegerValue(7));
    EXPECT_EQ(integer_trail->UpperBoundBefore(pos_expr, mid_index),
              IntegerValue(17));
    EXPECT_EQ(integer_trail->LowerBoundBefore(neg_expr, mid_index),
              IntegerValue(-15));
    EXPECT_EQ(integer_trail->UpperBoundBefore(neg_expr, mid_index),
              IntegerValue(-5));

    // Level-zero / out-of-range source indices safely return level-0 bounds
    // (including Boolean level-0 indices without `integer_index`).
    EXPECT_EQ(integer_trail->LowerBoundBefore(x, GlobalTrailIndex{0, 0}),
              IntegerValue(0));
    EXPECT_EQ(integer_trail->UpperBoundBefore(x, GlobalTrailIndex{0, 0}),
              IntegerValue(10));
    EXPECT_EQ(integer_trail->LowerBoundBefore(x, GlobalTrailIndex{0, 0, 0}),
              IntegerValue(0));
    EXPECT_EQ(integer_trail->UpperBoundBefore(x, GlobalTrailIndex{0, 0, -1}),
              IntegerValue(10));
    if (use_new_resolution) {
      // Boolean GlobalTrailIndex at level 1 includes all integer bounds pushed
      // at or before (1, mid_index.bool_index).
      EXPECT_EQ(integer_trail->LowerBoundBefore(
                    x, GlobalTrailIndex{mid_index.level, mid_index.bool_index}),
                IntegerValue(3));
      EXPECT_EQ(integer_trail->UpperBoundBefore(
                    x, GlobalTrailIndex{mid_index.level, mid_index.bool_index}),
                IntegerValue(8));
    }
  }
}

TEST(IntegerTrailDeathTest,
     LowerBoundBeforeRequiresIntegerIndexWithoutNewResolution) {
  if (!DEBUG_MODE) GTEST_SKIP() << "Moot in opt mode";
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* trail = model.GetOrCreate<Trail>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const Literal b_dec(model.Add(NewBooleanVariable()), true);
  ASSERT_TRUE(sat_solver->Propagate());
  ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b_dec));
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 3),
                                     {b_dec.Negated()}, {}));
  EXPECT_DEATH(
      integer_trail->LowerBoundBefore(
          x, GlobalTrailIndex{trail->CurrentDecisionLevel(), trail->Index()}),
      "IsInteger");
}

TEST(IntegerTrailTest, LowerBoundBeforeHandlesUnlinkedAssociatedLiteral) {
  Model model;
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* trail = model.GetOrCreate<Trail>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  auto* encoder = model.GetOrCreate<IntegerEncoder>();
  integer_trail->UseNewConflictResolution();

  const IntegerVariable x = model.Add(NewIntegerVariable(0, 10));
  const IntegerVariable y = model.Add(NewIntegerVariable(0, 10));
  const Literal b_dec1(model.Add(NewBooleanVariable()), true);
  const Literal b_x_ge_5 = encoder->GetOrCreateAssociatedLiteral(
      IntegerLiteral::GreaterOrEqual(x, 5));
  const Literal b_dec2(model.Add(NewBooleanVariable()), true);
  ASSERT_TRUE(sat_solver->Propagate());

  ASSERT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(b_dec1));
  ASSERT_EQ(trail->CurrentDecisionLevel(), 1);

  // Enqueue b_x_ge_5 at bool_index B0 and b_dec2 at B0 + 1 without running
  // IntegerTrail::Propagate(), then push weaker bound x >= 2 at bool_index
  // B0 + 2 before capturing `source_index`.
  ASSERT_TRUE(integer_trail->EnqueueLiteral(b_x_ge_5, {b_dec1.Negated()}, {}));
  ASSERT_TRUE(integer_trail->EnqueueLiteral(b_dec2, {b_dec1.Negated()}, {}));
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(x, 2),
                                     {b_dec2.Negated()}, {}));

  const GlobalTrailIndex source_index{
      .level = trail->CurrentDecisionLevel(),
      .bool_index = trail->Index(),
      .integer_index = integer_trail->Index(),
  };

  // Push y >= 1 AFTER `source_index` at the exact same (level, bool_index).
  ASSERT_TRUE(integer_trail->Enqueue(IntegerLiteral::GreaterOrEqual(y, 1),
                                     {b_dec2.Negated()}, {}));

  // Propagating b_x_ge_5 calls EnqueueAssociatedIntegerLiteral(x >= 5), which
  // unlinks x >= 2 and appends x >= 5 at a higher integer_trail_index with an
  // earlier GlobalTrailIndex (level 1, bool_index = B0 + 1 < B0 + 2).
  ASSERT_TRUE(sat_solver->Propagate());

  EXPECT_EQ(integer_trail->LowerBoundBefore(x, source_index), IntegerValue(5));
  EXPECT_EQ(integer_trail->LowerBoundBefore(y, source_index), IntegerValue(0));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
