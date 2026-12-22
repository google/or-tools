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

#include "ortools/sat/implied_bounds.h"

#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/strong_vector.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(ImpliedBoundsTest, BasicTest) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();

  const Literal enforcement(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 10)));

  EXPECT_TRUE(ib->Add(enforcement,
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3))));
  EXPECT_TRUE(ib->Add(enforcement.Negated(),
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7))));

  // Here because we are at level-zero everything is propagated right away.
  EXPECT_EQ(integer_trail->LowerBound(var), IntegerValue(3));
  EXPECT_EQ(integer_trail->LevelZeroLowerBound(var), IntegerValue(3));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->LowerBound(var), IntegerValue(3));
}

TEST(ImpliedBoundsTest, BasicTestPositiveLevel) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();

  const Literal enforcement(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 10)));

  // We can do the same at a positive level.
  const Literal to_enqueue(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(sat_solver->ResetToLevelZero());
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(to_enqueue));
  EXPECT_GT(sat_solver->CurrentDecisionLevel(), 0);

  EXPECT_TRUE(ib->Add(enforcement,
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3))));
  EXPECT_TRUE(ib->Add(enforcement.Negated(),
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7))));

  // Now, because the new "root bound" is better, we update both bounds.
  EXPECT_EQ(integer_trail->LowerBound(var), IntegerValue(3));
  EXPECT_EQ(integer_trail->LevelZeroLowerBound(var), IntegerValue(3));

  // And on the next restart, nothing is lost.
  EXPECT_TRUE(sat_solver->ResetToLevelZero());
  EXPECT_EQ(integer_trail->LowerBound(var), IntegerValue(3));
}

// Same test as above but no deduction since parameter is false.
TEST(ImpliedBoundsTest, BasicTestWithFalseParameters) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(false);
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();

  const Literal enforcement(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 10)));

  EXPECT_TRUE(ib->Add(enforcement,
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(3))));
  EXPECT_TRUE(ib->Add(enforcement.Negated(),
                      IntegerLiteral::GreaterOrEqual(var, IntegerValue(7))));

  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_EQ(integer_trail->LowerBound(var), IntegerValue(0));
}

TEST(ImpliedBoundsTest, ReadBoundsFromTrail) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal l(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  // Make sure l has a view.
  const IntegerVariable view(model.Add(NewIntegerVariable(0, 1)));
  model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerEqualValue(
      l, view, IntegerValue(1));

  // So that there is a decision.
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(l));
  EXPECT_TRUE(sat_solver->Propagate());

  // Enqueue a bunch of facts.
  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(2)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(4)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(8)), {l.Negated()}, {}));
  EXPECT_TRUE(integer_trail->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(9)), {l.Negated()}, {}));

  // Read from trail.
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  ib->ProcessIntegerTrail(l);

  std::vector<ImpliedBoundEntry> result = ib->GetImpliedBounds(var);
  EXPECT_EQ(result.size(), 1);
  EXPECT_EQ(result[0].literal_view, view);
  EXPECT_EQ(result[0].lower_bound, IntegerValue(9));
}

TEST(ImpliedBoundsTest, DetectEqualityFromMin) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  ib->Add(literal, IntegerLiteral::LowerOrEqual(var, IntegerValue(0)));

  EXPECT_THAT(
      ib->GetImpliedValues(literal),
      testing::UnorderedElementsAre(testing::Pair(var, IntegerValue(0))));
}

TEST(ImpliedBoundsTest, DetectEqualityFromMax) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, IntegerValue(100)));

  EXPECT_THAT(ib->GetImpliedValues(literal),
              UnorderedElementsAre(Pair(var, IntegerValue(100))));
}

TEST(ImpliedBoundsTest, DetectEqualityFromBothInequalities) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  ib->Add(literal, IntegerLiteral::LowerOrEqual(var, IntegerValue(7)));
  ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, IntegerValue(7)));

  EXPECT_THAT(ib->GetImpliedValues(literal),
              UnorderedElementsAre(Pair(var, IntegerValue(7))));
}

TEST(ImpliedBoundsTest, NoEqualityDetection) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  ib->Add(literal, IntegerLiteral::LowerOrEqual(var, IntegerValue(7)));
  ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, IntegerValue(6)));

  EXPECT_TRUE(ib->GetImpliedValues(literal).empty());
}

TEST(ImpliedBoundsTest, ClearAndDisableImpliedValues) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  EXPECT_TRUE(ib->Add(literal, IntegerLiteral::LowerOrEqual(var, 0)));
  EXPECT_THAT(ib->GetImpliedValues(literal),
              UnorderedElementsAre(Pair(var, IntegerValue(0))));

  ib->ClearAndDisableImpliedValues();
  EXPECT_TRUE(ib->GetImpliedValues(literal).empty());

  const Literal literal2(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(ib->Add(literal2, IntegerLiteral::GreaterOrEqual(var, 100)));
  EXPECT_TRUE(ib->GetImpliedValues(literal2).empty());
  ib->AddLiteralImpliesVarEqValue(literal2, var, IntegerValue(50));
  EXPECT_TRUE(ib->GetImpliedValues(literal2).empty());

  // Bounds and level-zero deductions still work after disabling implied values.
  EXPECT_EQ(ib->GetImpliedBounds(literal2, var).first, IntegerValue(100));
  EXPECT_TRUE(
      ib->Add(literal2.Negated(), IntegerLiteral::GreaterOrEqual(var, 20)));
  EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->LevelZeroLowerBound(var),
            IntegerValue(20));
}

