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

#include "ortools/sat/linear_relaxation.h"

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/glop/lp_solver.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

TEST(AppendRelaxationForEqualityEncodingTest, DomainOfSize2) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({4, 8})));
  encoder->FullyEncodeVariable(var);

  // Initially we don't have a view, so this should return false.
  LinearRelaxation relaxation;
  int num_tight = 0;
  int num_loose = 0;
  AppendRelaxationForEqualityEncoding(var, model, &relaxation, &num_tight,
                                      &num_loose);
  EXPECT_EQ(num_tight, 0);
  EXPECT_EQ(num_loose, 0);

  // Make sure all literals have a view.
  for (const auto literal_value : encoder->FullDomainEncoding(var)) {
    model.Add(NewIntegerVariableFromLiteral(literal_value.literal));
  }
  AppendRelaxationForEqualityEncoding(var, model, &relaxation, &num_tight,
                                      &num_loose);
  EXPECT_EQ(num_tight, 1);

  // In this case, because there are just two values, we should get a literal
  // and its negation, so just one constraint (the first one is empty).
  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].num_terms, 0);

  // The variable (0) is equal to 8 - 4 * [var == 4].
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "8 <= 1*I0 4*I1 <= 8");
}

// Convert the at_most_one to a linear constraint and call DebugString().
std::string AtMostOneAsString(absl::Span<const Literal> at_most_one,
                              Model* model) {
  LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(1));
  for (const Literal literal : at_most_one) {
    const bool unused [[maybe_unused]] =
        lc.AddLiteralTerm(literal, IntegerValue(1));
  }
  return lc.Build().DebugString();
}

TEST(AppendRelaxationForEqualityEncodingTest, DomainOfSize4) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({1, 5, 8, 9})));
  encoder->FullyEncodeVariable(var);

  // Make sure all relevant literals have a view.
  for (const auto literal_value : encoder->FullDomainEncoding(var)) {
    model.Add(NewIntegerVariableFromLiteral(literal_value.literal));
  }

  LinearRelaxation relaxation;
  int num_tight = 0;
  int num_loose = 0;
  AppendRelaxationForEqualityEncoding(var, model, &relaxation, &num_tight,
                                      &num_loose);

  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1 <= 1*I1 1*I2 1*I3 1*I4");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "1 <= 1*I0 -4*I2 -7*I3 -8*I4 <= 1");

  EXPECT_EQ(relaxation.at_most_ones.size(), 1);
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[0], &model),
            "1*I1 1*I2 1*I3 1*I4 <= 1");
}

TEST(AppendRelaxationForEqualityEncodingTest, PartialEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));
  for (const int value : {1, 5}) {
    encoder->AssociateToIntegerEqualValue(
        Literal(model.Add(NewBooleanVariable()), true), var,
        IntegerValue(value));
  }

  // Make sure all relevant literals have a view.
  for (const auto literal_value : encoder->PartialDomainEncoding(var)) {
    model.Add(NewIntegerVariableFromLiteral(literal_value.literal));
  }

  // The encoded values should be 0, 1 and 5, so the min/max not encoded should
  // be 2 and 10.
  LinearRelaxation relaxation;
  int num_tight = 0;
  int num_loose = 0;
  AppendRelaxationForEqualityEncoding(var, model, &relaxation, &num_tight,
                                      &num_loose);
  EXPECT_EQ(num_tight, 0);
  EXPECT_EQ(num_loose, 2);

  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "2 <= 1*I0 2*I1 1*I2 -3*I3");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "1*I0 10*I1 9*I2 5*I3 <= 10");

  EXPECT_EQ(relaxation.at_most_ones.size(), 1);
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[0], &model),
            "1*I1 1*I2 1*I3 <= 1");
}

TEST(AppendPartialGreaterThanEncodingRelaxationTest, FullEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var =
      model.Add(NewIntegerVariable(Domain::FromValues({1, 5, 8, 9})));
  encoder->FullyEncodeVariable(var);

  // Make sure all >= literals have a view.
  for (const auto value_literal : encoder->PartialGreaterThanEncoding(var)) {
    model.Add(NewIntegerVariableFromLiteral(value_literal.literal));
  }

  LinearRelaxation relaxation;
  AppendPartialGreaterThanEncodingRelaxation(var, model, &relaxation);

  // The implications.
  EXPECT_EQ(relaxation.at_most_ones.size(), 2);
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[0], &model),
            "-1*I1 1*I2 <= 0");
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[1], &model),
            "-1*I2 1*I3 <= 0");

  // The "diffs" are 4,3,1.
  // Because here we have a full encoding, we actually have == 1.
  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1 <= 1*I0 -4*I1 -3*I2 -1*I3");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "-1 <= -1*I0 4*I1 3*I2 1*I3");
}

TEST(AppendPartialGreaterThanEncodingRelaxationTest, PartialEncoding) {
  Model model;
  IntegerEncoder* encoder = model.GetOrCreate<IntegerEncoder>();
  const IntegerVariable var = model.Add(NewIntegerVariable(0, 10));

  // Create a literal for  var >= 1, var >= 2 and var >= 6
  for (const int value : {1, 2, 6}) {
    encoder->AssociateToIntegerLiteral(
        Literal(model.Add(NewBooleanVariable()), true),
        IntegerLiteral::GreaterOrEqual(var, IntegerValue(value)));
  }

  // Make sure all >= literals have a view.
  for (const auto value_literal : encoder->PartialGreaterThanEncoding(var)) {
    model.Add(NewIntegerVariableFromLiteral(value_literal.literal));
  }

  LinearRelaxation relaxation;
  AppendPartialGreaterThanEncodingRelaxation(var, model, &relaxation);

  // The implications.
  EXPECT_EQ(relaxation.at_most_ones.size(), 2);
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[0], &model),
            "-1*I1 1*I2 <= 0");
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[1], &model),
            "-1*I2 1*I3 <= 0");

  // The first constraint is var >= 0 + (>=1) + (>=2) + 4*(>=6)
  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "0 <= 1*I0 -1*I1 -1*I2 -4*I3");

  // The second is var <= (>=1) + 4*(>=2) + 5*(>=6) which gives the bounds
  // <=0,<=1,<=5 and <=10.
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "0 <= -1*I0 1*I1 4*I2 5*I3");
}

TEST(TryToLinearizeConstraint, BoolOr) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ -2, 2 ] }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "-1 <= -1*I0 -1*I1 1*I2");
}

TEST(TryToLinearizeConstraint, BoolOrLevel1) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      bool_or { literals: [ -2, 2 ] }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
  EXPECT_EQ(relaxation.at_most_ones.size(), 0);
}

TEST(TryToLinearizeConstraint, BoolAndSingleEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 0
      bool_and { literals: [ -2, 2 ] }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  EXPECT_EQ(relaxation.at_most_ones.size(), 2);
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[0], &model),
            "1*I0 1*I1 <= 1");
  EXPECT_EQ(AtMostOneAsString(relaxation.at_most_ones[1], &model),
            "1*I0 -1*I2 <= 0");
}

