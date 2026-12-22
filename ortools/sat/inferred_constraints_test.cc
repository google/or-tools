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

#include "ortools/sat/inferred_constraints.h"

#include <cstdint>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

TEST(InferredConstraintsTest,
     DetectsPartialDisjunctiveComponentAndSkipsGlobal) {
  // 3 machines: {m0, m1} form a partial component (cap = 2 < 3) with 3 tasks
  // (t0, t1, t2); m2 is a separate component (cap = 1) with 1 task (t3).
  CpModelBuilder cp;
  const Domain dom(0, 100);
  const IntVar s0 = cp.NewIntVar(dom);
  const IntVar s1 = cp.NewIntVar(dom);
  const IntVar s2 = cp.NewIntVar(dom);
  const IntVar s3 = cp.NewIntVar(dom);
  const IntVar dur_v = cp.NewIntVar(Domain::FromValues({0, 2}));
  const IntVar makespan = cp.NewIntVar(dom);
  const BoolVar l0_a = cp.NewBoolVar();
  const BoolVar l0_b = cp.NewBoolVar();

  const IntervalVar i0_a = cp.NewOptionalFixedSizeIntervalVar(s0, 10, l0_a);
  const IntervalVar i0_b = cp.NewOptionalFixedSizeIntervalVar(s0, 6, l0_b);
  const IntervalVar i1 = cp.NewFixedSizeIntervalVar(s1, 4);
  const IntervalVar i2 = cp.NewFixedSizeIntervalVar(s2, 5);
  const IntervalVar i3 = cp.NewFixedSizeIntervalVar(s3, 7);

  cp.AddExactlyOne({l0_a, l0_b});
  cp.AddNoOverlap({i0_a, i1});
  cp.AddNoOverlap({i0_b, i2});
  cp.AddNoOverlap({i3});

  // Affine duration for t0: l0_a => dur_v == 0 (10), l0_b => dur_v == 2 (6).
  cp.AddEquality(dur_v, 0).OnlyEnforceIf(l0_a);
  cp.AddEquality(dur_v, 2).OnlyEnforceIf(l0_b);
  cp.AddLessOrEqual(s0 - 2 * dur_v + 10, makespan);

  const InferredConstraints res = DetectInferredConstraints(cp.Build());
  ASSERT_EQ(res.cumulatives.size(), 1);
  const InferredCumulative& ct = res.cumulatives[0];
  EXPECT_EQ(ct.source, InferredCumulative::Source::kDisjunctiveUnion);
  EXPECT_EQ(ct.capacity_offset, 2);
  EXPECT_TRUE(ct.capacity_literals.empty());
  EXPECT_FALSE(ct.add_basic_propagator);
  EXPECT_FALSE(ct.run_shaving_dff);
  EXPECT_FALSE(ct.add_lp_relaxation);
  EXPECT_TRUE(ct.add_cuts);
  EXPECT_EQ(ct.intervals.size(), 3);
}

TEST(InferredConstraintsTest, SkipsWhenExplicitCumulativeExists) {
  CpModelBuilder cp;
  const Domain dom(0, 100);
  const IntVar s0 = cp.NewIntVar(dom);
  const IntVar s1 = cp.NewIntVar(dom);
  const IntVar s2 = cp.NewIntVar(dom);
  const BoolVar l0 = cp.NewBoolVar();
  const BoolVar l1 = cp.NewBoolVar();
  const IntervalVar i0_a = cp.NewOptionalFixedSizeIntervalVar(s0, 5, l0);
  const IntervalVar i0_b = cp.NewOptionalFixedSizeIntervalVar(s0, 5, l1);
  const IntervalVar i1 = cp.NewFixedSizeIntervalVar(s1, 4);
  const IntervalVar i2 = cp.NewFixedSizeIntervalVar(s2, 4);
  cp.AddExactlyOne({l0, l1});
  cp.AddNoOverlap({i0_a, i1});
  cp.AddNoOverlap({i0_b});
  cp.AddNoOverlap({i2});
  cp.AddCumulative(2).AddDemand(i1, 1);

  EXPECT_TRUE(DetectInferredConstraints(cp.Build()).empty());
}

