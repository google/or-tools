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

#include "ortools/sat/presolve/presolve_util.h"

#include <stdint.h>

#include <algorithm>
#include <array>
#include <limits>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/log/log.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::ElementsAre;
using ::testing::EqualsProto;

TEST(DomainDeductionsTest, BasicTest) {
  DomainDeductions deductions;

  deductions.AddDeduction(0, 3, Domain(0, 4));
  deductions.AddDeduction(1, 3, Domain(1, 8));

  EXPECT_TRUE(deductions.ProcessClause({0, 1, 2}).empty());
  EXPECT_THAT(deductions.ProcessClause({0, 1}),
              ElementsAre(std::make_pair(3, Domain(0, 8))));
  EXPECT_THAT(deductions.ProcessClause({0}),
              ElementsAre(std::make_pair(3, Domain(0, 4))));
  EXPECT_THAT(deductions.ProcessClause({1}),
              ElementsAre(std::make_pair(3, Domain(1, 8))));

  deductions.MarkProcessingAsDoneForNow();
  EXPECT_TRUE(deductions.ProcessClause({0}).empty());

  deductions.AddDeduction(0, 3, Domain(4, 4));
  EXPECT_EQ(deductions.ImpliedDomain(0, 3), Domain(4, 4));
  EXPECT_EQ(deductions.ImpliedDomain(7, 3), Domain::AllValues());
  EXPECT_TRUE(deductions.ProcessClause({1}).empty());
  EXPECT_THAT(deductions.ProcessClause({0}),
              ElementsAre(std::make_pair(3, Domain(4, 4))));
  EXPECT_THAT(deductions.ProcessClause({0, 1}),
              ElementsAre(std::make_pair(3, Domain(1, 8))));
}

TEST(AddLinearConstraintMultiple, BasicTestWithPositiveCoeff) {
  ConstraintProto to_modify = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 3, 4, 5 ]
      domain: [ 0, 10 ]
    }
  )pb");
  const ConstraintProto to_add = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 1, 4, 5 ]
      domain: [ 3, 3 ]
    }
  )pb");

  EXPECT_TRUE(AddLinearConstraintMultiple(3, to_add, &to_modify));
  const ConstraintProto expected = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 8, 6, 16, 20 ]
      domain: [ 9, 19 ]
    }
  )pb");
  EXPECT_THAT(to_modify, testing::EqualsProto(expected));
}

TEST(SubstituteVariableTest, BasicTestWithPositiveCoeff) {
  ConstraintProto constraint = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 3, 4, 5 ]
      domain: [ 0, 10 ]
    }
  )pb");
  const ConstraintProto definition = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 1, 4, 5 ]
      domain: [ 3, 3 ]
    }
  )pb");

  EXPECT_TRUE(SubstituteVariable(1, 1, definition, &constraint));

  // We have X1 = 3 - 2X0 - 4X2 -5X3 and the coeff of X1 in constraint is 3.
  const ConstraintProto expected = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 2, 3 ]
      coeffs: [ -4, -8, -10 ]
      domain: [ -9, 1 ]
    }
  )pb");
  EXPECT_THAT(constraint, testing::EqualsProto(expected));
}

TEST(SubstituteVariableTest, BasicTestWithNegativeCoeff) {
  ConstraintProto constraint = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 3, 4, 5 ]
      domain: [ 0, 10 ]
    }
  )pb");
  const ConstraintProto definition = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, -1, 4, 5 ]
      domain: [ 3, 3 ]
    }
  )pb");

  EXPECT_TRUE(SubstituteVariable(1, -1, definition, &constraint));

  // We have X1 = 2X0 + 4X2 + 5X3 - 3 and the coeff of X1 in constraint is 3.
  const ConstraintProto expected = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 2, 3 ]
      coeffs: [ 8, 16, 20 ]
      domain: [ 9, 19 ]
    }
  )pb");
  EXPECT_THAT(constraint, testing::EqualsProto(expected));
}

