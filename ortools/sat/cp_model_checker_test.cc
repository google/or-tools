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

#include "ortools/sat/cp_model_checker.h"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "absl/log/check.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::HasSubstr;

// This just checks that the code is at least properly executed.
TEST(SolutionIsFeasibleTest, BasicExample) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  EXPECT_FALSE(SolutionIsFeasible(model, {8, 8}));
  EXPECT_FALSE(SolutionIsFeasible(model, {11, -1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {5, 5}));
}

TEST(SolutionIsFeasibleTest, LinMax) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 30 ] }  # y
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 offset: 0 }
        exprs { vars: 0 coeffs: 2 offset: 1 }
        exprs { vars: 0 coeffs: 3 offset: -5 }
      }
    }
  )pb");
  EXPECT_FALSE(SolutionIsFeasible(model, {2, 4}));
  EXPECT_FALSE(SolutionIsFeasible(model, {11, -1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {2, 5}));
  EXPECT_TRUE(SolutionIsFeasible(model, {8, 19}));
}

TEST(SolutionIsFeasibleTest, OrToolsIssue3769) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      no_overlap_2d {
        x_intervals: [ 1, 2 ]
        y_intervals: [ 3, 4 ]
      }
    }
    constraints {
      interval {
        start { offset: 2 }
        end {
          vars: [ 1 ]
          coeffs: [ 1 ]
          offset: 2
        }
        size {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      interval {
        start { offset: 1 }
        end { offset: 3 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { offset: 1 }
        end {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: 1
        }
        size {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      interval {
        start { offset: 2 }
        end { offset: 2 }
        size {}
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 0}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {2, 0}));
}

TEST(SolutionIsFeasibleTest, LegacyInverse) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      inverse {
        f_direct: [ 0, 1, 2 ]
        f_inverse: [ 3, 4, 5 ]
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {2, 0, 1, 1, 2, 0}));
  EXPECT_FALSE(SolutionIsFeasible(model, {2, 0, 1, 1, 0, 2}));
}

TEST(SolutionIsFeasibleTest, Inverse) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      inverse {
        f_expr_direct: { vars: 0 coeffs: -1 offset: 3 }
        f_expr_direct: { vars: 1 coeffs: 1 offset: -1 }
        f_expr_direct: { vars: 2 coeffs: 3 offset: -2 }
        f_expr_inverse: { vars: 0 coeffs: 1 offset: 0 }
        f_expr_inverse: { vars: 1 coeffs: 1 offset: 1 }
        f_expr_inverse: { vars: 2 coeffs: -2 offset: 2 }
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 0, 2}));
}

TEST(SolutionIsFeasibleTest, Reservoir) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        time_exprs: { vars: 0 coeffs: 1 }
        time_exprs: { vars: 1 coeffs: 1 }
        level_changes: { offset: -1 }
        level_changes: { offset: 1 }
        active_literals: [ 2, 3 ]
        min_level: 0
        max_level: 2
      }
    }
  )pb");
  EXPECT_FALSE(SolutionIsFeasible(model, {0, 0, 1, 0}));
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 0, 1, 1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 0, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {0, 1, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {0, 0, 1, 0}));
}

TEST(SolutionIsFeasibleTest, ReservoirWithNegativeTime) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -2, 2 ] }
    variables { domain: [ -2, 2 ] }
    constraints {
      reservoir {
        time_exprs: { vars: 0 coeffs: 1 }
        time_exprs: { vars: 1 coeffs: 1 }
        level_changes: { offset: 2 }
        level_changes: { offset: -2 }
        min_level: 0
        max_level: 2
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 0}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 0}));
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {-2, 2}));
}

TEST(SolutionIsFeasibleTest, SelfArcAreOk) {
  // The literal -1 is the negation of the first variable.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        literals: [ -1, 1, 2, 3, 0 ]
        tails: [ 0, 1, 2, 3, 0 ]
        heads: [ 0, 2, 3, 1, 2 ]
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 1, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 1, 1, 1}));
}

TEST(SolutionIsFeasibleTest, SparseCircuit) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        literals: [ 0, 1, 2, 3 ]
        tails: [ -10, 10, 9, 1000 ]
        heads: [ 10, 9, 1000, -10 ]
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 0, 1, 1}));
}