TEST(ImpliedBoundsTest, ClearAndDisable) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_use_implied_bounds(true);
  params->set_linearization_level(1);
  params->set_cut_level(1);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerLiteral(
      literal, IntegerLiteral::GreaterOrEqual(
                   IntegerVariable(model.Add(NewIntegerVariable(0, 1))), 1));
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));

  auto* ib = model.GetOrCreate<ImpliedBounds>();
  EXPECT_TRUE(ib->IsCollectingImpliedValues());
  EXPECT_TRUE(ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, 100)));
  EXPECT_FALSE(ib->GetModelImpliedBounds().empty());
  EXPECT_FALSE(ib->GetImpliedValues(literal).empty());
  EXPECT_TRUE(ib->HasImpliedBounds(var));

  ib->ClearAndDisable();
  EXPECT_FALSE(ib->IsCollectingImpliedValues());
  EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
  EXPECT_TRUE(ib->GetImpliedValues(literal).empty());
  EXPECT_FALSE(ib->HasImpliedBounds(var));
  EXPECT_TRUE(ib->GetImpliedBounds(var).empty());

  // Subsequent Add() and ProcessIntegerTrail() calls are ignored.
  const Literal literal2(model.Add(NewBooleanVariable()), true);
  EXPECT_TRUE(ib->Add(literal2, IntegerLiteral::GreaterOrEqual(var, 50)));
  EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
  EXPECT_EQ(ib->GetImpliedBounds(literal2, var).first, kMinIntegerValue);

  auto* sat_solver = model.GetOrCreate<SatSolver>();
  EXPECT_TRUE(sat_solver->EnqueueDecisionIfNotConflicting(literal2));
  EXPECT_TRUE(sat_solver->Propagate());
  EXPECT_TRUE(model.GetOrCreate<IntegerTrail>()->Enqueue(
      IntegerLiteral::GreaterOrEqual(var, IntegerValue(25)),
      {literal2.Negated()}, {}));
  EXPECT_TRUE(ib->ProcessIntegerTrail(literal2));
  EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
}

TEST(ImpliedBoundsTest, TightensAndIgnoresWeakerImpliedBound) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);

  const Literal literal(model.Add(NewBooleanVariable()), true);
  const IntegerVariable var(model.Add(NewIntegerVariable(0, 100)));
  auto* ib = model.GetOrCreate<ImpliedBounds>();

  EXPECT_TRUE(ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, 10)));
  EXPECT_EQ(ib->GetImpliedBounds(literal, var).first, IntegerValue(10));

  // A weaker implied bound must not overwrite the tighter one.
  EXPECT_TRUE(ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, 5)));
  EXPECT_EQ(ib->GetImpliedBounds(literal, var).first, IntegerValue(10));

  // A tighter implied bound replaces the previous one.
  EXPECT_TRUE(ib->Add(literal, IntegerLiteral::GreaterOrEqual(var, 20)));
  EXPECT_EQ(ib->GetImpliedBounds(literal, var).first, IntegerValue(20));
}

TEST(ImpliedBoundsTest, ExtractElementEncodingUsesImpliedValuesAndReleases) {
  CpModelProto model_proto;
  // Variable 0: x in [0, 10].
  auto* x_proto = model_proto.add_variables();
  x_proto->add_domain(0);
  x_proto->add_domain(10);
  // Variables 1, 2, 3: Booleans b0, b1, b2.
  for (int i = 0; i < 3; ++i) {
    auto* b_proto = model_proto.add_variables();
    b_proto->add_domain(0);
    b_proto->add_domain(1);
  }

  // Place an unenforced non-candidate constraint before the exactly_one so
  // candidate detection must scan past it.
  {
    auto* lin = model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_domain(0);
    lin->add_domain(10);
  }

  // Enforced equalities: b_i => (x == values[i]).
  const int values[3] = {2, 5, 9};
  for (int i = 0; i < 3; ++i) {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(i + 1);
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_domain(values[i]);
    lin->add_domain(values[i]);
  }

  // Unenforced exactly_one(b0, b1, b2) triggers ExtractElementEncoding().
  auto* exo = model_proto.add_constraints()->mutable_exactly_one();
  exo->add_literals(1);
  exo->add_literals(2);
  exo->add_literals(3);

  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/false, &model);
  ExtractEncoding(model_proto, &model);
  ExtractElementEncoding(model_proto, &model);

  auto* mapping = model.GetOrCreate<CpModelMapping>();
  const IntegerVariable x = mapping->Integer(0);
  const auto& encodings = model.GetOrCreate<ElementEncodings>()->Get(x);
  ASSERT_EQ(encodings.size(), 1);
  EXPECT_THAT(encodings.begin()->second,
              UnorderedElementsAre(
                  ValueLiteralPair{IntegerValue(2), mapping->Literal(1)},
                  ValueLiteralPair{IntegerValue(5), mapping->Literal(2)},
                  ValueLiteralPair{IntegerValue(9), mapping->Literal(3)}));

  // Implied values are cleared and disabled once ExtractElementEncoding() ends.
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  EXPECT_TRUE(ib->GetImpliedValues(mapping->Literal(1)).empty());
  EXPECT_TRUE(ib->GetImpliedValues(mapping->Literal(2)).empty());
  EXPECT_TRUE(ib->GetImpliedValues(mapping->Literal(3)).empty());
}