TEST(TryToLinearizeConstraint, BoolAndMultipleEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 3 ]
      bool_and { literals: [ -2, 2 ] }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  // I0 & I3 => I2 == 1 & not(I1) == 1:
  // I1 + (1 - I2) <= 2 * ((1 - I0) + (1 - I3)).
  ASSERT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "2*I0 1*I1 -1*I2 2*I3 <= 3");
}

TEST(TryToLinearizeConstraint, BoolAndNoEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_and { literals: [ -2, 2 ] } }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
  EXPECT_EQ(relaxation.at_most_ones.size(), 0);
}

TEST(TryToLinearizeConstraint, BoolAndLevel1) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 3 ]
      bool_and { literals: [ -2, 2 ] }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
  EXPECT_EQ(relaxation.at_most_ones.size(), 0);
}

TEST(TryToLinearizeConstraint, LinMaxLevel1Bis) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ -1, 7 ] }
    variables { domain: [ -2, 9 ] }
    variables { domain: [ -5, 10 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 2 coeffs: -1 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "1*I0 -1*I3 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "1*I1 -1*I3 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(), "-1*I2 -1*I3 <= 0");
}

TEST(TryToLinearizeConstraint, EnforcedLinMaxLevel2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ -1, 7 ] }
    variables { domain: [ -2, 9 ] }
    variables { domain: [ -5, 10 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 4
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 2 coeffs: -1 }
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1*I0 -1*I3 10*I4 <= 10");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "1*I1 -1*I3 12*I4 <= 12");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "-1*I2 -1*I3 7*I4 <= 7");
}

testing::AssertionResult ConstraintSatisfied(const LinearConstraint& ct,
                                             const ModelLpValues& lp_values) {
  const double act = ComputeActivity(ct, lp_values);
  if (act < ToDouble(ct.lb) - 1e-6 || act > ToDouble(ct.ub) + 1e-6) {
    return testing::AssertionFailure()
           << "Constraint violated: " << ct.DebugString()
           << " (activity=" << act << ")";
  }
  return testing::AssertionSuccess();
}

testing::AssertionResult AllConstraintsSatisfied(
    absl::Span<const LinearConstraint> cts, const ModelLpValues& lp_values) {
  for (const LinearConstraint& ct : cts) {
    testing::AssertionResult res = ConstraintSatisfied(ct, lp_values);
    if (!res) return res;
  }
  return testing::AssertionSuccess();
}

void SetLpVar(IntegerVariable var, double val, ModelLpValues* lp_values) {
  (*lp_values)[var] = val;
  (*lp_values)[NegationOf(var)] = -val;
}

TEST(TryToLinearizeConstraint, LinMaxSmall) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ -1, 7 ] }
    variables { domain: [ -5, 10 ] }
    constraints {
      lin_max {
        target: { vars: 2 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  const IntegerVariable num_vars_before =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  const IntegerVariable num_vars_after =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  ASSERT_EQ(num_vars_after.value() - num_vars_before.value(), 4);
  const IntegerVariable z0 = num_vars_before;
  const IntegerVariable z1 = num_vars_before + 2;

  EXPECT_EQ(relaxation.cut_generators.size(), 1);
  ASSERT_GE(relaxation.linear_constraints.size(), 3);

  ModelLpValues lp_values;
  lp_values.assign(num_vars_after.value(), 0.0);

  // Valid point: x2 = max(x0, x1) = 5 (second branch active).
  SetLpVar(mapping->Integer(0), 2.0, &lp_values);
  SetLpVar(mapping->Integer(1), 5.0, &lp_values);
  SetLpVar(mapping->Integer(2), 5.0, &lp_values);
  SetLpVar(z0, 0.0, &lp_values);
  SetLpVar(z1, 1.0, &lp_values);
  EXPECT_TRUE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Valid point: x2 = max(x0, x1) = 5 (first branch active).
  SetLpVar(mapping->Integer(0), 5.0, &lp_values);
  SetLpVar(mapping->Integer(1), 3.0, &lp_values);
  SetLpVar(mapping->Integer(2), 5.0, &lp_values);
  SetLpVar(z0, 1.0, &lp_values);
  SetLpVar(z1, 0.0, &lp_values);
  EXPECT_TRUE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Invalid point: x2 < max(x0, x1).
  SetLpVar(mapping->Integer(2), 4.0, &lp_values);
  EXPECT_FALSE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Invalid point: x2 > expr_0 when z0 = 1 (upper-bound violation).
  SetLpVar(mapping->Integer(2), 6.0, &lp_values);
  EXPECT_FALSE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Invalid point: z0 + z1 != 1.
  SetLpVar(mapping->Integer(2), 5.0, &lp_values);
  SetLpVar(z0, 0.0, &lp_values);
  SetLpVar(z1, 0.0, &lp_values);
  EXPECT_FALSE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));
}

TEST(TryToLinearizeConstraint, LinMaxNegativeAndOffsetTarget) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ -10, 10 ] }
    constraints {
      lin_max {
        target: { vars: 2 coeffs: -1 offset: 3 }
        exprs: { vars: 0 coeffs: -1 offset: 1 }
        exprs: { vars: 1 coeffs: -1 offset: 2 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  const IntegerVariable num_vars_before =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/2, &model, &relaxation);

  const IntegerVariable num_vars_after =
      model.GetOrCreate<IntegerTrail>()->NumIntegerVariables();
  ASSERT_EQ(num_vars_after.value() - num_vars_before.value(), 4);
  const IntegerVariable z0 = num_vars_before;
  const IntegerVariable z1 = num_vars_before + 2;

  ASSERT_EQ(relaxation.cut_generators.size(), 1);
  ASSERT_GE(relaxation.linear_constraints.size(), 3);

  auto& lp_values = *model.GetOrCreate<ModelLpValues>();
  lp_values.assign(num_vars_after.value(), 0.0);

  auto set_valid_point_1 = [&]() {
    // Valid point 1: x0=0, x1=5 => max(1, -3) = 1 => -x2+3 = 1 => x2=2.
    SetLpVar(mapping->Integer(0), 0.0, &lp_values);
    SetLpVar(mapping->Integer(1), 5.0, &lp_values);
    SetLpVar(mapping->Integer(2), 2.0, &lp_values);
    SetLpVar(z0, 1.0, &lp_values);
    SetLpVar(z1, 0.0, &lp_values);
  };
  auto set_valid_point_2 = [&]() {
    // Valid point 2: x0=4, x1=0 => max(-3, 2) = 2 => -x2+3 = 2 => x2=1.
    SetLpVar(mapping->Integer(0), 4.0, &lp_values);
    SetLpVar(mapping->Integer(1), 0.0, &lp_values);
    SetLpVar(mapping->Integer(2), 1.0, &lp_values);
    SetLpVar(z0, 0.0, &lp_values);
    SetLpVar(z1, 1.0, &lp_values);
  };

  set_valid_point_1();
  EXPECT_TRUE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  set_valid_point_2();
  EXPECT_TRUE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Invalid point: upper-bound violation (-x2+3 = 2 > 1 when z0 = 1).
  set_valid_point_1();
  SetLpVar(mapping->Integer(2), 1.0, &lp_values);
  EXPECT_FALSE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Invalid point: z0 + z1 != 1.
  set_valid_point_1();
  SetLpVar(z0, 0.0, &lp_values);
  SetLpVar(z1, 0.0, &lp_values);
  EXPECT_FALSE(
      AllConstraintsSatisfied(relaxation.linear_constraints, lp_values));

  // Violated LP point: x0=0, x1=7, x2=1 (-x2+3 = 2 > max(1, -5) = 1).
  SetLpVar(mapping->Integer(0), 0.0, &lp_values);
  SetLpVar(mapping->Integer(1), 7.0, &lp_values);
  SetLpVar(mapping->Integer(2), 1.0, &lp_values);
  SetLpVar(z0, 0.5, &lp_values);
  SetLpVar(z1, 0.5, &lp_values);
  LinearConstraintManager* manager =
      model.GetOrCreate<LinearConstraintManager>();
  EXPECT_TRUE(relaxation.cut_generators[0].generate_cuts(manager));
  ASSERT_GE(manager->num_cuts(), 1);
  const LinearConstraint& cut = manager->AllConstraints().front().constraint;
  EXPECT_FALSE(ConstraintSatisfied(cut, lp_values));

  // Verify the generated cut is valid on both integer points.
  set_valid_point_1();
  EXPECT_TRUE(ConstraintSatisfied(cut, lp_values));
  set_valid_point_2();
  EXPECT_TRUE(ConstraintSatisfied(cut, lp_values));
}

TEST(TryToLinearizeConstraint, IntSquare) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 100 ] }
    constraints {
      int_prod {
        target: { vars: 1 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "-11*I0 1*I1 <= -10");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "-2 <= -3*I0 1*I1");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "-90 <= -19*I0 1*I1");
}

