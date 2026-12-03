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

#include "ortools/sat/flow_path_cuts.h"

#include <cstdint>

#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/integer_base.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::Contains;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::Pair;
using ::testing::UnorderedElementsAre;

TEST(FlowPathCutHelperTest, WalksStepFlowChainIgnoringBinaryGubRows) {
  // Variables:
  //   0..2: flow states z_0, z_1, z_2 in [0, 25], with LP values
  //         z_0 = 10.0 (interior), z_1 = 18.0 (interior), z_2 = 25.0 (at UB).
  //   3..5: binary variables x_0, x_1, x_2 in [0, 1] with fractional LP values.
  FlowPathCutHelper helper;
  helper.ProcessVariables(
      /*lp_values=*/{10.0, 18.0, 25.0, 0.5, 0.4, 0.7},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(25), IntegerValue(25), IntegerValue(25), IntegerValue(1),
       IntegerValue(1), IntegerValue(1)});

  // Row 0: z_0 - 20 * x_0 == 0
  helper.AddOneConstraint(glop::RowIndex(0),
                          {glop::ColIndex(0), glop::ColIndex(3)},
                          {IntegerValue(1), IntegerValue(-20)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/false,
                          /*ub_is_trivial=*/false);
  // Row 1: z_1 - z_0 - 20 * x_1 == 0
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(0), glop::ColIndex(4)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-20)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 2: z_2 - z_1 - 10 * x_2 == 0
  helper.AddOneConstraint(
      glop::RowIndex(2),
      {glop::ColIndex(2), glop::ColIndex(1), glop::ColIndex(5)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-10)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 3: binary GUB x_0 + x_1 == 0.9 (scaled: 10 x_0 + 10 x_1 <= 9) -- must
  // be ignored because it contains no non-binary flow variable.
  helper.AddOneConstraint(glop::RowIndex(3),
                          {glop::ColIndex(3), glop::ColIndex(4)},
                          {IntegerValue(10), IntegerValue(10)}, IntegerValue(0),
                          IntegerValue(9), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);

  absl::BitGen random;
  const auto candidates = helper.InterestingCandidates(random);

  // Starting from Row 2 (z_2 at UB = 25), the walk eliminates z_1 using Row 1
  // and z_0 using Row 0, yielding both orientations of Row 0 + Row 1 + Row 2.
  EXPECT_THAT(candidates.AsVectorOfSpan(),
              Contains(ElementsAre(Pair(glop::RowIndex(0), IntegerValue(1)),
                                   Pair(glop::RowIndex(1), IntegerValue(1)),
                                   Pair(glop::RowIndex(2), IntegerValue(1)))));
  EXPECT_THAT(candidates.AsVectorOfSpan(),
              Contains(ElementsAre(Pair(glop::RowIndex(0), IntegerValue(-1)),
                                   Pair(glop::RowIndex(1), IntegerValue(-1)),
                                   Pair(glop::RowIndex(2), IntegerValue(-1)))));
}

TEST(FlowPathCutHelperTest, CombinesLotSizingFlowAndTightVariableUpperBounds) {
  // Lot-sizing over 2 periods:
  //   0: s_0 in [0, 100], LP = 0 (at LB)
  //   1: s_1 in [0, 100], LP = 5 (interior)
  //   2: s_2 in [0, 100], LP = 0 (at LB)
  //   3: y_1 in [0, 20],  LP = 15 (slack VUB)
  //   4: y_2 in [0, 20],  LP = 5  (tight VUB: y_2 = 20 * x_2)
  //   5: x_2 in [0, 1],   LP = 0.25
  FlowPathCutHelper helper;
  helper.ProcessVariables(
      /*lp_values=*/{0.0, 5.0, 0.0, 15.0, 5.0, 0.25},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(100), IntegerValue(100), IntegerValue(100),
       IntegerValue(20), IntegerValue(20), IntegerValue(1)});

  // Row 0: s_0 + y_1 - s_1 == 10
  helper.AddOneConstraint(
      glop::RowIndex(0),
      {glop::ColIndex(0), glop::ColIndex(3), glop::ColIndex(1)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)}, IntegerValue(10),
      IntegerValue(10), /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 1: s_1 + y_2 - s_2 == 10
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(4), glop::ColIndex(2)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)}, IntegerValue(10),
      IntegerValue(10), /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 2: y_2 - 20 * x_2 <= 0 (tight at LP = 5 - 5 = 0)
  helper.AddOneConstraint(glop::RowIndex(2),
                          {glop::ColIndex(4), glop::ColIndex(5)},
                          {IntegerValue(1), IntegerValue(-20)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);

  absl::BitGen random;
  const auto candidates = helper.InterestingCandidates(random);

  // (-Row 0) + (-Row 1) + Row 2 eliminates s_1 and y_2, leaving
  // -s_0 - y_1 + s_2 - 20 * x_2 <= -20 with s_0* = s_2* = 0.
  EXPECT_THAT(candidates.AsVectorOfSpan(),
              Contains(ElementsAre(Pair(glop::RowIndex(0), IntegerValue(-1)),
                                   Pair(glop::RowIndex(1), IntegerValue(-1)),
                                   Pair(glop::RowIndex(2), IntegerValue(1)))));
}