TEST(InferredConstraintsTest, RejectsWideDomainAffineDurationCandidate) {
  // Partial component {m0, m1} (cap = 2 < 3) with 3 tasks. t0 has alternatives
  // of duration 0 (l0) and 10^10 (l1). An unrelated variable `v` in [0, 10^10]
  // satisfies l0 => v == 0 and l1 => v == 1, which would yield scale = 10^10
  // and overflow int64_t when evaluated at v_max = 10^10. `v` must be rejected.
  constexpr int64_t kLarge = 10'000'000'000LL;
  CpModelBuilder cp;
  const Domain dom(0, 100);
  const IntVar s0 = cp.NewIntVar({0, kLarge});
  const IntVar s1 = cp.NewIntVar(dom);
  const IntVar s2 = cp.NewIntVar(dom);
  const IntVar s3 = cp.NewIntVar(dom);
  const IntVar v = cp.NewIntVar({0, kLarge});
  const BoolVar l0 = cp.NewBoolVar();
  const BoolVar l1 = cp.NewBoolVar();
  cp.AddExactlyOne({l0, l1});
  cp.AddEquality(v, 0).OnlyEnforceIf(l0);
  cp.AddEquality(v, 1).OnlyEnforceIf(l1);

  cp.AddNoOverlap({cp.NewOptionalFixedSizeIntervalVar(s0, 0, l0),
                   cp.NewFixedSizeIntervalVar(s1, 5)});
  cp.AddNoOverlap({cp.NewOptionalFixedSizeIntervalVar(s0, kLarge, l1),
                   cp.NewFixedSizeIntervalVar(s2, 5)});
  cp.AddNoOverlap({cp.NewFixedSizeIntervalVar(s3, 5)});

  const InferredConstraints res = DetectInferredConstraints(cp.Build());
  ASSERT_EQ(res.cumulatives.size(), 1);
  for (const InferredCumulative::Interval& iv : res.cumulatives[0].intervals) {
    if (iv.existing_interval == -1 && iv.duration_expr.has_value()) {
      EXPECT_NE(iv.duration_expr->var, v.index());
    }
  }
}

TEST(InferredConstraintsTest, DetectsNoOverlap2dProjectionsWithAmoIndicators) {
  // 3 bins of size 10 x 10: bin 0 always active (unconditional item 0),
  // bins 1 and 2 gated by u1 and u2 (encoded via at_most_one cliques as after
  // presolve). Item 1 spans all 3 bins via exactly_one; item 2 spans bins 1..2.
  CpModelBuilder cp;
  const IntVar x0 = cp.NewIntVar({0, 4});
  const IntVar y0 = cp.NewIntVar({0, 3});
  const IntVar x1 = cp.NewIntVar({0, 5});
  const IntVar y1 = cp.NewIntVar({0, 4});
  const IntVar x2 = cp.NewIntVar({0, 6});
  const IntVar y2 = cp.NewIntVar({0, 2});
  const BoolVar p1_0 = cp.NewBoolVar();
  const BoolVar p1_1 = cp.NewBoolVar();
  const BoolVar p1_2 = cp.NewBoolVar();
  const BoolVar p2_1 = cp.NewBoolVar();
  const BoolVar p2_2 = cp.NewBoolVar();
  const BoolVar u1 = cp.NewBoolVar();
  const BoolVar u2 = cp.NewBoolVar();

  cp.AddExactlyOne({p1_0, p1_1, p1_2});
  cp.AddExactlyOne({p2_1, p2_2});
  cp.AddAtMostOne({~u1, p1_1, p2_1});
  cp.AddAtMostOne({~u2, p1_2});
  // Presolve canonicalizes binary implications into single-enforced `bool_and`.
  cp.AddBoolAnd({u2}).OnlyEnforceIf(p2_2);

  NoOverlap2DConstraint b0 = cp.AddNoOverlap2D();
  b0.AddRectangle(cp.NewFixedSizeIntervalVar(x0, 6),
                  cp.NewFixedSizeIntervalVar(y0, 7));
  b0.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(x1, 5, p1_0),
                  cp.NewOptionalFixedSizeIntervalVar(y1, 6, p1_0));

  NoOverlap2DConstraint b1 = cp.AddNoOverlap2D();
  b1.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(x1, 5, p1_1),
                  cp.NewOptionalFixedSizeIntervalVar(y1, 6, p1_1));
  b1.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(x2, 4, p2_1),
                  cp.NewOptionalFixedSizeIntervalVar(y2, 8, p2_1));

  NoOverlap2DConstraint b2 = cp.AddNoOverlap2D();
  b2.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(x1, 5, p1_2),
                  cp.NewOptionalFixedSizeIntervalVar(y1, 6, p1_2));
  b2.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(x2, 4, p2_2),
                  cp.NewOptionalFixedSizeIntervalVar(y2, 8, p2_2));

  const InferredConstraints res = DetectInferredConstraints(cp.Build());
  ASSERT_EQ(res.cumulatives.size(), 2);
  for (const InferredCumulative& ct : res.cumulatives) {
    EXPECT_EQ(ct.source, InferredCumulative::Source::kNoOverlap2dProjection);
    EXPECT_EQ(ct.capacity_offset, 10);
    ASSERT_EQ(ct.capacity_literals.size(), 2);
    EXPECT_EQ(ct.capacity_literals[0].first, u1.index());
    EXPECT_EQ(ct.capacity_literals[0].second, 10);
    EXPECT_EQ(ct.capacity_literals[1].first, u2.index());
    EXPECT_EQ(ct.capacity_literals[1].second, 10);
    EXPECT_EQ(ct.intervals.size(), 3);
    EXPECT_TRUE(ct.add_basic_propagator);
    EXPECT_TRUE(ct.run_shaving_dff);
    EXPECT_FALSE(ct.add_lp_relaxation);
    EXPECT_FALSE(ct.add_cuts);
  }
}