TEST(ImpliedBoundsTest, LoadCpModelDisablesImpliedBoundsAtLinearizationLevel0) {
  // Model with an unenforced exactly_one encoding x in {2, 5, 9} and a
  // bool_or(b0, b1, b2) that triggers GreaterThanAtLeastOneOfDetector.
  auto build_model = [](bool with_exactly_one) {
    CpModelProto model_proto;
    auto* x_proto = model_proto.add_variables();
    x_proto->add_domain(0);
    x_proto->add_domain(10);
    for (int i = 0; i < 3; ++i) {
      auto* b_proto = model_proto.add_variables();
      b_proto->add_domain(0);
      b_proto->add_domain(1);
    }
    const int values[3] = {2, 5, 9};
    for (int i = 0; i < 3; ++i) {
      auto* ct = model_proto.add_constraints();
      ct->add_enforcement_literal(i + 1);
      auto* lin = ct->mutable_linear();
      lin->add_vars(0);
      lin->add_coeffs(1);
      lin->add_domain(values[i]);
      lin->add_domain(with_exactly_one ? values[i] : 10);
    }
    if (with_exactly_one) {
      auto* exo = model_proto.add_constraints()->mutable_exactly_one();
      exo->add_literals(1);
      exo->add_literals(2);
      exo->add_literals(3);
    } else {
      auto* clause = model_proto.add_constraints()->mutable_bool_or();
      clause->add_literals(1);
      clause->add_literals(2);
      clause->add_literals(3);
    }
    return model_proto;
  };

  // With linearization_level == 0 and no element encoding candidates:
  // GreaterThanAtLeastOneOfDetector still deduces x >= 2 before ImpliedBounds
  // is cleared and disabled.
  {
    const CpModelProto model_proto = build_model(/*with_exactly_one=*/false);
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_linearization_level(0);
    params->set_cp_model_probing_level(2);
    LoadCpModel(model_proto, &model);

    const auto* mapping = model.GetOrCreate<CpModelMapping>();
    const IntegerVariable x = mapping->Integer(0);
    EXPECT_EQ(model.GetOrCreate<IntegerTrail>()->LevelZeroLowerBound(x),
              IntegerValue(2));
    auto* ib = model.GetOrCreate<ImpliedBounds>();
    EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
    EXPECT_TRUE(ib->Add(mapping->Literal(1),
                        IntegerLiteral::GreaterOrEqual(x, IntegerValue(7))));
    EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
  }

  // With linearization_level == 0 and an exactly_one constraint:
  // ExtractElementEncoding() still extracts the encoding before ImpliedBounds
  // is cleared and disabled.
  {
    const CpModelProto model_proto = build_model(/*with_exactly_one=*/true);
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_linearization_level(0);
    params->set_cp_model_probing_level(2);
    LoadCpModel(model_proto, &model);

    const auto* mapping = model.GetOrCreate<CpModelMapping>();
    const IntegerVariable x = mapping->Integer(0);
    EXPECT_EQ(model.GetOrCreate<ElementEncodings>()->Get(x).size(), 1);
    auto* ib = model.GetOrCreate<ImpliedBounds>();
    EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
    EXPECT_TRUE(ib->Add(mapping->Literal(1),
                        IntegerLiteral::GreaterOrEqual(x, IntegerValue(7))));
    EXPECT_TRUE(ib->GetModelImpliedBounds().empty());
  }

  // With linearization_level > 0, ImpliedBounds remains active after loading.
  {
    const CpModelProto model_proto = build_model(/*with_exactly_one=*/false);
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_linearization_level(1);
    params->set_cp_model_probing_level(2);
    LoadCpModel(model_proto, &model);

    auto* ib = model.GetOrCreate<ImpliedBounds>();
    EXPECT_FALSE(ib->GetModelImpliedBounds().empty());
  }
}

TEST(ImpliedBoundsTest, ExtractEncodingSkipsImpliedValuesWithoutCandidate) {
  CpModelProto model_proto;
  auto* x_proto = model_proto.add_variables();
  x_proto->add_domain(0);
  x_proto->add_domain(10);
  for (int i = 0; i < 3; ++i) {
    auto* b_proto = model_proto.add_variables();
    b_proto->add_domain(0);
    b_proto->add_domain(1);
  }

  // Enforced equality: b0 => (x == 5).
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(1);
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_domain(5);
    lin->add_domain(5);
  }
  // An enforced exactly_one is not an element-encoding candidate.
  {
    auto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(3);
    auto* exo = ct->mutable_exactly_one();
    exo->add_literals(1);
    exo->add_literals(2);
  }

  Model model;
  model.GetOrCreate<SatParameters>()->set_use_implied_bounds(true);
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/false, &model);
  ExtractEncoding(model_proto, &model);

  auto* mapping = model.GetOrCreate<CpModelMapping>();
  auto* ib = model.GetOrCreate<ImpliedBounds>();
  EXPECT_TRUE(ib->GetImpliedValues(mapping->Literal(1)).empty());
}

