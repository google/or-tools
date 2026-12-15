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

#include "ortools/sat/presolve/cp_constraint_presolve.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/affine_relation.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::google::protobuf::contrib::parse_proto::ParseTextProtoOrDie;
using ::testing::ElementsAre;
using ::testing::EqualsProto;
using ::testing::IsEmpty;

CpModelProto PresolveOneConstraint(const CpModelProto& initial_model,
                                   const int constraint_index) {
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_keep_all_feasible_solutions_in_presolve(true);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(constraint_index), kOk);
  context.RemoveEmptyConstraints();
  for (int i = 0; i < presolved_model.variables_size(); ++i) {
    FillDomainInProto(context.DomainOf(i),
                      presolved_model.mutable_variables(i));
  }
  return presolved_model;
}

// 44a + 59b + 59c in {0, 44, 59, 118} forbids a = 1 with b = 1 or c = 1. Its
// coefficients must not be reduced to one (a + b + c <= 2), which would accept
// a = c = 1.
TEST(PresolveCpModelTest, CoefficientsAreNotReducedToOneWithHolesInRhs) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 44, 59, 59 ]
        domain: [ 0, 0, 44, 44, 59, 59, 118, 118 ]
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved_model.variables_size(), 3);
  for (int mask = 0; mask < 8; ++mask) {
    const std::vector<int64_t> solution = {mask & 1, (mask >> 1) & 1,
                                           (mask >> 2) & 1};
    EXPECT_EQ(SolutionIsFeasible(presolved_model, solution),
              SolutionIsFeasible(initial_model, solution))
        << "a=" << solution[0] << " b=" << solution[1] << " c=" << solution[2];
  }
}

// The holes of the rhs are below the smallest coefficient, so they cannot be
// reached and the coefficients can still be reduced to one. We use more than 6
// variables so that PresolveSmallLinearOnBooleans() does not apply.
TEST(PresolveCpModelTest, CoefficientsAreReducedToOneWithUnreachableHoles) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6 ]
        coeffs: [ 6, 7, 8, 8, 8, 8, 8 ]
        domain: [ 0, 0, 6, 16 ]
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6 ]
        coeffs: [ 1, 1, 1, 1, 1, 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinMaxBasicPresolveExprs) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -2, -1 ] }
    variables { domain: [ -3, 0 ] }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 2, 3 ]
          offset: -5
        }
        exprs {
          vars: [ 1, 2 ]
          coeffs: [ 2, -5 ]
          offset: -6
        }
        exprs {
          vars: [ 0, 2 ]
          coeffs: [ -2, 3 ]
        }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -2, -1 ] }
    variables { domain: [ -1, 0 ] }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 2, 3 ]
          offset: -5
        }
        exprs {
          vars: [ 1, 2 ]
          coeffs: [ 2, -5 ]
          offset: -6
        }
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, InferAllDiffsControlsNoOverlapConversion) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }

    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 1 }
        end { vars: 0 coeffs: 1 offset: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 1 }
        end { vars: 1 coeffs: 1 offset: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 1 }
        end { vars: 2 coeffs: 1 offset: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;

  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_keep_all_feasible_solutions_in_presolve(true);
  params->set_infer_all_diffs(false);

  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(3), kOk);
  context.RemoveEmptyConstraints();

  bool has_no_overlap = false;
  bool has_all_diff = false;

  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.has_no_overlap()) has_no_overlap = true;
    if (ct.has_all_diff()) has_all_diff = true;
  }

  EXPECT_TRUE(has_no_overlap);
  EXPECT_FALSE(has_all_diff);
}