TEST(TryToLinearizeConstraint, IntAbs) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 100 ] }
    variables { domain: [ -20, 30 ] }
    constraints {
      lin_max {
        target: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 1 coeffs: -1 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "-1*I0 1*I1 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "-1*I0 -1*I1 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "50*I0 -10*I1 <= 1200");
}

TEST(TryToLinearizeConstraint, LinMaxLevel1) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ -1, 7 ] }
    variables { domain: [ -2, 9 ] }
    variables { domain: [ -5, 10 ] }
    constraints {
      lin_max {
        target: {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: 3
        }
        exprs: {
          vars: [ 1 ]
          coeffs: [ 2 ]
          offset: 1
        }
        exprs: {
          vars: [ 2 ]
          coeffs: [ -1 ]
          offset: 2
        }
        exprs: {
          vars: [ 3 ]
          coeffs: [ 3 ]
          offset: 3
        }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  TryToLinearizeConstraint(initial_model, initial_model.constraints(0),
                           /*linearization_level=*/1, &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "-1*I0 2*I1 <= 2");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "-1*I0 -1*I2 <= 1");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(), "-1*I0 3*I3 <= 0");
}

TEST(AppendLinMaxRelaxation, BasicBehavior) {
  Model model;
  IntegerVariable x0 = model.Add(NewIntegerVariable(0, 5));
  IntegerVariable x1 = model.Add(NewIntegerVariable(-1, 7));
  IntegerVariable x2 = model.Add(NewIntegerVariable(-2, 9));
  IntegerVariable target = model.Add(NewIntegerVariable(-5, 10));
  LinearExpression e0;
  e0.vars = {x0};
  e0.coeffs = {IntegerValue(1)};
  LinearExpression e1;
  e1.vars = {x1};
  e1.coeffs = {IntegerValue(1)};
  LinearExpression e2;
  e2.vars = {x2};
  e2.coeffs = {IntegerValue(-1)};

  const std::vector<LinearExpression> exprs = {e0, e1, e2};

  LinearRelaxation relaxation;
  const std::vector<Literal> literals =
      CreateAlternativeLiteralsWithView(exprs.size(), &model, &relaxation);
  AppendLinMaxRelaxationPart2(target, literals, exprs, &model, &relaxation);

  EXPECT_EQ(literals.size(), 3);
  ASSERT_EQ(relaxation.linear_constraints.size(), 4);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1 <= 1*I4 1*I5 1*I6 <= 1");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "-1*I0 1*I3 -7*I5 -2*I6 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "-1*I1 1*I3 -6*I4 -3*I6 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[3].DebugString(),
            "1*I2 1*I3 -14*I4 -16*I5 <= 0");
}

TEST(AppendLinMaxRelaxation, BasicBehaviorExprs) {
  Model model;
  IntegerVariable x0 = model.Add(NewIntegerVariable(-1, 1));
  IntegerVariable x1 = model.Add(NewIntegerVariable(-1, 1));
  IntegerVariable target = model.Add(NewIntegerVariable(-100, 100));
  LinearExpression e0;
  e0.offset = IntegerValue(1);
  LinearExpression e1;
  e1.vars = {x0, x1};
  e1.coeffs = {IntegerValue(-1), IntegerValue(-2)};
  LinearExpression e2;
  e2.vars = {x0, x1};
  e2.coeffs = {IntegerValue(-1), IntegerValue(1)};

  const std::vector<LinearExpression> exprs = {e0, e1, e2};

  LinearRelaxation relaxation;
  const std::vector<Literal> literals =
      CreateAlternativeLiteralsWithView(exprs.size(), &model, &relaxation);
  AppendLinMaxRelaxationPart2(target, literals, exprs, &model, &relaxation);

  EXPECT_EQ(literals.size(), 3);
  ASSERT_EQ(relaxation.linear_constraints.size(), 4);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1 <= 1*I3 1*I4 1*I5 <= 1");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "1*I2 -1*I3 -3*I4 -2*I5 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "1*I0 2*I1 1*I2 -4*I3 -3*I5 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[3].DebugString(),
            "1*I0 -1*I1 1*I2 -3*I3 -3*I4 <= 0");
}

TEST(AppendLinMaxRelaxation, BasicBehaviorExprs2) {
  Model model;
  IntegerVariable x0 = model.Add(NewIntegerVariable(1, 2));
  IntegerVariable x1 = model.Add(NewIntegerVariable(0, 1));
  IntegerVariable x2 = model.Add(NewIntegerVariable(-2, -1));
  IntegerVariable target = model.Add(NewIntegerVariable(-3, 0));
  LinearExpression e0;
  e0.vars = {x0, x1};
  e0.coeffs = {IntegerValue(-2), IntegerValue(-3)};
  e0.offset = IntegerValue(5);
  LinearExpression e1;
  e1.vars = {x1, x2};
  e1.coeffs = {IntegerValue(-2), IntegerValue(-5)};
  e1.offset = IntegerValue(-6);
  LinearExpression e2;
  e2.vars = {x0, x2};
  e2.coeffs = {IntegerValue(-2), IntegerValue(-3)};

  const std::vector<LinearExpression> exprs = {e0, e1, e2};

  LinearRelaxation relaxation;
  const std::vector<Literal> literals =
      CreateAlternativeLiteralsWithView(exprs.size(), &model, &relaxation);
  AppendLinMaxRelaxationPart2(NegationOf(target), literals, exprs, &model,
                              &relaxation);

  EXPECT_EQ(literals.size(), 3);
  ASSERT_EQ(relaxation.linear_constraints.size(), 4);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1 <= 1*I4 1*I5 1*I6 <= 1");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "2*I0 3*I1 -1*I3 -5*I4 -9*I5 -9*I6 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(),
            "2*I1 5*I2 -1*I3 2*I4 6*I5 2*I6 <= 0");
  EXPECT_EQ(relaxation.linear_constraints[3].DebugString(),
            "2*I0 3*I2 -1*I3 -2*I4 -2*I5 <= 0");
}