TEST(SolutionIsFeasibleTest, BoolXor) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 0, 0, 0}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1, 1, 0}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 1, 1, 1}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 0, 1, 0}));
}

TEST(SolutionIsFeasibleTest, WithEnforcement) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }   # a
    variables { domain: [ 0, 1 ] }   # b
    variables { domain: [ 0, 10 ] }  # y
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: 2
        coeffs: 1
        domain: [ 7, 7 ]
      }
    }
  )pb");
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 0, 5}));
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 1, 5}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 0, 5}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 1, 5}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 1, 7}));
}

TEST(SolutionIsFeasibleTest, ObjectiveDomain) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      domain: [ 5, 15 ]
    }
  )pb");
  EXPECT_FALSE(SolutionIsFeasible(model, {8, 8}));
  EXPECT_TRUE(SolutionIsFeasible(model, {5, 5}));
  EXPECT_FALSE(SolutionIsFeasible(model, {0, 0}));
}

TEST(ValidateCpModelTest, BadVariableDomain1) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1, 3 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("odd domain"));
}

TEST(ValidateCpModelTest, VariableUpperBoundTooLarge) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9223372036854775807 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("does not fall in"));
}

TEST(ValidateCpModelTest, VariableLowerBoundTooLarge1) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -9223372036854775807, 0 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("does not fall in"));
}

TEST(ValidateCpModelTest, VariableLowerBoundTooLarge2) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -9223372036854775808, 0 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("does not fall in"));
}

TEST(ValidateCpModelTest, VariableDomainOverflow) {
  CHECK_EQ(kint64max / 2, int64_t{4611686018427387903});

  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ -2305843009213693951, 2305843009213693952 ] }  # a
  )pb");
  EXPECT_TRUE(ValidateCpModel(model_ok).empty());

  // max(0, UB) - min(0, LB) > kint64max / 2.
  const CpModelProto model_too_large = ParseTestProto(R"pb(
    variables { domain: [ -1, 4611686018427387903 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model_too_large), HasSubstr("too large"));

  const CpModelProto model_bad0 = ParseTestProto(R"pb(
    variables { domain: [ 0, 4611686018427387904 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad0), HasSubstr("does not fall in"));

  const CpModelProto model_bad1 = ParseTestProto(R"pb(
    variables { domain: [ -4611686018427387904, 0 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad1), HasSubstr("does not fall in"));

  CHECK_EQ(kint64min + 2, int64_t{-9223372036854775806});
  const CpModelProto model_bad2 = ParseTestProto(R"pb(
    variables { domain: [ -9223372036854775806, 2 ] }  # a
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad2), HasSubstr("does not fall in"));
}

TEST(ValidateCpModelTest, LinearActivityRangeOverflow) {
  // The activity of x + w is in [-kint64max / 2, 1]. Both bounds are within
  // [-kint64max / 2, kint64max / 2], but their difference is not.
  const CpModelProto model_bad = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -4611686018427387903, 0 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -4611686018427387903, 0 ]
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad), HasSubstr("overflow"));

  // The activity of x + w is in [1 - kint64max / 2, 1].
  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -4611686018427387902, 0 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -4611686018427387902, 0 ]
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(model_ok), "");
}