TEST(SubstituteVariableTest, WorkWithDuplicate) {
  ConstraintProto constraint = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3, 1, 3 ]
      coeffs: [ 2, 3, 4, 5, 5, 5 ]
      domain: [ 0, 10 ]
    }
  )pb");
  const ConstraintProto definition = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 1, 4, 5 ]
      domain: [ 3, 3 ]
    }
  )pb");

  EXPECT_TRUE(SubstituteVariable(1, 1, definition, &constraint));

  // Constraint is actually 2X0 + 7X1 + 4X2 + 10X3
  // Which gives  2X0 + 8(3 - 2X0 - 4X2 -5X3) + 4X2 + 10X3
  const ConstraintProto expected = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 2, 3 ]
      coeffs: [ -14, -28, -30 ]
      domain: [ -24, -14 ]
    }
  )pb");
  EXPECT_THAT(constraint, testing::EqualsProto(expected));
}

TEST(SubstituteVariableTest, FalseIfVariableNotThere) {
  ConstraintProto constraint = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 1 ]
      coeffs: [ 2, 3, -3 ]
      domain: [ 0, 10 ]
    }
  )pb");
  const ConstraintProto definition = ParseTestProto(R"pb(
    linear {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 2, 1, 4, 5 ]
      domain: [ 3, 3 ]
    }
  )pb");

  EXPECT_FALSE(SubstituteVariable(1, 1, definition, &constraint));
}

TEST(ActivityBoundHelperTest, TrivialMaxBound) {
  ActivityBoundHelper helper;

  // If there are no amo, we get trivial values
  std::vector<std::array<int64_t, 2>> conditional;
  const int64_t result =
      helper.ComputeMaxActivity({{+3, 4}, {-1, -7}, {-3, 5}}, &conditional);
  EXPECT_EQ(result, 9);
  ASSERT_EQ(conditional.size(), 3);
  EXPECT_EQ(conditional[0][0], 5);
  EXPECT_EQ(conditional[0][1], 9);
  EXPECT_EQ(conditional[1][0], 9);
  EXPECT_EQ(conditional[1][1], 2);
  EXPECT_EQ(conditional[2][0], 4);
  EXPECT_EQ(conditional[2][1], 9);
}

TEST(ActivityBoundHelperTest, TrivialMinBound) {
  ActivityBoundHelper helper;

  // If there are no amo, we get trivial values
  std::vector<std::array<int64_t, 2>> conditional;
  const int64_t result =
      helper.ComputeMinActivity({{+3, 4}, {-1, -7}, {-3, 5}}, &conditional);
  EXPECT_EQ(result, -7);
  ASSERT_EQ(conditional.size(), 3);
  EXPECT_EQ(conditional[0][0], -7);
  EXPECT_EQ(conditional[0][1], -3);
  EXPECT_EQ(conditional[1][0], 0);
  EXPECT_EQ(conditional[1][1], -7);
  EXPECT_EQ(conditional[2][0], -7);
  EXPECT_EQ(conditional[2][1], -2);
}

TEST(ActivityBoundHelperTest, DisjointAmo) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2, -3});
  helper.AddAtMostOne({-5, -6, -7});

  std::vector<std::array<int64_t, 2>> conditional;
  const int64_t result = helper.ComputeMaxActivity(
      {{+1, 4}, {+2, 7}, {-5, 5}, {-6, 6}, {10, 3}}, &conditional);

  // We have a partition [+1, +2] [-5, -6] [10].
  EXPECT_EQ(result, 16);
  ASSERT_EQ(conditional.size(), 5);
  EXPECT_EQ(conditional[0][0], 16);
  EXPECT_EQ(conditional[0][1], 13);
  EXPECT_EQ(conditional[1][0], 13);
  EXPECT_EQ(conditional[1][1], 16);

  EXPECT_EQ(conditional[2][0], 16);
  EXPECT_EQ(conditional[2][1], 15);
  EXPECT_EQ(conditional[3][0], 15);
  EXPECT_EQ(conditional[3][1], 16);

  EXPECT_EQ(conditional[4][0], 13);
  EXPECT_EQ(conditional[4][1], 16);
}