void AppendNoOverlapRelaxation(const ConstraintProto& ct, Model* model,
                               LinearRelaxation* relaxation) {
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  std::vector<IntervalVariable> intervals =
      mapping->Intervals(ct.no_overlap().intervals());
  const IntegerValue one(1);
  std::vector<AffineExpression> demands(intervals.size(), one);
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();
  SchedulingConstraintHelper* helper =
      repository->GetOrCreateHelper(/*enforcement_literals=*/{}, intervals);
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper(demands, helper, model);
  model->TakeOwnership(demands_helper);

  AddCumulativeRelaxation(/*capacity=*/one, helper, demands_helper,
                          /*makespan=*/std::nullopt, model, relaxation);
}

TEST(AppendNoOverlapRelaxation, IntersectingIntervals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    constraints { no_overlap { intervals: [ 1, 2 ] } }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendNoOverlapRelaxation(initial_model.constraints(0), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "1*I1 1*I4 <= 12");
}

TEST(AppendNoOverlapRelaxation, NoIntersection) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 2, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendNoOverlapRelaxation(initial_model.constraints(2), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "1*I4 <= 11");
}

TEST(AppendNoOverlapRelaxation, IntervalWithEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 2, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 2, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: 6
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendNoOverlapRelaxation(initial_model.constraints(2), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "1*I1 1*I6 <= 10");
}

TEST(AppendNoOverlapRelaxation, ZeroMinEnergy) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 5 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: 7
      interval {
        start { vars: 4 coeffs: 1 }
        size { vars: 5 coeffs: 1 }
        end { vars: 6 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendNoOverlapRelaxation(initial_model.constraints(2), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
}

TEST(AppendNoOverlapRelaxation, OneInterval) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: 0 } }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendNoOverlapRelaxation(initial_model.constraints(1), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
}

void AppendCumulativeRelaxation(const ConstraintProto& ct, Model* model,
                                LinearRelaxation* relaxation) {
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  std::vector<IntervalVariable> intervals =
      mapping->Intervals(ct.cumulative().intervals());
  const std::vector<AffineExpression> demands =
      mapping->Affines(ct.cumulative().demands());
  const AffineExpression capacity = mapping->Affine(ct.cumulative().capacity());
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();
  SchedulingConstraintHelper* helper =
      repository->GetOrCreateHelper(/*enforcement_literals=*/{}, intervals);
  SchedulingDemandHelper* demands_helper =
      new SchedulingDemandHelper(demands, helper, model);
  model->TakeOwnership(demands_helper);

  AddCumulativeRelaxation(capacity, helper, demands_helper,
                          /*makespan=*/std::nullopt, model, relaxation);
}

TEST(AppendCumulativeRelaxation, GcdOnFixedDemandsSizesAndCapacity) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 4 }
        end { vars: 0 coeffs: 1 offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 4 }
        end { vars: 1 coeffs: 1 offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 4
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ]
        demands { offset: 3 }
        demands { offset: 6 }
        demands { offset: 3 }
        capacity { offset: 7 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendCumulativeRelaxation(initial_model.constraints(3), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "4*I3 1*I4 <= 6");
}

TEST(AppendCumulativeRelaxation, IgnoreZeroDemandOrSize) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 4 }
        end { vars: 0 coeffs: 1 offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 4 }
        end { vars: 1 coeffs: 1 offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 4
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      enforcement_literal: 5
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 0 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: 6
      interval {
        start { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 3 }
        end { vars: 2 coeffs: 1 offset: 8 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2, 3, 4 ]
        demands { offset: 3 }
        demands { offset: 6 }
        demands { offset: 3 }
        demands { offset: 3 }
        demands { offset: 0 }
        capacity { offset: 7 }
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendCumulativeRelaxation(initial_model.constraints(5), &model, &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(), "4*I3 1*I4 <= 6");
}

TEST(AppendLinearConstraintRelaxation, NoEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ 3, 4 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "3 <= 2*I0 1*I2 <= 4");
}

TEST(AppendLinearConstraintRelaxation, SmallLinearizationLevel) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ 3, 5 ]
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);
  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
}

TEST(AppendLinearConstraintRelaxation, PbConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 1, 3 ]
        domain: [ 3, 5 ]
      }
    }
  )pb");

  Model model;
  LoadVariables(initial_model, false, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);
  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "3 <= 2*I0 1*I1 3*I2 <= 5");
}

TEST(AppendLinearConstraintRelaxation, SmallConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 0
        coeffs: 2
        domain: [ 3, 5 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
}

TEST(AppendLinearConstraintRelaxation, SingleEnforcementLiteralLowerBound) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ 3, 9223372036854775807 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "0 <= 2*I0 -3*I1 1*I2");
}

TEST(AppendLinearConstraintRelaxation, SingleEnforcementLiteralUpperBound) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ -9223372036854775808, 3 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "2*I0 1*I1 1*I2 <= 4");
}

TEST(AppendLinearConstraintRelaxation, SingleEnforcementLiteralBothBounds) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ 2, 3 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "0 <= 2*I0 -2*I1 1*I2");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "2*I0 1*I1 1*I2 <= 4");
}

TEST(AppendLinearConstraintRelaxation, MultipleEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 1, 3, 4 ]
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, 1 ]
        domain: [ 2, 3 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "-4 <= 2*I0 -2*I1 1*I2 -2*I3 -2*I4");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "2*I0 1*I1 1*I2 1*I3 1*I4 <= 6");
}

// This used to generate the completely wrong constraint:
// 1*I0 -8*I1 1*I2 -8*I3 <= -6 before.
TEST(AppendLinearConstraintRelaxation, BoundsNotTight) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 1, 3 ]
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 10 ]  # 10 > implied ub of 2.
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
}