TEST(DetectLinearEncodingOfProductsTest, MatchingElementEncodings) {
  Model model;
  const Literal l0(model.Add(NewBooleanVariable()), true);
  const Literal l1(model.Add(NewBooleanVariable()), true);
  const Literal l2(model.Add(NewBooleanVariable()), true);
  const Literal l3(model.Add(NewBooleanVariable()), true);

  model.Add(NewIntegerVariableFromLiteral(l0));
  model.Add(NewIntegerVariableFromLiteral(l1));
  model.Add(NewIntegerVariableFromLiteral(l2));
  model.Add(NewIntegerVariableFromLiteral(l3));

  const IntegerVariable x0(model.Add(NewIntegerVariable(0, 100)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(0, 100)));
  auto* element_encodings = model.GetOrCreate<ElementEncodings>();
  element_encodings->Add(x0,
                         {{IntegerValue(2), l0},
                          {IntegerValue(4), l1},
                          {IntegerValue(2), l2},
                          {IntegerValue(10), l3}},
                         2);
  element_encodings->Add(x1,
                         {{IntegerValue(3), l0},
                          {IntegerValue(10), l1},
                          {IntegerValue(20), l2},
                          {IntegerValue(30), l3}},
                         2);
  LinearConstraintBuilder builder(&model);
  builder.AddConstant(IntegerValue(-1));  // To be cleared.
  EXPECT_TRUE(
      model.GetOrCreate<ProductDecomposer>()->TryToLinearize(x0, x1, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "34*I1 34*I2 294*I3 + 6");

  builder.Clear();
  EXPECT_TRUE(
      model.GetOrCreate<ProductDecomposer>()->TryToLinearize(x1, x0, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "34*I1 34*I2 294*I3 + 6");
}

TEST(DetectLinearEncodingOfProductsTest, MatchingEncodingAndSizeTwoEncoding) {
  Model model;
  const Literal l0(model.Add(NewBooleanVariable()), true);
  const Literal l1(model.Add(NewBooleanVariable()), true);
  const Literal l2(model.Add(NewBooleanVariable()), true);
  const Literal l3(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(0, 100)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));
  auto* element_encodings = model.GetOrCreate<ElementEncodings>();
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  element_encodings->Add(x0,
                         {{IntegerValue(2), l0},
                          {IntegerValue(4), l1},
                          {IntegerValue(2), l2},
                          {IntegerValue(10), l3}},
                         2);
  integer_encoder->AssociateToIntegerEqualValue(l2, x1, IntegerValue(7));
  model.Add(NewIntegerVariableFromLiteral(l0));
  model.Add(NewIntegerVariableFromLiteral(l1));
  model.Add(NewIntegerVariableFromLiteral(l2));
  model.Add(NewIntegerVariableFromLiteral(l3));

  LinearConstraintBuilder builder(&model);
  builder.AddConstant(IntegerValue(-1));  // To be cleared.
  EXPECT_TRUE(
      model.GetOrCreate<ProductDecomposer>()->TryToLinearize(x0, x1, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "12*I3 2*I4 48*I5 + 12");

  EXPECT_TRUE(
      model.GetOrCreate<ProductDecomposer>()->TryToLinearize(x1, x0, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "12*I3 2*I4 48*I5 + 12");
}

TEST(DetectLinearEncodingOfProductsTest, BooleanAffinePosPosProduct) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const AffineExpression left(var, IntegerValue(2), IntegerValue(-1));
  const AffineExpression right(var, IntegerValue(3), IntegerValue(1));

  LinearConstraintBuilder builder(&model);
  util_intops::StrongVector<IntegerVariable, double> lp_values(2, 0.0);

  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }

  builder.Clear();
  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      right, left, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }
}

TEST(DetectLinearEncodingOfProductsTest, BooleanAffinePosNegProduct) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const AffineExpression left(var, IntegerValue(2), IntegerValue(-1));
  const AffineExpression right(NegationOf(var), IntegerValue(3),
                               IntegerValue(1));

  LinearConstraintBuilder builder(&model);
  util_intops::StrongVector<IntegerVariable, double> lp_values(2, 0.0);

  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }
  builder.Clear();
  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      right, left, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }
}

TEST(DetectLinearEncodingOfProductsTest, BooleanAffineNegNegProduct) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 1));
  const AffineExpression left(NegationOf(var), IntegerValue(2),
                              IntegerValue(-1));
  const AffineExpression right(NegationOf(var), IntegerValue(3),
                               IntegerValue(1));

  LinearConstraintBuilder builder(&model);
  util_intops::StrongVector<IntegerVariable, double> lp_values(2, 0.0);

  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }

  builder.Clear();
  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      right, left, &builder));
  for (int value : {0, 1}) {
    lp_values[var] = static_cast<double>(value);
    lp_values[NegationOf(var)] = static_cast<double>(-value);
    EXPECT_EQ(builder.BuildExpression().LpValue(lp_values),
              left.LpValue(lp_values) * right.LpValue(lp_values));
  }
}

TEST(DetectLinearEncodingOfProductsTest, NoDetectionWhenNotBooleanA) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 2));
  const AffineExpression left(var, IntegerValue(2), IntegerValue(-1));
  const AffineExpression right(var, IntegerValue(3), IntegerValue(1));

  LinearConstraintBuilder builder(&model);
  EXPECT_FALSE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
}

TEST(DetectLinearEncodingOfProductsTest, NoDetectionWhenNotBooleanB) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(-1, 1));
  const AffineExpression left(var, IntegerValue(2), IntegerValue(-1));
  const AffineExpression right(var, IntegerValue(3), IntegerValue(1));

  LinearConstraintBuilder builder(&model);
  EXPECT_FALSE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
}

TEST(DetectLinearEncodingOfProductsTest, AffineTimesConstant) {
  Model model;
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 5));
  const AffineExpression left(var, IntegerValue(2), IntegerValue(-1));
  const AffineExpression right = IntegerValue(3);

  LinearConstraintBuilder builder(&model);
  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      left, right, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "6*I0 + -3");

  EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()->TryToLinearize(
      right, left, &builder));
  EXPECT_EQ(builder.BuildExpression().DebugString(), "6*I0 + -3");
}