TEST(PresolveCpModelTest, IntProdWithLeftConstant) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 12 ] }  # x
    variables { domain: [ 2, 2 ] }    # y
    variables { domain: [ 0, 100 ] }  # p
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 12 ] }  # x
    variables { domain: [ 2, 2 ] }    # y
    variables { domain: [ 20, 24 ] }  # p
    constraints {
      linear {
        vars: [ 2, 0 ]
        coeffs: [ 1, -2 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EnforcedIntProdWithLeftConstant) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 12 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 12 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 2, 0 ]
        coeffs: [ 1, -2 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdWithRightConstant) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 14 ] }  # x
    variables { domain: [ 2, 2 ] }    # y
    variables { domain: [ 0, 100 ] }  # p
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 14 ] }  # x
    variables { domain: [ 2, 2 ] }    # y
    variables { domain: [ 20, 28 ] }  # p
    constraints {
      linear {
        vars: [ 2, 0 ]
        coeffs: [ 1, -2 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdWithXEqualX2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntSquareDomainReduction) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -3, 5 ] }
    variables { domain: [ -30, 30 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -3, 5 ] }
    variables { domain: [ 0, 1, 4, 4, 9, 9, 16, 16, 25, 25 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntSquareLargeDomainReduction) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 110 ] }
    variables { domain: [ -200000, 200000 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 110 ] }
    variables { domain: [ 0, 12100 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntSquareExprDomainReduction) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 110 ] }
    variables { domain: [ -9000, 9000 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 94 ] }
    variables { domain: [ 0, 9000 ] }
    constraints {
      int_prod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdCoeffDividesTarget) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 9 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 1000 ] }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 10 offset: 20 }
        exprs { vars: 0 coeffs: 1 offset: 3 }
        exprs { vars: 1 coeffs: 5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 9 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 58 ] }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 2 offset: 4 }
        exprs { vars: 0 coeffs: 1 offset: 3 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveOneConstraint(initial_model, /*constraint_index=*/0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdTargetAlsoInExprsWithConstantFactor) {
  struct TestCase {
    int64_t lb;
    int64_t ub;
    int64_t factor;
  };
  for (const TestCase& tc : std::vector<TestCase>{
           {0, 3, 3},
           {-3, 0, -3},
           {-2, 0, -2},
           {-4, 0, -4},
           {0, 6, 3},
           {-3, 3, 3},
       }) {
    CpModelProto working_model;
    FillDomainInProto(Domain(tc.lb, tc.ub), working_model.add_variables());
    auto* int_prod = working_model.add_constraints()->mutable_int_prod();
    int_prod->mutable_target()->add_vars(0);
    int_prod->mutable_target()->add_coeffs(1);
    auto* expr1 = int_prod->add_exprs();
    expr1->add_vars(0);
    expr1->add_coeffs(tc.factor);
    auto* expr2 = int_prod->add_exprs();
    expr2->add_vars(0);
    expr2->add_coeffs(1);

    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    ASSERT_EQ(presolver.PresolveOneConstraint(0), kOk);
    ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    const AffineRelation::Relation r = context.GetAffineRelation(0);
    ASSERT_TRUE(context.IsFixed(r.representative));
    EXPECT_EQ(r.coeff * context.FixedValue(r.representative) + r.offset, 0);
  }
}

TEST(PresolveCpModelTest, RemoveNonUsefulTerms) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 10, 4, 3 ]
        domain: [ 0, 29 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, RemoveNonUsefulTerms2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 9, 9, 4, 3 ]
        domain: [ 0, 26 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, RemoveNonUsefulTerms3) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 10, 7 ]
        domain: [ 0, 17 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DetectApproximateGCD) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 100 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1001, 999 ]
        domain: [ 0, 28500 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 28 ] }
    variables { domain: [ 0, 28 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 28 ]
      }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     LinearConstraintWithGcdFalseConstraintWithEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 4, 4 ]
        domain: [ 9, 9 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 0 ] }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntervalPresolveNegativeSize) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -7, -7, 0, 0 ] }
    constraints {
      interval {
        start { offset: 0 }
        end { vars: 0 coeffs: 1 }
        size { vars: 0 coeffs: 1 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BoolXorNotPresolvedIfEnforcementUnknown) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      bool_xor { literals: [ 0, 1 ] }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      bool_and { literals: [ -1 ] }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BoolXorChangedToBoolOrIfAlwaysFalseWhenEnforced) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_xor {}
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ -3, -2, -1 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BoolXorChangedToBoolOrIfAlwaysFalseWhenEnforced2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_xor { literals: [ 1, 1 ] }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ -3, -2, -1 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BoolXorChangedToBoolOrIfAlwaysFalseWhenEnforced3) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_xor { literals: [ 1, -2, 3 ] }
    }
  )pb");
  const CpModelProto presolved_model = PresolveOneConstraint(initial_model, 0);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    constraints { bool_or { literals: [ -3, -2, -1 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DetectSimpleSum) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 10, 10, 3 ]
        domain: [ 0, 22 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3 ]
                coeffs: [ 1, 1, 1, 1 ]
                domain: [ 0, 2 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTilting) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, 40 ]
        domain: [ 0, 100 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, 2 ]
                domain: [ 0, 5 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingMixedSignsAndOffset) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ -5, 0 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, -40 ]
        domain: [ -1000, 100 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, -2 ]
                domain: [ 0, 5 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingLargeDomain) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1000 ] }
    variables { domain: [ 0, 1000 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 100001, 200003 ]
        domain: [ 0, 200053000 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, 2 ]
                domain: [ 0, 2000 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingShiftedQuadrant) {
  // Here a1 * R1 = 170 and a2 * R2 = 400, so B = 450 triggers both shifts:
  // s1 = floor((450 - 400) / 17) = 2 and s2 = floor((450 - 170) / 40) = 7.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, 40 ]
        domain: [ 0, 450 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 2, 5 ]
                domain: [ 0, 55 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingLowerBound) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, 40 ]
        domain: [ 185, 285 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, 2 ]
                domain: [ 10, 15 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingRandom) {
  absl::BitGen random;
  for (int iter = 0; iter < 100; ++iter) {
    const int64_t a = absl::Uniform<int64_t>(random, 1, 101);
    const int64_t b = absl::Uniform<int64_t>(random, 1, 101);
    const int64_t ub_x = absl::Uniform<int64_t>(random, 0, 101);
    const int64_t ub_y = absl::Uniform<int64_t>(random, 0, 101);
    const int64_t c = absl::Uniform<int64_t>(random, 0, 101);

    CpModelProto model_proto;
    FillDomainInProto(Domain(0, ub_x), model_proto.add_variables());
    FillDomainInProto(Domain(0, ub_y), model_proto.add_variables());
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_vars(1);
    lin->add_coeffs(a);
    lin->add_coeffs(b);
    FillDomainInProto(Domain(0, c), lin);

    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &model_proto, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    ASSERT_FALSE(
        presolver
            .DetectTwoTermTilting(0, context.BuildMergedLinearConstraintView(
                                         model_proto.constraints(0).linear()))
            .unsat());

    const auto& new_lin = model_proto.constraints(0).linear();
    const Domain rhs_domain = ReadDomainFromProto(new_lin);
    const int64_t new_a = new_lin.coeffs(0);
    const int64_t new_b = new_lin.coeffs(1);
    ASSERT_LE(new_a, a);
    ASSERT_LE(new_b, b);

    for (int64_t x = 0; x <= ub_x; ++x) {
      for (int64_t y = 0; y <= ub_y; ++y) {
        const bool orig_feasible = (a * x + b * y <= c);
        const bool presolved_feasible =
            rhs_domain.Contains(new_a * x + new_b * y);
        ASSERT_EQ(orig_feasible, presolved_feasible);
      }
    }
  }
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedRanged) {
  // 21 <= 10*x0 + 11*x1 <= 25 on [0, 3] x [0, 3] has F = {(1, 1), (0, 2)}.
  // V_mono = V_ub ∩ V_lb = (2/3, 1), whose simplest fraction is 3/4.
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 10, 11 ]
        domain: [ 21, 25 ]
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       model_proto.constraints(0).linear())),
            kModified);
  EXPECT_THAT(model_proto.constraints(0).linear(), testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 3, 4 ]
                domain: [ 7, 8 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedMergedMixedSignsOffset) {
  // Merged shifted variables: X1 = (x0 - 2) + x1 in [0, 3], X2 = -x2 in [0, 3].
  // min_activity = 20, so [41, 45] shifts to [21, 25], tilting to [3, 3, -4]
  // with new_activity_min = 6 and domain [6 + 7, 6 + 8] = [13, 14].
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 2, 3 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ -3, 0 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 10, 10, -11 ]
        domain: [ 41, 45 ]
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       model_proto.constraints(0).linear())),
            kModified);
  EXPECT_THAT(model_proto.constraints(0).linear(), testing::EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 3, 3, -4 ]
                domain: [ 13, 14 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedBothSidesShifted) {
  // a1 * R1 = 170, a2 * R2 = 400, M = 570. Both U = 450 and M - L = 450
  // trigger top and right positive-quadrant shifts (s1 = 2, s2 = 7).
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, 40 ]
        domain: [ 120, 450 ]
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       model_proto.constraints(0).linear())),
            kModified);
  EXPECT_THAT(model_proto.constraints(0).linear(), testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 2, 5 ]
                domain: [ 15, 55 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedEquality) {
  // Single solution (1, 1): 2*x0 + 3*x1 == 5 on [0, 2]^2 tilts to x0 + 2*x1 ==
  // 3.
  {
    CpModelProto model_proto = ParseTestProto(R"pb(
      variables { domain: [ 0, 2 ] }
      variables { domain: [ 0, 2 ] }
      constraints {
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 2, 3 ]
          domain: [ 5, 5 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &model_proto, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(presolver.DetectTwoTermTilting(
                  0, context.BuildMergedLinearConstraintView(
                         model_proto.constraints(0).linear())),
              kModified);
    EXPECT_THAT(model_proto.constraints(0).linear(), testing::EqualsProto(R"pb(
                  vars: [ 0, 1 ]
                  coeffs: [ 1, 2 ]
                  domain: [ 3, 3 ]
                )pb"));
  }

  // No solutions: 3*x0 + 5*x1 == 7 on [0, 2]^2 is detected infeasible.
  {
    CpModelProto model_proto = ParseTestProto(R"pb(
      variables { domain: [ 0, 2 ] }
      variables { domain: [ 0, 2 ] }
      constraints {
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 3, 5 ]
          domain: [ 7, 7 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &model_proto, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(presolver.DetectTwoTermTilting(
                  0, context.BuildMergedLinearConstraintView(
                         model_proto.constraints(0).linear())),
              kUnsat);
  }

  // Two coprime solutions (2, 3) and (7, 0): irreducible.
  {
    CpModelProto model_proto = ParseTestProto(R"pb(
      variables { domain: [ 0, 10 ] }
      variables { domain: [ 0, 10 ] }
      constraints {
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 3, 5 ]
          domain: [ 21, 21 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &model_proto, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(presolver.DetectTwoTermTilting(
                  0, context.BuildMergedLinearConstraintView(
                         model_proto.constraints(0).linear())),
              kUnchanged);
  }
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedEnforcedInfeasible) {
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 2 ]
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 3, 5 ]
        domain: [ 7, 7 ]
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       model_proto.constraints(0).linear())),
            kModified);
  EXPECT_TRUE(context.LiteralIsFalse(2));
  EXPECT_EQ(model_proto.constraints(0).constraint_case(),
            ConstraintProto::CONSTRAINT_NOT_SET);
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedRhsTighteningOnly) {
  // 3*x0 + 5*x1 in [7, 21] on [0, 7] x [0, 4]: UB allows (2, 3) and (7, 0)
  // while excluding (4, 2) = 22, forcing 1/2 < n/d < 2/3 so (3, 5) cannot
  // shrink, yet 7 is unachievable and tightens to 8 = 3*1 + 5*1.
  CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 3, 5 ]
        domain: [ 7, 21 ]
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       model_proto.constraints(0).linear())),
            kModified);
  EXPECT_THAT(model_proto.constraints(0).linear(), testing::EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 3, 5 ]
                domain: [ 8, 21 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectTwoTermTiltingTwoSidedRandom) {
  absl::BitGen random;
  for (int iter = 0; iter < 500; ++iter) {
    const int64_t a = absl::Uniform<int64_t>(random, 1, 30);
    const int64_t b = absl::Uniform<int64_t>(random, a + 1, 60);
    const int64_t ub_x = absl::Uniform<int64_t>(random, 1, 20);
    const int64_t ub_y = absl::Uniform<int64_t>(random, 1, 20);
    const int64_t max_act = a * ub_x + b * ub_y;
    const int64_t lb = absl::Uniform<int64_t>(random, 1, max_act);
    const int64_t ub =
        (iter % 5 == 0) ? lb : absl::Uniform<int64_t>(random, lb, max_act);

    CpModelProto model_proto;
    FillDomainInProto(Domain(0, ub_x), model_proto.add_variables());
    FillDomainInProto(Domain(0, ub_y), model_proto.add_variables());
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_vars(1);
    lin->add_coeffs(a);
    lin->add_coeffs(b);
    FillDomainInProto(Domain(lb, ub), lin);

    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &model_proto, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    const ChangeStatus status = presolver.DetectTwoTermTilting(
        0, context.BuildMergedLinearConstraintView(
               model_proto.constraints(0).linear()));

    int64_t num_feasible = 0;
    for (int64_t x = 0; x <= ub_x; ++x) {
      for (int64_t y = 0; y <= ub_y; ++y) {
        const int64_t v = a * x + b * y;
        if (v >= lb && v <= ub) ++num_feasible;
      }
    }
    if (num_feasible == 0) {
      ASSERT_EQ(status, kUnsat);
      continue;
    }

    ASSERT_NE(status, kUnsat);
    const auto& new_lin = model_proto.constraints(0).linear();
    const Domain rhs_domain = ReadDomainFromProto(new_lin);
    const int64_t new_a = new_lin.coeffs(0);
    const int64_t new_b = new_lin.coeffs(1);
    ASSERT_GT(new_a, 0);
    ASSERT_GT(new_b, 0);
    ASSERT_LE(new_a, a);
    ASSERT_LE(new_b, b);

    int64_t min_feas_val = std::numeric_limits<int64_t>::max();
    int64_t max_feas_val = std::numeric_limits<int64_t>::min();
    for (int64_t x = 0; x <= ub_x; ++x) {
      for (int64_t y = 0; y <= ub_y; ++y) {
        const int64_t v = a * x + b * y;
        const bool orig_feasible = (v >= lb && v <= ub);
        const int64_t new_v = new_a * x + new_b * y;
        ASSERT_EQ(orig_feasible, rhs_domain.Contains(new_v));
        if (orig_feasible) {
          min_feas_val = std::min(min_feas_val, new_v);
          max_feas_val = std::max(max_feas_val, new_v);
        }
      }
    }
    // Bounds must be tight (attained by feasible integer points).
    EXPECT_EQ(rhs_domain.Min(), min_feas_val);
    EXPECT_EQ(rhs_domain.Max(), max_feas_val);

    // On smaller instances, also verify (new_a, new_b) minimizes n + d over
    // V_mono = V_ub ∩ V_lb.
    if (iter < 100 && ub_x <= 10 && ub_y <= 10) {
      for (int64_t sum = 2; sum < new_a + new_b; ++sum) {
        for (int64_t n = 1; n < sum; ++n) {
          const int64_t d = sum - n;
          int64_t max_low = std::numeric_limits<int64_t>::min();
          int64_t min_f = std::numeric_limits<int64_t>::max();
          int64_t max_f = std::numeric_limits<int64_t>::min();
          int64_t min_high = std::numeric_limits<int64_t>::max();
          for (int64_t x = 0; x <= ub_x; ++x) {
            for (int64_t y = 0; y <= ub_y; ++y) {
              const int64_t v = a * x + b * y;
              const int64_t g = n * x + d * y;
              if (v < lb) {
                max_low = std::max(max_low, g);
              } else if (v > ub) {
                min_high = std::min(min_high, g);
              } else {
                min_f = std::min(min_f, g);
                max_f = std::max(max_f, g);
              }
            }
          }
          ASSERT_FALSE(max_low < min_f && max_f < min_high)
              << "Found smaller monotone tilt (" << n << ", " << d << ") than ("
              << new_a << ", " << new_b << ") for " << lb << " <= " << a
              << "*x + " << b << "*y <= " << ub << " on [0," << ub_x << "]x[0,"
              << ub_y << "]";
        }
      }
    }
  }
}

TEST(PresolveCpModelTest, TiltTwoTermConstraint) {
  {
    const TwoTermTilt tilt = TiltTwoTermConstraint(
        /*a1=*/17, /*a2=*/40, /*lb=*/0, /*ub=*/100, /*R1=*/5, /*R2=*/5);
    EXPECT_EQ(tilt.new_a1, 1);
    EXPECT_EQ(tilt.new_a2, 2);
    EXPECT_EQ(tilt.best_lb, 0);
    EXPECT_EQ(tilt.best_ub, 5);
  }
  {
    const TwoTermTilt tilt = TiltTwoTermConstraint(
        /*a1=*/17, /*a2=*/40, /*lb=*/0, /*ub=*/450, /*R1=*/10, /*R2=*/10);
    EXPECT_EQ(tilt.new_a1, 2);
    EXPECT_EQ(tilt.new_a2, 5);
    EXPECT_EQ(tilt.best_lb, 0);
    EXPECT_EQ(tilt.best_ub, 55);
  }

  absl::BitGen random;
  for (int iter = 0; iter < 500; ++iter) {
    const int64_t a1 = absl::Uniform<int64_t>(random, 1, 100);
    const int64_t a2 = absl::Uniform<int64_t>(random, a1 + 1, 200);
    const int64_t R1 = absl::Uniform<int64_t>(random, 1, 50);
    const int64_t R2 = absl::Uniform<int64_t>(random, 1, 50);
    const int64_t B = absl::Uniform<int64_t>(random, 0, a1 * R1 + a2 * R2);

    const TwoTermTilt tilt =
        TiltTwoTermConstraint(a1, a2, /*lb=*/0, /*ub=*/B, R1, R2);
    ASSERT_GT(tilt.new_a1, 0);
    ASSERT_GT(tilt.new_a2, 0);
    ASSERT_LE(tilt.new_a1, a1);
    ASSERT_LE(tilt.new_a2, a2);
    ASSERT_EQ(tilt.best_lb, 0);

    bool tight = false;
    for (int64_t x1 = 0; x1 <= R1; ++x1) {
      for (int64_t x2 = 0; x2 <= R2; ++x2) {
        const bool orig_feasible = (a1 * x1 + a2 * x2 <= B);
        const int64_t tilted_lhs = tilt.new_a1 * x1 + tilt.new_a2 * x2;
        ASSERT_EQ(orig_feasible, tilted_lhs <= tilt.best_ub);
        if (orig_feasible && tilted_lhs == tilt.best_ub) tight = true;
      }
    }
    EXPECT_TRUE(tight);
  }
}

TEST(PresolveCpModelTest, DetectApproximateGCDWithMergedTerms) {
  // 1000*x0 + 1000*x1 + 2001*x2 <= 5005 with x0, x1, x2 in [0, 5].
  // x0 and x1 have equal magnitude 1000 and merge into a single canonical term
  // with range = 10. With divisor 1000, this reduces to x0 + x1 + 2*x2 <= 5.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1000, 1000, 2001 ]
        domain: [ 0, 5005 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 1, 2 ]
                domain: [ 0, 5 ]
              )pb"));
}