TEST(AppendLinearConstraintRelaxation,
     OverflowWithMultipleEnforcementLiterals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 1, 2, 3 ]
      linear {
        vars: [ 0, 4 ]
        coeffs: [ 4611686018427387902, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: [ 1, 2, 3 ]
      linear {
        vars: [ 0, 4 ]
        coeffs: [ -4611686018427387902, -1 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinearConstraintRelaxation(initial_model.constraints(0), &model,
                                   &relaxation);
  AppendLinearConstraintRelaxation(initial_model.constraints(1), &model,
                                   &relaxation);

  EXPECT_EQ(relaxation.linear_constraints.size(), 0);
}

TEST(AppendLinMaxRelaxation, SkipsOverflowingRelaxations) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -1, 1 ] }
    variables { domain: [ -1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 4000000000000000000 }
        exprs { vars: 1 coeffs: 4000000000000000000 }
      }
    }
    constraints {
      enforcement_literal: [ 2, -3, 3 ]
      lin_max {
        target { vars: 2 coeffs: 1 offset: -1 }
        exprs { offset: 4611686018427387903 }
      }
    }
    constraints {
      lin_max {
        target { offset: -4611686018427387904 }
        exprs { offset: 4611686018427387903 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: [ 2, 3 ]
      lin_max {
        target { vars: 4 coeffs: 4611686018427387904 }
        exprs { vars: 4 coeffs: -4611686018427387904 }
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(initial_model, true, &model);

  LinearRelaxation relaxation;
  AppendLinMaxRelaxationPart1(initial_model.constraints(0), &model,
                              &relaxation);
  AppendLinMaxRelaxationPart1(initial_model.constraints(1), &model,
                              &relaxation);
  AppendLinMaxRelaxationPart1(initial_model.constraints(3), &model,
                              &relaxation);
  EXPECT_EQ(relaxation.linear_constraints.size(), 0);

  AppendLinMaxRelaxationPart1(initial_model.constraints(2), &model,
                              &relaxation);
  EXPECT_EQ(relaxation.linear_constraints.size(), 1);
}

TEST(ComputeLinearRelaxationTest, InfersShiftedNoOverlapCutGenerators) {
  // Four tasks with release-date shifts r = {0, 12, 25, 40} and processing
  // times p = {10, 15, 14, 12}, modeled with shifted non-negative start
  // variables y_i = t_i - r_i in [0, 100]. Five of the six pairs allow
  // y_i - y_j == 0 (interior exclusion holes) while pair (1, 2) excludes 0.
  const int64_t r[4] = {0, 12, 25, 40};
  const int64_t p[4] = {10, 15, 14, 12};

  CpModelProto cp_model;
  for (int i = 0; i < 4; ++i) {
    IntegerVariableProto* var = cp_model.add_variables();
    var->add_domain(0);
    var->add_domain(100);
  }
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int lit = cp_model.variables_size();
      IntegerVariableProto* b = cp_model.add_variables();
      b->add_domain(0);
      b->add_domain(1);

      // lit => y_i - y_j <= r_j - r_i - p_i.
      ConstraintProto* ct1 = cp_model.add_constraints();
      ct1->add_enforcement_literal(lit);
      ct1->mutable_linear()->add_vars(i);
      ct1->mutable_linear()->add_vars(j);
      ct1->mutable_linear()->add_coeffs(1);
      ct1->mutable_linear()->add_coeffs(-1);
      ct1->mutable_linear()->add_domain(-100);
      ct1->mutable_linear()->add_domain(r[j] - r[i] - p[i]);

      // ~lit => y_i - y_j >= r_j - r_i + p_j.
      ConstraintProto* ct2 = cp_model.add_constraints();
      ct2->add_enforcement_literal(-lit - 1);
      ct2->mutable_linear()->add_vars(i);
      ct2->mutable_linear()->add_vars(j);
      ct2->mutable_linear()->add_coeffs(1);
      ct2->mutable_linear()->add_coeffs(-1);
      ct2->mutable_linear()->add_domain(r[j] - r[i] + p[j]);
      ct2->mutable_linear()->add_domain(100);
    }
  }

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  EXPECT_EQ(relaxation.cut_generators.size(), 2);

  auto* repository = model.GetOrCreate<IntervalsRepository>();
  ASSERT_EQ(repository->NumIntervals(), 4);
  for (int i = 0; i < 4; ++i) {
    const IntervalVariable iv(i);
    EXPECT_EQ(repository->Start(iv).constant, IntegerValue(r[i]));
    EXPECT_EQ(repository->Size(iv).constant, IntegerValue(p[i]));
    EXPECT_EQ(repository->End(iv).constant, IntegerValue(r[i] + p[i]));
  }
}

TEST(ComputeLinearRelaxationTest, InfersNoOverlapFromIncompatibleLinears) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 91, 905 ] }
    variables { domain: [ 638, 937 ] }
    variables { domain: [ 0, 69 ] }
    variables { domain: [ 575, 930 ] }
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -863, -506 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 569, 909 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -846, -32 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 3 ]
        coeffs: [ -1, 1 ]
        domain: [ -868, -22 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -839, -300 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 310, 330 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ 275, 292 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ -362, -123 ]
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  EXPECT_EQ(relaxation.cut_generators.size(), 2);
  auto* repository = model.GetOrCreate<IntervalsRepository>();
  EXPECT_EQ(repository->NumIntervals(), 4);
}

TEST(ComputeLinearRelaxationTest, InfersShiftedAllDiffCutGenerator) {
  // Four variables y_i in [0, 6] with pairwise (y_i + r_i) != (y_j + r_j)
  // for shifts r = {0, 2, 4, 5}. Every pair allows y_i - y_j == 0 and has its
  // forbidden difference strictly inside [-6, 6].
  const int64_t r[4] = {0, 2, 4, 5};
  CpModelProto cp_model;
  for (int i = 0; i < 4; ++i) {
    IntegerVariableProto* var = cp_model.add_variables();
    var->add_domain(0);
    var->add_domain(6);
  }
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int64_t forbidden = r[j] - r[i];
      ConstraintProto* ct = cp_model.add_constraints();
      ct->mutable_linear()->add_vars(i);
      ct->mutable_linear()->add_vars(j);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_coeffs(-1);
      ct->mutable_linear()->add_domain(-6);
      ct->mutable_linear()->add_domain(forbidden - 1);
      ct->mutable_linear()->add_domain(forbidden + 1);
      ct->mutable_linear()->add_domain(6);
    }
  }

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  EXPECT_EQ(relaxation.cut_generators.size(), 1);

  // Cyclic exclusions x_0 - x_1 != 1, x_1 - x_2 != 1, x_2 - x_0 != 1 do not
  // correspond to any shifted all_diff; ComputeLinearRelaxation must not infer
  // a cut generator.
  CpModelProto cycle_model;
  for (int i = 0; i < 3; ++i) {
    IntegerVariableProto* var = cycle_model.add_variables();
    var->add_domain(0);
    var->add_domain(3);
  }
  for (int i = 0; i < 3; ++i) {
    ConstraintProto* ct = cycle_model.add_constraints();
    ct->mutable_linear()->add_vars(i);
    ct->mutable_linear()->add_vars((i + 1) % 3);
    ct->mutable_linear()->add_coeffs(1);
    ct->mutable_linear()->add_coeffs(-1);
    ct->mutable_linear()->add_domain(-3);
    ct->mutable_linear()->add_domain(0);
    ct->mutable_linear()->add_domain(2);
    ct->mutable_linear()->add_domain(3);
  }
  Model cycle_local_model;
  cycle_local_model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cycle_model, true, &cycle_local_model);
  const LinearRelaxation cycle_relaxation =
      ComputeLinearRelaxation(cycle_model, &cycle_local_model);
  EXPECT_TRUE(cycle_relaxation.cut_generators.empty());
}