TEST(ValidateCpModelTest, LinearExpressionOffsetOverflow) {
  // The partial sums of y - 2e18 with y in [0, 2.7e18] are in [-2e18, 2.7e18],
  // which is included in [-kint64max / 2, kint64max / 2] (although its width
  // 4.7e18 is larger than kint64max / 2).
  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 2700000000000000000 ] }
    constraints {
      all_diff {
        exprs {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: -2000000000000000000
        }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(model_ok), "");

  // y - 6e18 with y in [2e18, 4e18] has values in [-4e18, -2e18], but its
  // offset is not in [-kint64max / 2, kint64max / 2].
  const CpModelProto model_bad_offset = ParseTestProto(R"pb(
    variables { domain: [ 2000000000000000000, 4000000000000000000 ] }
    constraints {
      all_diff {
        exprs {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: -6000000000000000000
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad_offset), HasSubstr("overflow"));

  // y + 3e18 with y in [0, 2e18] has values in [3e18, 5e18].
  const CpModelProto model_bad_max = ParseTestProto(R"pb(
    variables { domain: [ 0, 2000000000000000000 ] }
    constraints {
      all_diff {
        exprs {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: 3000000000000000000
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_bad_max), HasSubstr("overflow"));

  // In an interval, start + size - end combines three offsets: 3e18 + 3e18
  // exceeds kint64max / 2, but subtracting end's 3e18 offset brings the
  // combined offset back to 3e18 <= kint64max / 2.
  const CpModelProto interval_ok = ParseTestProto(R"pb(
    variables { domain: [ -2000000000000000000, 0 ] }
    variables { domain: [ -2000000000000000000, 0 ] }
    constraints {
      interval {
        start {
          vars: [ 0 ]
          coeffs: [ 1 ]
          offset: 3000000000000000000
        }
        size {
          vars: [ 1 ]
          coeffs: [ 1 ]
          offset: 3000000000000000000
        }
        end { offset: 3000000000000000000 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(interval_ok), "");

  // When start.offset + size.offset - end.offset overflows int64_t (4e18 +
  // 4e18 - (-4e18) = 12e18), the interval must be rejected rather than wrapping
  // around.
  const CpModelProto interval_bad = ParseTestProto(R"pb(
    constraints {
      interval {
        start { offset: 4000000000000000000 }
        size { offset: 4000000000000000000 }
        end { offset: -4000000000000000000 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(interval_bad), HasSubstr("overflow"));
}

TEST(LinearOverflowCheckerTest, TermContributions) {
  using Pair = std::pair<int64_t, int64_t>;
  EXPECT_EQ(LinearOverflowChecker::TermContributions(3, 2, 5), Pair(0, 15));
  EXPECT_EQ(LinearOverflowChecker::TermContributions(-3, 2, 5), Pair(-15, 0));
  EXPECT_EQ(LinearOverflowChecker::TermContributions(2, -4, 5), Pair(-8, 10));
  EXPECT_EQ(LinearOverflowChecker::TermContributions(-2, -4, 5), Pair(-10, 8));
  EXPECT_EQ(LinearOverflowChecker::TermContributions(0, -4, 5), Pair(0, 0));
  EXPECT_EQ(LinearOverflowChecker::TermContributions(kint64min, 0, 1),
            std::nullopt);
  EXPECT_EQ(LinearOverflowChecker::TermContributions(2, 0, kint64max / 2 + 1),
            std::nullopt);
}

TEST(LinearOverflowCheckerTest, SumsAreValid) {
  const int64_t kHalfMax = kint64max / 2;
  EXPECT_TRUE((LinearOverflowChecker{.sum_min = 0, .sum_max = kHalfMax})
                  .SumsAreValid());
  EXPECT_TRUE((LinearOverflowChecker{.sum_min = -kHalfMax, .sum_max = 0})
                  .SumsAreValid());
  EXPECT_TRUE((LinearOverflowChecker{.sum_min = -1, .sum_max = kHalfMax - 1})
                  .SumsAreValid());
  EXPECT_FALSE((LinearOverflowChecker{.sum_min = 0, .sum_max = kHalfMax + 1})
                   .SumsAreValid());
  EXPECT_FALSE((LinearOverflowChecker{.sum_min = -kHalfMax - 1, .sum_max = 0})
                   .SumsAreValid());
  EXPECT_FALSE((LinearOverflowChecker{.sum_min = -1, .sum_max = kHalfMax})
                   .SumsAreValid());

  const int64_t kQuarterMax = kint64max / 4;
  EXPECT_TRUE(
      (LinearOverflowChecker{
           .sum_min = -1, .sum_max = kQuarterMax - 1, .limit = kQuarterMax})
          .SumsAreValid());
  EXPECT_FALSE(
      (LinearOverflowChecker{
           .sum_min = -1, .sum_max = kQuarterMax, .limit = kQuarterMax})
          .SumsAreValid());
}

TEST(LinearOverflowCheckerTest, CheckOffset) {
  const int64_t kHalfMax = kint64max / 2;
  LinearOverflowChecker checker;
  ASSERT_TRUE(checker.AddTerm(1, -10, 20));
  EXPECT_TRUE(checker.CheckOffset(kHalfMax - 20));
  EXPECT_FALSE(checker.CheckOffset(kHalfMax - 19));
  EXPECT_TRUE(checker.CheckOffset(-kHalfMax + 10));
  EXPECT_FALSE(checker.CheckOffset(-kHalfMax + 9));
  EXPECT_FALSE(checker.CheckOffset(kint64max));
  EXPECT_FALSE(checker.CheckOffset(kint64min));
}

TEST(ValidateCpModelTest, ObjectiveOverflow) {
  CHECK_EQ(kint64max / 4, int64_t{2305843009213693951});
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -2305843009213693951, 2305843009213693951 ] }
    variables { domain: [ -2305843009213693951, 2305843009213693951 ] }
    variables { domain: [ -2305843009213693951, 2305843009213693951 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
  )pb");

  // The min/max sum does not overflow, but their difference does.
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("overflow"));
}

TEST(ValidateCpModelTest, ValidSolutionHint) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 2 ]
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, SolutionHint1) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 1, 2, 3, 4 ]
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("same size"));
}

TEST(ValidateCpModelTest, SolutionHint2) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    solution_hint {
      vars: [ 0, 10, 2 ]
      values: [ 1, 2, 3 ]
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("Invalid variable"));
}

TEST(ValidateCpModelTest, SolutionHint3) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    solution_hint {
      vars: [ 0, 2, 0 ]
      values: [ 1, 2, 3 ]
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("duplicate"));
}

TEST(ValidateCpModelTest, Assumptions) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    assumptions: [ 0, 1, 4 ]
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              "Invalid literal reference 4 in the 'assumptions' field.");
}