TEST(ActivityBoundHelperTest, PartitionLiteralsIntoAmo) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2, -3});
  helper.AddAtMostOne({-5, -6, -7});

  // The order is not documented, but it actually follows the original order.
  std::vector<int> literals({+1, -6, +2, 10, -5});
  EXPECT_THAT(
      helper.PartitionLiteralsIntoAmo(literals),
      ElementsAre(ElementsAre(+1, +2), ElementsAre(-6, -5), ElementsAre(10)));
}

TEST(ActivityBoundHelperTest, IsAmo) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2, -3});
  helper.AddAtMostOne({-5, -6, -7});

  EXPECT_FALSE(helper.IsAmo({+1, +2, +3}));
  EXPECT_FALSE(helper.IsAmo({+1, -5, -6}));
  EXPECT_TRUE(helper.IsAmo({+1, -3}));
  EXPECT_TRUE(helper.IsAmo({-5, -7}));
}

// We will compare with CP-SAT on small instances, and make sure bounds are
// correct.
TEST(ActivityBoundHelperTest, RandomTest) {
  for (int num_test = 0; num_test < 10; ++num_test) {
    absl::BitGen random;
    const int num_vars = 10;
    const int num_amos = 5;

    // Generate random sat instances.
    // These are always feasible.
    CpModelBuilder model;
    std::vector<BoolVar> vars;
    for (int i = 0; i < num_vars; ++i) vars.push_back(model.NewBoolVar());
    for (int c = 0; c < num_amos; ++c) {
      std::vector<BoolVar> amo;
      for (int i = 0; i < num_vars; ++i) {
        if (absl::Bernoulli(random, 0.5)) {
          amo.push_back(vars[i]);
        }
      }
      if (!amo.empty()) model.AddAtMostOne(amo);
    }
    LinearExpr obj;
    std::vector<std::pair<int, int64_t>> terms;
    for (int i = 0; i < num_vars; ++i) {
      const int coeff = absl::Uniform(random, -100, 100);
      obj += coeff * vars[i];
      terms.push_back({i, coeff});
    }
    model.Maximize(obj);

    // Get Maximum bound.
    SatParameters params;
    params.set_log_search_progress(false);
    params.set_cp_model_presolve(false);
    const CpModelProto proto = model.Build();
    const CpSolverResponse response = SolveWithParameters(proto, params);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);

    // Same with helper
    ActivityBoundHelper helper;
    helper.AddAllAtMostOnes(proto);
    std::vector<std::array<int64_t, 2>> conditional_max;
    const int64_t max_activity =
        helper.ComputeMaxActivity(terms, &conditional_max);
    EXPECT_GE(max_activity, response.objective_value());
    LOG(INFO) << response.objective_value() << " " << max_activity;
    for (int i = 0; i < conditional_max.size(); ++i) {
      // We also know the exact bound for the returned optimal solution.
      EXPECT_GE(conditional_max[i][response.solution(i)],
                response.objective_value());
    }
  }
}

TEST(ActivityBoundHelperTest, PresolveEnforcement) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2, +3});
  helper.AddAtMostOne({+4, +5, +6, +7});

  std::vector<int> enforcement = {+1, NegatedRef(+2), +6};

  absl::flat_hash_set<int> at_true;
  EXPECT_TRUE(
      helper.PresolveEnforcement({1, 2, 3, 4, 5}, &enforcement, &at_true));

  // NegatedRef(+2) is a consequence of +1 (we process in order), so removed.
  EXPECT_THAT(enforcement, ElementsAre(+1, +6));
  EXPECT_TRUE(at_true.contains(+1));
  EXPECT_TRUE(at_true.contains(NegatedRef(+2)));
  EXPECT_TRUE(at_true.contains(NegatedRef(+3)));
  EXPECT_TRUE(at_true.contains(NegatedRef(+4)));
  EXPECT_TRUE(at_true.contains(NegatedRef(+5)));

  // Not in the list, so not contained.
  EXPECT_FALSE(at_true.contains(+7));
  EXPECT_FALSE(at_true.contains(NegatedRef(+7)));
}