TEST(ComputeLinearRelaxationTest,
     InfersAllDiffAndNoOverlapIndependentlyOfOtherType) {
  // Model containing an explicit kNoOverlap (on vars 0..2) plus pairwise x != y
  // differences on vars 3..5: kNoOverlap must NOT suppress inferred all_diff.
  CpModelProto cp_model;
  for (int i = 0; i < 6; ++i) {
    IntegerVariableProto* var = cp_model.add_variables();
    var->add_domain(0);
    var->add_domain(20);
  }
  std::vector<int> intervals;
  for (int i = 0; i < 3; ++i) {
    intervals.push_back(cp_model.constraints_size());
    IntervalConstraintProto* iv =
        cp_model.add_constraints()->mutable_interval();
    iv->mutable_start()->add_vars(i);
    iv->mutable_start()->add_coeffs(1);
    iv->mutable_size()->set_offset(5);
    iv->mutable_end()->add_vars(i);
    iv->mutable_end()->add_coeffs(1);
    iv->mutable_end()->set_offset(5);
  }
  NoOverlapConstraintProto* no_overlap =
      cp_model.add_constraints()->mutable_no_overlap();
  for (const int idx : intervals) no_overlap->add_intervals(idx);

  for (int i = 3; i < 6; ++i) {
    for (int j = i + 1; j < 6; ++j) {
      LinearConstraintProto* lin = cp_model.add_constraints()->mutable_linear();
      lin->add_vars(i);
      lin->add_vars(j);
      lin->add_coeffs(1);
      lin->add_coeffs(-1);
      lin->add_domain(-20);
      lin->add_domain(-1);
      lin->add_domain(1);
      lin->add_domain(20);
    }
  }

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (int i = 0; i < 3; ++i) {
    LoadConstraint(cp_model, cp_model.constraints(i), &model);
  }
  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  bool has_all_diff_cut = false;
  for (const CutGenerator& gen : relaxation.cut_generators) {
    if (gen.vars.size() == 3) {
      bool all_in_3_5 = true;
      const auto* mapping = model.Get<CpModelMapping>();
      for (const IntegerVariable v : gen.vars) {
        if (v != mapping->Integer(3) && v != mapping->Integer(4) &&
            v != mapping->Integer(5)) {
          all_in_3_5 = false;
        }
      }
      if (all_in_3_5) has_all_diff_cut = true;
    }
  }
  EXPECT_TRUE(has_all_diff_cut);
}

TEST(ComputeLinearRelaxationTest,
     MultiEnforcedBoolAndSingleConstraintWithSingleAmo) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 3, 4, 5 ] } }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_and { literals: [ -4, -5, -6 ] }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  ASSERT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1*I0 1*I1 1*I2 1*I3 1*I4 1*I5 <= 3");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(),
            "1*I3 1*I4 1*I5 <= 1");
}

TEST(ComputeLinearRelaxationTest,
     MultiEnforcedBoolAndSingleConstraintAcrossMultipleAmos) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 3, 4 ] } }
    constraints { at_most_one { literals: [ 5, 6 ] } }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_and { literals: [ -4, -5, -6, -7 ] }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  ASSERT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "2*I0 2*I1 2*I2 1*I3 1*I4 1*I5 1*I6 <= 6");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "1*I3 1*I4 <= 1");
  EXPECT_EQ(relaxation.linear_constraints[2].DebugString(), "1*I5 1*I6 <= 1");
}

TEST(ComputeLinearRelaxationTest, InferredConstraintsAddsCutGeneratorsOnly) {
  auto run = [](int linearization_level, int cut_level) {
    const CpModelProto cp_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 20 ] }
      variables { domain: [ 0, 20 ] }
      variables { domain: [ 0, 20 ] }
    )pb");
    Model model;
    SatParameters* params = model.GetOrCreate<SatParameters>();
    params->set_linearization_level(linearization_level);
    params->set_cut_level(cut_level);
    LoadVariables(cp_model, true, &model);
    auto* mapping = model.GetOrCreate<CpModelMapping>();
    auto* repo = model.GetOrCreate<IntervalsRepository>();
    auto* cache = model.GetOrCreate<InferredConstraintsCache>();
    std::vector<IntervalVariable> ivs;
    for (int i = 0; i < 3; ++i) {
      const AffineExpression s(mapping->Integer(i));
      const AffineExpression sz{IntegerValue(5)};
      const AffineExpression e(mapping->Integer(i), IntegerValue(1),
                               IntegerValue(5));
      ivs.push_back(repo->CreateInterval(s, e, sz, kNoLiteralIndex, false));
    }
    std::vector<AffineExpression> demands(ivs.size(),
                                          AffineExpression(IntegerValue(1)));
    cache->cumulatives.push_back({.capacity = AffineExpression(IntegerValue(2)),
                                  .intervals = std::move(ivs),
                                  .demands = std::move(demands),
                                  .add_lp_relaxation = false,
                                  .add_cuts = true});
    return ComputeLinearRelaxation(cp_model, &model);
  };

  EXPECT_EQ(
      run(/*linearization_level=*/1, /*cut_level=*/1).cut_generators.size(), 0);
  EXPECT_EQ(
      run(/*linearization_level=*/2, /*cut_level=*/0).cut_generators.size(), 0);
  const LinearRelaxation rel = run(/*linearization_level=*/2, /*cut_level=*/1);
  EXPECT_GT(rel.cut_generators.size(), 0);
  // Only cut generators are added; no basic cumulative LP relaxation rows.
  EXPECT_TRUE(rel.linear_constraints.empty());
}

TEST(ComputeLinearRelaxationTest, MultiEnforcedBoolAndDeduplicatesLiterals) {
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 2, 3 ] } }
    constraints {
      enforcement_literal: [ 0, 1, 0 ]
      bool_and { literals: [ -3, -3 ] }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  ASSERT_EQ(relaxation.linear_constraints.size(), 2);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "1*I0 1*I1 1*I2 <= 2");
  EXPECT_EQ(relaxation.linear_constraints[1].DebugString(), "1*I2 1*I3 <= 1");
}

// Adds `num_copies` new variables, each equal to an existing variable (in a
// round robin fashion), so that the linear relaxation has enough columns for
// the flow relaxation of the automaton constraints to fit in its budget.
void AddVariableCopiesToEnlargeTheLp(int num_copies, CpModelProto* model) {
  const int num_vars = model->variables_size();
  for (int i = 0; i < num_copies; ++i) {
    const int original = i % num_vars;
    const int copy = model->variables_size();
    *model->add_variables() = model->variables(original);
    LinearConstraintProto* lin = model->add_constraints()->mutable_linear();
    lin->add_vars(copy);
    lin->add_coeffs(1);
    lin->add_vars(original);
    lin->add_coeffs(-1);
    lin->add_domain(0);
    lin->add_domain(0);
  }
}