TEST(PresolveCpModelTest, DetectApproximateGCDWithMultipleDistinctMergedTerms) {
  // 1000*x0 + 2000*x1 + 2999*x2 + 2999*x3 <= 13996 with x0, x1 in [0, 1] and
  // x2, x3 in [0, 3]. x2 and x3 have equal magnitude 2999 and merge into a
  // single canonical term of range 6. With divisor 1000, this reduces to
  // x0 + 2*x1 + 3*x2 + 3*x3 <= 14.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1000, 2000, 2999, 2999 ]
        domain: [ 0, 13996 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  const auto& lin = presolved.constraints(0).linear();
  EXPECT_THAT(lin, testing::EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3 ]
                coeffs: [ 1, 2, 3, 3 ]
                domain: [ 0, 14 ]
              )pb"));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMInEquality) {
  // x + y + 101*b1 - 101*b2 == 1 with x, y, b1, b2 in [0, 1].
  // Any non-zero value of 101*(b1 - b2) pushes the LHS outside [1, 1], so the
  // constraint decouples into b1 - b2 == 0 and x + y == 1.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 101, -101 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMInNarrowRange) {
  // 1 <= x + y + z + 150*b1 - 100*b2 <= 2 with x, y, z in [0, 1],
  // b1 in {0, 2}, b2 in {0, 3}. Here gcd(150, 100) = 50 > max(2 - 0, 3 - 1),
  // so this decouples into 3*b1 - 2*b2 == 0 and 1 <= x + y + z <= 2.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 0, 3, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 150, -100 ]
        domain: [ 1, 2 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 0, 3, 3 ] }
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 3, -2 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMWithNonZeroForcedMultiple) {
  // x + y + 101*y1 - 101*y2 == 102 with x, y in [0, 1] and y1, y2 in [1, 3].
  // Domain propagation tightens y1 to [2, 3] and y2 to [1, 2], and big-M
  // decoupling splits the constraint into y1 - y2 == 1 and x + y == 1.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 101, -101 ]
        domain: [ 102, 102 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 3 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMWithEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 100, -100 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMInfeasibleGap) {
  // With 10 variables, PropagateDomainsInLinear uses fast interval bounds
  // [-100, 108] which contain 50, and overall gcd is 1, so only the big-M
  // suffix check detects that 100*(b1 - b2) has no multiple in [42, 50].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 10
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 1, 1, 1, 1, 1, 1, 1, 1, 100, -100 ]
        domain: [ 50, 50 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved.constraints(), IsEmpty());
  EXPECT_THAT(presolved.variables(10), EqualsProto(R"pb(domain: [ 0, 0 ])pb"));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMDoesNotTriggerAtBoundary) {
  // x + y + z + 2*b1 - 2*b2 == 2 with x, y, z, b1, b2 in [0, 1].
  // Here big_gcd = 2 == max(ub - min(R), max(R) - lb) = max(2 - 0, 3 - 2) = 2:
  // both (b1 == b2, x + y + z == 2) and (b1 = 1, b2 = 0, x = y = z = 0) are
  // feasible, so the constraint must NOT decouple.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 2, -2 ]
        domain: [ 2, 2 ]
      }
    }
  )pb");

  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(initial_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMStopsOnFirstSplit) {
  // x + y + 101*b1 - 101*b2 + 202*c1 - 202*c2 == 1 on Booleans: stopping on the
  // first valid suffix split (big_gcd = 202 > 103) immediately peels off
  // c1 - c2 == 0 rather than mixing tiers into b1 - b2 + 2*c1 - 2*c2 == 0.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5 ]
        coeffs: [ 1, 1, 101, -101, 202, -202 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 4, 5 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 101, -101 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMDividesSmallPartByGcd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 2, 2, 2, 105, -105 ]
        domain: [ 2, 4 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMInfeasibleAfterSmallGcd) {
  // Peeling forced 5769*v2 == 0 leaves -1024*v0 - 1024*v1 in [-2773, -2767],
  // whose domain becomes empty after dividing by small_gcd = 1024.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ -3, 3 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ -1024, -1024, 5769 ]
        domain: [ -2773, -2767 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved.constraints(), IsEmpty());
  EXPECT_THAT(presolved.variables(3), EqualsProto(R"pb(domain: [ 0, 0 ])pb"));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMOneSidedBounds) {
  const CpModelProto upper_only_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 10 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  const CpModelProto expected_upper_only = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(upper_only_model, 0),
              EqualsProto(expected_upper_only));

  const CpModelProto lower_only_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 10 ]
        domain: [ 24, 26 ]
      }
    }
  )pb");
  const CpModelProto expected_lower_only = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 2, 2 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 4, 6 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(lower_only_model, 0),
              EqualsProto(expected_lower_only));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMClampedBounds) {
  // Exercises clamping of big_lb / big_ub when MaxBoundedSubsetSum falls back
  // to GCD mode (num_values > 10), as well as clamping small_lb / small_ub to
  // [0, max_error] when > 10 variables keep fast interval bounds.
  const CpModelProto gcd_mode_lb = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 10 ]
        domain: [ 5, 8 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveOneConstraint(gcd_mode_lb, 0).constraints_size(), 2);

  const CpModelProto gcd_mode_ub = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 10 ]
        domain: [ 122, 125 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveOneConstraint(gcd_mode_ub, 0).constraints_size(), 2);

  const CpModelProto clamp_r_lb = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 10
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 1, 1, 1, 1, 1, 1, 1, 1, 100, -100 ]
        domain: [ -50, 1 ]
      }
    }
  )pb");
  const CpModelProto clamp_r_lb_presolved =
      PresolveOneConstraint(clamp_r_lb, 0);
  ASSERT_EQ(clamp_r_lb_presolved.constraints_size(), 2);
  EXPECT_THAT(clamp_r_lb_presolved.constraints(1).linear().domain(),
              ElementsAre(0, 1));

  const CpModelProto clamp_r_ub = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 10
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 1, 1, 1, 1, 1, 1, 1, 1, 100, -100 ]
        domain: [ 7, 50 ]
      }
    }
  )pb");
  const CpModelProto clamp_r_ub_presolved =
      PresolveOneConstraint(clamp_r_ub, 0);
  ASSERT_EQ(clamp_r_ub_presolved.constraints_size(), 2);
  EXPECT_THAT(clamp_r_ub_presolved.constraints(1).linear().domain(),
              ElementsAre(7, 8));
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMSkipsNewlyFixedVar) {
  // PropagateDomainsInLinear intersects doubleton variable 2 with its second
  // constraint (fixing it to 5) without recanonicalizing constraint 0; the
  // decoupling pass must skip fixed variable 2 when splitting constraint 0.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 101, -101 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 5 ]
        coeffs: [ 1, 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 3, 4 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");

  CpModelProto presolved = initial_model;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &presolved, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  context.RemoveEmptyConstraints();

  ASSERT_EQ(presolved.constraints_size(), 4);
  EXPECT_THAT(presolved.constraints(2), EqualsProto(R"pb(
                linear {
                  vars: [ 3, 4 ]
                  coeffs: [ 1, -1 ]
                  domain: [ 0, 0 ]
                }
              )pb"));
  EXPECT_THAT(presolved.constraints(3), EqualsProto(R"pb(
                linear {
                  vars: [ 0, 1 ]
                  coeffs: [ 1, 1 ]
                  domain: [ 1, 1 ]
                }
              )pb"));
}

TEST(PresolveCpModelTest, TightenBigMInBoxedLinearConstraintBoolean) {
  // 1 <= x + y + 1000 * b <= 1000 with x, y in [-5, 5] and b in [0, 1].
  // min_activity = -10 (ub_threshold = 11), max_activity = 1010
  // (lb_threshold = 10), so 1000 is tightened to max(11, 10) = 11 and the RHS
  // becomes [1, 11].
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ -5, 5 ] }
    variables { domain: [ -5, 5 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1000 ]
        domain: [ 1, 1000 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 1, 11 ]
                domain: [ 1, 11 ]
              )pb"));
}

TEST(PresolveCpModelTest,
     TightenBigMInBoxedLinearConstraintNegativeAndGeneralIntegerWithGcd) {
  // -3984 <= 2 * x - 1000 * z <= -1990 with x in [-10, 10] and z in [2, 4].
  // min_activity = -4020 (ub_threshold = 36), max_activity = -1980
  // (lb_threshold = 10), so -1000 is tightened to -36 with RHS [-128, -62],
  // and GCD division by 2 reduces this to -64 <= x - 18 * z <= -31.
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ 2, 4 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 2, -1000 ]
        domain: [ -3984, -1990 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, -18 ]
                domain: [ -64, -31 ]
              )pb"));
}

TEST(PresolveCpModelTest, TightenBigMInBoxedLinearConstraintMultipleTerms) {
  // -995 <= x + 1000 * b0 - 1000 * b1 <= 995 with x in [-10, 10] and
  // b0, b1 in [0, 1] tightens both big-M coefficients to 15 in one pass.
  const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1000, -1000 ]
        domain: [ -995, 995 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 15, -15 ]
                domain: [ -10, 10 ]
              )pb"));
}

TEST(PresolveCpModelTest,
     TightenBigMInBoxedLinearConstraintSkipsMultiIntervalRhs) {
  // Multi-interval RHS domains must not be shifted/tightened as a single box,
  // even when max_coeff_magnitude (3000) exceeds max(ub_threshold,
  // lb_threshold) = max(2900, 2516) = 2900.
  CpModelProto hole_rhs_model;
  LinearConstraintProto* hole_lin =
      hole_rhs_model.add_constraints()->mutable_linear();
  for (int i = 0; i < 8; ++i) {
    IntegerVariableProto* var = hole_rhs_model.add_variables();
    var->add_domain(0);
    var->add_domain(2);
    hole_lin->add_vars(i);
    hole_lin->add_coeffs(1);
  }
  for (const int64_t coeff : {500, 3000}) {
    const int idx = hole_rhs_model.variables_size();
    IntegerVariableProto* b = hole_rhs_model.add_variables();
    b->add_domain(0);
    b->add_domain(1);
    hole_lin->add_vars(idx);
    hole_lin->add_coeffs(coeff);
  }
  for (const int64_t bound : {1, 1000, 2900, 3515}) {
    hole_lin->add_domain(bound);
  }
  const CpModelProto presolved_hole_rhs =
      PresolveOneConstraint(hole_rhs_model, 0);
  ASSERT_EQ(presolved_hole_rhs.constraints_size(), 1);
  EXPECT_THAT(presolved_hole_rhs.constraints(0).linear(),
              EqualsProto(hole_rhs_model.constraints(0).linear()));
}

TEST(PresolveCpModelTest, TightenBigMInBoxedLinearConstraintDetectsUnsat) {
  // With 10 variables (above PropagateDomainsInLinear's slow_mode cutoff):
  // sum_{i=0..8} y_i in [0, 18] and b in [0, 1].
  // 40 <= sum y_i + 100 * b <= 45 has threshold = max(40, 118 - 45) = 73 < 100.
  // Tightening 100 -> 73 shifts the RHS to [40, 18], proving infeasibility.
  CpModelProto initial_model;
  LinearConstraintProto* lin =
      initial_model.add_constraints()->mutable_linear();
  for (int i = 0; i < 9; ++i) {
    IntegerVariableProto* var = initial_model.add_variables();
    var->add_domain(0);
    var->add_domain(2);
    lin->add_vars(i);
    lin->add_coeffs(1);
  }
  IntegerVariableProto* b = initial_model.add_variables();
  b->add_domain(0);
  b->add_domain(1);
  lin->add_vars(9);
  lin->add_coeffs(100);
  lin->add_domain(40);
  lin->add_domain(45);

  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kUnsat);
}

TEST(PresolveCpModelTest,
     TightenBigMInBoxedLinearConstraintSkipsFixedVariable) {
  // PropagateDomainsInLinear fixes var 3 to [1, 1] in context without removing
  // it from the proto yet; ExtractEnforcementLiteralFromLinearConstraint skips
  // fixed var 3 while tightening var 2 from 100 to 2, and PresolveSmallLinear
  // then canonicalizes fixed var 3 out of the constraint.
  const CpModelProto fixed_var_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 2, 100, 500 ]
        domain: [ 502, 613 ]
      }
    }
  )pb");
  const CpModelProto presolved_fixed =
      PresolveOneConstraint(fixed_var_model, 0);
  EXPECT_THAT(presolved_fixed.variables(3).domain(), ElementsAre(1, 1));
  ASSERT_EQ(presolved_fixed.constraints_size(), 1);
  EXPECT_THAT(presolved_fixed.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 2, 2 ]
                domain: [ 2, 15 ]
              )pb"));
}