TEST(DecomposeProductTest, MatchingElementEncodings) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const Literal l1(model.Add(NewBooleanVariable()), true);
  const Literal l2(model.Add(NewBooleanVariable()), true);
  const Literal l3(model.Add(NewBooleanVariable()), true);

  model.Add(NewIntegerVariableFromLiteral(l0));
  model.Add(NewIntegerVariableFromLiteral(l1));
  model.Add(NewIntegerVariableFromLiteral(l2));
  model.Add(NewIntegerVariableFromLiteral(l3));

  const IntegerVariable x0(model.Add(NewIntegerVariable(0, 100)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(0, 100)));

  auto* element_encodings = model.GetOrCreate<ElementEncodings>();
  element_encodings->Add(x0,
                         {{IntegerValue(2), l0},
                          {IntegerValue(4), l1},
                          {IntegerValue(2), l2},
                          {IntegerValue(10), l3}},
                         2);
  element_encodings->Add(x1,
                         {{IntegerValue(3), l0},
                          {IntegerValue(10), l1},
                          {IntegerValue(20), l2},
                          {IntegerValue(30), l3}},
                         2);

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0, IntegerValue(2), IntegerValue(3)},
      {l1, IntegerValue(4), IntegerValue(10)},
      {l2, IntegerValue(2), IntegerValue(20)},
      {l3, IntegerValue(10), IntegerValue(30)},
  };
  ASSERT_FALSE(terms_a.empty());
  EXPECT_EQ(terms_a, expected_terms_a);

  const std::vector<LiteralValueValue> terms_b =
      decomposer->TryToDecompose(x1, x0);
  const std::vector<LiteralValueValue> expected_terms_b = {
      {l0, IntegerValue(3), IntegerValue(2)},
      {l1, IntegerValue(10), IntegerValue(4)},
      {l2, IntegerValue(20), IntegerValue(2)},
      {l3, IntegerValue(30), IntegerValue(10)},
  };
  ASSERT_FALSE(terms_b.empty());
  EXPECT_EQ(terms_b, expected_terms_b);
}

TEST(DecomposeProductTest, MatchingEncodingAndSizeTwoEncoding) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const Literal l1(model.Add(NewBooleanVariable()), true);
  const Literal l2(model.Add(NewBooleanVariable()), true);
  const Literal l3(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(0, 100)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));

  auto* element_encodings = model.GetOrCreate<ElementEncodings>();
  element_encodings->Add(x0,
                         {{IntegerValue(2), l0},
                          {IntegerValue(4), l1},
                          {IntegerValue(2), l2},
                          {IntegerValue(10), l3}},
                         2);

  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(l2, x1, IntegerValue(7));
  model.Add(NewIntegerVariableFromLiteral(l0));
  model.Add(NewIntegerVariableFromLiteral(l1));
  model.Add(NewIntegerVariableFromLiteral(l2));
  model.Add(NewIntegerVariableFromLiteral(l3));

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0, IntegerValue(2), IntegerValue(6)},
      {l1, IntegerValue(4), IntegerValue(6)},
      {l2, IntegerValue(2), IntegerValue(7)},
      {l3, IntegerValue(10), IntegerValue(6)},
  };
  EXPECT_EQ(terms_a, expected_terms_a);

  const std::vector<LiteralValueValue> terms_b =
      decomposer->TryToDecompose(x1, x0);
  const std::vector<LiteralValueValue> expected_terms_b = {
      {l0, IntegerValue(6), IntegerValue(2)},
      {l1, IntegerValue(6), IntegerValue(4)},
      {l2, IntegerValue(7), IntegerValue(2)},
      {l3, IntegerValue(6), IntegerValue(10)},
  };
  EXPECT_EQ(terms_b, expected_terms_b);
}

TEST(DecomposeProductTest, MatchingSizeTwoEncodingsFirstFirst) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(5, 6)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));

  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(l0, x0, IntegerValue(5));
  integer_encoder->AssociateToIntegerEqualValue(l0, x1, IntegerValue(6));

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0, IntegerValue(5), IntegerValue(6)},
      {l0.Negated(), IntegerValue(6), IntegerValue(7)},
  };
  EXPECT_EQ(terms_a, expected_terms_a);
}

TEST(DecomposeProductTest, MatchingSizeTwoEncodingsFirstLast) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(5, 6)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));

  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(l0, x0, IntegerValue(5));
  integer_encoder->AssociateToIntegerEqualValue(l0, x1, IntegerValue(7));

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0, IntegerValue(5), IntegerValue(7)},
      {l0.Negated(), IntegerValue(6), IntegerValue(6)},
  };
  EXPECT_EQ(terms_a, expected_terms_a);
}

TEST(DecomposeProductTest, MatchingSizeTwoEncodingslastFirst) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(5, 6)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));

  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(l0, x0, IntegerValue(6));
  integer_encoder->AssociateToIntegerEqualValue(l0, x1, IntegerValue(6));

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0.Negated(), IntegerValue(5), IntegerValue(7)},
      {l0, IntegerValue(6), IntegerValue(6)},
  };
  EXPECT_EQ(terms_a, expected_terms_a);
}

TEST(DecomposeProductTest, MatchingSizeTwoEncodingsLastLast) {
  Model model;

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x0(model.Add(NewIntegerVariable(5, 6)));
  const IntegerVariable x1(model.Add(NewIntegerVariable(6, 7)));

  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
  integer_encoder->AssociateToIntegerEqualValue(l0, x0, IntegerValue(6));
  integer_encoder->AssociateToIntegerEqualValue(l0, x1, IntegerValue(7));

  auto* decomposer = model.GetOrCreate<ProductDecomposer>();
  const std::vector<LiteralValueValue> terms_a =
      decomposer->TryToDecompose(x0, x1);
  const std::vector<LiteralValueValue> expected_terms_a = {
      {l0.Negated(), IntegerValue(5), IntegerValue(6)},
      {l0, IntegerValue(6), IntegerValue(7)},
  };
  EXPECT_EQ(terms_a, expected_terms_a);
}