TEST(FlowPathCutHelperTest,
     FindsScaledLotSizingRegenerationIntervalWithSingletonProductionVars) {
  // Simulates CP-SAT after MIP scaling (scale = 10^10) when VUBs y_t <= C x_t
  // are stored in ImpliedBoundsProcessor instead of LP rows, so y_t appears in
  // only one LP row while stock s_t connects consecutive periods.
  constexpr int64_t kScale = 10'000'000'000LL;
  // Cols: s_0 (at 0), s_1 (interior), s_2 (interior), s_3 (at 0),
  //       y_1, y_2, y_3 (singleton production vars, all interior).
  FlowPathCutHelper helper;
  helper.ProcessVariables(
      /*lp_values=*/{0.5, 8.0 * kScale, 4.0 * kScale, 0.2, 18.0 * kScale,
                     6.0 * kScale, 6.0 * kScale},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(100 * kScale), IntegerValue(100 * kScale),
       IntegerValue(100 * kScale), IntegerValue(100 * kScale),
       IntegerValue(20 * kScale), IntegerValue(20 * kScale),
       IntegerValue(20 * kScale)});

  // Row 0: s_0 + y_1 - s_1 == 10 * kScale
  helper.AddOneConstraint(
      glop::RowIndex(0),
      {glop::ColIndex(0), glop::ColIndex(4), glop::ColIndex(1)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)},
      IntegerValue(10 * kScale), IntegerValue(10 * kScale),
      /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 1: s_1 + y_2 - s_2 == 10 * kScale
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(5), glop::ColIndex(2)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)},
      IntegerValue(10 * kScale), IntegerValue(10 * kScale),
      /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);
  // Row 2: s_2 + y_3 - s_3 == 10 * kScale
  helper.AddOneConstraint(
      glop::RowIndex(2),
      {glop::ColIndex(2), glop::ColIndex(6), glop::ColIndex(3)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)},
      IntegerValue(10 * kScale), IntegerValue(10 * kScale),
      /*lb_is_trivial=*/false, /*ub_is_trivial=*/false);

  absl::BitGen random;
  const auto candidates = helper.InterestingCandidates(random);

  EXPECT_THAT(candidates.AsVectorOfSpan(),
              Contains(ElementsAre(Pair(glop::RowIndex(0), IntegerValue(-1)),
                                   Pair(glop::RowIndex(1), IntegerValue(-1)),
                                   Pair(glop::RowIndex(2), IntegerValue(-1)))));
}