TEST(ValidateCpModelTest, NegativeValueInIntervalSizeDomain) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ -7, -7, 0, 0 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("The size of a performed interval must be >= 0"));
}

TEST(ValidateCpModelTest, ParallelVectorMustHaveTheSameSize) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4503599627370529 ] }
    constraints {
      interval {
        start { offset: 1 }
        size { offset: 2 }
        end { offset: 3 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: 0
        y_intervals: [ 0, 0 ]
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("must have the same size"));
}

TEST(ValidateCpModelTest, InvalidDomainInLinear) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -288230376151711744, 262144 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, 2 ]
        domain: [ 1, 3, 5 ]
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("Invalid domain"));
}

TEST(ValidateCpModelTest, InvalidDomainInLinear2) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ -288230376151711744, 262144 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      name: "T"
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, 2 ]
        domain: [ 3, 0 ]
      }
    }
  )pb");

  EXPECT_THAT(ValidateCpModel(model), HasSubstr("Invalid domain"));
}

TEST(ValidateCpModelTest, NegatedReferenceInLinear) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }  # c
    variables { domain: [ 0, 1 ] }
    constraints {
      int_div {
        target {}
        exprs {}
        exprs { vars: -2 coeffs: 792633495762501632 }
      }
    }
  )pb");

  EXPECT_THAT(ValidateCpModel(model), HasSubstr("Invalid negated variable"));
}

TEST(ValidateCpModelTest, ArityOneInIntProd) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, ArityThreeInIntProd) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, WrongArityInIntDiv) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("have exactly 2 terms"));
}

TEST(ValidateCpModelTest, DivisorDomainContainsZero) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ -3, 3 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("The domain of the divisor cannot contain 0"));
}

TEST(ValidateCpModelTest, DivisorSpanningAcrossZero) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ -3, 3 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 2 offset: -3 }
      }
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, TwoTermDivisorNeverZero) {
  // a + b with a in {-2, 2} and b in {-1, 1} is never 0, even though 0 lies
  // between its min and max.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ -2, -2, 2, 2 ] }
    variables { domain: [ -1, -1, 1, 1 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs {
          vars: [ 2, 3 ]
          coeffs: [ 1, 1 ]
        }
      }
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, TwoTermDivisorCanBeZero) {
  // 2 * a + b - 1 is 0 for a = 0 and b = 1.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs {
          vars: [ 2, 3 ]
          coeffs: [ 2, 1 ]
          offset: -1
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("The domain of the divisor cannot contain 0"));
}