TEST(ProductDetectorTest, BasicCases) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_detect_linearized_product(true);
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  auto* detector = model.GetOrCreate<ProductDetector>();
  detector->ProcessTernaryClause(Literals({+1, +2, +3}));
  detector->ProcessBinaryClause(Literals({-1, -2}));
  detector->ProcessBinaryClause(Literals({-1, -3}));
  EXPECT_EQ(kNoLiteralIndex, detector->GetProduct(Literal(-1), Literal(-2)));
  EXPECT_EQ(kNoLiteralIndex, detector->GetProduct(Literal(-1), Literal(-3)));
  EXPECT_EQ(Literal(+1).Index(),
            detector->GetProduct(Literal(-2), Literal(-3)));
}

TEST(ProductDetectorTest, BasicIntCase1) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_detect_linearized_product(true);
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  auto* detector = model.GetOrCreate<ProductDetector>();

  IntegerVariable x(10);
  IntegerVariable y(20);
  detector->ProcessConditionalZero(Literal(+1), x);
  detector->ProcessConditionalEquality(Literal(-1), x, y);

  EXPECT_EQ(x, detector->GetProduct(Literal(-1), y));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(-1), x));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(1), x));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(1), y));
}

TEST(ProductDetectorTest, BasicIntCase2) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_detect_linearized_product(true);
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  auto* detector = model.GetOrCreate<ProductDetector>();

  IntegerVariable x(10);
  IntegerVariable y(20);
  detector->ProcessConditionalEquality(Literal(-1), x, y);
  detector->ProcessConditionalZero(Literal(+1), x);

  EXPECT_EQ(x, detector->GetProduct(Literal(-1), y));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(-1), x));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(1), x));
  EXPECT_EQ(kNoIntegerVariable, detector->GetProduct(Literal(1), y));
}

TEST(ProductDetectorTest, RLT) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_add_rlt_cuts(true);
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  auto* detector = model.GetOrCreate<ProductDetector>();
  auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();

  const Literal l0(model.Add(NewBooleanVariable()), true);
  const IntegerVariable x(model.Add(NewIntegerVariable(0, 1)));
  integer_encoder->AssociateToIntegerEqualValue(l0, x, IntegerValue(1));

  const Literal l1(model.Add(NewBooleanVariable()), true);
  const IntegerVariable y(model.Add(NewIntegerVariable(0, 1)));
  integer_encoder->AssociateToIntegerEqualValue(l1, y, IntegerValue(1));

  const Literal l2(model.Add(NewBooleanVariable()), true);
  const IntegerVariable z(model.Add(NewIntegerVariable(0, 1)));
  integer_encoder->AssociateToIntegerEqualValue(l2, z, IntegerValue(1));

  // X + (1 - Y) + Z >= 1
  detector->ProcessTernaryClause(Literals({+1, -2, +3}));

  // Let's choose values so that X + Z >= Y is tight.
  util_intops::StrongVector<IntegerVariable, double> lp_values(10, 0.0);
  lp_values[x] = 0.7;
  lp_values[y] = 0.9;
  lp_values[z] = 0.2;
  std::vector<IntegerVariable> lp_vars = {x, y, z};
  detector->InitializeBooleanRLTCuts(lp_vars, lp_values);

  // (1 - X) * Y <= Z,   0.3 * 0.9 == 0.27 <= 0.2,   interesting!
  // (1 - X) * (1 - Z) <= (1 - Y), 0.3 * 0.8 == 0.24 <= 0.1,   interesting !
  // Y * (1 - Z) <= X,  0.9 * 0.8 == 0.72 <= 0.7,  interesting !
  EXPECT_THAT(detector->BoolRLTCandidates(NegationOf(x)),
              UnorderedElementsAre(y, NegationOf(z)));
  EXPECT_THAT(detector->BoolRLTCandidates(y),
              UnorderedElementsAre(NegationOf(x), NegationOf(z)));
  EXPECT_THAT(detector->BoolRLTCandidates(NegationOf(z)),
              UnorderedElementsAre(y, NegationOf(x)));

  // And we can recover the literal ub.
  EXPECT_EQ(detector->LiteralProductUpperBound(NegationOf(x), y), z);
  EXPECT_EQ(detector->LiteralProductUpperBound(NegationOf(x), NegationOf(z)),
            NegationOf(y));
  EXPECT_EQ(detector->LiteralProductUpperBound(y, NegationOf(z)), x);

  // If we change values, we might get fewer candidates though
  lp_values[x] = 0.0;
  lp_values[y] = 0.2;
  lp_values[z] = 0.2;
  detector->InitializeBooleanRLTCuts(lp_vars, lp_values);

  // (1 - X) * Y <= Z,   1.0 * 0.2 <= 0.2,  tight, but not interesting.
  // (1 - X) * (1 - Z) <= (1 - Y), 1.0 * 0.8 <= 0.8  tight, but not interesting.
  // Y * (1 - Z) <= X,  0.2 * 0.8 <= 0.0,  interesting !
  EXPECT_THAT(detector->BoolRLTCandidates(y),
              UnorderedElementsAre(NegationOf(z)));
  EXPECT_THAT(detector->BoolRLTCandidates(NegationOf(z)),
              UnorderedElementsAre(y));
}