TEST(PresolveCpModelTest, TightenBigMInBoxedLinearConstraintRandomEquivalence) {
  absl::BitGen random;
  int num_tightened = 0;
  for (int iter = 0; iter < 200; ++iter) {
    CpModelProto initial_model;
    const int num_vars = 3;
    std::vector<Domain> orig_domains(num_vars);
    for (int i = 0; i < num_vars; ++i) {
      const int64_t lb = absl::Uniform<int64_t>(random, -4, 4);
      const int64_t ub = lb + absl::Uniform<int64_t>(random, 1, 5);
      Domain d(lb, ub);
      if (ub - lb >= 2 && absl::Bernoulli(random, 0.3)) {
        d = d.IntersectionWith(Domain(lb + 1, lb + 1).Complement());
      }
      orig_domains[i] = d;
      FillDomainInProto(d, initial_model.add_variables());
    }

    ConstraintProto* ct = initial_model.add_constraints();
    LinearConstraintProto* lin = ct->mutable_linear();
    std::vector<int64_t> coeffs(num_vars);
    int64_t min_act = 0;
    int64_t max_act = 0;
    int64_t small_span = 0;
    for (int i = 0; i < num_vars; ++i) {
      int64_t c = (i == num_vars - 1) ? absl::Uniform<int64_t>(random, 20, 80)
                                      : absl::Uniform<int64_t>(random, 1, 6);
      if (absl::Bernoulli(random, 0.5)) c = -c;
      coeffs[i] = c;
      lin->add_vars(i);
      lin->add_coeffs(c);
      min_act += c > 0 ? c * orig_domains[i].Min() : c * orig_domains[i].Max();
      max_act += c > 0 ? c * orig_domains[i].Max() : c * orig_domains[i].Min();
      if (i < num_vars - 1) {
        small_span +=
            std::abs(c) * (orig_domains[i].Max() - orig_domains[i].Min());
      }
    }
    if (max_act - min_act < 2) continue;
    int64_t rhs_lb = 0;
    int64_t rhs_ub = 0;
    if (iter % 2 == 1 && std::abs(coeffs[num_vars - 1]) > small_span) {
      // Sample bounds inside the two outer big-M activity islands so the
      // constraint remains feasible and two-sided after domain propagation.
      rhs_lb =
          absl::Uniform<int64_t>(random, min_act + 1, min_act + small_span + 1);
      rhs_ub = absl::Uniform<int64_t>(random, max_act - small_span, max_act);
    } else {
      rhs_lb = absl::Uniform<int64_t>(random, min_act + 1, max_act);
      rhs_ub = absl::Bernoulli(random, 0.2)
                   ? rhs_lb
                   : absl::Uniform<int64_t>(random, rhs_lb, max_act);
    }
    lin->add_domain(rhs_lb);
    lin->add_domain(rhs_ub);

    CpModelProto presolved_model = initial_model;
    CpModelProto mapping_model;
    Model model;
    SatParameters* params = model.GetOrCreate<SatParameters>();
    params->set_keep_all_feasible_solutions_in_presolve(true);
    params->set_enumerate_all_solutions(true);
    params->set_presolve_extract_integer_enforcement(false);
    PresolveContext context(&model, &presolved_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    const bool is_unsat = presolver.PresolveOneConstraint(0).unsat();
    context.RemoveEmptyConstraints();
    if (!is_unsat && presolved_model.constraints_size() == 1 &&
        presolved_model.constraints(0).constraint_case() ==
            ConstraintProto::kLinear &&
        presolved_model.constraints(0).linear().coeffs_size() == num_vars &&
        std::abs(presolved_model.constraints(0).linear().coeffs(num_vars - 1)) <
            std::abs(coeffs[num_vars - 1])) {
      ++num_tightened;
    }

    const int total_vars = presolved_model.variables_size();
    auto eval_lit = [](int lit, const std::vector<int64_t>& vals) -> bool {
      const int var = PositiveRef(lit);
      return RefIsPositive(lit) ? (vals[var] != 0) : (vals[var] == 0);
    };
    auto eval_ct = [&](const ConstraintProto& c_proto,
                       const std::vector<int64_t>& vals) -> bool {
      for (const int lit : c_proto.enforcement_literal()) {
        if (!eval_lit(lit, vals)) return true;
      }
      switch (c_proto.constraint_case()) {
        case ConstraintProto::CONSTRAINT_NOT_SET:
          return true;
        case ConstraintProto::kBoolOr: {
          for (const int lit : c_proto.bool_or().literals()) {
            if (eval_lit(lit, vals)) return true;
          }
          return false;
        }
        case ConstraintProto::kBoolAnd: {
          for (const int lit : c_proto.bool_and().literals()) {
            if (!eval_lit(lit, vals)) return false;
          }
          return true;
        }
        case ConstraintProto::kLinear: {
          int64_t sum = 0;
          for (int k = 0; k < c_proto.linear().vars_size(); ++k) {
            const int var = c_proto.linear().vars(k);
            CHECK_GE(var, 0);
            sum += c_proto.linear().coeffs(k) * vals[var];
          }
          return ReadDomainFromProto(c_proto.linear()).Contains(sum);
        }
        default:
          ADD_FAILURE() << "Unexpected constraint case: "
                        << c_proto.constraint_case();
          return false;
      }
    };
    auto check_full_assignment = [&](const std::vector<int64_t>& vals) -> bool {
      for (int j = 0; j < total_vars; ++j) {
        if (!context.DomainOf(j).Contains(vals[j])) return false;
        const AffineRelation::Relation r = context.GetAffineRelation(j);
        if (r.representative != j &&
            vals[j] != r.coeff * vals[r.representative] + r.offset) {
          return false;
        }
      }
      for (const ConstraintProto& c_proto : presolved_model.constraints()) {
        if (!eval_ct(c_proto, vals)) return false;
      }
      for (const ConstraintProto& c_proto : mapping_model.constraints()) {
        if (!eval_ct(c_proto, vals)) return false;
      }
      return true;
    };
    auto eval_presolved = [&](std::vector<int64_t> vals) -> bool {
      if (is_unsat) return false;
      for (int i = 0; i < num_vars; ++i) {
        if (!context.DomainOf(i).Contains(vals[i])) return false;
      }
      vals.resize(total_vars, 0);
      const auto extend = [&](auto& self, int var_idx) -> bool {
        if (var_idx == total_vars) return check_full_assignment(vals);
        for (const int64_t v : context.DomainOf(var_idx).Values()) {
          vals[var_idx] = v;
          if (self(self, var_idx + 1)) return true;
        }
        return false;
      };
      return extend(extend, num_vars);
    };

    const Domain orig_rhs(rhs_lb, rhs_ub);
    for (const int64_t x0 : orig_domains[0].Values()) {
      for (const int64_t x1 : orig_domains[1].Values()) {
        for (const int64_t x2 : orig_domains[2].Values()) {
          const int64_t act = coeffs[0] * x0 + coeffs[1] * x1 + coeffs[2] * x2;
          const bool orig_feasible = orig_rhs.Contains(act);
          const bool presolved_feasible = eval_presolved({x0, x1, x2});
          ASSERT_EQ(orig_feasible, presolved_feasible)
              << "x=(" << x0 << "," << x1 << "," << x2 << ") initial:\n"
              << initial_model << "\npresolved:\n"
              << presolved_model;
        }
      }
    }
  }
  EXPECT_GT(num_tightened, 20);
}

TEST(PresolveCpModelTest,
     CumulativeConvertsTwoValueDemandToOptionalAndNoOverlap) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 10, 20 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 10, 20 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 10 }
        end { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 10 }
        end { vars: 3 coeffs: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 3 }
        intervals: [ 0, 1 ]
        demands { vars: 4 coeffs: 1 }
        demands { vars: 5 coeffs: 1 }
      }
    }
  )pb");

  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(/*c=*/2), kOk);
  context.RemoveEmptyConstraints();

  bool has_no_overlap = false;
  bool has_cumulative = false;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) {
      has_no_overlap = true;
    }
    if (ct.constraint_case() == ConstraintProto::kCumulative) {
      has_cumulative = true;
    }
  }
  EXPECT_TRUE(has_no_overlap);
  EXPECT_FALSE(has_cumulative);
}

TEST(PresolveCpModelTest, CumulativeWithNewlyAbsentOptionalInterval) {
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 0
      interval {
        start {}
        size { offset: 1 }
        end { offset: 1 }
      }
    }
    constraints {
      enforcement_literal: 0
      interval {
        start { offset: 1 }
        size { offset: 1 }
        end { offset: 2 }
      }
    }
    constraints {
      interval {
        start {}
        size { offset: 1 }
        end { offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity {}
        intervals: [ 0, 1 ]
        demands { vars: 1 coeffs: 1 }
        demands { offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 1 coeffs: 1 }
        intervals: [ 2 ]
        demands { offset: 2 }
      }
    }
  )pb");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(/*c=*/3), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(/*c=*/4), kOk);
  EXPECT_TRUE(context.IsFixed(0));
  EXPECT_EQ(context.FixedValue(0), 0);
  EXPECT_EQ(context.DomainOf(1), Domain(2));
}

TEST(PresolveCpModelTest,
     PropagateDomainsInLinearKeepsMultiEnforcedNonBooleansUnsplit) {
  // Minimum activity of 2*b0 - 3*b1 + 4*y0 - 5*y1 with b_j in [0, 1] and y_j in
  // [0, 3] is -3 - 15 = -18. Because there is more than one enforcement literal
  // and not all variables are Booleans, the constraint is never split: all
  // terms stay in a single normalized +-1 linear equality and reach a fixpoint
  // on the next pass.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3, 4, 5 ]
        coeffs: [ 2, -3, 4, -5 ]
        domain: [ -100, -18 ]
      }
    }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3, 4, 5 ]
        coeffs: [ 1, -1, 1, -1 ]
        domain: [ -4, -4 ]
      }
    }
  )pb");

  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_keep_all_feasible_solutions_in_presolve(true);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_GT(context.num_presolve_operations(), 0);
  const int64_t ops_after_first_pass = context.num_presolve_operations();
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_EQ(context.num_presolve_operations(), ops_after_first_pass);
  context.RemoveEmptyConstraints();
  EXPECT_THAT(presolved_model, EqualsProto(expected_model));
}

TEST(PresolveCpModelTest,
     PropagateDomainsInLinearCombinesMultiEnforcedBooleansIntoBoolAnd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3, 4 ]
        coeffs: [ 2, -3, 4 ]
        domain: [ -10, -3 ]
      }
    }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      bool_and { literals: [ -3, 3, -5 ] }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_model));
}

TEST(PresolveCpModelTest,
     PresolveEnforcedLinear2EqCstCombinesBooleansIntoSingleBoolAnd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 2, 3 ]
        domain: [ 5, 5 ]
      }
    }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      bool_and { literals: [ 2, 3 ] }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_model));
}

TEST(PresolveCpModelTest,
     PresolveEnforcedLinear2EqCstKeepsMultiEnforcedNonBooleansUnsplit) {
  // 2*x + 5*y == 10 over x in [0, 3], y in [0, 2] has the unique solution
  // (x, y) = (0, 2), which lies at domain extrema, so it normalizes in place to
  // x - y == -2 without splitting across [0, 1].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 2, 5 ]
        domain: [ 10, 10 ]
      }
    }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ -2, -2 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPartialAmoGcd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 2, 2, 4, 4, 6 ]
        domain: [ 0, 7 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3, 4 ]
                coeffs: [ 1, 1, 2, 2, 3 ]
                domain: [ 0, 3 ]
              )pb"));
}