TEST(ValidateCpModelTest, DivisorIsZero) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs {}
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("Division by 0"));
}

TEST(ValidateCpModelTest, WrongArityInIntMod) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_mod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("have exactly 2 terms"));
}

TEST(ValidateCpModelTest, NegativeModulo) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ -3, 3 ] }
    constraints {
      int_mod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("strictly positive modulo argument"));
}

TEST(ValidateCpModelTest, InvalidLegacyInverseConstraint) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints { inverse { f_direct: [ 0 ] } }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("Non-matching fields size in inverse"));
}

TEST(ValidateCpModelTest, InvalidInverseConstraint) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      inverse {
        f_expr_direct: {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("Non-matching fields size in inverse"));
}

TEST(ValidateCpModelTest, InconsistentInverseConstraint) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      inverse {
        f_direct: [ 0 ]
        f_inverse: [ 0 ]
        f_expr_direct: {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
        f_expr_inverse: {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
      }
    }
  )pb");
  EXPECT_THAT(
      ValidateCpModel(model),
      HasSubstr(
          "Inconsistent inverse with both legacy and new format defined"));
}

TEST(ValidateCpModelTest, IncompatibleAutomatonTransitions) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      automaton {
        final_states: 0
        transition_tail: [ 0, 0 ]
        transition_head: [ 0, 1 ]
        transition_label: [ 0, 0 ]
        vars: 0
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("automaton: incompatible transitions"));
}

TEST(ValidateCpModelTest, DuplicateAutomatonTransitions) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      automaton {
        final_states: 0
        transition_tail: [ 0, 0 ]
        transition_head: [ 0, 0 ]
        transition_label: [ 0, 0 ]
        vars: 0
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("automaton: duplicate transition"));
}

TEST(ValidateCpModelTest, SharedArrays) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values_array: 0
      }
    }
    constraints {
      automaton {
        final_states: 1
        exprs { vars: 0 coeffs: 1 }
        transition_tail_array: 1
        transition_head_array: 2
        transition_label: [ 0, 1 ]
      }
    }
    int64_arrays { values: [ 0, 1, 1, 0 ] }
    int64_arrays { values: [ 0, 0 ] }
    int64_arrays { values: [ 1, 1 ] }
  )pb");
  EXPECT_EQ(ValidateCpModel(model), "");

  CpModelProto bad_index = model;
  bad_index.mutable_constraints(0)->mutable_table()->set_values_array(3);
  EXPECT_THAT(ValidateCpModel(bad_index),
              HasSubstr("Out of bound values_array index"));

  CpModelProto both_set = model;
  both_set.mutable_constraints(0)->mutable_table()->add_values(0);
  EXPECT_THAT(ValidateCpModel(both_set),
              HasSubstr("Both values_array and its inline counterpart"));

  CpModelProto bad_arity = model;
  bad_arity.mutable_int64_arrays(0)->add_values(1);
  EXPECT_THAT(ValidateCpModel(bad_arity), HasSubstr("must be a multiple"));

  CpModelProto bad_size = model;
  bad_size.mutable_int64_arrays(2)->add_values(0);
  EXPECT_THAT(ValidateCpModel(bad_size), HasSubstr("same size"));

  CpModelProto negative_index = model;
  negative_index.mutable_constraints(1)
      ->mutable_automaton()
      ->set_transition_head_array(-1);
  EXPECT_THAT(ValidateCpModel(negative_index),
              HasSubstr("Out of bound transition_head_array index"));
}

TEST(ValidateCpModelTest, DuplicateTransitionsInSharedArrays) {
  // Each automaton is valid on its own, but the shared transitions are
  // validated only once, so the second automaton must still be checked as it
  // uses a different set of shared arrays.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      automaton {
        final_states: 0
        vars: 0
        transition_tail_array: 0
        transition_head_array: 0
        transition_label_array: 1
      }
    }
    constraints {
      automaton {
        final_states: 0
        vars: 0
        transition_tail_array: 0
        transition_head_array: 0
        transition_label_array: 0
      }
    }
    int64_arrays { values: [ 0, 0 ] }
    int64_arrays { values: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("automaton: duplicate transition"));
}