TEST(DetectLinearEncodingOfProductsTest,
     ReconcileSize2WithManyModeImplications) {
  // 4 modes {m0..m3}: durations {0, 4, 8, 12} (element-encoded),
  // demands {3, 3, 5, 5} (size-2 affine demand = 3 + 2 * b_dem).
  for (const bool use_amo_cliques : {false, true}) {
    Model model;
    const Literal m0(model.Add(NewBooleanVariable()), true);
    const Literal m1(model.Add(NewBooleanVariable()), true);
    const Literal m2(model.Add(NewBooleanVariable()), true);
    const Literal m3(model.Add(NewBooleanVariable()), true);
    const Literal b_dem(model.Add(NewBooleanVariable()), true);

    EXPECT_TRUE(
        model.GetOrCreate<SatSolver>()->AddProblemClause({m0, m1, m2, m3}));
    auto* implications = model.GetOrCreate<BinaryImplicationGraph>();
    EXPECT_TRUE(implications->AddAtMostOne({m0, m1, m2, m3}));
    if (use_amo_cliques) {
      EXPECT_TRUE(implications->AddAtMostOne({b_dem, m0, m1}));
      EXPECT_TRUE(implications->AddAtMostOne({b_dem.Negated(), m2, m3}));
    } else {
      implications->AddImplication(m0, b_dem.Negated());
      implications->AddImplication(m1, b_dem.Negated());
      implications->AddImplication(m2, b_dem);
      implications->AddImplication(m3, b_dem);
    }

    const IntegerVariable size = model.Add(NewIntegerVariable(0, 12));
    const IntegerVariable b_var = model.Add(NewIntegerVariable(0, 1));
    auto* integer_encoder = model.GetOrCreate<IntegerEncoder>();
    integer_encoder->AssociateToIntegerEqualValue(b_dem, b_var,
                                                  IntegerValue(1));
    auto* element_encodings = model.GetOrCreate<ElementEncodings>();
    element_encodings->Add(size,
                           {{IntegerValue(0), m0},
                            {IntegerValue(4), m1},
                            {IntegerValue(8), m2},
                            {IntegerValue(12), m3}},
                           /*key=*/1);

    model.Add(NewIntegerVariableFromLiteral(m0));
    model.Add(NewIntegerVariableFromLiteral(m1));
    model.Add(NewIntegerVariableFromLiteral(m2));
    model.Add(NewIntegerVariableFromLiteral(m3));

    const AffineExpression demand_expr(b_var, IntegerValue(2), IntegerValue(3));
    auto* decomposer = model.GetOrCreate<ProductDecomposer>();
    const std::vector<LiteralValueValue> decomp =
        decomposer->TryToDecompose(size, demand_expr);
    ASSERT_EQ(decomp.size(), 4);
    EXPECT_THAT(decomp,
                UnorderedElementsAre(
                    LiteralValueValue{m0, IntegerValue(0), IntegerValue(3)},
                    LiteralValueValue{m1, IntegerValue(4), IntegerValue(3)},
                    LiteralValueValue{m2, IntegerValue(8), IntegerValue(5)},
                    LiteralValueValue{m3, IntegerValue(12), IntegerValue(5)}));

    // Symmetric order (size2 left, element right).
    const std::vector<LiteralValueValue> rev_decomp =
        decomposer->TryToDecompose(demand_expr, size);
    EXPECT_THAT(rev_decomp,
                UnorderedElementsAre(
                    LiteralValueValue{m0, IntegerValue(3), IntegerValue(0)},
                    LiteralValueValue{m1, IntegerValue(3), IntegerValue(4)},
                    LiteralValueValue{m2, IntegerValue(5), IntegerValue(8)},
                    LiteralValueValue{m3, IntegerValue(5), IntegerValue(12)}));

    LinearConstraintBuilder builder(&model);
    ASSERT_TRUE(decomposer->TryToLinearize(size, demand_expr, &builder));
    const LinearExpression expr = builder.BuildExpression();
    EXPECT_EQ(expr.offset, IntegerValue(0));
    EXPECT_EQ(expr.vars.size(), 3);
    EXPECT_THAT(expr.coeffs,
                UnorderedElementsAre(IntegerValue(12), IntegerValue(40),
                                     IntegerValue(60)));
  }

  // Negative control: if one mode (m3) does NOT imply either value of b_dem,
  // reconciliation must return empty rather than guessing.
  {
    Model model;
    const Literal m0(model.Add(NewBooleanVariable()), true);
    const Literal m1(model.Add(NewBooleanVariable()), true);
    const Literal m2(model.Add(NewBooleanVariable()), true);
    const Literal m3(model.Add(NewBooleanVariable()), true);
    const Literal b_dem(model.Add(NewBooleanVariable()), true);
    EXPECT_TRUE(
        model.GetOrCreate<SatSolver>()->AddProblemClause({m0, m1, m2, m3}));
    auto* implications = model.GetOrCreate<BinaryImplicationGraph>();
    EXPECT_TRUE(implications->AddAtMostOne({m0, m1, m2, m3}));
    implications->AddImplication(m0, b_dem.Negated());
    implications->AddImplication(m1, b_dem.Negated());
    implications->AddImplication(m2, b_dem);
    const IntegerVariable size = model.Add(NewIntegerVariable(2, 12));
    const IntegerVariable b_var = model.Add(NewIntegerVariable(0, 1));
    model.GetOrCreate<IntegerEncoder>()->AssociateToIntegerEqualValue(
        b_dem, b_var, IntegerValue(1));
    model.GetOrCreate<ElementEncodings>()->Add(size,
                                               {{IntegerValue(2), m0},
                                                {IntegerValue(4), m1},
                                                {IntegerValue(8), m2},
                                                {IntegerValue(12), m3}},
                                               /*key=*/1);
    const AffineExpression demand_expr(b_var, IntegerValue(2), IntegerValue(3));
    EXPECT_TRUE(model.GetOrCreate<ProductDecomposer>()
                    ->TryToDecompose(size, demand_expr)
                    .empty());
  }
}