TEST(FlowPathCutHelperTest, ReturnsFalseWhenNoInteriorFlowVariablesExist) {
  FlowPathCutHelper helper;
  // Binary fractional variables + non-binary variable at its bound.
  EXPECT_FALSE(helper.ProcessVariables(
      /*lp_values=*/{0.5, 0.3, 25.0},
      /*lower_bounds=*/{IntegerValue(0), IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/{IntegerValue(1), IntegerValue(1), IntegerValue(25)}));

  absl::BitGen random;
  EXPECT_THAT(helper.InterestingCandidates(random).AsVectorOfSpan(), IsEmpty());
}

TEST(FlowPathCutHelperTest, DiscardsUnusableOneSidedInequalities) {
  // Variables:
  //   0..3: interior flow vars z_0..z_3 in [0, 10] with LP = 5.0 (rel_dist =
  //         0.5 > kMaxExtraHeadSlack = 0.25).
  //   4..5: binary vars x_0, x_1 in [0, 1] with LP = 0.5.
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{5.0, 5.0, 5.0, 5.0, 0.5, 0.5},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(10), IntegerValue(10), IntegerValue(10), IntegerValue(10),
       IntegerValue(1), IntegerValue(1)}));

  // Row 0: -z_0 + 10 * x_0 <= 0 (valid start row eliminating z_0).
  helper.AddOneConstraint(glop::RowIndex(0),
                          {glop::ColIndex(0), glop::ColIndex(4)},
                          {IntegerValue(-1), IntegerValue(10)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);
  // Row 1 (tight UB, sign = +1): z_0 + z_1 <= 10. Both positive flow terms have
  // extra head slack 0.5 > 0.25 and no negative flow term -> filtered out.
  helper.AddOneConstraint(glop::RowIndex(1),
                          {glop::ColIndex(0), glop::ColIndex(1)},
                          {IntegerValue(1), IntegerValue(1)}, IntegerValue(0),
                          IntegerValue(10), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);
  // Row 2: -z_2 + 10 * x_1 <= 0 (valid start row eliminating z_2).
  helper.AddOneConstraint(glop::RowIndex(2),
                          {glop::ColIndex(2), glop::ColIndex(5)},
                          {IntegerValue(-1), IntegerValue(10)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);
  // Row 3 (tight LB, sign = -1): -z_2 - z_3 >= -10. After multiplying by -1,
  // both positive flow terms have extra head slack 0.5 > 0.25 -> filtered out.
  helper.AddOneConstraint(
      glop::RowIndex(3), {glop::ColIndex(2), glop::ColIndex(3)},
      {IntegerValue(-1), IntegerValue(-1)}, IntegerValue(-10), IntegerValue(0),
      /*lb_is_trivial=*/false, /*ub_is_trivial=*/true);

  absl::BitGen random;
  EXPECT_THAT(helper.InterestingCandidates(random).AsVectorOfSpan(), IsEmpty());
}

TEST(FlowPathCutHelperTest, AcceptsOneSidedInequalityWithSmallExtraHeadSlack) {
  // z_0 = 9.0, z_1 = 1.0 in [0, 10] -> rel_dist = 0.1 each (<= 0.25).
  // x_0 = 0.9 in [0, 1].
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{9.0, 1.0, 0.9},
      /*lower_bounds=*/{IntegerValue(0), IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/{IntegerValue(10), IntegerValue(10), IntegerValue(1)}));

  // Row 0: -z_0 + 10 * x_0 <= 0 (tight at 0).
  helper.AddOneConstraint(glop::RowIndex(0),
                          {glop::ColIndex(0), glop::ColIndex(2)},
                          {IntegerValue(-1), IntegerValue(10)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);
  // Row 1: z_0 + z_1 <= 10 (tight at 10; extra head slack for z_0 is 0.1).
  helper.AddOneConstraint(glop::RowIndex(1),
                          {glop::ColIndex(0), glop::ColIndex(1)},
                          {IntegerValue(1), IntegerValue(1)}, IntegerValue(0),
                          IntegerValue(10), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);

  absl::BitGen random;
  EXPECT_THAT(
      helper.InterestingCandidates(random).AsVectorOfSpan(),
      ElementsAre(ElementsAre(Pair(glop::RowIndex(0), IntegerValue(1)),
                              Pair(glop::RowIndex(1), IntegerValue(1)))));
}

TEST(FlowPathCutHelperTest,
     AcceptsOneSidedInequalityWithNegativeFlowVarDespiteLargeHeadSlack) {
  // z_0 = z_1 = z_2 = 5.0 in [0, 10] (rel_dist = 0.5 > 0.25), x_0 = x_1 = 0.5.
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{5.0, 5.0, 5.0, 0.5, 0.5},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(10), IntegerValue(10), IntegerValue(10), IntegerValue(1),
       IntegerValue(1)}));

  // Row 0: -z_0 + 10 * x_0 <= 0 (cannot pivot onto Row 1 because Row 1's extra
  // head slack on z_0 is 0.5 > 0.25).
  helper.AddOneConstraint(glop::RowIndex(0),
                          {glop::ColIndex(0), glop::ColIndex(3)},
                          {IntegerValue(-1), IntegerValue(10)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);
  // Row 1: z_0 + z_1 - z_2 <= 5 (passes side_is_usable because -z_2 gives
  // num_neg > 0, so it can start a walk eliminating z_2).
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(0), glop::ColIndex(1), glop::ColIndex(2)},
      {IntegerValue(1), IntegerValue(1), IntegerValue(-1)}, IntegerValue(0),
      IntegerValue(5), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 2: z_2 - 10 * x_1 <= 0 (extra head slack 0.0 on z_2).
  helper.AddOneConstraint(glop::RowIndex(2),
                          {glop::ColIndex(2), glop::ColIndex(4)},
                          {IntegerValue(1), IntegerValue(-10)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);

  absl::BitGen random;
  EXPECT_THAT(
      helper.InterestingCandidates(random).AsVectorOfSpan(),
      ElementsAre(ElementsAre(Pair(glop::RowIndex(1), IntegerValue(1)),
                              Pair(glop::RowIndex(2), IntegerValue(1)))));
}