TEST(SolutionIsFeasibleTest, SharedArrays) {
  // The table allows (0, 1) and (1, 0). The automaton accepts the sequences
  // of length 2 with labels 0 then 1, or 1 then 0.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values_array: 0
      }
    }
    constraints {
      automaton {
        starting_state: 0
        final_states: 3
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        transition_tail_array: 1
        transition_head_array: 2
        transition_label_array: 3
      }
    }
    int64_arrays { values: [ 0, 1, 1, 0 ] }
    int64_arrays { values: [ 0, 0, 1, 2 ] }
    int64_arrays { values: [ 1, 2, 3, 3 ] }
    int64_arrays { values: [ 0, 1, 1, 0 ] }
  )pb");
  ASSERT_EQ(ValidateCpModel(model), "");
  EXPECT_TRUE(SolutionIsFeasible(model, {0, 1}));
  EXPECT_TRUE(SolutionIsFeasible(model, {1, 0}));
  EXPECT_FALSE(SolutionIsFeasible(model, {0, 0}));
  EXPECT_FALSE(SolutionIsFeasible(model, {1, 1}));
}

TEST(ValidateCpModelTest, IntervalMustAppearBeforeTheyAreUsed) {
  const CpModelProto model = ParseTestProto(R"pb(
    constraints { no_overlap { intervals: [ 1, 2 ] } }
    constraints {
      interval {
        start { offset: 0 }
        end { offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { offset: 4 }
        end { offset: 5 }
        size { offset: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model, CpModelValidationMode::kPresolvedModel),
              HasSubstr("must appear before"));
}

TEST(ValidateCpModelTest, ValidNodeExpressions) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 0, 1 ]
        dimensions {
          exprs {
            vars: [ 2 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 3 ]
            coeffs: [ 2 ]
          }
        }
        dimensions {
          exprs {}
          exprs {}
        }
      }
    }
  )pb");
  EXPECT_TRUE(ValidateCpModel(model).empty());
}

TEST(ValidateCpModelTest, InvalidNodeExpressionsCount) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 0, 1 ]
        dimensions {
          exprs {
            vars: [ 2 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 3 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 2 ]
            coeffs: [ 1 ]
          }
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model), HasSubstr("must be of size num_nodes:2"));
}

TEST(ValidateCpModelTest, InvalidNodeExpressionInRoutesConstraint) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 0, 1 ]
        dimensions {
          exprs {
            vars: [ 2 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 3 ]
            coeffs: [ 1 ]
          }
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model),
              HasSubstr("Out of bound integer variable 3 in route constraint"));
}

TEST(ValidateCpModelTest, ReservoirLevelChangesOverflow) {
  CHECK_EQ(kint64max / 2, int64_t{4611686018427387903});
  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1
        max_level: 5
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        active_literals: [ 0, -2 ]
        level_changes { offset: 1 }
        level_changes { offset: -4611686018427387902 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(model_ok), "");

  const CpModelProto model_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1
        max_level: 5
        time_exprs { offset: 0 }
        time_exprs { offset: 1 }
        active_literals: [ 0, -2 ]
        level_changes { offset: 1 }
        level_changes { offset: -4611686018427387903 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_overflow),
              HasSubstr("Possible integer overflow in constraint"));
}