// Builds the linear relaxation of `cp_model` at the given level and returns the
// minimum of its objective over this relaxation, computed with glop.
double SolveLinearRelaxationWithGlop(const CpModelProto& cp_model,
                                     int linearization_level) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(
      linearization_level);
  LoadVariables(cp_model, /*view_all_booleans_as_integers=*/true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }
  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);

  auto* integer_trail = model.GetOrCreate<IntegerTrail>();
  glop::LinearProgram lp;
  absl::flat_hash_map<IntegerVariable, glop::ColIndex> var_to_col;
  const auto get_col = [&](IntegerVariable var) {
    const auto [it, inserted] = var_to_col.insert({var, glop::ColIndex(0)});
    if (inserted) {
      it->second = lp.CreateNewVariable();
      lp.SetVariableBounds(
          it->second,
          static_cast<double>(integer_trail->LowerBound(var).value()),
          static_cast<double>(integer_trail->UpperBound(var).value()));
    }
    return it->second;
  };
  const auto to_double = [](IntegerValue bound) {
    if (bound <= kMinIntegerValue) return -glop::kInfinity;
    if (bound >= kMaxIntegerValue) return glop::kInfinity;
    return static_cast<double>(bound.value());
  };
  for (const LinearConstraint& ct : relaxation.linear_constraints) {
    const glop::RowIndex row = lp.CreateNewConstraint();
    lp.SetConstraintBounds(row, to_double(ct.lb), to_double(ct.ub));
    for (int i = 0; i < ct.num_terms; ++i) {
      IntegerVariable var = ct.vars[i];
      IntegerValue coeff = ct.coeffs[i];
      if (!VariableIsPositive(var)) {
        var = NegationOf(var);
        coeff = -coeff;
      }
      lp.SetCoefficient(row, get_col(var), static_cast<double>(coeff.value()));
    }
  }
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  for (int i = 0; i < cp_model.objective().vars_size(); ++i) {
    lp.SetObjectiveCoefficient(
        get_col(mapping->Integer(cp_model.objective().vars(i))),
        static_cast<double>(cp_model.objective().coeffs(i)));
  }
  glop::LPSolver solver;
  CHECK_EQ(solver.Solve(lp).problem_status(), glop::ProblemStatus::OPTIMAL);
  return solver.GetObjectiveValue();
}

TEST(AutomatonFlowRelaxationTest, ImprovesTheBound) {
  // Minimizes the sum of 2 * n Booleans whose consecutive pairs are (0, 1) or
  // (1, 0): the optimum is n, but each variable alone can be 0.
  const int n = 4;
  CpModelProto model;
  for (int i = 0; i < 2 * n; ++i) {
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(1);
    model.mutable_objective()->add_vars(i);
    model.mutable_objective()->add_coeffs(1);
  }
  AutomatonConstraintProto* automaton =
      model.add_constraints()->mutable_automaton();
  automaton->set_starting_state(0);
  automaton->add_final_states(0);
  for (const auto [tail, label, head] :
       {std::array<int, 3>{0, 0, 1}, {0, 1, 2}, {1, 1, 0}, {2, 0, 0}}) {
    automaton->add_transition_tail(tail);
    automaton->add_transition_label(label);
    automaton->add_transition_head(head);
  }
  for (int i = 0; i < 2 * n; ++i) {
    auto* e = automaton->add_exprs();
    e->add_vars(i);
    e->add_coeffs(1);
  }
  // The compiled layered DAG has 4 edges per pair of variables.
  AddVariableCopiesToEnlargeTheLp(4 * n, &model);
  EXPECT_NEAR(SolveLinearRelaxationWithGlop(model, 2), n, 1e-6);
  EXPECT_NEAR(SolveLinearRelaxationWithGlop(model, 1), 0.0, 1e-6);
}

TEST(AutomatonFlowRelaxationTest, GivesTheConvexHullOfRandomAutomata) {
  absl::BitGen rng;
  for (int trial = 0; trial < 50; ++trial) {
    // A random cyclic automaton on variables in [0, 2] with affine
    // expressions. Note that the convex hull property needs distinct
    // variables per step.
    const int num_steps = absl::Uniform(rng, 1, 5);
    const int num_vars = num_steps;
    CpModelProto model;
    for (int i = 0; i < num_vars; ++i) {
      auto* v = model.add_variables();
      v->add_domain(0);
      v->add_domain(2);
      model.mutable_objective()->add_vars(i);
      model.mutable_objective()->add_coeffs(absl::Uniform(rng, -5, 6));
    }
    AutomatonConstraintProto* automaton =
        model.add_constraints()->mutable_automaton();
    for (int k = 0; k < num_steps; ++k) {
      auto* e = automaton->add_exprs();
      e->add_vars(k);
      e->add_coeffs(absl::Bernoulli(rng, 0.5) ? 1 : -1);
      e->set_offset(absl::Uniform(rng, 0, 3));
    }
    const int num_states = absl::Uniform(rng, 1, 5);
    automaton->set_starting_state(0);
    for (int s = 0; s < num_states; ++s) {
      if (absl::Bernoulli(rng, 0.5)) automaton->add_final_states(s);
      for (int64_t label = -2; label <= 4; ++label) {
        if (!absl::Bernoulli(rng, 0.5)) continue;
        automaton->add_transition_tail(s);
        automaton->add_transition_head(absl::Uniform(rng, 0, num_states));
        automaton->add_transition_label(label);
      }
    }

    // Brute force optimum.
    std::optional<int64_t> optimum;
    std::vector<int64_t> values(num_vars, 0);
    std::function<void(int)> rec = [&](int var) {
      if (var == num_vars) {
        int64_t state = 0;
        for (int k = 0; k < num_steps; ++k) {
          const LinearExpressionProto& expr = automaton->exprs(k);
          const int64_t value =
              expr.coeffs(0) * values[expr.vars(0)] + expr.offset();
          int64_t next = -1;
          for (int t = 0; t < automaton->transition_tail_size(); ++t) {
            if (automaton->transition_tail(t) == state &&
                automaton->transition_label(t) == value) {
              next = automaton->transition_head(t);
            }
          }
          if (next == -1) return;
          state = next;
        }
        if (!absl::c_linear_search(automaton->final_states(), state)) return;
        int64_t objective = 0;
        for (int i = 0; i < num_vars; ++i) {
          objective += model.objective().coeffs(i) * values[i];
        }
        if (!optimum.has_value() || objective < *optimum) optimum = objective;
        return;
      }
      for (int64_t v = 0; v <= 2; ++v) {
        values[var] = v;
        rec(var + 1);
      }
    };
    rec(0);
    if (!optimum.has_value()) continue;
    // There are at most num_transitions edges per layer.
    AddVariableCopiesToEnlargeTheLp(
        num_steps * automaton->transition_tail_size(), &model);
    EXPECT_NEAR(SolveLinearRelaxationWithGlop(model, 2), *optimum, 1e-6)
        << model.DebugString();
  }
}

TEST(ComputeLinearRelaxationTest, ReservoirMandatoryFixedGlobalIntegral) {
  // Two mandatory fixed events: (+10 at t0 in [0, 5]), (-10 at t1 in [0, 5]),
  // level in [0, 10].
  // Global integral over [0, 5] (W = 6):
  //   0 <= 10*(6 - t0) - 10*(6 - t1) <= 60  <=>  0 <= -10*t0 + 10*t1 <= 60.
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 10
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { offset: 10 }
        level_changes { offset: -10 }
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  ASSERT_EQ(relaxation.linear_constraints.size(), 1);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "0 <= -10*I0 10*I1 <= 60");
  EXPECT_EQ(relaxation.cut_generators.size(), 2);
}