TEST(PresolveCpModelTest,
     LowerThanCoeffStrengtheningPartialAmoGcdUpdatesCanonical) {
  // Enforced constraint: (x3 && x4) => 2*x0 + 6*x1 + 11*x2 <= 9
  // with x0 in [0, 4], x1 in [0, 2], x2 in [0, 1].
  // 1. LowerThanCoeffStrengthening ("linear with partial amo: gcd" with gcd=2)
  //    rewrites the constraint to x0 + 3*x1 + 5*x2 <= 4 and updates
  //    `canonical` in place. (With x0 in [0, 4], (4, 0) is feasible, so
  //    x0 + 3*x1 <= 4 is already tilt-minimal.)
  // 2. TryToReduceCoefficientsOfLinearConstraint then uses the updated
  //    `canonical` to decouple the forced big-M term 5*x2 into x2 == 0 and
  //    x0 + 3*x1 <= 4.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3, 4 ]
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 6, 11 ]
        domain: [ 0, 9 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 2);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 2 ]
                coeffs: [ 1 ]
                domain: [ 0, 0 ]
              )pb"));
  EXPECT_THAT(presolved.constraints(1).linear(), EqualsProto(R"pb(
                vars: [ 0, 1 ]
                coeffs: [ 1, 3 ]
                domain: [ 0, 4 ]
              )pb"));
}

TEST(PresolveCpModelTest, FixVariablesExceedingRhsFixesVariableToBound) {
  // PropagateDomainsInLinear narrows x9 from {0, 3, 4} to [3, 4] (not fixed,
  // so the constraint is not recanonicalized), raising min_activity from 0 to
  // 33 and reducing the effective upper-bound slack rhs = 44 - 33 = 11.
  // FixVariablesExceedingRhs then sees coeff(x8) = 12 > rhs = 11 on an
  // unenforced constraint and fixes x8 to its lower bound 0.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 3, 4 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 2, 2, 2, 2, 2, 2, 2, 3, 12, 11 ]
        domain: [ 32, 44 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved.variables(8).domain(), ElementsAre(0, 0));
  EXPECT_THAT(presolved.variables(9).domain(), ElementsAre(3, 4));
}

TEST(PresolveCpModelTest, FixVariablesExceedingRhsDetectsInfeasible) {
  // PropagateDomainsInLinear narrows x9 from {0, 10, 11} to [10, 11], raising
  // min_activity from 0 to 100 and reducing the upper-bound slack to 28.
  // FixVariablesExceedingRhs fixes x7 = x8 = 0 (coeff 30 > 28), leaving
  // 2*(x0+...+x5) + 3*x6 + 10*x9 in [126, 128], whose max_activity is 125 < 126
  // (infeasible, with gcd == 1 so CanonicalizeConstraint keeps the constraint).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 10, 11 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 2, 2, 2, 2, 2, 2, 3, 30, 30, 10 ]
        domain: [ 126, 128 ]
      }
    }
  )pb");

  CpModelProto working_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_keep_all_feasible_solutions_in_presolve(true);
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kUnsat);
}

TEST(PresolveCpModelTest, FixVariablesExceedingRhsClearsTriviallyTrue) {
  // PropagateDomainsInLinear narrows x9 from {0, 1, 10} to [0, 1], raising
  // min_activity from -100 to -10 and reducing the upper-bound slack to 28.
  // FixVariablesExceedingRhs fixes x7 = x8 = 0 (coeff 30 > 28), leaving
  // 2*(x0+...+x5) + 3*x6 - 10*x9 in [-24, 18], which is trivially true since
  // its activity lies in [-10, 15].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1, 10, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 2, 2, 2, 2, 2, 2, 3, 30, 30, -10 ]
        domain: [ -24, 18 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved.variables(7).domain(), ElementsAre(0, 0));
  EXPECT_THAT(presolved.variables(8).domain(), ElementsAre(0, 0));
  EXPECT_THAT(presolved.variables(9).domain(), ElementsAre(0, 1));
  EXPECT_EQ(presolved.constraints_size(), 0);
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPhaseBUpperAndLowerBound) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 2, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5 ]
        coeffs: [ 3, 4, 5, 6, 8, 9 ]
        domain: [ -100, 28 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5 ]
        coeffs: [ 3, 4, 5, 6, -8, 9 ]
        domain: [ 5, 100 ]
      }
    }
  )pb");

  const CpModelProto presolved_ub = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved_ub.constraints_size(), 2);
  EXPECT_THAT(presolved_ub.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3, 4, 5 ]
                coeffs: [ 3, 4, 5, 6, 9, 9 ]
                domain: [ 21, 30 ]
              )pb"));

  const CpModelProto presolved_lb = PresolveOneConstraint(initial_model, 1);
  ASSERT_EQ(presolved_lb.constraints_size(), 2);
  EXPECT_THAT(presolved_lb.constraints(1).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3, 4, 5 ]
                coeffs: [ 3, 4, 5, 6, -9, 9 ]
                domain: [ 3, 12 ]
              )pb"));
}

TEST(PresolveCpModelTest,
     LowerThanCoeffStrengtheningSetAllToOneDecouplesForcedBigM) {
  // Enforced constraint: (x4 && x5) => 4*x0 + 5*x1 + 5*x2 + 20*x3 <= 10
  // with all variables in [0, 1].
  // 1. LowerThanCoeffStrengthening ("linear with partial amo: constant coeff"
  //    with 10/4 == 10/5 == 2) sets `set_all_to_one`, rewrites the constraint
  //    to x0 + x1 + x2 + 3*x3 <= 2, and updates `canonical` in place.
  // 2. TryToReduceCoefficientsOfLinearConstraint then uses the updated
  //    `canonical` to decouple the forced big-M term 3*x3 into x3 == 0 and
  //    x0 + x1 + x2 <= 2.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 4, 5 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 4, 5, 5, 20 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 2);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 3 ]
                coeffs: [ 1 ]
                domain: [ 0, 0 ]
              )pb"));
  EXPECT_THAT(presolved.constraints(1).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 1, 1 ]
                domain: [ 0, 2 ]
              )pb"));
}

TEST(PresolveCpModelTest, TwoTermTiltingRunsBeforeApproximateGcd) {
  // Enforced constraint: (x3 && x4) => 7*x0 + 7*x1 + 19*x2 <= 26 with
  // x0, x1 in [0, 1] and x2 in [0, 2].
  // LowerThanCoeffStrengthening skips 2-magnitude constraints (< 3), and
  // DetectTwoTermTilting runs before TryToReduceCoefficientsOfLinearConstraint
  // so it yields the optimal x0 + x1 + 2*x2 <= 3 instead of approximate GCD's
  // (base = 7) x0 + x1 + 3*x2 <= 4.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3, 4 ]
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 7, 7, 19 ]
        domain: [ 0, 26 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2 ]
                coeffs: [ 1, 1, 2 ]
                domain: [ 0, 3 ]
              )pb"));
}

TEST(PresolveCpModelTest, FixVariablesExceedingRhsEnablesTwoTermTilting) {
  // With 10 variables, PropagateDomainsInLinear runs in fast mode and narrows
  // x9 from {0, 9, 10} to [9, 10] (not fixed, so the constraint is not
  // recanonicalized), raising min_activity from 0 to 45 and reducing the
  // effective upper-bound slack rhs = 53 - 45 = 8.
  // FixVariablesExceedingRhs fixes x8 (coeff = 12 > 8) to 0, removes x8 via
  // CanonicalizeConstraint, and refreshes `view` from 3 magnitudes {3, 5, 12}
  // down to 2 magnitudes {3, 5}. DetectTwoTermTilting then immediately tilts
  // 3*(x0+...+x5) + 5*(x6+x7+(x9-9)) <= 8 to
  // 2*(x0+...+x5) + 3*(x6+x7+(x9-9)) <= 5.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 9, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 3, 3, 3, 3, 3, 3, 5, 5, 12, 5 ]
        domain: [ 41, 53 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  EXPECT_THAT(presolved.variables(8).domain(), ElementsAre(0, 0));
  EXPECT_THAT(presolved.variables(9).domain(), ElementsAre(9, 10));
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 9 ]
                coeffs: [ 2, 2, 2, 2, 2, 2, 3, 3, 3 ]
                domain: [ 27, 32 ]
              )pb"));
}

TEST(PresolveCpModelTest,
     PresolveLinearOfSizeOnePreservesSimplifiedRhsOnGappedDomain) {
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 2, 2, 4, 4, 6, 6, 8, 8 ] }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 0, 0, 4, 4, 6, 6, 8, 8 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 2, 2 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(1), kOk);
  EXPECT_FALSE(context.NeedsCanonicalization());
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_THAT(working_model.constraints(0).linear().domain(),
              ElementsAre(0, 0, 4, 8));
  EXPECT_TRUE(context.HasVarValueEncoding(1, 2, nullptr));
}

TEST(PresolveCpModelTest,
     PresolveCircuitSingletonFixesReachFixedPointBeforeRemoval) {
  // Singleton outgoing arcs on nodes 0 and 2147483647 fix x0 = 1 and x2 = 0
  // after incoming_arcs has already been scanned. Reaching the fixed point must
  // revisit node -1 and set its competing self-loop literal -2 (~x1) to false
  // (x1 = 1) before removing the fully specified circuit.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 2147483647, -1, -1, -1, 0, -1, -1 ]
        heads: [ -1, 2147483647, 2147483647, -1, 0, 0, 2147483647 ]
        literals: [ -3, -3, -1, -2, 0, -1, -1 ]
      }
    }
  )pb");

  EXPECT_THAT(PresolveOneConstraint(initial_model, 0), EqualsProto(R"pb(
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 0, 0 ] }
              )pb"));
}

TEST(PresolveCpModelTest,
     PresolveCircuitSingleNonFalseArcPropagatesToFixedPoint) {
  // x2 is already fixed to 0, leaving literal 0 (x0) as the only non-false
  // outgoing arc of node 1; fixing x0 = 1 must cascade to falsify literal 1
  // (x1 = 0) on node 0's self-loop before removing the circuit.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    constraints {
      circuit {
        tails: [ 0, 1, 1, 0 ]
        heads: [ 1, 0, 1, 0 ]
        literals: [ 0, 0, 2, 1 ]
      }
    }
  )pb");

  EXPECT_THAT(PresolveOneConstraint(initial_model, 0), EqualsProto(R"pb(
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 0, 0 ] }
                variables { domain: [ 0, 0 ] }
              )pb"));
}

TEST(PresolveCpModelTest,
     PresolveCircuitDuplicateTrueLiteralOnSameNodeMarksModelUnsat) {
  // Singleton incoming arc 0 -> 1 fixes x0 = 1, activating both 1 -> 0 and
  // 2 -> 0 into node 0 with the same literal 0.
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 2, 0, 1, 2, 0 ]
        heads: [ 0, 1, 0, 2, 2 ]
        literals: [ 0, 0, 0, 1, 2 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kUnsat);
}

FeasibilityStatus PresolveFirstConstraintStatus(
    const CpModelProto& initial_model) {
  EXPECT_THAT(ValidateCpModel(initial_model), IsEmpty());
  CpModelProto working_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  return presolver.PresolveOneConstraint(0);
}