TEST(ValidateCpModelTest, ReservoirTimeExprsOverflow) {
  CHECK_EQ(kint64max / 4, int64_t{2305843009213693951});
  // The range of each time expression is 2e18 < kint64max / 4, so the range
  // of time_exprs[i] - time_exprs[j] is less than kint64max / 2.
  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ -1000000000000000000, 1000000000000000000 ] }
    variables { domain: [ -1000000000000000000, 1000000000000000000 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 1
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { offset: 1 }
        level_changes { offset: -1 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(model_ok), "");

  // The values of each time expression are in (-kint64max / 4,
  // kint64max / 4), but its range is 4e18 >= kint64max / 4.
  const CpModelProto model_overflow = ParseTestProto(R"pb(
    variables { domain: [ -2000000000000000000, 2000000000000000000 ] }
    variables { domain: [ -2000000000000000000, 2000000000000000000 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 1
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { offset: 1 }
        level_changes { offset: -1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_overflow),
              HasSubstr("Possible overflow in linear expression"));
}

TEST(ValidateCpModelTest, VariableModuloIntModOverflow) {
  // Constant modulo with dividend in [-kint64max / 4, kint64max / 4] is valid
  // (handled by fixed-mod propagator without decomposition).
  const CpModelProto const_mod_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 2000000000000000000 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_mod {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 7 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(const_mod_ok), "");

  // Non-fixed modulo where each expression fits in [-kint64max / 4,
  // kint64max / 4] but `expr - prod - target` exceeds kint64max / 2 is
  // rejected upfront.
  const CpModelProto var_mod_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 2000000000000000000 ] }
    variables { domain: [ 1, 2000000000000000000 ] }
    variables { domain: [ 0, 2000000000000000000 ] }
    constraints {
      int_mod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(var_mod_overflow),
              HasSubstr("Possible integer overflow in int_mod"));

  // Enforced non-fixed modulo does not narrow target_expr's live domain in
  // ExpandIntMod(), so ValidateCpModel() must use the un-narrowed target domain
  // when checking overflow.
  const CpModelProto enforced_var_mod_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1000000000000000000 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ -1000000000000000000, 1000000000000000000 ] }
    constraints {
      enforcement_literal: [ 0 ]
      int_mod {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(enforced_var_mod_overflow),
              HasSubstr("Possible integer overflow in int_mod"));
}

TEST(ValidateCpModelTest, LinMaxDifferenceOverflow) {
  const CpModelProto model_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1000000000000000000 ] }
    variables { domain: [ 0, 1000000000000000000 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(model_ok), "");

  const CpModelProto model_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 3000000000000000000 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_overflow),
              HasSubstr("Possible overflow in linear expression"));
}

TEST(ValidateCpModelTest, CumulativeCapacityAndSumDemandsOverflow) {
  const CpModelProto cap_minus_demand_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 1 }
        end { vars: 0 coeffs: 1 offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 1 coeffs: 1 }
        intervals: [ 0 ]
        demands { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(cap_minus_demand_overflow),
              HasSubstr("Possible overflow in sum(demands) - capacity"));

  const CpModelProto sum_demands_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 1 }
        end { vars: 0 coeffs: 1 offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 100 }
        intervals: [ 0, 0 ]
        demands { vars: 1 coeffs: 1 }
        demands { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(sum_demands_overflow),
              HasSubstr("Possible overflow in sum(demands) - capacity"));

  // Constant demand == constant capacity of 3e18: sum(demands) - capacity has
  // offset 0 and satisfies the LinearExpressionProto overflow precondition.
  const CpModelProto equal_large_constants_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 1 }
        end { vars: 0 coeffs: 1 offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 3000000000000000000 }
        intervals: [ 0 ]
        demands { offset: 3000000000000000000 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(equal_large_constants_ok), "");
}

TEST(ValidateCpModelTest, IntDivExpressionOverflow) {
  const CpModelProto model_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 3000000000000000000 ] }
    variables { domain: [ 0, 3000000000000000000 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { offset: 2 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(model_overflow),
              HasSubstr("Possible overflow in linear expression"));
}

TEST(ValidateCpModelTest, ValidateMappingModel) {
  constexpr int64_t kHalfMax = std::numeric_limits<int64_t>::max() / 2;
  auto add_var = [](CpModelProto& model, int64_t lb, int64_t ub) {
    auto* v = model.add_variables();
    v->add_domain(lb);
    v->add_domain(ub);
  };

  // Sum of all variable domains exceeding kint64max is allowed in kMappingModel
  // (which holds both original and presolve-created variables and never runs
  // LP/cuts), while individual invalid variable domains are still rejected.
  {
    CpModelProto model;
    add_var(model, 0, kHalfMax);
    add_var(model, 0, kHalfMax);
    add_var(model, 0, kHalfMax);
    EXPECT_THAT(ValidateCpModel(model, CpModelValidationMode::kInputModel),
                HasSubstr("sum of all variable domains"));
    EXPECT_THAT(ValidateCpModel(model, CpModelValidationMode::kPresolvedModel),
                HasSubstr("sum of all variable domains"));
    EXPECT_EQ(ValidateCpModel(model, CpModelValidationMode::kMappingModel), "");

    add_var(model, 0, kHalfMax + 1);
    EXPECT_THAT(ValidateCpModel(model, CpModelValidationMode::kMappingModel),
                HasSubstr("does not fall in"));
  }

  // Linear overflow preconditions remain strictly enforced in kMappingModel.
  {
    CpModelProto model;
    auto* v0 = model.add_variables();
    v0->add_domain(0);
    v0->add_domain(0);
    v0->add_domain(kHalfMax);
    v0->add_domain(kHalfMax);
    add_var(model, 0, 1);
    auto* lin = model.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-kHalfMax);
    lin->add_domain(0);
    lin->add_domain(0);
    EXPECT_THAT(ValidateCpModel(model, CpModelValidationMode::kMappingModel),
                HasSubstr("Possible integer overflow"));
  }
}