TEST(ComputeLinearRelaxationTest,
     ReservoirVariableDemandAddsTerminalAndIntegral) {
  // Two mandatory variable-demand events: d0 in [1, 10] at t0 in [0, 4],
  // d1 in [-10, -1] at t1 in [0, 4], level in [0, 5].
  const CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ -10, -1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 5
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { vars: 2 coeffs: 1 }
        level_changes { vars: 3 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  // Terminal level constraint: 0 <= d0 + d1 <= 5, plus two one-sided McCormick
  // global integral constraints.
  ASSERT_EQ(relaxation.linear_constraints.size(), 3);
  EXPECT_EQ(relaxation.linear_constraints[0].DebugString(),
            "0 <= 1*I2 1*I3 <= 5");
  EXPECT_EQ(relaxation.cut_generators.size(), 2);
}

TEST(ComputeLinearRelaxationTest,
     ReservoirGlobalIntegralRejectsSentinelCollisionBounds) {
  // Witness where offset_ == kMaxIntegerValue shifts finite ub = 0 onto
  // kMinIntegerValue (`-infinity` sentinel).
  const int64_t b = 1844674407370955159LL;
  CpModelProto cp_model;
  // var 0: t0 in [b - 6, b - 5]
  auto* v0 = cp_model.add_variables();
  v0->add_domain(b - 6);
  v0->add_domain(b - 5);
  // var 1: t2 in [b - 5, b]
  auto* v1 = cp_model.add_variables();
  v1->add_domain(b - 5);
  v1->add_domain(b);
  // var 2: z2 in [0, 1]
  auto* v2 = cp_model.add_variables();
  v2->add_domain(0);
  v2->add_domain(1);
  // var 3: always-true literal
  auto* v3 = cp_model.add_variables();
  v3->add_domain(1);
  v3->add_domain(1);

  auto* res = cp_model.add_constraints()->mutable_reservoir();
  res->set_min_level(-6);
  res->set_max_level(0);
  // Event 0: mandatory +5 at t0
  res->add_time_exprs()->add_vars(0);
  res->mutable_time_exprs(0)->add_coeffs(1);
  res->add_level_changes()->set_offset(5);
  res->add_active_literals(3);
  // Event 1: mandatory +1 at fixed t1 = b - 5
  res->add_time_exprs()->set_offset(b - 5);
  res->add_level_changes()->set_offset(1);
  res->add_active_literals(3);
  // Event 2: optional -6 at t2, active z2
  res->add_time_exprs()->add_vars(1);
  res->mutable_time_exprs(2)->add_coeffs(1);
  res->add_level_changes()->set_offset(-6);
  res->add_active_literals(2);

  Model model;
  model.GetOrCreate<SatParameters>()->set_linearization_level(2);
  LoadVariables(cp_model, true, &model);
  for (const ConstraintProto& ct : cp_model.constraints()) {
    LoadConstraint(cp_model, ct, &model);
  }

  const LinearRelaxation relaxation = ComputeLinearRelaxation(cp_model, &model);
  for (const LinearConstraint& lc : relaxation.linear_constraints) {
    EXPECT_FALSE(lc.lb == kMinIntegerValue && lc.ub == kMinIntegerValue);
    EXPECT_FALSE(lc.lb == kMaxIntegerValue && lc.ub == kMaxIntegerValue);
    if (lc.lb != kMinIntegerValue) {
      EXPECT_GT(lc.lb, kMinIntegerValue);
      EXPECT_LT(lc.lb, kMaxIntegerValue);
    }
    if (lc.ub != kMaxIntegerValue) {
      EXPECT_GT(lc.ub, kMinIntegerValue);
      EXPECT_LT(lc.ub, kMaxIntegerValue);
    }
  }
}

TEST(ComputeLinearRelaxationTest, SkipRedundantRoutesDimensionConstraints) {
  // Model with routes dimension variables only used in routes and arc-enforced
  // MTZ constraints.
  const CpModelProto redundant_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }    # 0: 0->1
    variables { domain: [ 0, 1 ] }    # 1: 1->2
    variables { domain: [ 0, 1 ] }    # 2: 2->0
    variables { domain: [ 0, 1 ] }    # 3: 0->2
    variables { domain: [ 0, 1 ] }    # 4: 2->1
    variables { domain: [ 0, 1 ] }    # 5: 1->0
    variables { domain: [ 0, 100 ] }  # 6: dim[1]
    variables { domain: [ 0, 100 ] }  # 7: dim[2]
    constraints {
      routes {
        tails: [ 0, 1, 2, 0, 2, 1 ]
        heads: [ 1, 2, 0, 2, 1, 0 ]
        literals: [ 0, 1, 2, 3, 4, 5 ]
        dimensions {
          exprs {}
          exprs {
            vars: [ 6 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 7 ]
            coeffs: [ 1 ]
          }
        }
      }
    }
    constraints {
      enforcement_literal: [ 1 ]
      linear {
        vars: [ 6, 7 ]
        coeffs: [ -1, 1 ]
        domain: [ 10, 100 ]
      }
    }
    constraints {
      enforcement_literal: [ 4 ]
      linear {
        vars: [ 7, 6 ]
        coeffs: [ -1, 1 ]
        domain: [ 10, 100 ]
      }
    }
  )pb");

  // Note: the routes constraint itself emits degree linear constraints (at
  // least one incoming/outgoing + depot balance). Count baseline rows without
  // the enforced linear2 constraints.
  int baseline_rows = 0;
  {
    CpModelProto routes_only = redundant_model;
    routes_only.mutable_constraints()->RemoveLast();
    routes_only.mutable_constraints()->RemoveLast();
    Model model;
    model.GetOrCreate<SatParameters>()->set_linearization_level(2);
    LoadVariables(routes_only, true, &model);
    baseline_rows =
        ComputeLinearRelaxation(routes_only, &model).linear_constraints.size();
  }

  {
    Model model;
    model.GetOrCreate<SatParameters>()->set_linearization_level(2);
    LoadVariables(redundant_model, true, &model);
    const LinearRelaxation relaxation =
        ComputeLinearRelaxation(redundant_model, &model);
    // The enforced linear2 constraints on the routes dimension should NOT be
    // linearized.
    EXPECT_EQ(relaxation.linear_constraints.size(), baseline_rows);
  }

  // If a dimension variable appears in the objective, it is not redundant and
  // should be linearized.
  CpModelProto non_redundant_model = redundant_model;
  non_redundant_model.mutable_objective()->add_vars(6);
  non_redundant_model.mutable_objective()->add_coeffs(1);

  {
    Model model;
    model.GetOrCreate<SatParameters>()->set_linearization_level(2);
    LoadVariables(non_redundant_model, true, &model);
    const LinearRelaxation relaxation =
        ComputeLinearRelaxation(non_redundant_model, &model);
    // The enforced linear2 constraints are not redundant and should be
    // linearized into big-M rows.
    EXPECT_GT(relaxation.linear_constraints.size(), baseline_rows);
  }

  // If an enforced constraint has same-sign coefficients (e.g. var6 + var7 <=
  // 50), it is not a difference transition and must NOT be skipped.
  CpModelProto sum_model = redundant_model;
  sum_model.mutable_constraints(1)->mutable_linear()->set_coeffs(0, 1);
  sum_model.mutable_constraints(1)->mutable_linear()->set_coeffs(1, 1);
  {
    Model model;
    model.GetOrCreate<SatParameters>()->set_linearization_level(2);
    LoadVariables(sum_model, true, &model);
    const LinearRelaxation relaxation =
        ComputeLinearRelaxation(sum_model, &model);
    EXPECT_GT(relaxation.linear_constraints.size(), baseline_rows);
  }
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
