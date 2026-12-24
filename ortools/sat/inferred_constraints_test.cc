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
#include "ortools/util/sorted_interval_list.h"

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

}  // namespace
}  // namespace sat
}  // namespace operations_research