// This used to fail because of the degenerate AMO with x and not(x).
TEST(ActivityBoundHelperTest, PresolveEnforcementCornerCase) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, -2});

  std::vector<int> enforcement = {+1};

  absl::flat_hash_set<int> at_true;
  EXPECT_TRUE(helper.PresolveEnforcement({}, &enforcement, &at_true));
  EXPECT_THAT(enforcement, ElementsAre(+1));
}

TEST(ClauseWithOneMissingHasherTest, BasicTest) {
  absl::BitGen random;
  ClauseWithOneMissingHasher hasher(random);

  hasher.RegisterClause(0, {+1, -5, +6, +7});
  hasher.RegisterClause(2, {+1, +7, +6, -4});
  EXPECT_EQ(hasher.HashWithout(0, -5), hasher.HashWithout(2, -4));
  EXPECT_NE(hasher.HashWithout(0, +6), hasher.HashWithout(2, +6));
}

// !X1 =>  X2 + X3 <= 1
// X1 + X2 <= 1
//
// when X1 is true, we can see that X2 + X3 <= 1 still stands, so we don't need
// the enforcement.
TEST(ActivityBoundHelper, RemoveEnforcementThatCouldBeLifted) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2});

  std::vector<int> enforcement = {NegatedRef(1)};
  std::vector<std::pair<int, int64_t>> terms{{+2, 1}, {+3, 1}};

  const int num_removed = helper.RemoveEnforcementThatMakesConstraintTrivial(
      terms, Domain(0), Domain(0, 1), &enforcement);
  EXPECT_EQ(num_removed, 1);
  EXPECT_TRUE(enforcement.empty());
}

// !X1 => 2 * X2 + X3 + X4 <= 2 and X1 + X2 + X3 <= 1
// Note that in this case, if X1 is 1, we have some slack, so we could lift it
// into X1 + 2 * X2 + X3 + X4 <= 2.
//
// But here, we could just extract X2 as an enforcement too, and just have
// X2 => X4 <= 0. This should just be a stronger relaxation.
TEST(ActivityBoundHelper, RemoveEnforcementThatCouldBeLiftedCase2) {
  ActivityBoundHelper helper;
  helper.AddAtMostOne({+1, +2, +3});

  std::vector<int> enforcement = {NegatedRef(1)};
  std::vector<std::pair<int, int64_t>> terms{{+2, 2}, {+3, 1}, {+4, 1}};

  const int num_removed = helper.RemoveEnforcementThatMakesConstraintTrivial(
      terms, Domain(0), Domain(0, 2), &enforcement);
  EXPECT_EQ(num_removed, 1);
  EXPECT_TRUE(enforcement.empty());
}

TEST(ClauseIsEnforcementImpliesLiteralTest, BasicTest) {
  EXPECT_TRUE(ClauseIsEnforcementImpliesLiteral(
      {+1, -5, +7, -9}, {NegatedRef(+1), NegatedRef(-5), NegatedRef(-9)}, +7));
}

LinearConstraintProto GetLinear(
    absl::Span<const std::pair<int, int64_t>> terms) {
  LinearConstraintProto result;
  for (const auto [var, coeff] : terms) {
    result.add_vars(var);
    result.add_coeffs(coeff);
  }
  return result;
}

TEST(FindSingleLinearDifferenceTest, TwoDiff1) {
  LinearConstraintProto lin1 = GetLinear({{0, 1}, {1, 1}, {2, 1}});
  LinearConstraintProto lin2 = GetLinear({{0, 2}, {1, 1}, {2, 2}});
  int var1, var2;
  int64_t coeff1, coeff2;
  TimeLimit time_limit;
  EXPECT_FALSE(FindSingleLinearDifference(lin1, lin2, &var1, &coeff1, &var2,
                                          &coeff2, &time_limit));
  EXPECT_FALSE(FindSingleLinearDifference(lin2, lin1, &var1, &coeff1, &var2,
                                          &coeff2, &time_limit));
}