TEST(ValidateCpModelTest, NonAffineLinearExpressionOverflow) {
  CHECK_EQ(kint64max / 4, int64_t{2305843009213693951});

  // Non-affine reservoir level_change with span exactly kint64max / 4 is valid.
  const CpModelProto reservoir_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1000000
        max_level: 1000000
        time_exprs { offset: 0 }
        level_changes {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2305843009213693950 ]
        }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(reservoir_ok), "");

  // Non-affine reservoir level_change with span kint64max / 4 + 1 is rejected
  // because ModelCopy expands it into a defining linear constraint whose span
  // doubles and exceeds kint64max / 2.
  const CpModelProto reservoir_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1000000
        max_level: 1000000
        time_exprs { offset: 0 }
        level_changes {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2305843009213693951 ]
        }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(reservoir_overflow),
              HasSubstr("Possible overflow in linear expression"));

  // An affine reservoir level_change with span kint64max / 4 + 1 is still
  // valid because ModelCopy does not expand affine expressions.
  const CpModelProto reservoir_affine_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: -1000000
        max_level: 1000000
        time_exprs { offset: 0 }
        level_changes {
          vars: [ 0 ]
          coeffs: [ 2305843009213693952 ]
        }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(reservoir_affine_ok), "");

  // Non-affine all_diff expression follows the same kint64max / 4 limit.
  const CpModelProto all_diff_ok = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      all_diff {
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2305843009213693950 ]
        }
        exprs { offset: 0 }
      }
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(all_diff_ok), "");

  const CpModelProto all_diff_overflow = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      all_diff {
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, 2305843009213693951 ]
        }
        exprs { offset: 0 }
      }
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(all_diff_overflow),
              HasSubstr("Possible overflow in linear expression"));
}

TEST(ValidateCpModelTest, ObjectiveIntegerScalingAndAfterOffsetBounds) {
  const CpModelProto neg_scaling = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
      domain: [ 0, 1 ]
      integer_scaling_factor: -2
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(neg_scaling),
              HasSubstr("integer_scaling_factor must be non-negative"));

  const CpModelProto after_with_zero_scaling = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
      domain: [ 0, 1 ]
      integer_scaling_factor: 0
      integer_after_offset: 1
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(after_with_zero_scaling),
              HasSubstr("integer_after_offset must be strictly between"));

  const CpModelProto after_equals_scaling = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
      domain: [ 0, 1 ]
      integer_scaling_factor: 3
      integer_after_offset: 3
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(after_equals_scaling),
              HasSubstr("integer_after_offset must be strictly between"));

  const CpModelProto valid = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
      domain: [ 0, 1 ]
      integer_scaling_factor: 3
      integer_after_offset: -2
    }
  )pb");
  EXPECT_EQ(ValidateCpModel(valid), "");

  const CpModelProto before_offset_overflow = ParseTestProto(R"pb(
    variables { domain: [ 100, 100 ] }
    variables { domain: [ -115, -105 ] }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      domain: [ -10, -10 ]
      integer_before_offset: 9223372036854775806
    }
  )pb");
  EXPECT_THAT(ValidateCpModel(before_offset_overflow),
              HasSubstr("Possible integer overflow in objective"));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