TEST(PresolveCpModelTest, PresolveCircuitNonCoveringFixedSubcircuitIsUnsat) {
  // Fixed cycle 0 -> 1 -> 0 leaves mandatory nodes 2 and 3 without self-loops.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }  # 0: 0 -> 1 and 1 -> 0 (true)
    variables { domain: [ 0, 1 ] }  # 1: 2 -> 3 and 3 -> 2
    variables { domain: [ 0, 1 ] }  # 2: 2 -> 3 and 3 -> 2
    constraints {
      circuit {
        tails: [ 0, 1, 2, 2, 3, 3 ]
        heads: [ 1, 0, 3, 3, 2, 2 ]
        literals: [ 0, 0, 1, 2, 1, 2 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveFirstConstraintStatus(initial_model), kUnsat);
}

TEST(PresolveCpModelTest,
     PresolveCircuitConflictingSelfLoopsOutsideFixedSubcircuitIsUnsat) {
  // Fixed cycle 0 -> 1 -> 0 requires both 2 -> 2 (x1) and 3 -> 3 (~x1) to be
  // true, which is contradictory.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }  # 0: 0 -> 1 and 1 -> 0 (true)
    variables { domain: [ 0, 1 ] }  # 1: 2 -> 2 (x1) and 3 -> 3 (~x1)
    variables { domain: [ 0, 1 ] }  # 2: 2 -> 3 and 3 -> 2
    constraints {
      circuit {
        tails: [ 3, 0, 1, 2, 2, 3 ]
        heads: [ 3, 1, 0, 2, 3, 2 ]
        literals: [ -2, 0, 0, 1, 2, 2 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveFirstConstraintStatus(initial_model), kUnsat);
}

TEST(PresolveCpModelTest, PresolveCircuitEmptyCircuitClearsConstraint) {
  // Single self-loop 0 -> 0 is fixed to true and cleared as an empty circuit.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 0 ]
        heads: [ 0 ]
        literals: [ 0 ]
      }
    }
  )pb");
  ASSERT_THAT(ValidateCpModel(initial_model), IsEmpty());

  EXPECT_THAT(PresolveOneConstraint(initial_model, 0), EqualsProto(R"pb(
                variables { domain: [ 1, 1 ] }
              )pb"));
}

TEST(PresolveCpModelTest, PresolveCircuitDegree2ContradictionIsUnsat) {
  // Outgoing degree-2 arcs on node 0 both use literal 0, so
  // ExtractGraphDegreeTwoRelations() detects UNSAT.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 0, 0, 1, 1 ]
        heads: [ 0, 1, 0, 1 ]
        literals: [ 0, 0, 1, 1 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveFirstConstraintStatus(initial_model), kUnsat);
}

TEST(PresolveCpModelTest, PresolveRoutesMultiRouteFixedPointClearsConstraint) {
  // Two routes through depot 0 (0 -> 1 -> 0 and 0 -> 2 -> 0) must allow
  // depot 0 to have degree 2 while fixing all singleton non-depot arcs and
  // clearing the constraint.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 0 -> 1
    variables { domain: [ 0, 1 ] }  # 1: 1 -> 0
    variables { domain: [ 0, 1 ] }  # 2: 0 -> 2
    variables { domain: [ 0, 1 ] }  # 3: 2 -> 0
    constraints {
      routes {
        tails: [ 0, 1, 0, 2 ]
        heads: [ 1, 0, 2, 0 ]
        literals: [ 0, 1, 2, 3 ]
      }
    }
  )pb");
  ASSERT_THAT(ValidateCpModel(initial_model), IsEmpty());

  EXPECT_THAT(PresolveOneConstraint(initial_model, 0), EqualsProto(R"pb(
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 1, 1 ] }
                variables { domain: [ 1, 1 ] }
              )pb"));
}

TEST(PresolveCpModelTest, PresolveRoutesDetachedNonDepotCycleIsUnsat) {
  // Fixed cycle 1 -> 2 -> 1 disjoint from depot 0 must be detected as UNSAT.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 0 -> 1
    variables { domain: [ 0, 1 ] }  # 1: 2 -> 0
    variables { domain: [ 1, 1 ] }  # 2: 1 -> 2 and 2 -> 1 (true)
    constraints {
      routes {
        tails: [ 0, 2, 1, 2 ]
        heads: [ 1, 0, 2, 1 ]
        literals: [ 0, 1, 2, 2 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveFirstConstraintStatus(initial_model), kUnsat);
}

TEST(PresolveCpModelTest, PresolveRoutesDegree2Equivalences) {
  // Non-depot node 1 has in-degree 2 ({0, 2}) and out-degree 2 ({1, 2}), while
  // node 2 has a fixed self-loop (2 -> 2 = 1). Stage 4 skips node 2's fixed
  // true arc and relates 0 == 1 == ~2 on node 1 without fixing them.
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 0 -> 1
    variables { domain: [ 0, 1 ] }  # 1: 1 -> 0
    variables { domain: [ 0, 1 ] }  # 2: 1 -> 1
    variables { domain: [ 1, 1 ] }  # 3: 2 -> 2 (true)
    constraints {
      routes {
        tails: [ 0, 1, 1, 2 ]
        heads: [ 1, 0, 1, 2 ]
        literals: [ 0, 1, 2, 3 ]
      }
    }
  )pb");
  ASSERT_THAT(ValidateCpModel(working_model), IsEmpty());
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_EQ(context.GetLiteralRepresentative(0),
            context.GetLiteralRepresentative(1));
  EXPECT_EQ(context.GetLiteralRepresentative(2),
            NegatedRef(context.GetLiteralRepresentative(0)));
}

TEST(PresolveCpModelTest,
     PresolveRoutesDuplicateTrueLiteralOnSameNonDepotNodeIsUnsat) {
  // Singleton incoming arc 0 -> 2 fixes lit 1 = 1, activating both 2 -> 0 and
  // 2 -> 1 out of non-depot node 2 with the same literal.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 1 -> 0
    variables { domain: [ 0, 1 ] }  # 1: 0 -> 2, 2 -> 0, 2 -> 1
    constraints {
      routes {
        tails: [ 1, 0, 2, 2 ]
        heads: [ 0, 2, 0, 1 ]
        literals: [ 0, 1, 1, 1 ]
      }
    }
  )pb");
  EXPECT_EQ(PresolveFirstConstraintStatus(initial_model), kUnsat);
}

TEST(PresolveCpModelTest, PresolveRoutesMissingIncidentArcIsUnsat) {
  // All arcs unfixed so CanonicalizeGraph() skips its fixed-arc degree scan.
  // Non-depot node 1 has out-degree 0.
  EXPECT_EQ(PresolveFirstConstraintStatus(ParseTestProto(R"pb(
              variables { domain: [ 0, 1 ] }
              constraints {
                routes {
                  tails: [ 0 ]
                  heads: [ 1 ]
                  literals: [ 0 ]
                }
              }
            )pb")),
            kUnsat);

  // Non-depot node 1 has in-degree 0.
  EXPECT_EQ(PresolveFirstConstraintStatus(ParseTestProto(R"pb(
              variables { domain: [ 0, 1 ] }
              constraints {
                routes {
                  tails: [ 1 ]
                  heads: [ 0 ]
                  literals: [ 0 ]
                }
              }
            )pb")),
            kUnsat);
}

TEST(PresolveCpModelTest, PresolveRoutesEnforcedDelegatesToPropagator) {
  // Enforced routes constraint with singleton arcs on node 1 must delegate to
  // RunPropagatorsForConstraint() rather than fixing arc literals globally.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 0 -> 1
    variables { domain: [ 0, 1 ] }  # 1: 1 -> 0
    variables { domain: [ 0, 1 ] }  # 2: enforcement
    constraints {
      enforcement_literal: 2
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 0, 1 ]
      }
    }
  )pb");
  ASSERT_THAT(ValidateCpModel(initial_model), IsEmpty());
  EXPECT_THAT(PresolveOneConstraint(initial_model, 0),
              EqualsProto(initial_model));
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPartialAmoEmptyPrefix) {
  // Enforced constraint: (x4 && x5) => 4*x0 + 5*x1 + 6*x2 + 10*x3 <= 7.
  // Here rhs = 7, min_magnitude = 4, so second_threshold = 3 and num_left = 0.
  // Case 0 rewrites the constraint to x0 + x1 + x2 + 2*x3 <= 1 and updates
  // `*view` in place, allowing TryToReduceCoefficientsOfLinearConstraint to
  // immediately decouple x3 == 0 and x0 + x1 + x2 <= 1 in the same pass.
  {
    const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        enforcement_literal: [ 4, 5 ]
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 4, 5, 6, 10 ]
          domain: [ 0, 7 ]
        }
      }
    )pb");

    const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
    ASSERT_EQ(presolved.constraints_size(), 2);
    EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                  vars: [ 3 ]
                  coeffs: [ 1 ]
                  domain: [ 0, 0 ]
                )pb"));
    EXPECT_THAT(presolved.constraints(1).linear(), EqualsProto(R"pb(
                  vars: [ 0, 1, 2 ]
                  coeffs: [ 1, 1, 1 ]
                  domain: [ 0, 1 ]
                )pb"));
  }

  // Case 0 fallthrough when min_magnitude == 1 and rhs == 1:
  // (x4 && x5) => x0 + x1 + 2*x2 + 5*x3 <= 1 strengthens 5 -> 2 so both
  // oversized terms merge into magnitude 2 and decouple together as
  // x2 + x3 == 0 and x0 + x1 <= 1.
  {
    const CpModelProto initial_model = ParseTextProtoOrDie(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        enforcement_literal: [ 4, 5 ]
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 1, 1, 2, 5 ]
          domain: [ 0, 1 ]
        }
      }
    )pb");

    const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
    ASSERT_EQ(presolved.constraints_size(), 2);
    EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                  vars: [ 2, 3 ]
                  coeffs: [ 1, 1 ]
                  domain: [ 0, 0 ]
                )pb"));
    EXPECT_THAT(presolved.constraints(1).linear(), EqualsProto(R"pb(
                  vars: [ 0, 1 ]
                  coeffs: [ 1, 1 ]
                  domain: [ 0, 1 ]
                )pb"));
  }
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPartialAmoSimpleSum) {
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 2, 2, 3, 5 ]
          domain: [ 0, 5 ]
        }
      }
    )pb");

    const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
    ASSERT_EQ(presolved.constraints_size(), 1);
    EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                  vars: [ 0, 1, 2, 3 ]
                  coeffs: [ 1, 1, 1, 2 ]
                  domain: [ 0, 2 ]
                )pb"));
  }

  // Works even when min_magnitude == 1.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 1, 1, 2, 3 ]
          domain: [ 0, 3 ]
        }
      }
    )pb");

    const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
    ASSERT_EQ(presolved.constraints_size(), 1);
    EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                  vars: [ 0, 1, 2, 3 ]
                  coeffs: [ 1, 1, 1, 2 ]
                  domain: [ 0, 2 ]
                )pb"));
  }
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPartialAmoTwoTermTilting) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 4, 5 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 7, 7, 19, 25 ]
        domain: [ 0, 25 ]
      }
    }
  )pb");

  const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
  ASSERT_EQ(presolved.constraints_size(), 1);
  EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3 ]
                coeffs: [ 1, 1, 2, 2 ]
                domain: [ 0, 2 ]
              )pb"));
}

TEST(PresolveCpModelTest, LowerThanCoeffStrengtheningPartialAmoMultiTermGcd) {
  CpModelProto working_model = ParseTextProtoOrDie(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 2, 4, 6, 8, 11 ]
        domain: [ 0, 11 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_keep_all_feasible_solutions_in_presolve(true);
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_TRUE(context.NeedsCanonicalization());
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
  ASSERT_EQ(working_model.constraints_size(), 1);
  EXPECT_THAT(working_model.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 1, 2, 3, 4 ]
                coeffs: [ 1, 2, 3, 4, 5 ]
                domain: [ 0, 5 ]
              )pb"));
}