TEST(FindSingleLinearDifferenceTest, TwoDiff2) {
  LinearConstraintProto lin1 = GetLinear({{0, 1}, {1, 1}, {3, 1}});
  LinearConstraintProto lin2 = GetLinear({{0, 2}, {1, 1}, {2, 1}});
  int var1, var2;
  int64_t coeff1, coeff2;
  TimeLimit time_limit;
  EXPECT_FALSE(FindSingleLinearDifference(lin1, lin2, &var1, &coeff1, &var2,
                                          &coeff2, &time_limit));
  EXPECT_FALSE(FindSingleLinearDifference(lin2, lin1, &var1, &coeff1, &var2,
                                          &coeff2, &time_limit));
}

TEST(FindSingleLinearDifferenceTest, OkNotSameVariable) {
  LinearConstraintProto lin1 = GetLinear({{0, 1}, {1, 1}, {3, 1}});
  LinearConstraintProto lin2 = GetLinear({{0, 1}, {2, 1}, {3, 1}});
  int var1, var2;
  int64_t coeff1, coeff2;
  TimeLimit time_limit;
  EXPECT_TRUE(FindSingleLinearDifference(lin2, lin1, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_TRUE(FindSingleLinearDifference(lin1, lin2, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_EQ(var1, 1);
  EXPECT_EQ(coeff1, 1);
  EXPECT_EQ(var2, 2);
  EXPECT_EQ(coeff2, 1);
}

TEST(FindSingleLinearDifferenceTest, OkNotSameCoeff) {
  LinearConstraintProto lin1 = GetLinear({{0, 1}, {1, 1}, {3, 1}});
  LinearConstraintProto lin2 = GetLinear({{0, 1}, {1, 3}, {3, 1}});
  int var1, var2;
  int64_t coeff1, coeff2;
  TimeLimit time_limit;
  EXPECT_TRUE(FindSingleLinearDifference(lin2, lin1, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_TRUE(FindSingleLinearDifference(lin1, lin2, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_EQ(var1, 1);
  EXPECT_EQ(coeff1, 1);
  EXPECT_EQ(var2, 1);
  EXPECT_EQ(coeff2, 3);
}

TEST(FindSingleLinearDifferenceTest, OkNotSamePosition) {
  LinearConstraintProto lin1 = GetLinear({{0, 1}, {3, 1}, {5, 1}});
  LinearConstraintProto lin2 = GetLinear({{0, 1}, {1, 3}, {3, 1}});
  int var1, var2;
  int64_t coeff1, coeff2;
  TimeLimit time_limit;
  EXPECT_TRUE(FindSingleLinearDifference(lin2, lin1, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_TRUE(FindSingleLinearDifference(lin1, lin2, &var1, &coeff1, &var2,
                                         &coeff2, &time_limit));
  EXPECT_EQ(var1, 5);
  EXPECT_EQ(coeff1, 1);
  EXPECT_EQ(var2, 1);
  EXPECT_EQ(coeff2, 3);
}

TEST(VectorWithSparseUsageTest, RandomTest) {
  absl::BitGen random;
  VectorWithSparseUsage<int> to_test;
  for (int num_test = 0; num_test < 20; ++num_test) {
    const int size = absl::Uniform(random, 0, 1000);
    auto view = to_test.ClearedView(size);
    std::vector<int> reference(size, 0);
    for (int j = 0; j < size; ++j) {
      const int index = absl::Uniform(random, 0, size);
      reference[index] += 1;
      view[index] += 1;
      ASSERT_EQ(view[index], reference[index]);
    }
  }
}

std::vector<int64_t> BuildShiftedOffsetMatrix(absl::Span<const int64_t> r,
                                              absl::Span<const int64_t> p) {
  const int n = r.size();
  constexpr int64_t kInf = std::numeric_limits<int64_t>::max();
  std::vector<int64_t> m(n * n, kInf);
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i != j) m[i * n + j] = p[i] + r[i] - r[j];
    }
  }
  return m;
}

TEST(ComputeCliqueShiftsAndSizesTest, RecoversShiftedNoOverlapAndAllDiff) {
  std::vector<int64_t> shifts, sizes;

  // Large release-date shifts where zero shifts are infeasible (`o(i, j) <=
  // 0`).
  ASSERT_TRUE(ComputeCliqueShiftsAndSizes(
      4, BuildShiftedOffsetMatrix({0, 12, 25, 40}, {10, 15, 14, 12}), &shifts,
      &sizes));
  EXPECT_THAT(shifts, ElementsAre(0, 12, 25, 40));
  EXPECT_THAT(sizes, ElementsAre(10, 15, 14, 12));

  // Small shifts where `s = 0` is feasible (`o(i, j) >= 1`) but suboptimal.
  ASSERT_TRUE(ComputeCliqueShiftsAndSizes(
      3, BuildShiftedOffsetMatrix({5, 8, 10}, {10, 10, 10}), &shifts, &sizes));
  EXPECT_THAT(shifts, ElementsAre(0, 3, 5));
  EXPECT_THAT(sizes, ElementsAre(10, 10, 10));

  // Equal-shift ties and shifted all_diff (`p_i = 1`).
  ASSERT_TRUE(ComputeCliqueShiftsAndSizes(
      4, BuildShiftedOffsetMatrix({0, 0, 10, 10}, {5, 7, 4, 6}), &shifts,
      &sizes));
  EXPECT_THAT(shifts, ElementsAre(0, 0, 10, 10));
  EXPECT_THAT(sizes, ElementsAre(5, 7, 4, 6));

  ASSERT_TRUE(ComputeCliqueShiftsAndSizes(
      4, BuildShiftedOffsetMatrix({3, 5, 7, 8}, {1, 1, 1, 1}), &shifts,
      &sizes));
  EXPECT_THAT(shifts, ElementsAre(0, 2, 4, 5));
  EXPECT_THAT(sizes, ElementsAre(1, 1, 1, 1));
}

TEST(ComputeCliqueShiftsAndSizesTest, RejectsNegativeCyclesAndOverflow) {
  constexpr int64_t kInf = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
  std::vector<int64_t> shifts, sizes;

  // Cyclic `x_0 - x_1 != 1, x_1 - x_2 != 1, x_2 - x_0 != 1` (`o = 0` cycle).
  EXPECT_FALSE(ComputeCliqueShiftsAndSizes(
      3, {kInf, 0, 2, 2, kInf, 0, 0, 2, kInf}, &shifts, &sizes));

  // Extreme int64_t magnitudes rejected without signed overflow.
  EXPECT_FALSE(ComputeCliqueShiftsAndSizes(
      3, {kInf, kMin, 1, 1, kInf, 1, 1, 1, kInf}, &shifts, &sizes));
  EXPECT_FALSE(ComputeCliqueShiftsAndSizes(
      3, {kInf, kInf / 2, 1, 1, kInf, 1, 1, 1, kInf}, &shifts, &sizes));
}

TEST(ComputeCliqueShiftsAndSizesTest, RandomizedSoundnessAndExactRecovery) {
  constexpr int64_t kInf = std::numeric_limits<int64_t>::max();
  absl::BitGen random;
  std::vector<int64_t> shifts, sizes;
  for (int trial = 0; trial < 200; ++trial) {
    const int n = absl::Uniform(random, 3, 12);
    std::vector<int64_t> r(n), p(n);
    for (int i = 0; i < n; ++i) {
      r[i] = (trial % 4 == 1) ? (absl::Uniform(random, 0, 3) * 15)
                              : absl::Uniform(random, 0, 200);
      p[i] = (trial % 4 == 2) ? 1 : absl::Uniform(random, 1, 30);
    }
    std::vector<int64_t> m = BuildShiftedOffsetMatrix(r, p);
    const bool exact = (trial % 4 < 3);
    if (!exact) {
      for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) {
          if (i == j) continue;
          if (absl::Bernoulli(random, 0.15)) {
            m[i * n + j] = kInf;
          } else {
            m[i * n + j] += absl::Uniform(random, 0, 4);
          }
        }
      }
    }

    ASSERT_TRUE(ComputeCliqueShiftsAndSizes(n, m, &shifts, &sizes));
    EXPECT_EQ(*std::min_element(shifts.begin(), shifts.end()), 0);
    for (int i = 0; i < n; ++i) {
      EXPECT_GE(sizes[i], 1);
      for (int j = 0; j < n; ++j) {
        if (i != j && m[i * n + j] < kInf) {
          EXPECT_LE(sizes[i] + shifts[i] - shifts[j], m[i * n + j]);
        }
      }
    }
    if (exact) {
      const int64_t min_r = *std::min_element(r.begin(), r.end());
      for (int i = 0; i < n; ++i) EXPECT_EQ(shifts[i], r[i] - min_r);
      EXPECT_EQ(sizes, p);
    }
  }
}

TEST(ComputeCliqueShiftsAndSizesTest, RecoversExactShiftedCliqueLargerThan256) {
  constexpr int n = 300;
  std::vector<int64_t> p(n);
  std::vector<int64_t> r(n);
  for (int i = 0; i < n; ++i) {
    p[i] = 5 + (i % 17);
    r[i] = (i * 37) % 1000;
  }
  const auto matrix = BuildShiftedOffsetMatrix(r, p);
  std::vector<int64_t> shifts;
  std::vector<int64_t> sizes;
  ASSERT_TRUE(ComputeCliqueShiftsAndSizes(n, matrix, &shifts, &sizes));
  const int64_t min_r = *std::min_element(r.begin(), r.end());
  for (int i = 0; i < n; ++i) {
    EXPECT_EQ(shifts[i], r[i] - min_r);
  }
  EXPECT_EQ(sizes, p);
}

ConstraintProto MakeLinearConstraint(absl::Span<const int> vars,
                                     absl::Span<const int64_t> coeffs,
                                     int64_t lb, int64_t ub) {
  ConstraintProto ct;
  LinearConstraintProto* lin = ct.mutable_linear();
  for (const int var : vars) lin->add_vars(var);
  for (const int64_t coeff : coeffs) lin->add_coeffs(coeff);
  lin->add_domain(lb);
  lin->add_domain(ub);
  return ct;
}

TEST(AddLinearConstraintMultiple, RejectsRhsOverflowWithoutMutatingTarget) {
  ConstraintProto to_modify = MakeLinearConstraint({0, 1}, {1, 2}, 0, 100);
  const ConstraintProto original = to_modify;
  constexpr int64_t kLarge = std::numeric_limits<int64_t>::max() / 2;
  const ConstraintProto to_add = MakeLinearConstraint({0}, {1}, kLarge, kLarge);

  // factor * kLarge overflows MultiplicationBy(exact), leaving to_modify
  // intact.
  EXPECT_FALSE(AddLinearConstraintMultiple(3, to_add, &to_modify));
  EXPECT_THAT(to_modify, EqualsProto(original));

  // Unbounded upper endpoint stays unbounded while finite lower endpoint
  // shifts.
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  ConstraintProto one_sided = MakeLinearConstraint({0}, {1}, 0, kMax);
  EXPECT_TRUE(AddLinearConstraintMultiple(1, to_add, &one_sided));
  EXPECT_EQ(one_sided.linear().domain(0), kLarge);
  EXPECT_EQ(one_sided.linear().domain(1), kMax);
}

TEST(SubstituteVariableTest, RejectsDuplicateCoefficientOverflow) {
  constexpr int64_t kLarge = std::numeric_limits<int64_t>::max() / 2 + 10;
  ConstraintProto constraint =
      MakeLinearConstraint({0, 0}, {kLarge, kLarge}, 0, 10);
  const ConstraintProto original = constraint;
  const ConstraintProto definition =
      MakeLinearConstraint({0, 1}, {1, -1}, 0, 0);
  EXPECT_FALSE(SubstituteVariable(0, 1, definition, &constraint));
  EXPECT_THAT(constraint, EqualsProto(original));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