TEST(InferredConstraintsTest, KeepsDeduplicatedUnconditionalRectsAcrossBins) {
  // Two identical fixed 10x8 corner rectangles deduplicated by presolve to the
  // same interval pair in two distinct 10x10 bins must both be kept, plus an
  // optional bin so a variable-capacity projection is emitted.
  CpModelBuilder cp;
  const IntVar zero = cp.NewConstant(0);
  const IntervalVar fixed_x = cp.NewFixedSizeIntervalVar(zero, 10);
  const IntervalVar fixed_y = cp.NewFixedSizeIntervalVar(zero, 8);
  const IntVar y_pad = cp.NewIntVar({8, 8});
  const IntVar x_pad = cp.NewIntVar({0, 10});
  const BoolVar p2 = cp.NewBoolVar();
  const BoolVar u2 = cp.NewBoolVar();
  cp.AddBoolAnd({u2}).OnlyEnforceIf(p2);

  NoOverlap2DConstraint b0 = cp.AddNoOverlap2D();
  b0.AddRectangle(fixed_x, fixed_y);
  b0.AddRectangle(cp.NewFixedSizeIntervalVar(x_pad, 0),
                  cp.NewFixedSizeIntervalVar(y_pad, 2));

  NoOverlap2DConstraint b1 = cp.AddNoOverlap2D();
  b1.AddRectangle(fixed_x, fixed_y);
  b1.AddRectangle(cp.NewFixedSizeIntervalVar(x_pad, 0),
                  cp.NewFixedSizeIntervalVar(y_pad, 2));

  NoOverlap2DConstraint b2 = cp.AddNoOverlap2D();
  b2.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(zero, 10, p2),
                  cp.NewOptionalFixedSizeIntervalVar(zero, 10, p2));

  const InferredConstraints res = DetectInferredConstraints(cp.Build());
  ASSERT_EQ(res.cumulatives.size(), 2);
  // Both copies of (fixed_x, fixed_y) are emitted in each projection.
  EXPECT_EQ(res.cumulatives[0].capacity_offset, 20);
  ASSERT_EQ(res.cumulatives[0].intervals.size(), 2);
  EXPECT_EQ(res.cumulatives[0].intervals[0].demand, 8);
  EXPECT_EQ(res.cumulatives[0].intervals[1].demand, 8);
  EXPECT_EQ(res.cumulatives[1].capacity_offset, 20);
  ASSERT_EQ(res.cumulatives[1].intervals.size(), 2);
  EXPECT_EQ(res.cumulatives[1].intervals[0].demand, 10);
  EXPECT_EQ(res.cumulatives[1].intervals[1].demand, 10);
}

TEST(InferredConstraintsTest, ShavingCheckDetectsInfeasibleCapacityAndPasses) {
  // 2 bins of size 10x10: bin 0 mandatory (one fixed 10x6 item), bin 1 gated
  // by u1. A second item of size 10x5 spans both bins via {p0, p1}. When u1
  // is forced false by the shaved objective bound, total demand 6 + 5 > 10 is
  // infeasible; when u1 is allowed true, capacity 20 is feasible.
  CpModelBuilder cp;
  const IntVar zero = cp.NewConstant(0);
  const IntVar y1 = cp.NewIntVar({0, 5});
  const BoolVar p0 = cp.NewBoolVar();
  const BoolVar p1 = cp.NewBoolVar();
  const BoolVar u1 = cp.NewBoolVar();
  cp.AddExactlyOne({p0, p1});
  cp.AddBoolAnd({u1}).OnlyEnforceIf(p1);

  NoOverlap2DConstraint b0 = cp.AddNoOverlap2D();
  b0.AddRectangle(cp.NewFixedSizeIntervalVar(zero, 10),
                  cp.NewFixedSizeIntervalVar(zero, 6));
  b0.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(zero, 10, p0),
                  cp.NewOptionalFixedSizeIntervalVar(y1, 5, p0));

  NoOverlap2DConstraint b1 = cp.AddNoOverlap2D();
  b1.AddRectangle(cp.NewOptionalFixedSizeIntervalVar(zero, 10, p1),
                  cp.NewOptionalFixedSizeIntervalVar(y1, 5, p1));

  const CpModelProto base_proto = cp.Build();
  const InferredConstraints inferred = DetectInferredConstraints(base_proto);
  ASSERT_EQ(inferred.cumulatives.size(), 2);

  TimeLimit time_limit(/*limit_in_seconds=*/10.0);
  EXPECT_TRUE(
      CheckInferredConstraintsForShaving(base_proto, inferred, &time_limit));

  CpModelProto shaved_proto = base_proto;
  auto* obj_ct = shaved_proto.add_constraints()->mutable_linear();
  obj_ct->add_vars(u1.index());
  obj_ct->add_coeffs(1);
  obj_ct->add_domain(0);
  obj_ct->add_domain(0);
  EXPECT_FALSE(
      CheckInferredConstraintsForShaving(shaved_proto, inferred, &time_limit));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