TEST(PresolveCpModelTest, FixVariablesExceedingRhsEnablesSimpleSumAndTwoSided) {
  // Case 1: With 10 variables, PropagateDomainsInLinear narrows x9 from
  // {0, 11, 12} to [11, 12] without recanonicalizing, leaving slack ub = 5.
  // FixVariablesExceedingRhs fixes x8 (coeff = 12 > 5) to 0, removes x8 via
  // CanonicalizeConstraint, and refreshes the merged view before
  // DetectSimpleSum reduces {3, 4, 5} <= 5 to unit coefficients.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 0, 11, 12 ] }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
          coeffs: [ 3, 3, 3, 4, 4, 4, 5, 5, 12, 5 ]
          domain: [ 44, 60 ]
        }
      }
    )pb");

    const CpModelProto presolved = PresolveOneConstraint(initial_model, 0);
    EXPECT_THAT(presolved.variables(8).domain(), ElementsAre(0, 0));
    EXPECT_THAT(presolved.variables(9).domain(), ElementsAre(11, 12));
    ASSERT_EQ(presolved.constraints_size(), 1);
    EXPECT_THAT(presolved.constraints(0).linear(), EqualsProto(R"pb(
                  vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 9 ]
                  coeffs: [ 1, 1, 1, 1, 1, 1, 1, 1, 1 ]
                  domain: [ 11, 12 ]
                )pb"));
  }

  // Case 2: Two-sided constraint (`lb = 2 > 0` and `ub = 11 < max_variation`).
  // FixVariablesExceedingRhs still fixes x8 (coeff = 12 > 11) to 0 and
  // immediately removes x8 via CanonicalizeConstraint even though
  // LowerThanCoeffStrengthening skips two-sided constraints.
  {
    CpModelProto working_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 0, 3, 4 ] }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9 ]
          coeffs: [ 2, 2, 2, 2, 2, 2, 2, 3, 12, 11 ]
          domain: [ 35, 44 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    model.GetOrCreate<SatParameters>()
        ->set_keep_all_feasible_solutions_in_presolve(true);
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

    EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
    EXPECT_EQ(context.DomainOf(8), Domain(0));
    EXPECT_EQ(context.DomainOf(9), Domain(3, 4));
    EXPECT_THAT(working_model.constraints(0).linear().vars(),
                ElementsAre(0, 1, 2, 3, 4, 5, 6, 7, 9));
    EXPECT_TRUE(context.ConstraintIsCanonical(0));
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    EXPECT_TRUE(context.ModelProtoIsCanonical());
  }
}

TEST(PresolveCpModelTest,
     PresolveOneConstraintDoesNotMarkCanonicalOutputsForRecanonicalization) {
  CpModelProto working_model = ParseTestProto(R"pb(
    # 0..2: literals for at_most_one (var 2 is a removable singleton).
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    # 3..5: integer vars for linear equality with removable singleton var 5
    # (vars 3 and 4 also appear in c3 below so only var 5 is a singleton).
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 10 ] }
    # 6: removable singleton literal in bool_or (triggers ClearConstraint).
    variables { domain: [ 0, 1 ] }
    # c0: at_most_one with singleton var 2 -> removes 2 and canonicalizes in
    # place without dirtying lazy canonicalization.
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    # c1: linear inequality 2*v3 + 2*v4 + v5 <= 10? Use equality with coeff 1 on
    # v3, v4, v5 so PresolveLinearEqualityWithModulo does not fire and only
    # singleton v5 is eliminated by RemoveSingletonInLinear.
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 5, 5 ]
      }
    }
    # c2: bool_or with singleton var 6 -> fixes var 6 to 1 and clears c2.
    constraints { bool_or { literals: [ 0, 1, 6 ] } }
    # c3: keeps vars 3 and 4 non-singleton during PresolveOneConstraint(1).
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, 2 ]
        domain: [ 1, 8 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  ASSERT_FALSE(context.NeedsCanonicalization());

  // PresolveAtMostOne removes singleton var 2 (fixing it, which only touches
  // c0; var 2 is no longer in c0 after PresolveAtMostOne canonicalizes c0).
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  ASSERT_FALSE(context.NeedsCanonicalization());

  // RemoveSingletonInLinear removes var 5 without fixing any variable, so
  // NeedsCanonicalization() stays false immediately.
  EXPECT_EQ(presolver.PresolveOneConstraint(1), kOk);
  EXPECT_FALSE(context.NeedsCanonicalization());
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());

  // Entry canonicalization: append an unsorted linear constraint, presolve it
  // directly via PresolveOneConstraint, and check that NeedsCanonicalization()
  // is false immediately after PresolveOneConstraint.
  context.AddConstraint([](ConstraintProto* new_ct) {
    new_ct->mutable_linear()->add_vars(4);
    new_ct->mutable_linear()->add_coeffs(2);
    new_ct->mutable_linear()->add_vars(3);
    new_ct->mutable_linear()->add_coeffs(2);
    new_ct->mutable_linear()->add_vars(0);
    new_ct->mutable_linear()->add_coeffs(2);
    new_ct->mutable_linear()->add_domain(2);
    new_ct->mutable_linear()->add_domain(8);
  });
  EXPECT_TRUE(context.NeedsCanonicalization());
  EXPECT_EQ(presolver.PresolveOneConstraint(4), kOk);
  EXPECT_FALSE(context.NeedsCanonicalization());
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());

  // PresolveLinearOnBooleans converting 3 non-singleton Booleans to kBoolOr
  // leaves NeedsCanonicalization() false immediately.
  working_model.add_variables()->mutable_domain()->Add(0);
  working_model.mutable_variables(7)->mutable_domain()->Add(1);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.AddConstraint([](ConstraintProto* new_ct) {
    new_ct->mutable_bool_or()->add_literals(0);
    new_ct->mutable_bool_or()->add_literals(1);
    new_ct->mutable_bool_or()->add_literals(7);
  });
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.AddConstraint([](ConstraintProto* new_ct) {
    new_ct->mutable_linear()->add_vars(0);
    new_ct->mutable_linear()->add_coeffs(1);
    new_ct->mutable_linear()->add_vars(1);
    new_ct->mutable_linear()->add_coeffs(1);
    new_ct->mutable_linear()->add_vars(7);
    new_ct->mutable_linear()->add_coeffs(1);
    new_ct->mutable_linear()->add_domain(1);
    new_ct->mutable_linear()->add_domain(3);
  });
  EXPECT_EQ(presolver.PresolveOneConstraint(6), kOk);
  EXPECT_EQ(context.Constraint(6).constraint_case(), ConstraintProto::kBoolOr);
  EXPECT_FALSE(context.NeedsCanonicalization());
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());

  // PresolveBoolOr fixes singleton var 6 and clears c2; after flushing var 6's
  // domain invalidation (which has no remaining constraints), c2 is cleared and
  // canonical.
  EXPECT_EQ(presolver.PresolveOneConstraint(2), kOk);
  EXPECT_EQ(context.Constraint(2).constraint_case(),
            ConstraintProto::CONSTRAINT_NOT_SET);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_FALSE(context.NeedsCanonicalization());
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
}

TEST(PresolveCpModelTest,
     PresolveSmallLinearHandlesEncodingInducedAffineRelation) {
  for (const bool start_at_size_two : {true, false}) {
    Model model;
    CpModelProto working_model = ParseTextProtoOrDie(
        start_at_size_two ? R"pb(
              variables { domain: [ 0, 1 ] }
              variables { domain: [ 1, 3 ] }
              variables { domain: [ 0, 1 ] }
              # c0: ~v0 => v1 == 1
              constraints {
                enforcement_literal: -1
                linear {
                  vars: [ 1 ]
                  coeffs: [ 1 ]
                  domain: [ 1, 1 ]
                }
              }
              # c1: v0 => v1 + 10 * v2 in [3, 4], rewritten to v0 => v1 == 3 by
              # PresolveLinear2WithBooleans before PresolveLinearOfSizeOne pairs
              # it with c0 to register v1 = 2 * v0 + 1.
              constraints {
                enforcement_literal: 0
                linear {
                  vars: [ 1, 2 ]
                  coeffs: [ 1, 10 ]
                  domain: [ 3, 4 ]
                }
              }
            )pb"
                          : R"pb(
          variables { domain: [ 0, 1 ] }
          variables { domain: [ 1, 3 ] }
          # c0: ~v0 => v1 == 1
          constraints {
            enforcement_literal: -1
            linear {
              vars: [ 1 ]
              coeffs: [ 1 ]
              domain: [ 1, 1 ]
            }
          }
          # c1: already size-1 canonical v0 => v1 == 3 on entry; registers
          # v1 = 2 * v0 + 1 inside PresolveLinearOfSizeOne.
          constraints {
            enforcement_literal: 0
            linear {
              vars: [ 1 ]
              coeffs: [ 1 ]
              domain: [ 3, 3 ]
            }
          }
        )pb");
    CpModelProto mapping_model;

    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

    EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
    EXPECT_EQ(presolver.PresolveOneConstraint(1), kOk);
    EXPECT_TRUE(context.ConstraintIsCanonical(1));
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    EXPECT_FALSE(context.NeedsCanonicalization());
    EXPECT_TRUE(context.ModelProtoIsCanonical());
    EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
  }
}

TEST(PresolveCpModelTest, PresolveDiophantineInfeasibleAbortsLinearPipeline) {
  // 9 * (x0 + x1) + 11 * (x2 + x3) == 19 has no integer solution in [0, 3]^4
  // (non-negative combinations of 9 and 11 are 0, 9, 11, 18, 20, 22, >= 27),
  // even though activity bounds [0, 120] contain 19.
  {
    CpModelProto working_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 9, 9, 11, 11 ]
          domain: [ 19, 19 ]
        }
      }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 1, 1, 1, 1 ]
          domain: [ 0, 10 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

    EXPECT_EQ(presolver.PresolveOneConstraint(0), kUnsat);
    EXPECT_FALSE(context.NeedsCanonicalization());
  }

  // Enforced case: c0 is rewritten to bool_and (b0 => ~b1) and marked for lazy
  // canonicalization without falling through into the kLinear view pipeline.
  {
    CpModelProto working_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 3 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        enforcement_literal: [ 4, 5 ]
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 9, 9, 11, 11 ]
          domain: [ 19, 19 ]
        }
      }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 1, 1, 1, 1 ]
          domain: [ 0, 10 ]
        }
      }
      constraints {
        linear {
          vars: [ 4, 5 ]
          coeffs: [ 1, 2 ]
          domain: [ 0, 2 ]
        }
      }
    )pb");
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    EXPECT_EQ(context.InitializeNewDomains(), kOk);
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

    EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
    EXPECT_EQ(working_model.constraints(0).constraint_case(),
              ConstraintProto::kBoolAnd);
    EXPECT_TRUE(context.NeedsCanonicalization());
    EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    EXPECT_TRUE(context.ModelProtoIsCanonical());
    EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
  }
}