TEST(FlowPathCutHelperTest, EmitsLowSlackValleyBeforeReboundAndContinuesWalk) {
  // 4-step directed chain where tail slack drops to a valley at z_2 (0.02 <
  // 0.10) before rebounding at z_3 (0.30 > 0.02 + 0.05), then finishes at z_4
  // (at its lower bound):
  //   0..4: flow vars z_0..z_4 in [0, 100] with LP = {0, 20, 2, 30, 0}.
  //   5..8: binary vars x_0..x_3 in [0, 1] with LP = 0.5.
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{0.0, 20.0, 2.0, 30.0, 0.0, 0.5, 0.5, 0.5, 0.5},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(100), IntegerValue(100), IntegerValue(100),
       IntegerValue(100), IntegerValue(100), IntegerValue(1), IntegerValue(1),
       IntegerValue(1), IntegerValue(1)}));

  // Row 0: z_0 - z_1 + 40 * x_0 <= 0 (tail slack 0.20)
  helper.AddOneConstraint(
      glop::RowIndex(0),
      {glop::ColIndex(0), glop::ColIndex(1), glop::ColIndex(5)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(40)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 1: z_1 - z_2 - 36 * x_1 <= 0 (combined with Row 0 -> tail slack 0.02)
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(2), glop::ColIndex(6)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-36)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 2: z_2 - z_3 + 56 * x_2 <= 0 (tail slack rebounds to 0.30 -> emits
  // valley Row 0 + Row 1)
  helper.AddOneConstraint(
      glop::RowIndex(2),
      {glop::ColIndex(2), glop::ColIndex(3), glop::ColIndex(7)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(56)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 3: z_3 - z_4 - 60 * x_3 <= 0 (terminates walk at z_4 = 0)
  helper.AddOneConstraint(
      glop::RowIndex(3),
      {glop::ColIndex(3), glop::ColIndex(4), glop::ColIndex(8)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-60)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);

  absl::BitGen random;
  EXPECT_THAT(
      helper.InterestingCandidates(random).AsVectorOfSpan(),
      UnorderedElementsAre(
          // Valley emitted mid-walk from Row 0 when tail slack rebounds at z_3.
          ElementsAre(Pair(glop::RowIndex(0), IntegerValue(1)),
                      Pair(glop::RowIndex(1), IntegerValue(1))),
          // Full walk from Row 0 continuing past the valley to z_4.
          ElementsAre(Pair(glop::RowIndex(0), IntegerValue(1)),
                      Pair(glop::RowIndex(1), IntegerValue(1)),
                      Pair(glop::RowIndex(2), IntegerValue(1)),
                      Pair(glop::RowIndex(3), IntegerValue(1))),
          // Walks starting from Row 1 and Row 2.
          ElementsAre(Pair(glop::RowIndex(1), IntegerValue(1)),
                      Pair(glop::RowIndex(2), IntegerValue(1)),
                      Pair(glop::RowIndex(3), IntegerValue(1))),
          ElementsAre(Pair(glop::RowIndex(2), IntegerValue(1)),
                      Pair(glop::RowIndex(3), IntegerValue(1)))));
}

TEST(FlowPathCutHelperTest,
     EnforcesTriangularityToPreventReintroducingEliminatedFlowVar) {
  // Variables:
  //   0..2: flow vars z_0..z_2 in [0, 100] with LP = {0, 20, 10}.
  //   3..6: binary vars x_0..x_3 in [0, 1] with LP = 0.5.
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{0.0, 20.0, 10.0, 0.5, 0.5, 0.5, 0.5},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(100), IntegerValue(100), IntegerValue(100), IntegerValue(1),
       IntegerValue(1), IntegerValue(1), IntegerValue(1)}));

  // Row 0: z_0 - z_1 + 40 * x_0 <= 0
  helper.AddOneConstraint(
      glop::RowIndex(0),
      {glop::ColIndex(0), glop::ColIndex(1), glop::ColIndex(3)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(40)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 1: z_1 - z_2 - 20 * x_1 <= 0 (eliminates z_1 from Row 0)
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(2), glop::ColIndex(4)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-20)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 2: z_2 - z_1 + 20 * x_2 <= 0 (unit multipliers -> much lower score
  // than Row 3, but touches already-eliminated z_1 so triangularity blocks it
  // during the walk from Row 0).
  helper.AddOneConstraint(
      glop::RowIndex(2),
      {glop::ColIndex(2), glop::ColIndex(1), glop::ColIndex(5)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(20)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  // Row 3: 2 * z_2 - 40 * x_3 <= 0 (non-unit multiplier -> higher score than
  // Row 2, but does not touch z_1).
  helper.AddOneConstraint(glop::RowIndex(3),
                          {glop::ColIndex(2), glop::ColIndex(6)},
                          {IntegerValue(2), IntegerValue(-40)}, IntegerValue(0),
                          IntegerValue(0), /*lb_is_trivial=*/true,
                          /*ub_is_trivial=*/false);

  absl::BitGen random;
  EXPECT_THAT(
      helper.InterestingCandidates(random).AsVectorOfSpan(),
      UnorderedElementsAre(
          // Walk from Row 0 skips Row 2 (triangularity) and pivots on Row 3.
          ElementsAre(Pair(glop::RowIndex(0), IntegerValue(2)),
                      Pair(glop::RowIndex(1), IntegerValue(2)),
                      Pair(glop::RowIndex(3), IntegerValue(1))),
          // Walks starting from Row 1 / Row 2 cancel both z_1 and z_2 directly.
          ElementsAre(Pair(glop::RowIndex(1), IntegerValue(1)),
                      Pair(glop::RowIndex(2), IntegerValue(1)))));
}

TEST(FlowPathCutHelperTest,
     StopsWalkAndEmitsPartialPathWhenTriangularityBlocksOnlyNextRow) {
  // Same Row 0, Row 1, Row 2 without Row 3: after eliminating z_1 (slack 0.20)
  // to leave z_2 (slack 0.10), triangularity blocks Row 2 and the improved
  // partial walk Row 0 + Row 1 is emitted.
  FlowPathCutHelper helper;
  ASSERT_TRUE(helper.ProcessVariables(
      /*lp_values=*/{0.0, 20.0, 10.0, 0.5, 0.5, 0.5},
      /*lower_bounds=*/
      {IntegerValue(0), IntegerValue(0), IntegerValue(0), IntegerValue(0),
       IntegerValue(0), IntegerValue(0)},
      /*upper_bounds=*/
      {IntegerValue(100), IntegerValue(100), IntegerValue(100), IntegerValue(1),
       IntegerValue(1), IntegerValue(1)}));

  helper.AddOneConstraint(
      glop::RowIndex(0),
      {glop::ColIndex(0), glop::ColIndex(1), glop::ColIndex(3)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(40)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  helper.AddOneConstraint(
      glop::RowIndex(1),
      {glop::ColIndex(1), glop::ColIndex(2), glop::ColIndex(4)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(-20)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);
  helper.AddOneConstraint(
      glop::RowIndex(2),
      {glop::ColIndex(2), glop::ColIndex(1), glop::ColIndex(5)},
      {IntegerValue(1), IntegerValue(-1), IntegerValue(20)}, IntegerValue(0),
      IntegerValue(0), /*lb_is_trivial=*/true, /*ub_is_trivial=*/false);

  absl::BitGen random;
  EXPECT_THAT(helper.InterestingCandidates(random).AsVectorOfSpan(),
              UnorderedElementsAre(
                  ElementsAre(Pair(glop::RowIndex(0), IntegerValue(1)),
                              Pair(glop::RowIndex(1), IntegerValue(1))),
                  ElementsAre(Pair(glop::RowIndex(1), IntegerValue(1)),
                              Pair(glop::RowIndex(2), IntegerValue(1)))));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