TEST(DetectLinearEncodingOfProductsTest,
     PresolvedMultiModeCumulativeDecomposesFewDistinctValues) {
  // End-to-end: presolve a multi-mode task (4 modes with durations {0, 4, 8,
  // 12} and only 2 distinct demands {3, 3, 5, 5}), load into Model, and check
  // SchedulingDemandHelper recovers all 4 decomposed energy terms.
  CpModelProto initial_model;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // m0..m3
  }
  const int start = 4;
  const int dur = 5;
  const int end = 6;
  const int dem = 7;
  FillDomainInProto(Domain(0, 20), initial_model.add_variables());
  FillDomainInProto(Domain::FromValues({0, 4, 8, 12}),
                    initial_model.add_variables());
  FillDomainInProto(Domain(0, 32), initial_model.add_variables());
  FillDomainInProto(Domain::FromValues({3, 5}), initial_model.add_variables());

  ConstraintProto* exo = initial_model.add_constraints();
  for (int i = 0; i < 4; ++i) exo->mutable_exactly_one()->add_literals(i);

  const int durs[4] = {0, 4, 8, 12};
  const int dems[4] = {3, 3, 5, 5};
  for (int i = 0; i < 4; ++i) {
    ConstraintProto* c_dur = initial_model.add_constraints();
    c_dur->add_enforcement_literal(i);
    c_dur->mutable_linear()->add_vars(dur);
    c_dur->mutable_linear()->add_coeffs(1);
    c_dur->mutable_linear()->add_domain(durs[i]);
    c_dur->mutable_linear()->add_domain(durs[i]);

    ConstraintProto* c_dem = initial_model.add_constraints();
    c_dem->add_enforcement_literal(i);
    c_dem->mutable_linear()->add_vars(dem);
    c_dem->mutable_linear()->add_coeffs(1);
    c_dem->mutable_linear()->add_domain(dems[i]);
    c_dem->mutable_linear()->add_domain(dems[i]);
  }
  // Interval constraint (idx = 9) and cumulative (idx = 10).
  const int itv_idx = initial_model.constraints_size();
  ConstraintProto* itv = initial_model.add_constraints();
  itv->mutable_interval()->mutable_start()->add_vars(start);
  itv->mutable_interval()->mutable_start()->add_coeffs(1);
  itv->mutable_interval()->mutable_size()->add_vars(dur);
  itv->mutable_interval()->mutable_size()->add_coeffs(1);
  itv->mutable_interval()->mutable_end()->add_vars(end);
  itv->mutable_interval()->mutable_end()->add_coeffs(1);

  // Need a second interval before adding cumulative so vector growth doesn't
  // invalidate pointers.
  const int itv2_idx = initial_model.constraints_size();
  ConstraintProto* itv2 = initial_model.add_constraints();
  itv2->mutable_interval()->mutable_start()->set_offset(0);
  itv2->mutable_interval()->mutable_size()->set_offset(10);
  itv2->mutable_interval()->mutable_end()->set_offset(10);

  ConstraintProto* cum = initial_model.add_constraints();
  cum->mutable_cumulative()->mutable_capacity()->set_offset(5);
  cum->mutable_cumulative()->add_intervals(itv_idx);
  cum->mutable_cumulative()->add_demands()->add_vars(dem);
  cum->mutable_cumulative()->mutable_demands(0)->add_coeffs(1);
  cum->mutable_cumulative()->add_intervals(itv2_idx);
  cum->mutable_cumulative()->add_demands()->set_offset(1);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  Model presolve_model;
  CpModelProto working_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> postsolve_mapping;
  PresolveContext context(&presolve_model, &working_model, &mapping_model);
  PresolveCpModel(&context, &postsolve_mapping);

  Model load_model;
  load_model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadCpModel(working_model, &load_model);
  auto* repo = load_model.GetOrCreate<IntervalsRepository>();
  repo->InitAllDecomposedEnergies();

  int cum_interval_idx = -1;
  std::vector<AffineExpression> cum_demands;
  std::vector<IntervalVariable> cum_intervals;
  auto* mapping = load_model.GetOrCreate<CpModelMapping>();
  for (int c = 0; c < working_model.constraints_size(); ++c) {
    const ConstraintProto& ct = working_model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kCumulative) continue;
    for (int i = 0; i < ct.cumulative().intervals_size(); ++i) {
      const int itv_c = ct.cumulative().intervals(i);
      const IntervalVariable iv = mapping->Interval(itv_c);
      cum_intervals.push_back(iv);
      cum_demands.push_back(mapping->Affine(ct.cumulative().demands(i)));
      if (!working_model.constraints(itv_c).interval().size().vars().empty()) {
        cum_interval_idx = i;
      }
    }
  }
  ASSERT_GE(cum_interval_idx, 0);
  auto* helper =
      repo->GetOrCreateHelper(/*enforcement_literals=*/{}, cum_intervals);
  SchedulingDemandHelper* demands_helper =
      repo->GetOrCreateDemandHelper(helper, cum_demands);
  const std::vector<LiteralValueValue>& energy =
      demands_helper->DecomposedEnergies()[cum_interval_idx];
  ASSERT_EQ(energy.size(), 4);
  std::vector<std::pair<int64_t, int64_t>> pairs;
  for (const LiteralValueValue& term : energy) {
    pairs.push_back({term.left_value.value(), term.right_value.value()});
  }
  EXPECT_THAT(pairs, UnorderedElementsAre(Pair(0, 3), Pair(4, 3), Pair(8, 5),
                                          Pair(12, 5)));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