TEST(PresolveCpModelTest, PresolveStatusTypesContract) {
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 17, 40 ]
        domain: [ 0, 100 ]
      }
    }
    constraints {
      enforcement_literal: [ 2 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  // ChangeStatus: tilting rewrites c0 in place and marks it for lazy
  // canonicalization.
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       working_model.constraints(0).linear())),
            kModified);
  EXPECT_TRUE(context.NeedsCanonicalization());
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_EQ(presolver.DetectTwoTermTilting(
                0, context.BuildMergedLinearConstraintView(
                       working_model.constraints(0).linear())),
            kUnchanged);
  EXPECT_FALSE(context.NeedsCanonicalization());

  // ModificationStatus: duplicate terms in LinearExpressionProto are merged.
  ConstraintProto empty_ct;
  LinearExpressionProto expr = ParseTestProto(R"pb(
    vars: [ 0, 0 ]
    coeffs: [ 2, 3 ]
  )pb");
  EXPECT_EQ(presolver.CanonicalizeLinearExpression(empty_ct, &expr), kModified);
  EXPECT_EQ(presolver.CanonicalizeLinearExpression(empty_ct, &expr),
            kUnchanged);

  // FeasibilityStatus: singly-enforced infeasible temp_ct fixes its
  // enforcement literal to false without proving UNSAT; marking an enforced
  // model constraint false stays feasible; marking an unenforced constraint
  // false proves UNSAT.
  ConstraintProto infeasible_enforced_temp = ParseTestProto(R"pb(
    enforcement_literal: [ 3 ]
    linear {
      vars: [ 0 ]
      coeffs: [ 1 ]
      domain: [ 10, 20 ]
    }
  )pb");
  EXPECT_EQ(presolver.PropagateDomainsInLinear(&infeasible_enforced_temp), kOk);
  EXPECT_TRUE(context.LiteralIsFalse(3));

  const FeasibilityStatus marked_false =
      presolver.MarkConstraintAsFalse(1, "test enforced false");
  EXPECT_EQ(marked_false, kOk);
  EXPECT_TRUE(marked_false.ok());

  // ClearedConstraintStatus can be ignored as a statement or converted to
  // kModified / kOk.
  const ChangeStatus cleared_change = context.ClearConstraint(1);
  EXPECT_EQ(cleared_change, kModified);
  const FeasibilityStatus cleared_feas = context.ClearConstraint(1);
  EXPECT_EQ(cleared_feas, kOk);
  context.ClearConstraint(1);

  EXPECT_EQ(presolver.MarkConstraintAsFalse(0, "test unenforced false"),
            kUnsat);

  // 3rd state of ChangeStatus: kUnsat is distinct from kUnchanged and
  // kModified.
  const ChangeStatus unsat_change = kUnsat;
  EXPECT_EQ(unsat_change, kUnsat);
  EXPECT_EQ(FeasibilityStatus(unsat_change), kUnsat);
  EXPECT_TRUE(unsat_change.unsat());
  EXPECT_FALSE(unsat_change.modified());
  EXPECT_NE(unsat_change, kUnchanged);
  EXPECT_NE(unsat_change, kModified);
}

TEST(PresolveCpModelTest,
     PresolveLinearEqualityWithModuloCanonicalizesAfterOddBooleans) {
  // x0 + x1 + 4*x2 + 6*x3 == 20 with Booleans x0, x1 and integers x2, x3.
  // PresolveLinearEqualityWithModulo links x0 == x1 and must immediately
  // recanonicalize the constraint (merging x0 + x1 into 2*x0 and dividing by
  // GCD 2 to x0 + 2*x2 + 3*x3 == 10) so no non-representative variable remains
  // for subsequent rules in PresolveOneConstraint.
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 4, 6 ]
        domain: [ 20, 20 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_TRUE(context.ConstraintIsCanonical(0));
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
  EXPECT_EQ(context.GetAffineRelation(1), AffineRelation::Relation(0, 1, 0));
  EXPECT_THAT(working_model.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 0, 2, 3 ]
                coeffs: [ 1, 2, 3 ]
                domain: [ 10, 10 ]
              )pb"));
}
TEST(PresolveCpModelTest,
     PropagateDomainsInLinearCanonicalizesOtherConstraintsBeforeSubstitution) {
  // v0 is implied free in c0 (v0 + v1 + v2 == 10 with v0 in [0, 10] and v1, v2
  // in [0, 5]). c1 (v0 + v4 <= 8) references v4, which is demoted to v3 before
  // PresolveOneConstraint(0) runs. PropagateDomainsInLinear must canonicalize
  // c1 before substituting v0 so ReplaceConstraint only sees active
  // representatives.
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 4 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 8 ]
      }
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  ASSERT_EQ(context.StoreAffineRelation(4, 3, 1, 0), kOk);
  ASSERT_FALSE(context.VariableIsUnfixedRepresentative(4));

  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_TRUE(context.VariableWasRemoved(0));
  EXPECT_EQ(working_model.constraints(0).constraint_case(),
            ConstraintProto::CONSTRAINT_NOT_SET);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  EXPECT_TRUE(context.ModelProtoIsCanonical());
  EXPECT_THAT(working_model.constraints(1).linear(), EqualsProto(R"pb(
                vars: [ 1, 2, 3 ]
                coeffs: [ 1, 1, -1 ]
                domain: [ 2, 10 ]
              )pb"));

  // Doubleton-free case where `other_c` is an uncanonicalized size-1 linear
  // constraint on `v0` (v0 in [1, 4]): intersecting `DomainOf(0)` with [1, 4]
  // makes `other_c` trivially true during `CanonicalizeConstraint(other_c)`, so
  // `v0` must NOT be eliminated without `other_c` remaining to constrain
  // `6 - v1 - v2 - v3`.
  CpModelProto doubleton_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 5 ]
      }
    }
  )pb");
  CpModelProto doubleton_mapping;
  Model model2;
  PresolveContext context2(&model2, &doubleton_model, &doubleton_mapping);
  CpConstraintPresolver presolver2(&context2);
  ASSERT_EQ(context2.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver2.PresolveOneConstraint(0), kOk);
  // PropagateDomainsInLinear aborts eliminating `v0` so `c0` is not dropped;
  // RemoveSingletonInLinear then projects `v0 in [1, 4]` onto `c0` as
  // `v1 + v2 + v3 in [2, 5]`.
  EXPECT_THAT(doubleton_model.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 1, 2, 3 ]
                coeffs: [ 1, 1, 1 ]
                domain: [ 2, 5 ]
              )pb"));

  // Implied-free case where canonicalizing `other_c` cancels `v4 - v5` (after
  // `v5 == v4`) and absorbs `v0 in [1, 4]` into `DomainOf(0)`: `v0` is no
  // longer implied free by `c0` alone (`new_domain` is [0, 6]) and must not be
  // eliminated.
  CpModelProto implied_free_shrunk_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 4, 5 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 1, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 5 ]
      }
    }
  )pb");
  CpModelProto shrunk_mapping;
  Model model3;
  PresolveContext context3(&model3, &implied_free_shrunk_model,
                           &shrunk_mapping);
  CpConstraintPresolver presolver3(&context3);
  ASSERT_EQ(context3.InitializeNewDomains(), kOk);
  ASSERT_EQ(context3.CanonicalizeConstraintsLazily(), kOk);
  ASSERT_EQ(context3.StoreAffineRelation(5, 4, 1, 0), kOk);
  EXPECT_EQ(presolver3.PresolveOneConstraint(0), kOk);
  EXPECT_THAT(implied_free_shrunk_model.constraints(0).linear(),
              EqualsProto(R"pb(
                vars: [ 1, 2, 3 ]
                coeffs: [ 1, 1, 1 ]
                domain: [ 2, 5 ]
              )pb"));
}

TEST(PresolveCpModelTest, SkipsLinearConversionsThatWouldOverflow) {
  // 1. Enforced PresolveIntProd with saturated constant_factor (kint64min via
  // two fixed factors -2^31 * 2^32) must not trigger UB or unsound rewrite.
  {
    CpModelProto working_model;
    FillDomainInProto(Domain(0, 1), working_model.add_variables());
    FillDomainInProto(Domain(0, 10), working_model.add_variables());
    FillDomainInProto(Domain(-10, 10), working_model.add_variables());
    ConstraintProto* ct = working_model.add_constraints();
    ct->add_enforcement_literal(0);
    auto* int_prod = ct->mutable_int_prod();
    int_prod->mutable_target()->add_vars(1);
    int_prod->mutable_target()->add_coeffs(1);
    auto* v = int_prod->add_exprs();
    v->add_vars(2);
    v->add_coeffs(1);
    int_prod->add_exprs()->set_offset(-(int64_t{1} << 31));
    int_prod->add_exprs()->set_offset(int64_t{1} << 32);
    working_model.mutable_objective()->add_vars(0);
    working_model.mutable_objective()->add_coeffs(-1);
    working_model.mutable_objective()->add_vars(1);
    working_model.mutable_objective()->add_coeffs(1);

    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    context.ReadObjectiveFromProto();
    ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
    EXPECT_EQ(working_model.constraints(0).constraint_case(),
              ConstraintProto::kIntProd);
  }

  // 2. PresolveCumulativeIntervals: merging two variable demands x, y in
  // [0, kQuarter] on an identical interval passes ValidateCpModel (sum <=
  // kint64max / 2), but defining `var == x + y` has span 4 * kQuarter >
  // kint64max / 2, so NewIntVarWithDefinition returns -1 and both demands
  // remain unmerged.
  {
    constexpr int64_t kQuarter = std::numeric_limits<int64_t>::max() / 4 - 10;
    CpModelProto working_model;
    FillDomainInProto(Domain(0, kQuarter), working_model.add_variables());
    FillDomainInProto(Domain(0, kQuarter), working_model.add_variables());
    auto* iv = working_model.add_constraints()->mutable_interval();
    iv->mutable_start()->set_offset(0);
    iv->mutable_size()->set_offset(5);
    iv->mutable_end()->set_offset(5);
    auto* cum = working_model.add_constraints()->mutable_cumulative();
    cum->mutable_capacity()->set_offset(kQuarter);
    for (int var : {0, 1}) {
      cum->add_intervals(0);
      auto* demand = cum->add_demands();
      demand->add_vars(var);
      demand->add_coeffs(1);
    }

    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &working_model, &mapping_model);
    CpConstraintPresolver presolver(&context);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    EXPECT_EQ(presolver.PresolveOneConstraint(1), kOk);
    EXPECT_EQ(working_model.variables_size(), 2);
    EXPECT_EQ(working_model.constraints(1).cumulative().intervals_size(), 2);
  }
}

TEST(PresolveCpModelTest,
     PresolveExactlyOneDominatedSingletonPreservesSolutionCrush) {
  constexpr int64_t kMaxObj = std::numeric_limits<int64_t>::max() / 2;
  CpModelProto working_model;
  // 5 Booleans: v0 (cost -50) and v1 (cost -10) are singletons in c0;
  // v2 (cost kMaxObj - 60) and v3 (cost 0) are also in c1 so they are not
  // singletons. Shifting by -50 adds +50 to both v2 and v3, pushing
  // new_sum_max to kMaxObj + 40 and making ShiftCostInExactlyOne return false.
  for (int i = 0; i < 5; ++i) {
    FillDomainInProto(Domain(0, 1), working_model.add_variables());
  }
  auto* exo = working_model.add_constraints()->mutable_exactly_one();
  exo->add_literals(0);
  exo->add_literals(1);
  exo->add_literals(2);
  exo->add_literals(3);
  auto* bor = working_model.add_constraints()->mutable_bool_or();
  bor->add_literals(2);
  bor->add_literals(3);
  bor->add_literals(4);

  auto* obj = working_model.mutable_objective();
  obj->add_vars(0);
  obj->add_coeffs(-50);
  obj->add_vars(1);
  obj->add_coeffs(-10);
  obj->add_vars(2);
  obj->add_coeffs(kMaxObj - 60);

  ASSERT_THAT(ValidateCpModel(working_model), IsEmpty());

  const std::vector<int64_t> initial_solution = {0, 1, 0, 0, 1};
  ASSERT_TRUE(SolutionIsFeasible(working_model, initial_solution));

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  context.solution_crush().LoadSolution(initial_solution);
  ASSERT_EQ(presolver.PresolveOneConstraint(0), kOk);

  // Sync domains and objective back to working_model to check feasibility.
  for (int i = 0; i < working_model.variables_size(); ++i) {
    FillDomainInProto(context.DomainOf(i), working_model.mutable_variables(i));
  }
  context.WriteObjectiveToProto();

  // ShiftCostInExactlyOne overflows and returns false, so c0 stays an
  // exactly_one on {v0, v2}. Fixing the dominated singleton v1 to false must
  // also set v0 to true in SolutionCrush so the crushed solution stays
  // feasible.
  EXPECT_EQ(working_model.constraints(0).constraint_case(),
            ConstraintProto::kExactlyOne);
  EXPECT_TRUE(SolutionIsFeasible(working_model,
                                 context.solution_crush().GetVarValues()));
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
