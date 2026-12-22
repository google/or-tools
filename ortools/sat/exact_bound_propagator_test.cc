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

#include "ortools/sat/exact_bound_propagator.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/util/time_limit.h"

namespace operations_research::sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::ElementsAre;
using ::testing::IsEmpty;
using ::testing::UnorderedElementsAre;

constexpr double kInf = std::numeric_limits<double>::infinity();

BoundPropagatorParameters PrimalOnlyParams(
    double propagation_update_threshold = 0.0, double safety_margin = 0.0) {
  return {
      .enable_dual_reasoning = false,
      .propagation_update_threshold = propagation_update_threshold,
      .constraint_tolerance = safety_margin,
      .non_objective_var_tightening_limit = 0.0,
      .max_iterations = std::numeric_limits<uint64_t>::max(),
  };
}

BoundPropagatorParameters PrimalDualParams(
    double non_objective_var_tightening_limit = 0.0,
    double propagation_update_threshold = 0.0, double safety_margin = 0.0) {
  return {
      .enable_dual_reasoning = true,
      .propagation_update_threshold = propagation_update_threshold,
      .constraint_tolerance = safety_margin,
      .non_objective_var_tightening_limit = non_objective_var_tightening_limit,
      .max_iterations = std::numeric_limits<uint64_t>::max(),
  };
}

std::pair<std::vector<double>, std::vector<double>> ExtractBounds(
    const MipModelProtoWrapper& model) {
  std::vector<double> lbs(model.num_variables());
  std::vector<double> ubs(model.num_variables());
  for (int v = 0; v < model.num_variables(); ++v) {
    lbs[v] = model.variables(v).lower_bound();
    ubs[v] = model.variables(v).upper_bound();
  }
  return {lbs, ubs};
}

MipPresolveStatus RunPropagateBounds(
    const MipModelProtoWrapper& mp_model, absl::Span<double> var_lbs,
    absl::Span<double> var_ubs, const BoundPropagatorParameters& parameters,
    double obj_lb = -kInf, double obj_ub = kInf) {
  TimeLimit time_limit;
  return PropagateExactBounds(mp_model, parameters, var_lbs, var_ubs, obj_lb,
                              obj_ub, &time_limit);
}

TEST(ExactBoundPropagatorTest, EmptyModelReturnsTrue) {
  const MipModelProtoWrapper model(MPModelProto{});
  std::vector<double> lbs;
  std::vector<double> ubs;

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kUnchanged);
  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kUnchanged);
}

TEST(ExactBoundPropagatorTest, UnconstrainedVariablesHandledWithoutCrash) {
  // Variable 0 is constrained; variables 1 and 2 appear in no constraints.
  // This exercises CompactVectorVector sizing for trailing unconstrained vars.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: -5 upper_bound: 5 objective_coefficient: -1 }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: 2
      upper_bound: 4
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  // Var 0: primal [2, 4], dual pushes UB toward 0 clamped to lb=2 -> [2, 2].
  // Var 1: unconstrained with obj=0 -> dual fixes to [0, 0].
  // Var 2: unconstrained with obj=-1 -> dual raises LB to 5 -> [5, 5].
  EXPECT_THAT(lbs, ElementsAre(2.0, 0.0, 5.0));
  EXPECT_THAT(ubs, ElementsAre(2.0, 0.0, 5.0));
}

TEST(ExactBoundPropagatorTest, OnlyUsesAndUpdatesPassedBoundSpans) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -100 upper_bound: 100 }
    variable { lower_bound: -100 upper_bound: 100 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: 10
      upper_bound: 10
    }
  )pb"));
  std::vector<double> lbs = {3.0, 0.0};
  std::vector<double> ubs = {4.0, 20.0};

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(3.0, 6.0));
  EXPECT_THAT(ubs, ElementsAre(4.0, 7.0));
  // Underlying model bounds must remain untouched.
  EXPECT_EQ(model.variables(0).lower_bound(), -100.0);
  EXPECT_EQ(model.variables(1).upper_bound(), 100.0);
}

TEST(ExactBoundPropagatorTest, PrimalPositiveAndNegativeCoeffsNonZeroIndices) {
  // Variables 0 and 1 are unused in constraint 0 so term indices (0, 1) differ
  // from variable indices (3, 2).
  // Constraint: 2 * x3 - 3 * x2 in [4, 10], with x2 in [1, 4], x3 in [-10, 20].
  //   2 * x3 >= 4 + 3 * lb(x2) = 7   => x3 >= 3.5
  //   2 * x3 <= 10 + 3 * ub(x2) = 22 => x3 <= 11.0
  //   -3 * x2 >= 4 - 2 * ub(x3) = 4 - 22 = -18 => x2 <= 6 (no tighten from 4)
  //   -3 * x2 <= 10 - 2 * lb(x3) = 10 - 7 = 3  => x2 >= -1 (no tighten from 1)
  // Constraint 2: -2 * x3 + x2 >= -15 => 2 * x3 <= 15 + 4 = 19 => x3 <= 9.5,
  //   and x2 >= -15 + 2 * 3.5 = -8 (no change).
  // Then back in constraint 1:
  //   -3 * x2 >= 4 - 2 * 9.5 = -15 => x2 <= 5 (still 4).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 1 }
    variable { lower_bound: 0 upper_bound: 1 }
    variable { lower_bound: 1 upper_bound: 4 }
    variable { lower_bound: -10 upper_bound: 20 }
    constraint {
      var_index: [ 3, 2 ]
      coefficient: [ 2, -3 ]
      lower_bound: 4
      upper_bound: 10
    }
    constraint {
      var_index: [ 3, 2 ]
      coefficient: [ -2, 1 ]
      lower_bound: -15
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 1.0, 3.5));
  EXPECT_THAT(ubs, ElementsAre(1.0, 1.0, 4.0, 9.5));
}

TEST(ExactBoundPropagatorTest, PrimalCascadingRequeuesConstraints) {
  // Constraint 0: x0 - x1 <= 0  (x0 <= x1)
  // Constraint 1: x1 - x2 <= 0  (x1 <= x2)
  // Constraint 2: x2 <= 3
  // Constraint 3: x0 + x1 + x2 >= 9  (forces x0 = x1 = x2 = 3 once x0..x2 <= 3)
  // Constraint 0 must be re-queued after Constraint 1 updates x1, and
  // Constraint 3 must be re-queued after x0, x1, x2 shrink.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 }
    variable { lower_bound: 0 upper_bound: 10 }
    variable { lower_bound: 0 upper_bound: 10 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
    constraint {
      var_index: [ 1, 2 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
    constraint {
      var_index: [ 2 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 3
    }
    constraint {
      var_index: [ 0, 1, 2 ]
      coefficient: [ 1, 1, 1 ]
      lower_bound: 9
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(3.0, 3.0, 3.0));
  EXPECT_THAT(ubs, ElementsAre(3.0, 3.0, 3.0));
}

TEST(ExactBoundPropagatorTest, PrimalIntegerRoundingAndInfeasibility) {
  // 2 * x in [3, 5] for integer x => x in [ceil(1.5), floor(2.5)] = [2, 2].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 is_integer: true }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 2 ]
        lower_bound: 3
        upper_bound: 5
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(2.0));
    EXPECT_THAT(ubs, ElementsAre(2.0));
  }
  // 3 * x in [4, 5] for integer x => ceil(4/3)=2 > floor(5/3)=1 => infeasible.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 is_integer: true }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 3 ]
        lower_bound: 4
        upper_bound: 5
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kInfeasible);
  }
}

TEST(ExactBoundPropagatorTest, PrimalInfiniteTermsTransitionTwoToOneToZero) {
  // Constraint 0: x0 - 2*x1 + x2 <= 10.
  //   term_lb(x0) = -inf, term_lb(-2*x1) = -2*(+inf) = -inf, term_lb(x2) = 0,
  //   so num_infinite_term_lb_[0] starts at 2.
  // Constraint 1: x0 >= 4 drops num_infinite_term_lb_[0] to 1 (leaving -2*x1
  //   as the sole infinite-lb term, so primal deduces -2*x1 <= 6 => x1 >= -3).
  // Constraint 2: x1 <= 2 drops num_infinite_term_lb_[0] from 1 to 0 while
  //   activity_lb_[0] is already initialized; transitioning old_bnd = +inf to
  //   new_bnd = 2 must not poison TightSum.
  //   Then activity_lb_[0] = 4 + (-2)*2 + 0 = 0 => x2 <= 10 and x0 <= 14.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -inf upper_bound: inf }
    variable { lower_bound: -inf upper_bound: inf }
    variable { lower_bound: 0 upper_bound: inf }
    constraint {
      var_index: [ 0, 1, 2 ]
      coefficient: [ 1, -2, 1 ]
      lower_bound: -inf
      upper_bound: 10
    }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: 4
      upper_bound: inf
    }
    constraint {
      var_index: [ 1 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 2
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(4.0, -3.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(14.0, 2.0, 10.0));
}

TEST(ExactBoundPropagatorTest, PrimalOneInfiniteTermNegativeCoeffSoundness) {
  // Constraint: -2 * x + y >= 5, with x in [1, +inf], y in [0, 3].
  //   ub(-2 * x) = -2 * lb(x) = -2 (FINITE, even though ub(x) = +inf!).
  //   ub(y) = 3 (FINITE).
  //   Max activity = -2 + 3 = 1 < 5 => INFEASIBLE!
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 1 upper_bound: inf }
      variable { lower_bound: 0 upper_bound: 3 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ -2, 1 ]
        lower_bound: 5
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kInfeasible);
  }
  // Constraint: -2 * x + y >= 5, with x in [-inf, 10], y in [0, 3].
  //   ub(-2 * x) = -2 * (-inf) = +inf (the sole infinite term in activity_ub).
  //   -2 * x >= 5 - 3 = 2 => x <= -1. y must stay [0, 3] (cannot be tightened).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -inf upper_bound: 10 }
      variable { lower_bound: 0 upper_bound: 3 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ -2, 1 ]
        lower_bound: 5
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(-kInf, 0.0));
    EXPECT_THAT(ubs, ElementsAre(-1.0, 3.0));
  }
  // Constraint: -2 * x + y >= 5, with x in [1, 10], y in [0, +inf].
  //   ub(y) = +inf (the sole infinite term in activity_ub).
  //   y >= 5 - (-2 * 1) = 7. x must NOT be tightened!
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 1 upper_bound: 10 }
      variable { lower_bound: 0 upper_bound: inf }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ -2, 1 ]
        lower_bound: 5
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(1.0, 7.0));
    EXPECT_THAT(ubs, ElementsAre(10.0, kInf));
  }
}

TEST(ExactBoundPropagatorTest, PrimalSafetyMarginAndPropagationLimit) {
  // Constraint: 2 * x in [4, 10] with safety_margin = 1.0 =>
  //   2 * x in [3, 11] => x in [1.5, 5.5].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 2 ]
        lower_bound: 4
        upper_bound: 10
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(
                  model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                  PrimalOnlyParams(/*propagation_update_threshold=*/0.0,
                                   /*safety_margin=*/1.0)),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(1.5));
    EXPECT_THAT(ubs, ElementsAre(5.5));
  }
  // Propagation limit skips small updates (0 -> 0.5 skipped when limit = 1.0),
  // but still detects infeasibility (x in [0, 0] with x >= 0.5).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1 ]
        lower_bound: 0.5
        upper_bound: 9.5
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(
                  model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                  PrimalOnlyParams(/*propagation_update_threshold=*/1.0)),
              MipPresolveStatus::kUnchanged);
    EXPECT_THAT(lbs, ElementsAre(0.0));
    EXPECT_THAT(ubs, ElementsAre(10.0));

    std::vector<double> tight_lbs = {0.0};
    std::vector<double> tight_ubs = {0.0};
    EXPECT_EQ(RunPropagateBounds(
                  model, absl::MakeSpan(tight_lbs), absl::MakeSpan(tight_ubs),
                  PrimalOnlyParams(/*propagation_update_threshold=*/1.0)),
              MipPresolveStatus::kInfeasible);
  }
}

TEST(ExactBoundPropagatorTest, PrimalSkipsEnforcedConstraints) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 1 is_integer: true }
    variable { lower_bound: 0 upper_bound: 10 }
    general_constraint {
      indicator_constraint {
        var_index: 0
        var_value: 1
        constraint {
          var_index: [ 1 ]
          coefficient: [ 1 ]
          lower_bound: 20
          upper_bound: 30
        }
      }
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  // Even though x1 <= 10 contradicts x1 >= 20, the constraint is enforced by
  // x0 == 1, so primal propagation must not tighten x1 or report infeasibility.
  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kUnchanged);
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(1.0, 10.0));
}

TEST(ExactBoundPropagatorTest, PrimalExactPrecisionAndOverflowSafety) {
  // Large cancellation: 1e16 * x0 - 1e16 * x1 + x2 >= 1 + 2^-52
  // with x0 in [1, 1], x1 in [1, 1], x2 in [0, 10] integer.
  // Exact sum gives x2 >= 1 + 2^-52 => ceil => x2 >= 2!
  // Naive double arithmetic would evaluate (1 + 2^-52) - (1e16 - 1e16) or
  // lose the 2^-52 when adding 1e16 first.
  {
    MPModelProto proto;
    auto* x0 = proto.add_variable();
    x0->set_lower_bound(1.0);
    x0->set_upper_bound(1.0);
    auto* x1 = proto.add_variable();
    x1->set_lower_bound(1.0);
    x1->set_upper_bound(1.0);
    auto* x2 = proto.add_variable();
    x2->set_lower_bound(0.0);
    x2->set_upper_bound(10.0);
    x2->set_is_integer(true);

    auto* ct = proto.add_constraint();
    ct->add_var_index(0);
    ct->add_coefficient(1e16);
    ct->add_var_index(1);
    ct->add_coefficient(-1e16);
    ct->add_var_index(2);
    ct->add_coefficient(1.0);
    ct->set_lower_bound(1.0 + std::ldexp(1.0, -52));
    ct->set_upper_bound(kInf);

    const MipModelProtoWrapper model(std::move(proto));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[2], 2.0);
  }
  // Overflowing product / quotient: 1e-300 * x >= 1e300 with x in [0, +inf].
  // Must tighten lb to DBL_MAX (finite, not +inf) and remain feasible.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: inf }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1e-300 ]
        lower_bound: 1e300
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], std::numeric_limits<double>::max());
    EXPECT_EQ(ubs[0], kInf);
  }
}

TEST(ExactBoundPropagatorTest, DualZeroObjectiveTightensTowardZero) {
  // x0 in [-10, 10], x1 in [2, 10], x2 in [-10, -2], all obj = 0, no
  // constraints blocking movement toward 0 except x3 in [-10, 10] with
  // x3 + x4 >= 3 (x4 in [0, 10]) -> ub_barrier(x3) = 3 - 0 = 3.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: 2 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: -10 upper_bound: -2 objective_coefficient: 0 }
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
    constraint {
      var_index: [ 3, 4 ]
      coefficient: [ 1, 1 ]
      lower_bound: 3
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  // x0 -> [0, 0], x1 -> [2, 2], x2 -> [-2, -2].
  // x3: lb_barrier = +inf -> capped at 0; ub_barrier = 3 - lb(x4) = 3.
  // x4: lb = 0, ub_barrier = 3 - lb(x3) = 3 - (-10) = 13 initially; once x3's
  // lb rises to 0, x4's ub_barrier relaxes to 3 - 0 = 3!
  EXPECT_THAT(lbs, ElementsAre(0.0, 2.0, -2.0, 0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(0.0, 2.0, -2.0, 3.0, 3.0));
}

TEST(ExactBoundPropagatorTest, DualNonZeroObjectiveTightensToFavorableBound) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -100 upper_bound: 100 objective_coefficient: 2 }
    variable { lower_bound: -100 upper_bound: 100 objective_coefficient: -3 }
  )pb"));

  // Unconstrained costed variables tighten all the way to their favorable
  // finite bound: x0 (obj > 0) lowers UB to -100, x1 (obj < 0) raises LB to
  // +100.
  auto [lbs, ubs] = ExtractBounds(model);
  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(-100.0, 100.0));
  EXPECT_THAT(ubs, ElementsAre(-100.0, 100.0));
}

TEST(ExactBoundPropagatorTest, DualZeroObjectiveRespectsNonObjectiveLimit) {
  // Unconstrained variables with different initial ranges and objectives
  // (deferring 0-crossing fixes any unconstrained variable containing 0 to 0):
  //   x0 in [-100, 100], obj = 0  -> UB deferred at 0, then LB raised to 0 ->
  //   0. x1 in [5, 100],    obj = 0  -> UB lowered toward 0 to 5, stays [5, 5].
  //   x2 in [30, 100],   obj = 0  -> UB lowered toward 0 to 30, stays [30, 30].
  //   x3 in [-100, -30], obj = 0  -> LB raised toward 0 to -30, stays -30.
  //   x4 in [-100, 10],  obj = 0  -> LB deferred at 0, then UB lowered to 0 ->
  //   0. x5 in [-100, 100], obj = 2  -> uncapped favorable direction -> -100.
  //   x6 in [-100, 100], obj = -3 -> uncapped favorable direction -> +100.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -100 upper_bound: 100 objective_coefficient: 0 }
      variable { lower_bound: 5 upper_bound: 100 objective_coefficient: 0 }
      variable { lower_bound: 30 upper_bound: 100 objective_coefficient: 0 }
      variable { lower_bound: -100 upper_bound: -30 objective_coefficient: 0 }
      variable { lower_bound: -100 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: -100 upper_bound: 100 objective_coefficient: 2 }
      variable { lower_bound: -100 upper_bound: 100 objective_coefficient: -3 }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(
            model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
            PrimalDualParams(/*non_objective_var_tightening_limit=*/25.0)),
        MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, 5.0, 30.0, -30.0, 0.0, -100.0, 100.0));
    EXPECT_THAT(ubs, ElementsAre(0.0, 5.0, 30.0, -30.0, 0.0, -100.0, 100.0));
  }

  // One-sided constraints blocking movement in one direction verify both
  // +limit (pushing LB across 0) and -limit (pushing UB across 0):
  //   y (var 0) in [0, 10], pinned with z (var 1) in [0, 10] via y + z == 10.
  //   x_up   (var 2) in [-100, 100], obj = 0, x_up + 10*y >= 100:
  //     primal LB = 0, dual UB barrier = 100; dual LB pushes across 0 to +25.
  //   x_down (var 3) in [-100, 100], obj = 0, x_down + 10*y <= 0:
  //     primal UB = 0, dual LB barrier = -100; dual UB pushes across 0 to -25.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: -100 upper_bound: 100 objective_coefficient: 0 }
      variable { lower_bound: -100 upper_bound: 100 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: 10
      }
      constraint {
        var_index: [ 2, 0 ]
        coefficient: [ 1, 10 ]
        lower_bound: 100
        upper_bound: inf
      }
      constraint {
        var_index: [ 3, 0 ]
        coefficient: [ 1, 10 ]
        lower_bound: -inf
        upper_bound: 0
      }
    )pb"));

    // Baseline with non_objective_var_tightening_limit = 0: stops at 0.
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/0.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0, -100.0));
      EXPECT_THAT(ubs, ElementsAre(10.0, 10.0, 100.0, 0.0));
    }
    // With non_objective_var_tightening_limit = 25: crosses 0 in both signs.
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/25.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 25.0, -100.0));
      EXPECT_THAT(ubs, ElementsAre(10.0, 10.0, 100.0, -25.0));
    }
  }
}

TEST(ExactBoundPropagatorTest,
     DualNonObjectiveLimitCascadesAcrossInfiniteBoundsAndWatchers) {
  // 1) Free non-objective variable x0 in [-inf, +inf] with x0 + x1 >= 10,
  //    x0 <= 7, and x1 in [0, 100] (obj = +1):
  //    With limit = 0:  x0 stops at [0, 7], x1 tightens to [3, 10].
  //    With limit = 20: x0's LB barrier (7) stops x0 before 20, fixing x0 = 7,
  //                     which relaxes x1's UB barrier to 10 - 7 = 3 -> x1 = 3.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -inf upper_bound: inf objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 1 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: inf
      }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 7
      }
    )pb"));

    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/0.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 3.0));
      EXPECT_THAT(ubs, ElementsAre(7.0, 10.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/20.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(7.0, 3.0));
      EXPECT_THAT(ubs, ElementsAre(7.0, 3.0));
    }
  }

  // 2) Constraint c0 (x0 + y <= 10) is only dual-useful on Side::kRhs because
  //    x0 (obj = 0, initial lb = 0) has non_objective_var_tightening_limit > 0
  //    (y has obj = +1 so its maximum_dual_lb_ is -inf). Initially c0 blocks x0
  //    at lb_barrier = 10 - 10 = 0. When primal propagation on c1 (y <= 3)
  //    lowers ub(y) -> 3, c0 wakes x0's LB watcher (lb_barrier = 7, deferred at
  //    0 while c3 lowers ub(x0) -> 3), then flushing deferred dual bounds fixes
  //    x0 -> [3, 3] (whereas with limit = 0, x0 stays [0, 3]).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: -inf
        upper_bound: 10
      }
      constraint {
        var_index: [ 1 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 3
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: inf
      }
      constraint {
        var_index: [ 0, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: inf
      }
      constraint {
        var_index: [ 2, 3 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: 10
      }
    )pb"));

    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/0.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 7.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(3.0, 3.0, 10.0, 3.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/20.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(3.0, 0.0, 7.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(3.0, 3.0, 10.0, 3.0));
    }
  }
}

TEST(ExactBoundPropagatorTest,
     DualNonObjectiveLimitIntegerRoundingEnforcementsAndPropagationLimit) {
  // 1) Fractional non_objective_var_tightening_limit = 2.5 on integer vars:
  //    y in [0, 1] pinned with z via y + z == 1.
  //    x0 in [-10, 10] blocked from decreasing by x0 + 10*y >= 10 -> primal LB
  //      = 0, dual LB = floor(2.5) = 2 -> [2, 10].
  //    x1 in [-10, 10] blocked from increasing by x1 + 10*y <= 0 -> primal UB
  //      = 0, dual UB = ceil(-2.5) = -2 -> [-10, -2].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: -10
        upper_bound: 10
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: -10
        upper_bound: 10
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 0, 2 ]
        coefficient: [ 1, 10 ]
        lower_bound: 10
        upper_bound: inf
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 10 ]
        lower_bound: -inf
        upper_bound: 0
      }
      constraint {
        var_index: [ 2, 3 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                           PrimalDualParams(
                               /*non_objective_var_tightening_limit=*/2.5)),
        MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(2.0, -10.0, 0.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(10.0, -2.0, 1.0, 1.0));
  }

  // 2) Enforcement variables with obj = 0:
  //    e0 in [0, 5] enforces e0 == 3 => x2 >= 0 (interior enforcement value):
  //      LB is clamped at 3 - 1 = 2 and UB at 3 + 1 = 4, so with limit = 0 it
  //      tightens to [0, 4] and with limit = 10 to [2, 4].
  //    e1 in [0, 5] enforces e1 == 0 => x2 >= 0 (at lower bound):
  //      UB is clamped at 0 + 1 = 1 and LB is unclamped, so with limit = 0 it
  //      tightens to [0, 1] and with limit = 10 it fixes to [1, 1] (UB moves
  //      toward 0 first to 1, then LB catches up to 1).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 0
        upper_bound: 5
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 5
        objective_coefficient: 0
        is_integer: true
      }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      general_constraint {
        indicator_constraint {
          var_index: 0
          var_value: 3
          constraint {
            var_index: [ 2 ]
            coefficient: [ 1 ]
            lower_bound: 0
            upper_bound: inf
          }
        }
      }
      general_constraint {
        indicator_constraint {
          var_index: 1
          var_value: 0
          constraint {
            var_index: [ 2 ]
            coefficient: [ 1 ]
            lower_bound: 0
            upper_bound: inf
          }
        }
      }
    )pb"));
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/0.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(4.0, 1.0, 0.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/10.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(2.0, 1.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(4.0, 1.0, 0.0));
    }
  }

  // 3) Interaction with propagation_update_threshold:
  //    non_objective_var_tightening_limit = 2.0,
  //    propagation_update_threshold = 3.0.
  //    x0 in [0, 10]: max_lb = 2 <= 0 + 3 (LB skipped), min_ub = 0 < 10 - 3
  //      (UB tightened to 0) -> [0, 0].
  //    x1 in [-1, 1]: both LB (1 <= -1 + 3) and UB (-1 >= 1 - 3) skipped ->
  //      [-1, 1].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: -1 upper_bound: 1 objective_coefficient: 0 }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                           PrimalDualParams(
                               /*non_objective_var_tightening_limit=*/2.0,
                               /*propagation_update_threshold=*/3.0)),
        MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, -1.0));
    EXPECT_THAT(ubs, ElementsAre(0.0, 1.0));
  }
}

TEST(ExactBoundPropagatorTest,
     DualDeferringFavorsZeroAndIntegerBoundsAndFlushes) {
  // 1) Deferring 0-crossing:
  //    x0 in [-10, 10] unconstrained fixes to [0, 0].
  //    x1 in [-10, 10] blocked on UB by x1 + 10*y >= 10 (y in [0, 1] pinned via
  //    y + z == 1) stops at lb = 0 while constraints remain queued
  //    (max_iterations = 1) and flushes to [5, 10] once the queue empties.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 10 ]
        lower_bound: 10
        upper_bound: inf
      }
      constraint {
        var_index: [ 2, 3 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    {
      auto [lbs, ubs] = ExtractBounds(model);
      BoundPropagatorParameters params = PrimalDualParams(
          /*non_objective_var_tightening_limit=*/5.0);
      params.max_iterations = 1;
      EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), params),
                MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(0.0, 10.0, 1.0, 1.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/5.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.0, 5.0, 0.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(0.0, 10.0, 1.0, 1.0));
    }
  }

  // 2) Deferring non-integer crossing favors fixing continuous variables to an
  //    integer: x0 in [0.5, 4.5] with dual LB barrier 3.5 (x0 + y <= 4.5) and
  //    dual UB barrier 2.5 (x0 + y >= 2.5), where y in [0, 1] is pinned via
  //    y + z == 1. UB defers 2.5 at ceil(2.5) = 3, then LB raises to 3 -> [3,
  //    3] instead of [2.5, 2.5] or [3.5, 3.5].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0.5 upper_bound: 4.5 objective_coefficient: 0 }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 2.5
        upper_bound: 4.5
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                           PrimalDualParams(
                               /*non_objective_var_tightening_limit=*/10.0)),
        MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(3.0, 0.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(3.0, 1.0, 1.0));
  }

  // 3) Deferred non-integer bound flushes when no integer fixes the variable:
  //    x0 in [0.5, 4.5] with c0: x0 + y >= 1.5 (dual UB barrier = 1.5) and
  //    c1: x0 + 2*y <= 2.5 (primal UB = 2.5, dual LB barrier = 0.5), where
  //    y in [0, 1] is pinned via y + z == 1. During initial dual pass UB defers
  //    1.5 at ceil(1.5) = 2 (observed while constraints remain queued with
  //    max_iterations = 1); once the queue empties, flushing applies ub = 1.5
  //    -> [0.5, 1.5].
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0.5 upper_bound: 4.5 objective_coefficient: 0 }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1.5
        upper_bound: inf
      }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 2 ]
        lower_bound: -inf
        upper_bound: 2.5
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    {
      auto [lbs, ubs] = ExtractBounds(model);
      BoundPropagatorParameters params = PrimalDualParams(
          /*non_objective_var_tightening_limit=*/10.0);
      params.max_iterations = 1;
      EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), params),
                MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.5, 0.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(2.0, 1.0, 1.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(
          RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                             PrimalDualParams(
                                 /*non_objective_var_tightening_limit=*/10.0)),
          MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(0.5, 0.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(1.5, 1.0, 1.0));
    }
  }
}

TEST(ExactBoundPropagatorTest, DualBarriersAllFourSignCombinations) {
  // Variables y0 (var 0) and y1 (var 1) are pinned to [1, 2] by y0 + y1 == 3.
  // Test x2 (obj = -1, wants to increase):
  //   c1 (+coeff, rhs):  2*x2 + y0 <= 10 -> x2 <= (10 - 2)/2 = 4.0
  //   c2 (-coeff, lhs): -2*x2 + y0 >= -9 -> -2*x2 >= -9 - 1 = -10 -> x2 <= 5.0
  //   Tightest LB barrier for x2 is 4.0.
  // Test x3 (obj = +1, wants to decrease):
  //   c3 (+coeff, lhs):  2*x3 + y0 >= 7  -> x3 >= (7 - 1)/2 = 3.0
  //   c4 (-coeff, rhs): -2*x3 + y0 <= -2 -> -2*x3 <= -2 - 2 = -4 -> x3 >= 2.0
  //   Tightest UB barrier for x3 is 3.0.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 1 upper_bound: 2 objective_coefficient: 0 }
    variable { lower_bound: 1 upper_bound: 2 objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 20 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 20 objective_coefficient: 1 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: 3
      upper_bound: 3
    }
    constraint {
      var_index: [ 2, 0 ]
      coefficient: [ 2, 1 ]
      lower_bound: -inf
      upper_bound: 10
    }
    constraint {
      var_index: [ 2, 0 ]
      coefficient: [ -2, 1 ]
      lower_bound: -9
      upper_bound: inf
    }
    constraint {
      var_index: [ 3, 0 ]
      coefficient: [ 2, 1 ]
      lower_bound: 7
      upper_bound: inf
    }
    constraint {
      var_index: [ 3, 0 ]
      coefficient: [ -2, 1 ]
      lower_bound: -inf
      upper_bound: -2
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  // Primal on c1: 2*x2 <= 10 - 1 = 9 -> x2 <= 4.5.
  // Dual on x2: LB raised to min(4.0, 5.0) = 4.0.
  // Primal on c3: 2*x3 >= 7 - 2 = 5 -> x3 >= 2.5.
  // Dual on x3: UB lowered to max(3.0, 2.0) = 3.0.
  EXPECT_THAT(lbs, ElementsAre(1.0, 1.0, 4.0, 2.5));
  EXPECT_THAT(ubs, ElementsAre(2.0, 2.0, 4.5, 3.0));
}

TEST(ExactBoundPropagatorTest,
     DualPriorityQueueRefreshesMultipleConstraintsWithDifferentCoeffs) {
  // Variable x (var 0) in [0, 100], obj = -1 (wants to increase LB).
  // Variable y (var 1) in [0, 10], obj = 0 (pushed down to 0 by dual).
  // Variable z (var 2) in [0, 1], pinned by z + w == 1 (w = var 3).
  // Four constraints on x with different coefficients and signs:
  //   c0:  2*x + 2*y <= 22   -> lb_barrier: 1.0 -> 11.0 when y -> 0
  //   c1: -3*x - 3*y >= -42  -> lb_barrier: 4.0 -> 14.0 when y -> 0
  //   c2:  5*x + 5*y <= 55   -> lb_barrier: 1.0 (ties c0) -> 11.0 when y -> 0
  //   c3:  4*x + 4*z <= 40   -> constant lb_barrier: (40 - 4)/4 = 9.0,
  //                             primal UB: 40/4 = 10.0.
  // When y drops 10 -> 0, the priority queue must pop and recompute c2 (coeff
  // 5), c0 (coeff 2), c1 (coeff -3), and stop at c3 (coeff 4, lb = 9.0).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 1 objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 1 objective_coefficient: 0 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 2, 2 ]
      lower_bound: -inf
      upper_bound: 22
    }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ -3, -3 ]
      lower_bound: -42
      upper_bound: inf
    }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 5, 5 ]
      lower_bound: -inf
      upper_bound: 55
    }
    constraint {
      var_index: [ 0, 2 ]
      coefficient: [ 4, 4 ]
      lower_bound: -inf
      upper_bound: 40
    }
    constraint {
      var_index: [ 2, 3 ]
      coefficient: [ 1, 1 ]
      lower_bound: 1
      upper_bound: 1
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(lbs[0], 9.0);
  EXPECT_EQ(ubs[0], 10.0);
  EXPECT_EQ(lbs[1], 0.0);
  EXPECT_EQ(ubs[1], 0.0);
}

TEST(ExactBoundPropagatorTest, DualCascadesWithPrimalAcrossInfiniteBounds) {
  // x0 in [0, +inf], obj = -1 (wants to increase up to limit=50)
  // x1 in [0, +inf], obj = 0  (dual fixes to 0)
  // x2 in [0, +inf], obj = 0  (coupled to x0 via one-sided c1)
  // x3 in [0, 100],  obj = +1 (wants to decrease, coupled to x2 via c2)
  // c0: x0 + x1 <= 20  (starts with 2 infinite ub terms! Dual fixes x1 -> 0,
  //                     dropping num_infinite_term_ub_[0] from 2 to 1 and
  //                     freeing x0's dual LB barrier to 20; primal gives
  //                     x0 <= 20, fixing x0 = 20!)
  // c1: x0 + x2 >= 25  (one-sided: doesn't block x0 increasing. Once x0 = 20,
  //                     primal gives x2 >= 5 and dual UB barrier on x2 relaxes
  //                     from 25 - 0 = 25 down to 25 - 20 = 5, fixing x2 = 5!)
  // c2: x3 - x2 >= 0   (once x2 = 5, primal gives x3 >= 5 and dual UB barrier
  //                     on x3 relaxes from +inf down to ub(x2) = 5, fixing
  //                     x3 = 5!)
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 1 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: -inf
      upper_bound: 20
    }
    constraint {
      var_index: [ 0, 2 ]
      coefficient: [ 1, 1 ]
      lower_bound: 25
      upper_bound: inf
    }
    constraint {
      var_index: [ 3, 2 ]
      coefficient: [ 1, -1 ]
      lower_bound: 0
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(20.0, 0.0, 5.0, 5.0));
  EXPECT_THAT(ubs, ElementsAre(20.0, 0.0, 5.0, 5.0));
}

TEST(ExactBoundPropagatorTest, DualEqualityBlocksIndependentMovement) {
  // With x0 + x1 == 25, x0 in [0, 20] (obj = -1) and x1 in [0, +inf] (obj = 0):
  // Primal deduces x1 in [5, 25], and the equality blocks x0 from increasing
  // independently (25 - ub(x1) = 0) and blocks x1 from decreasing independently
  // (25 - lb(x0) = 25).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 20 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 0 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: 25
      upper_bound: 25
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(0.0, 5.0));
  EXPECT_THAT(ubs, ElementsAre(20.0, 25.0));
}

TEST(ExactBoundPropagatorTest, DualIntegerRoundingIsConservative) {
  // Lower bound barrier case:
  //   x integer in [0, 10], obj = -1 (wants to maximize x)
  //   y integer in [0, 1], obj = -100, pinned with z in [0, 1]: y + z == 1
  //   c0: 2*x + 2*y <= 7
  //   Primal on x: 2*x <= 7 -> x <= 3.
  //   Dual LB barrier on x: (7 - 2*1) / 2 = 2.5.
  //   Must round DOWN to floor(2.5) = 2 (NOT ceil(2.5) = 3, which would cut off
  //   the optimal solution x = 2, y = 1!).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 0
        upper_bound: 10
        objective_coefficient: -1
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: -100
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 2, 2 ]
        lower_bound: -inf
        upper_bound: 7
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 2.0);
    EXPECT_EQ(ubs[0], 3.0);
  }
  // Upper bound barrier case:
  //   x integer in [0, 10], obj = +1 (wants to minimize x)
  //   y integer in [0, 1], pinned with z: y + z == 1
  //   c0: 2*x + 2*y >= 7
  //   Primal on x: 2*x >= 5 -> x >= 3.
  //   Dual UB barrier on x: (7 - 2*0) / 2 = 3.5.
  //   Must round UP to ceil(3.5) = 4 (NOT floor(3.5) = 3, which would cut off
  //   feasible solution x = 4, y = 0!).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 0
        upper_bound: 10
        objective_coefficient: 1
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 1
        objective_coefficient: 0
        is_integer: true
      }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 2, 2 ]
        lower_bound: 7
        upper_bound: inf
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: 1
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 3.0);
    EXPECT_EQ(ubs[0], 4.0);
  }
}

TEST(ExactBoundPropagatorTest, DualDoesNotFalseInfeasibleWhenPrimalCrosses) {
  // x in [-10, 10], obj = +1 -> minimum_dual_ub_ = -10.
  // y in [0, 10], obj = 0 -> dual pushes y down to 0, then primal pushes x >=
  // 5 via x + y >= 5 (after y drops to 0).
  // Meanwhile x's dual UB barrier from x + y >= 5 starts at 5 and stays 5, and
  // let c1 be x >= 8 so primal pushes lb(x) = 8 ABOVE the dual barrier 5 (and
  // above minimum_dual_ub_ = -10)! Dual must clamp ub to lb = 8 and succeed.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
    variable { lower_bound: -10 upper_bound: 10 objective_coefficient: -1 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: 5
      upper_bound: inf
    }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: 8
      upper_bound: inf
    }
    constraint {
      var_index: [ 2 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: -8
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  // x0: primal lb=8, dual clamps UB to 8 -> [8, 8].
  // x1: dual fixes to [0, 0].
  // x2: primal ub=-8, dual LB limit=10 clamped to -8 -> [-8, -8].
  EXPECT_THAT(lbs, ElementsAre(8.0, 0.0, -8.0));
  EXPECT_THAT(ubs, ElementsAre(8.0, 0.0, -8.0));
}

TEST(ExactBoundPropagatorTest, DualHandlesEnforcedConstraintsSoundly) {
  // e0 in [0, 1], obj = -1, enforces e0 == 1 => x2 + x3 <= 6.
  //   Moving e0 up toward 1 activates the constraint -> e0 must stay [0, 1]!
  // e1 in [0, 1], obj = -1, enforces e1 == 0 => x2 >= 0.
  //   Moving e1 up from 0 to 1 ONLY deactivates the constraint -> e1 CAN fix
  //   to 1!
  // x2 in [0, 10], obj = -1: appears in enforced constraint x2 + x3 <= 6.
  //   x3 in [0, 4], obj = 0 (not blocked -> dual fixes x3 to 0!).
  //   Initially x2's LB barrier from enforced constraint is 6 - 4 = 2.
  //   After x3 -> 0, enforced constraint relaxes -> x2's LB barrier rises to 6!
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable {
      lower_bound: 0
      upper_bound: 1
      objective_coefficient: -1
      is_integer: true
    }
    variable {
      lower_bound: 0
      upper_bound: 1
      objective_coefficient: -1
      is_integer: true
    }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 4 objective_coefficient: 0 }
    general_constraint {
      indicator_constraint {
        var_index: 0
        var_value: 1
        constraint {
          var_index: [ 2, 3 ]
          coefficient: [ 1, 1 ]
          lower_bound: -inf
          upper_bound: 6
        }
      }
    }
    general_constraint {
      indicator_constraint {
        var_index: 1
        var_value: 0
        constraint {
          var_index: [ 2 ]
          coefficient: [ 1 ]
          lower_bound: 0
          upper_bound: inf
        }
      }
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(0.0, 1.0, 6.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(1.0, 1.0, 10.0, 0.0));
}

TEST(ExactBoundPropagatorTest, DualConstraintToleranceOnlyAffectsPrimal) {
  // x0 in [0, 10], obj = -1, x0 <= 6 -> with constraint_tolerance = 1.0:
  //   primal: x0 <= 6 + 1 = 7
  //   dual:   x0 >= 6 (constraint_tolerance is primal-only)
  // x1 in [0, 10], obj = +1, x1 >= 4 -> with constraint_tolerance = 1.0:
  //   primal: x1 >= 4 - 1 = 3
  //   dual:   x1 <= 4 (constraint_tolerance is primal-only)
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 6
    }
    constraint {
      var_index: [ 1 ]
      coefficient: [ 1 ]
      lower_bound: 4
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams(
                                   /*non_objective_var_tightening_limit=*/0.0,
                                   /*propagation_update_threshold=*/0.0,
                                   /*safety_margin=*/1.0)),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(6.0, 3.0));
  EXPECT_THAT(ubs, ElementsAre(7.0, 4.0));
}

TEST(ExactBoundPropagatorTest, DualMaximizeObjectiveHandledViaWrapper) {
  // Maximize x0 subject to x0 <= 7 (x0 in [0, 20]): wrapper negates obj to -1,
  // so dual raises LB to 7 and primal lowers UB to 7.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    maximize: true
    variable { lower_bound: 0 upper_bound: 20 objective_coefficient: 1 }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 7
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(7.0));
  EXPECT_THAT(ubs, ElementsAre(7.0));
}

TEST(ExactBoundPropagatorTest, DualExactPrecisionDoesNotCrossTightBarrier) {
  // x integer in [0, 10], obj = -1 (wants to maximize x).
  // Enforced constraint: 1e16 * y0 - 1e16 * y1 + x <= nextafter(3.0, 0.0)
  // with y0 = y1 = 1. The exact barrier is strictly below 3.0, so integer dual
  // LB must floor to 2 (not 3).
  MPModelProto proto;
  auto* x = proto.add_variable();
  x->set_lower_bound(0.0);
  x->set_upper_bound(10.0);
  x->set_objective_coefficient(-1.0);
  x->set_is_integer(true);
  auto* y0 = proto.add_variable();
  y0->set_lower_bound(1.0);
  y0->set_upper_bound(1.0);
  auto* y1 = proto.add_variable();
  y1->set_lower_bound(1.0);
  y1->set_upper_bound(1.0);
  // Make constraint enforced so primal does not also clamp ub(x) to 2.
  auto* e = proto.add_variable();
  e->set_lower_bound(0.0);
  e->set_upper_bound(1.0);
  e->set_is_integer(true);

  auto* ind = proto.add_general_constraint()->mutable_indicator_constraint();
  ind->set_var_index(3);
  ind->set_var_value(1);
  auto* ct = ind->mutable_constraint();
  ct->add_var_index(1);
  ct->add_coefficient(1e16);
  ct->add_var_index(2);
  ct->add_coefficient(-1e16);
  ct->add_var_index(0);
  ct->add_coefficient(1.0);
  ct->set_lower_bound(-kInf);
  ct->set_upper_bound(std::nextafter(3.0, 0.0));

  const MipModelProtoWrapper model(std::move(proto));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams()),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(lbs[0], 2.0);
  EXPECT_EQ(ubs[0], 10.0);
}

TEST(ExactBoundPropagatorTest,
     DualPessimisticBarrierRefinementRespectsOtherBarriers) {
  // 1) Cancellation causes c0's pessimistic barrier (~-32668) to sit below
  //    c1's exact barrier (6), even though c0's exact barrier is 100. Refining
  //    c0 must re-insert it into the heap so c1 (6) still blocks x from jumping
  //    to 100.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: -1e10
        upper_bound: 1e10
        objective_coefficient: -1
      }
      variable { lower_bound: 0 upper_bound: 1e20 objective_coefficient: 0 }
      variable {
        lower_bound: -1e20
        upper_bound: -1e20
        objective_coefficient: 0
      }
      constraint {
        var_index: [ 0, 1, 2 ]
        coefficient: [ 1, 1, 1 ]
        lower_bound: -inf
        upper_bound: 100
      }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 6
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 6.0);
    EXPECT_EQ(ubs[0], 6.0);
  }
  // 2) In the initial dual pass, tightening x0 (10 -> 0) relaxes c0's exact
  //    barrier on x1 from 5 to 15 while c0 still sits on top of x1's heap
  //    ahead of c1 (6). Re-inserting c0 after exact refinement must stop x1 at
  //    c1 (6), not jump to 10.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: -inf
        upper_bound: 15
      }
      constraint {
        var_index: [ 1 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 6
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, 6.0));
    EXPECT_THAT(ubs, ElementsAre(0.0, 6.0));
  }
  // 3) In the initial dual pass, raising var_lbs_[x] (-10 -> -2) right before
  //    computing x's upper barrier on c1 (x + z >= 5) must use x's updated
  //    lower bound, keeping ub(x) = 5 (preserving feasible x = 5, y = 7, z = 0)
  //    rather than corrupting ub(x) to -2.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -10 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      variable { lower_bound: 0 upper_bound: 1 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ -1, 1 ]
        lower_bound: 2
        upper_bound: inf
      }
      constraint {
        var_index: [ 0, 2 ]
        coefficient: [ 1, 1 ]
        lower_bound: 5
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(4.0, 6.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(5.0, 7.0, 1.0));
  }
}

TEST(ExactBoundPropagatorTest, TimeLimitAlreadyExpiredStopsImmediately) {
  // Without a time limit, x <= 2 and x >= 5 would prove infeasibility.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 2
    }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: 5
      upper_bound: inf
    }
  )pb"));

  // Expired via deterministic time.
  {
    auto [lbs, ubs] = ExtractBounds(model);
    std::unique_ptr<TimeLimit> limit = TimeLimit::FromDeterministicTime(0.0);
    limit->AdvanceDeterministicTime(1.0);
    ASSERT_TRUE(limit->LimitReached());

    EXPECT_EQ(
        PropagateExactBounds(model, PrimalDualParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs), -kInf, kInf, limit.get()),
        MipPresolveStatus::kUnchanged);
    EXPECT_THAT(lbs, ElementsAre(0.0));
    EXPECT_THAT(ubs, ElementsAre(10.0));
  }
  // Expired via external Boolean.
  {
    auto [lbs, ubs] = ExtractBounds(model);
    TimeLimit limit;
    std::atomic<bool> stop = true;
    limit.RegisterExternalBooleanAsLimit(&stop);

    EXPECT_EQ(
        PropagateExactBounds(model, PrimalOnlyParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs), -kInf, kInf, &limit),
        MipPresolveStatus::kUnchanged);
    EXPECT_THAT(lbs, ElementsAre(0.0));
    EXPECT_THAT(ubs, ElementsAre(10.0));
  }
}

TEST(ExactBoundPropagatorTest, TimeLimitStopsMidPropagationWithValidBounds) {
  // Slow contraction: x - y <= -1 and y - x <= 0 over [0, 1e9] would otherwise
  // run ~2e9 iterations before detecting infeasibility.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 1e9 }
    variable { lower_bound: 0 upper_bound: 1e9 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: -1
    }
    constraint {
      var_index: [ 1, 0 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  std::unique_ptr<TimeLimit> limit = TimeLimit::FromDeterministicTime(1e-5);

  EXPECT_EQ(PropagateExactBounds(model, PrimalOnlyParams(), absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), -kInf, kInf, limit.get()),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(limit->LimitReached());
  EXPECT_GT(limit->GetElapsedDeterministicTime(), 0.0);
  // Some partial tightening happened before stopping, and bounds remain valid.
  EXPECT_LT(ubs[0], 1e9);
  EXPECT_LT(ubs[1], 1e9);
  EXPECT_LE(lbs[0], ubs[0]);
  EXPECT_LE(lbs[1], ubs[1]);
}

TEST(ExactBoundPropagatorTest, TimeLimitDuringDualBarrierInitRemainsSound) {
  // x in [0, 100], obj = -1 (wants to maximize x).
  // Constraint 0 does not restrict x; constraint 1 (enforced so primal skips
  // it) blocks x <= 5. With a deterministic limit that expires right after
  // constraint 0 during barrier initialization, PropagateBounds must NOT run
  // dual tightening with incomplete barriers (which would unsoundly push lb(x)
  // past 5 to 100!).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 1 is_integer: true }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: 0
      upper_bound: inf
    }
    general_constraint {
      indicator_constraint {
        var_index: 1
        var_value: 1
        constraint {
          var_index: [ 0 ]
          coefficient: [ 1 ]
          lower_bound: -inf
          upper_bound: 5
        }
      }
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  // Constraint 0 has 1 term -> advances dtime by 2 * 1e-8 = 2e-8, hitting a
  // 1e-8 deterministic limit before constraint 1's barrier is built.
  std::unique_ptr<TimeLimit> limit = TimeLimit::FromDeterministicTime(1e-8);

  EXPECT_EQ(PropagateExactBounds(model, PrimalDualParams(), absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), -kInf, kInf, limit.get()),
            MipPresolveStatus::kUnchanged);
  EXPECT_TRUE(limit->LimitReached());
  EXPECT_EQ(lbs[0], 0.0);
  EXPECT_EQ(ubs[0], 100.0);
}

TEST(ExactBoundPropagatorTest, TimeLimitInfiniteCompletesAndAdvancesDtime) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: -inf
      upper_bound: 6
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  std::unique_ptr<TimeLimit> limit = TimeLimit::Infinite();

  EXPECT_EQ(PropagateExactBounds(model, PrimalDualParams(), absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), -kInf, kInf, limit.get()),
            MipPresolveStatus::kReduced);
  EXPECT_FALSE(limit->LimitReached());
  EXPECT_GT(limit->GetElapsedDeterministicTime(), 0.0);
  EXPECT_THAT(lbs, ElementsAre(6.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(6.0, 0.0));
}

TEST(ExactBoundPropagatorTest, MaxIterationsLimitsConstraintPropagations) {
  // Contraction pair: c0: x - y <= -1, c1: y - x <= 0 over [0, 100].
  // Queue pops alternate c0 (ub(x) -= 1, lb(y) += 1) and
  // c1 (ub(y) -= 1, lb(x) += 1):
  //   0 iters -> lbs={0, 0}, ubs={100, 100}
  //   1 iter  -> lbs={0, 1}, ubs={ 99, 100}
  //   2 iters -> lbs={1, 1}, ubs={ 99,  99}
  //   6 iters -> lbs={3, 3}, ubs={ 97,  97}
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 100 }
    variable { lower_bound: 0 upper_bound: 100 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: -1
    }
    constraint {
      var_index: [ 1, 0 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
  )pb"));

  struct ExpectedBounds {
    uint64_t max_iters;
    std::vector<double> expected_lbs;
    std::vector<double> expected_ubs;
  };
  for (const ExpectedBounds& tc : std::vector<ExpectedBounds>{
           {1, {0.0, 1.0}, {99.0, 100.0}},
           {2, {1.0, 1.0}, {99.0, 99.0}},
           {6, {3.0, 3.0}, {97.0, 97.0}},
       }) {
    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params = PrimalOnlyParams();
    params.max_iterations = tc.max_iters;
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kReduced)
        << "max_iterations=" << tc.max_iters;
    EXPECT_EQ(lbs, tc.expected_lbs) << "max_iterations=" << tc.max_iters;
    EXPECT_EQ(ubs, tc.expected_ubs) << "max_iterations=" << tc.max_iters;
  }

  // With enable_dual_reasoning = true and max_iterations = 1, the initial dual
  // pass runs (x1 -> 0, x0 LB -> initial barrier 6 - 4 = 2) and iteration 1
  // runs primal propagation on (c0, kLhs) (x0 UB -> 6), but the queued dual
  // cascade on (c0, kRhs) does not run yet (so x0 stops at [2, 6] instead of
  // [6, 6]).
  {
    const MipModelProtoWrapper dual_model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
      variable { lower_bound: 0 upper_bound: 4 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: -inf
        upper_bound: 6
      }
    )pb"));
    {
      auto [lbs, ubs] = ExtractBounds(dual_model);
      BoundPropagatorParameters params = PrimalDualParams();
      params.max_iterations = 1;
      EXPECT_EQ(RunPropagateBounds(dual_model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), params),
                MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(2.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(6.0, 0.0));
    }
    {
      auto [lbs, ubs] = ExtractBounds(dual_model);
      BoundPropagatorParameters params = PrimalDualParams();
      params.max_iterations = 2;
      EXPECT_EQ(RunPropagateBounds(dual_model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), params),
                MipPresolveStatus::kReduced);
      EXPECT_THAT(lbs, ElementsAre(6.0, 0.0));
      EXPECT_THAT(ubs, ElementsAre(6.0, 0.0));
    }
  }
}

TEST(ExactBoundPropagatorTest,
     ObjectiveBoundsPrimalPropagationWithOffsetAndSigns) {
  // Objective: 10 + 2*x0 - 3*x1 (x2 has coeff 0).
  // x0 in [0, 20], x1 in [0, 10], x2 in [0, 5].
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    objective_offset: 10
    variable { lower_bound: 0 upper_bound: 20 objective_coefficient: 2 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -3 }
    variable { lower_bound: 0 upper_bound: 5 objective_coefficient: 0 }
  )pb"));

  // Upper bound only: 10 + 2*x0 - 3*x1 <= 4 => 2*x0 - 3*x1 <= -6
  //   2*x0 <= -6 + 3*10 = 24 => x0 <= 12
  //   -3*x1 <= -6 - 0 = -6   => x1 >= 2
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/-kInf, /*obj_ub=*/4.0),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, 2.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(12.0, 10.0, 5.0));
  }

  // Lower bound only: 10 + 2*x0 - 3*x1 >= 35 => 2*x0 - 3*x1 >= 25
  //   2*x0 >= 25 + 0 = 25      => x0 >= 12.5
  //   -3*x1 >= 25 - 40 = -15   => x1 <= 5
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/35.0, /*obj_ub=*/kInf),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(12.5, 0.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(20.0, 5.0, 5.0));
  }

  // Both bounds simultaneously tightening x0 from both sides:
  // 14 <= 10 + 2*x0 - 3*x1 <= 16 => 4 <= 2*x0 - 3*x1 <= 6
  //   from >= 4: 2*x0 >= 4 + 0 = 4 => x0 >= 2
  //   from <= 6: 2*x0 <= 6 + 30 = 36 => x0 <= 18
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/14.0, /*obj_ub=*/16.0),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(2.0, 0.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(18.0, 10.0, 5.0));
  }

  // Infeasible objective upper bound (min obj is 10 + 0 - 30 = -20).
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/-kInf, /*obj_ub=*/-21.0),
              MipPresolveStatus::kInfeasible);
  }

  // Infeasible objective lower bound (max obj is 10 + 40 - 0 = 50).
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/51.0, /*obj_ub=*/kInf),
              MipPresolveStatus::kInfeasible);
  }
}

TEST(ExactBoundPropagatorTest,
     ObjectiveBoundsCascadeWithConstraintsAndInfiniteTerms) {
  // obj = x0 + x1, with x0 in [0, +inf], x1 in [0, +inf], x2 in [0, +inf].
  // Initially num_infinite_term_ub_[obj] == 2 (so obj_lb cannot propagate).
  // c0: x0 <= 5 drops num_infinite_term_ub_[obj] from 2 to 1 (x1 still has
  // +inf UB) ->
  //   obj_lb = 8 propagates the single infinite term x1 >= 3 ->
  //   c1: x2 - x1 >= 0 propagates x2 >= 3.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: inf objective_coefficient: 0 }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 1 ]
      lower_bound: -inf
      upper_bound: 5
    }
    constraint {
      var_index: [ 2, 1 ]
      coefficient: [ 1, -1 ]
      lower_bound: 0
      upper_bound: inf
    }
  )pb"));

  // obj_lb only: ub(x1) stays +inf, verifying 2 -> 1 infinite-term activation.
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/8.0, /*obj_ub=*/kInf),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, 3.0, 3.0));
    EXPECT_THAT(ubs, ElementsAre(5.0, kInf, kInf));
  }

  // With obj_ub = 9 as well: obj_ub bounds x1 <= 9 while obj_lb = 8 still
  // deduces x1 >= 3 and cascades x2 >= 3.
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/8.0, /*obj_ub=*/9.0),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0, 3.0, 3.0));
    EXPECT_THAT(ubs, ElementsAre(5.0, 9.0, kInf));
  }
}

TEST(ExactBoundPropagatorTest, ObjectiveBoundsDoNotBlockDualReasoning) {
  // x0 in [0, 10] (obj = 1), x1 in [0, 10] (obj = 1), x2 in [0, 10] (obj = -1),
  // with constraint x1 + x2 == 10 pinning both x1 and x2 in [0, 10].
  // Because the objective constraint (x0 + x1 - x2 >= -5) is skipped by dual
  // reasoning, x0 has no dual barrier and tightens to [0, 0] (instead of being
  // blocked at -5 - (lb(x1) - ub(x2)) = 5).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    constraint {
      var_index: [ 1, 2 ]
      coefficient: [ 1, 1 ]
      lower_bound: 10
      upper_bound: 10
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalDualParams(),
                               /*obj_lb=*/-5.0, /*obj_ub=*/5.0),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(0.0, 10.0, 10.0));
}

TEST(ExactBoundPropagatorTest,
     ObjectiveBoundsWithMaximizeModelAndSafetyMargin) {
  // Maximize 2*x0 + 5 (x0 in [0, 10]): wrapper negates to unscaled minimization
  // objective -2*x0 - 5.
  // Passing obj_lb = -15, obj_ub = -9 imposes -15 <= -2*x0 - 5 <= -9, i.e.
  // x0 in [2, 5]. With safety_margin = 1.0: -16 <= -2*x0 - 5 <= -8 => [1.5,
  // 5.5].
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    maximize: true
    objective_offset: 5
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 2 }
  )pb"));

  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/-15.0, /*obj_ub=*/-9.0),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(2.0));
    EXPECT_THAT(ubs, ElementsAre(5.0));
  }
  {
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(
                  model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                  PrimalOnlyParams(/*propagation_update_threshold=*/0.0,
                                   /*safety_margin=*/1.0),
                  /*obj_lb=*/-15.0, /*obj_ub=*/-9.0),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(1.5));
    EXPECT_THAT(ubs, ElementsAre(5.5));
  }
}

TEST(ExactBoundPropagatorTest,
     ObjectiveBoundsIntegerRoundingAndExactPrecision) {
  // Objective: 1e16 - 1e16*y + x, with y fixed to 1 and integer x in [0, 10].
  // Exact objective equals x despite large cancelling offset/term.
  // Requiring nextafter(2, 3) <= obj <= nextafter(7, 6) must tighten integer x
  // to [3, 6].
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    objective_offset: 1e16
    variable {
      lower_bound: 0
      upper_bound: 10
      objective_coefficient: 1
      is_integer: true
    }
    variable { lower_bound: 1 upper_bound: 1 objective_coefficient: -1e16 }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams(),
                               /*obj_lb=*/std::nextafter(2.0, 3.0),
                               /*obj_ub=*/std::nextafter(7.0, 6.0)),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(3.0, 1.0));
  EXPECT_THAT(ubs, ElementsAre(6.0, 1.0));
}

TEST(ExactBoundPropagatorTest, PrimalIntegerExactQuotientRounding) {
  // In IEEE-754 double, 0.1 > 1/10 so exact 0.5 / 0.1 = 4.9999999999999997...
  // even though 0.5 / 0.1 rounds to 5.0.
  ASSERT_EQ(0.5 / 0.1, 5.0);
  const double two_53 = std::ldexp(1.0, 53);
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 5 is_integer: true }
    variable { lower_bound: 0 upper_bound: 10 is_integer: true }
    variable { lower_bound: -10 upper_bound: 0 is_integer: true }
    variable { lower_bound: 0 upper_bound: 10 is_integer: false }
    variable { lower_bound: 0 upper_bound: inf is_integer: true }
    variable { lower_bound: -inf upper_bound: inf is_integer: true }
    constraint {
      var_index: [ 0 ]
      coefficient: [ 0.1 ]
      lower_bound: -inf
      upper_bound: 0.5
    }
    constraint {
      var_index: [ 1 ]
      coefficient: [ -0.1 ]
      lower_bound: -0.5
      upper_bound: inf
    }
    constraint {
      var_index: [ 2 ]
      coefficient: [ 0.1 ]
      lower_bound: -0.5
      upper_bound: inf
    }
    constraint {
      var_index: [ 3 ]
      coefficient: [ 0.1 ]
      lower_bound: -inf
      upper_bound: 0.5
    }
    constraint {
      var_index: [ 4 ]
      coefficient: [ 3.0 ]
      lower_bound: -inf
      upper_bound: 27021597764222984.0
    }
    constraint {
      var_index: [ 5 ]
      coefficient: [ 3.0 ]
      lower_bound: 27021597764222980.0
      upper_bound: inf
    }
  )pb"));
  // 3 * 2^53 = 27021597764222976.
  ASSERT_EQ(model.constraints(4).upper_bound(), 3.0 * two_53 + 8.0);
  ASSERT_EQ(model.constraints(5).lower_bound(), 3.0 * two_53 + 4.0);
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                               PrimalOnlyParams()),
            MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, -4.0, 0.0, 0.0, two_53 + 2.0));
  EXPECT_THAT(ubs, ElementsAre(4.0, 4.0, 0.0, 5.0, two_53 + 2.0, kInf));
}

TEST(ExactBoundPropagatorTest, DualClampingRoundsNearIntegerContinuousVars) {
  // Continuous variables with `maximum_distance_to_integer < 0.5` must have
  // dual bounds rounded outward to integers so near-integer feasibility is
  // preserved, while default `maximum_distance_to_integer == 0.5` stays exact:
  // - x0 (d = 0.25, obj = +1, x0 in [0, 10], x0 >= 2.3): primal lb = 2.3,
  //   dual ub rounds up to ceil(2.3) = 3.0 (not 2.3).
  // - x1 (d = 0.25, obj = -1, x1 in [0, 10], x1 <= 2.7): primal ub = 2.7,
  //   dual lb rounds down to floor(2.7) = 2.0 (not 2.7).
  // - x2 (d = 0.0, obj = 0, x2 in [0.4, 10], unconstrained): dual ub rounds up
  //   to ceil(0.4) = 1.0, then dual lb raises to floor(1.0) = 1.0, fixing x2 at
  //   the integer 1.0 (not 0.4, which violates d = 0.0).
  // - x3 (d = 0.5, obj = +1, x3 in [0, 10], x3 >= 2.3): dual ub stays 2.3.
  const MipModelProtoWrapper model =
      MipModelProtoWrapper::FromMipModelProto(ParseTestProto(R"pb(
        variables {
          lower_bound: 0
          upper_bound: 10
          objective_coefficient: 1
          maximum_distance_to_integer: 0.25
        }
        variables {
          lower_bound: 0
          upper_bound: 10
          objective_coefficient: -1
          maximum_distance_to_integer: 0.25
        }
        variables {
          lower_bound: 0.4
          upper_bound: 10
          objective_coefficient: 0
          maximum_distance_to_integer: 0.0
        }
        variables {
          lower_bound: 0
          upper_bound: 10
          objective_coefficient: 1
          maximum_distance_to_integer: 0.5
        }
        constraints {
          vars: [ 0 ]
          coeffs: [ 1 ]
          lower_bound: 2.3
        }
        constraints {
          vars: [ 1 ]
          coeffs: [ 1 ]
          upper_bound: 2.7
        }
        constraints {
          vars: [ 3 ]
          coeffs: [ 1 ]
          lower_bound: 2.3
        }
      )pb"));
  auto [lbs, ubs] = ExtractBounds(model);

  EXPECT_EQ(
      RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                         PrimalDualParams(
                             /*non_objective_var_tightening_limit=*/100.0)),
      MipPresolveStatus::kReduced);
  EXPECT_THAT(lbs, ElementsAre(2.3, 2.0, 1.0, 2.3));
  EXPECT_THAT(ubs, ElementsAre(3.0, 2.7, 1.0, 2.3));
}

TEST(ExactBoundPropagatorTest, DetectsEmptyAndAllZeroInfeasibleRows) {
  // Empty row: 0 >= 1.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      constraint { lower_bound: 1.0 upper_bound: inf }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kInfeasible);
  }
  // All-zero row: 0 * x <= -1.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -inf upper_bound: inf }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 0.0 ]
        lower_bound: -inf
        upper_bound: -1.0
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kInfeasible);
  }
  // Empty row within constraint tolerance: 0 >= 0.5 with tol = 0.5 is feasible.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      constraint { lower_bound: 0.5 upper_bound: inf }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params = PrimalOnlyParams();
    params.constraint_tolerance = 0.5;
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kUnchanged);
    params.constraint_tolerance = std::nextafter(0.5, 0.0);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kInfeasible);
  }
  // Enforced empty row: e == 1 => 0 >= 1 is still feasible when e can be 0.
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 1 is_integer: true }
      constraint { lower_bound: 1.0 upper_bound: inf }
    )pb"));
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(1);
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kUnchanged);
  }
  // Constant objective violating obj_ub: offset 5.0 <= 3.0.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      objective_offset: 5.0
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams(),
                                 /*obj_lb=*/-kInf, /*obj_ub=*/3.0),
              MipPresolveStatus::kInfeasible);
  }
}

TEST(ExactBoundPropagatorTest, TighterEnforcementDualClampAndAlwaysEnforced) {
  // Dual clamping stops at `value - 1` (for LB) and `value + 1` (for UB),
  // intersecting multiple enforcement values via `Loosest`.
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 0
        upper_bound: 10
        objective_coefficient: -1
        is_integer: true
      }
      variable {
        lower_bound: 0
        upper_bound: 10
        objective_coefficient: 1
        is_integer: true
      }
      variable { lower_bound: 0 upper_bound: 10 is_integer: true }
      constraint {
        var_index: [ 2 ]
        coefficient: [ 1.0 ]
        lower_bound: 9.0
        upper_bound: inf
      }
      constraint {
        var_index: [ 2 ]
        coefficient: [ 1.0 ]
        lower_bound: 9.0
        upper_bound: inf
      }
    )pb"));
    // v0 enforced at 7 and 5 => LB dual-tightens from 0 up to min(6, 4) = 4.
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(7);
    model.mutable_constraints(1)->add_enforcement_vars(0);
    model.mutable_constraints(1)->add_enforcement_values(5);
    // v1 enforced at 3 and 6 => UB dual-tightens from 10 down to max(4, 7) = 7.
    model.mutable_constraints(0)->add_enforcement_vars(1);
    model.mutable_constraints(0)->add_enforcement_values(3);
    model.mutable_constraints(1)->add_enforcement_vars(1);
    model.mutable_constraints(1)->add_enforcement_values(6);

    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params = PrimalOnlyParams();
    params.enable_dual_reasoning = true;
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 4.0);
    EXPECT_EQ(ubs[0], 10.0);
    EXPECT_EQ(lbs[1], 0.0);
    EXPECT_EQ(ubs[1], 7.0);
  }
  // Int64 boundary enforcement values do not overflow `value +- 1`.
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: -1e20
        upper_bound: 1e20
        objective_coefficient: -1
        is_integer: true
      }
      variable {
        lower_bound: -1e20
        upper_bound: 1e20
        objective_coefficient: 1
        is_integer: true
      }
      constraint { lower_bound: 1.0 upper_bound: inf }
    )pb"));
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(
        std::numeric_limits<int64_t>::min());
    model.mutable_constraints(0)->add_enforcement_vars(1);
    model.mutable_constraints(0)->add_enforcement_values(
        std::numeric_limits<int64_t>::max());
    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params = PrimalOnlyParams();
    params.enable_dual_reasoning = true;
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], std::nextafter(-std::ldexp(1.0, 63), -kInf));
    EXPECT_EQ(ubs[1], std::ldexp(1.0, 63));
  }
  // Enforced row whose enforcement literals are all fixed to their values
  // participates in primal propagation.
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 1 upper_bound: 1 is_integer: true }
      variable { lower_bound: 0 upper_bound: 10 is_integer: true }
      constraint {
        var_index: [ 1 ]
        coefficient: [ 1.0 ]
        lower_bound: 4.0
        upper_bound: 6.0
      }
    )pb"));
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(1);
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalOnlyParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[1], 4.0);
    EXPECT_EQ(ubs[1], 6.0);
  }
}

TEST(ExactBoundPropagatorTest, CanonicalizesNegativeZeroBounds) {
  // Dual tightening with limit = 0.0 computes `-limit = -0.0`; `Loosest()`
  // must canonicalize `-0.0` vs `+0.0` ties to `+0.0`.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                           PrimalDualParams(
                               /*non_objective_var_tightening_limit=*/0.0)),
        MipPresolveStatus::kReduced);
    EXPECT_EQ(ubs[0], 0.0);
    EXPECT_FALSE(std::signbit(ubs[0]));
  }
  // `RoundToTighter<kLower>(-0.5)` and `RoundToLooser<kUpper>(-0.5)` must
  // return `+0.0` rather than `-0.0` (note `std::ceil(-0.5) == -0.0`).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: -10
        upper_bound: 10
        objective_coefficient: 1
        is_integer: true
      }
      variable { lower_bound: -10 upper_bound: 10 is_integer: true }
      variable { lower_bound: 1 upper_bound: 1 }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 2.0 ]
        lower_bound: -1.0
        upper_bound: inf
      }
      constraint {
        var_index: [ 1, 2 ]
        coefficient: [ 1.0, 1.0 ]
        lower_bound: 0.9999999999999999
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(
        RunPropagateBounds(model, absl::MakeSpan(lbs), absl::MakeSpan(ubs),
                           PrimalDualParams(
                               /*non_objective_var_tightening_limit=*/0.0)),
        MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 0.0);
    EXPECT_FALSE(std::signbit(lbs[0]));
    EXPECT_EQ(ubs[0], 0.0);
    EXPECT_FALSE(std::signbit(ubs[0]));
    EXPECT_EQ(lbs[1], 0.0);
    EXPECT_FALSE(std::signbit(lbs[1]));
  }
}

TEST(ExactBoundPropagatorTest, DualDetectsUnblockedImprovingRays) {
  // Continuous variable with `obj < 0`, `ub = +inf`, and only a non-blocking
  // constraint `x + y >= 1` (`y in [-inf, 1]`).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
      variable { lower_bound: -inf upper_bound: 1 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 1
        upper_bound: inf
      }
    )pb"));
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), PrimalDualParams()),
                MipPresolveStatus::kInfeasibleOrUnbounded);
    }
    // With dual reasoning disabled, no ray is reported.
    {
      auto [lbs, ubs] = ExtractBounds(model);
      EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                   absl::MakeSpan(ubs), PrimalOnlyParams()),
                MipPresolveStatus::kUnchanged);
      EXPECT_THAT(lbs, ElementsAre(0.0, -kInf));
      EXPECT_THAT(ubs, ElementsAre(kInf, 1.0));
    }
  }
  // Integer variable with `obj > 0`, `lb = -inf`, and only a non-blocking
  // constraint `-2*x + y >= 0` (decreasing `x` increases `-2*x`).
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: -inf
        upper_bound: 5
        objective_coefficient: 3
        is_integer: true
      }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ -2, 1 ]
        lower_bound: 0
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  // Unblocked ray with large finite starting lower bound.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 200 upper_bound: inf objective_coefficient: -1 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: 10
        upper_bound: inf
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  // Same starting bound with a finite blocking constraint: rules out an
  // unblocked ray and tightens to the constraint barrier.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 200 upper_bound: inf objective_coefficient: -1 }
      variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 0 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, 1 ]
        lower_bound: -inf
        upper_bound: 1000
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 1000.0);
    EXPECT_EQ(ubs[0], 1000.0);
  }
  // Zero-objective unbounded variable is never an improving ray.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: -inf upper_bound: inf objective_coefficient: 0 }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(0.0));
    EXPECT_THAT(ubs, ElementsAre(0.0));
  }
}

TEST(ExactBoundPropagatorTest, DualUnblockedRayEnforcementAndOverflowSafety) {
  // Enforcement value strictly above `lb` blocks an upward ray (`x -> 4`).
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 0
        upper_bound: inf
        objective_coefficient: -1
        is_integer: true
      }
      variable { lower_bound: 0 upper_bound: 10 }
      constraint {
        var_index: [ 1 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 1
      }
    )pb"));
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(5);
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(lbs[0], 4.0);
    EXPECT_EQ(ubs[0], kInf);
  }
  // Enforcement value at or below `lb` cannot be activated by increasing `x`,
  // so `x` still witnesses an unblocked upward ray.
  {
    MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable {
        lower_bound: 5
        upper_bound: inf
        objective_coefficient: -1
        is_integer: true
      }
      variable { lower_bound: 0 upper_bound: 10 }
      constraint {
        var_index: [ 1 ]
        coefficient: [ 1 ]
        lower_bound: -inf
        upper_bound: 1
      }
    )pb"));
    model.mutable_constraints(0)->add_enforcement_vars(0);
    model.mutable_constraints(0)->add_enforcement_values(5);
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kInfeasibleOrUnbounded);
  }
  // Overflow-safe finite constraint `1e-10 * x <= 1e308`: the exact quotient
  // overflows double to `+inf`, yet `x` is bounded (`x <= 1e318`), so dual
  // tightens `x` to `DBL_MAX` and must NOT falsely report
  // `kInfeasibleOrUnbounded`.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1e-10 ]
        lower_bound: -inf
        upper_bound: 1e308
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(std::numeric_limits<double>::max()));
    EXPECT_THAT(ubs, ElementsAre(kInf));
  }
  // Multi-variable finite-barrier unbounded cycle (`x - 2*y <= 1`,
  // `y - 2*x <= 1`) terminates cleanly at `DBL_MAX` and returns `kReduced`
  // without producing an infinite lower bound or false single-variable ray.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
      variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
      constraint {
        var_index: [ 0, 1 ]
        coefficient: [ 1, -2 ]
        lower_bound: -inf
        upper_bound: 1
      }
      constraint {
        var_index: [ 1, 0 ]
        coefficient: [ 1, -2 ]
        lower_bound: -inf
        upper_bound: 1
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), PrimalDualParams()),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(std::numeric_limits<double>::max(),
                                 std::numeric_limits<double>::max()));
    EXPECT_THAT(ubs, ElementsAre(kInf, kInf));
  }
  // Time limit expiring after a non-blocking constraint and before a blocking
  // constraint must return `kUnchanged`, never a false
  // `kInfeasibleOrUnbounded`.
  {
    const MipModelProtoWrapper model(ParseTestProto(R"pb(
      variable { lower_bound: 0 upper_bound: inf objective_coefficient: -1 }
      variable { lower_bound: 0 upper_bound: 1 is_integer: true }
      constraint {
        var_index: [ 0 ]
        coefficient: [ 1 ]
        lower_bound: 0
        upper_bound: inf
      }
      general_constraint {
        indicator_constraint {
          var_index: 1
          var_value: 1
          constraint {
            var_index: [ 0 ]
            coefficient: [ 1 ]
            lower_bound: -inf
            upper_bound: 5
          }
        }
      }
    )pb"));
    auto [lbs, ubs] = ExtractBounds(model);
    std::unique_ptr<TimeLimit> limit = TimeLimit::FromDeterministicTime(1e-8);
    EXPECT_EQ(
        PropagateExactBounds(model, PrimalDualParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs), -kInf, kInf, limit.get()),
        MipPresolveStatus::kUnchanged);
    EXPECT_TRUE(limit->LimitReached());
    EXPECT_EQ(lbs[0], 0.0);
    EXPECT_EQ(ubs[0], kInf);
  }
}

TEST(ExactBoundPropagatorTest,
     IncrementalBoundPropagatorTracksTightenedVariablesAndCascades) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 0 }
    variable { lower_bound: 0 upper_bound: 100 objective_coefficient: 0 }
    constraint {
      var_index: [ 1, 0 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
    constraint {
      var_index: [ 2, 1 ]
      coefficient: [ 1, -2 ]
      lower_bound: -inf
      upper_bound: 0
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  BoundPropagator propagator(model, PrimalOnlyParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs));
  TimeLimit limit;

  propagator.Propagate(-kInf, kInf, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());
  EXPECT_EQ(propagator.applied_obj_lb(), -kInf);
  EXPECT_EQ(propagator.applied_obj_ub(), kInf);

  propagator.Propagate(-kInf, 20.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);
  EXPECT_THAT(propagator.tightened_variables(), UnorderedElementsAre(0, 1, 2));
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(20.0, 20.0, 40.0));
  EXPECT_EQ(propagator.applied_obj_ub(), 20.0);

  // Looser objective bounds are ignored, clear `tightened_variables()`, and
  // report `kUnchanged` for this call.
  propagator.Propagate(-kInf, 25.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());
  EXPECT_EQ(propagator.applied_obj_ub(), 20.0);

  // Tighter lower and upper objective bounds propagate incrementally.
  propagator.Propagate(5.0, 10.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);
  EXPECT_THAT(propagator.tightened_variables(), UnorderedElementsAre(0, 1, 2));
  EXPECT_THAT(lbs, ElementsAre(5.0, 0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(10.0, 10.0, 20.0));
  EXPECT_EQ(propagator.applied_obj_lb(), 5.0);
  EXPECT_EQ(propagator.applied_obj_ub(), 10.0);

  // An expired time limit on a subsequent call resets `status()` to
  // `kUnchanged` (not sticky `kReduced`).
  std::unique_ptr<TimeLimit> expired = TimeLimit::FromDeterministicTime(0.0);
  propagator.Propagate(5.0, 10.0, expired.get());
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());
}

TEST(ExactBoundPropagatorTest,
     IncrementalBoundPropagatorResumesAfterTimeLimit) {
  // Contraction pair: x0 - x1 <= -1, x1 - x0 <= 0 over [0, 100] is infeasible
  // after ~100 propagations.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 100 }
    variable { lower_bound: 0 upper_bound: 100 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: -1
    }
    constraint {
      var_index: [ 1, 0 ]
      coefficient: [ 1, -1 ]
      lower_bound: -inf
      upper_bound: 0
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  BoundPropagator propagator(model, PrimalOnlyParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs));

  // Tight deterministic budget stops mid-propagation with partial bounds.
  std::unique_ptr<TimeLimit> short_limit =
      TimeLimit::FromDeterministicTime(5e-8);
  propagator.Propagate(-kInf, kInf, short_limit.get());
  EXPECT_TRUE(short_limit->LimitReached());
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);
  EXPECT_GT(lbs[1], 0.0);
  EXPECT_LT(ubs[0], 100.0);

  // Resuming with a fresh limit drains the remaining queue to contradiction.
  TimeLimit full_limit;
  propagator.Propagate(-kInf, kInf, &full_limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kInfeasible);

  // Contradiction stays sticky even with an already-expired time limit.
  propagator.Propagate(-kInf, kInf, short_limit.get());
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kInfeasible);
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());
}

TEST(ExactBoundPropagatorTest,
     IncrementalBoundPropagatorDualCascadeAfterInitialPass) {
  // min 10*x0 - x1 + x2 s.t. c0: x0 + x1 <= 10, c1: x0 + x2 >= 10,
  // x0 integer in [0, 10], x1, x2 in [0, 10].
  // Initially c1 blocks dual UB tightening of x0 and x2 at 10, and c0 blocks
  // dual LB tightening of x1 at 0. Once obj_ub = 50 arrives in Call 2, primal
  // propagation on the objective row tightens x0 <= 6 (without primal-
  // tightening x1), which wakes c0's dual watcher and tightens x1's lower bound
  // via dual reasoning even though RunInitialDualPass() is not re-run.
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable {
      lower_bound: 0
      upper_bound: 10
      objective_coefficient: 10
      is_integer: true
    }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: -inf
      upper_bound: 10
    }
    constraint {
      var_index: [ 0, 2 ]
      coefficient: [ 1, 1 ]
      lower_bound: 10
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  BoundPropagator propagator(model, PrimalDualParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs));
  TimeLimit limit;

  // Call 1 finishes the initial dual pass with all variables blocked.
  propagator.Propagate(-kInf, kInf, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(lbs, ElementsAre(0.0, 0.0, 0.0));
  EXPECT_THAT(ubs, ElementsAre(10.0, 10.0, 10.0));
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());

  // Call 2 skips the initial dual pass; primal tightening of x0 wakes c0's dual
  // watcher to raise x1's lower bound (x0 <= 5, x1 >= 5, x2 >= 5).
  propagator.Propagate(-kInf, 50.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);
  EXPECT_EQ(ubs[0], 5.0);
  EXPECT_EQ(lbs[1], 5.0);
  EXPECT_EQ(lbs[2], 5.0);
  EXPECT_THAT(propagator.tightened_variables(), UnorderedElementsAre(0, 1, 2));
}

TEST(ExactBoundPropagatorTest,
     IncrementalBoundPropagatorMultiRowContradictionIsSticky) {
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    variable { lower_bound: 0 upper_bound: 4 objective_coefficient: 0 }
    constraint {
      var_index: [ 0, 1 ]
      coefficient: [ 1, 1 ]
      lower_bound: 10
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  BoundPropagator propagator(model, PrimalOnlyParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs));
  TimeLimit limit;

  propagator.Propagate(-kInf, 7.0, &limit);
  EXPECT_EQ(lbs[0], 6.0);
  EXPECT_EQ(ubs[0], 7.0);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);

  propagator.Propagate(-kInf, 5.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kInfeasible);
  EXPECT_EQ(propagator.applied_obj_ub(), 5.0);

  propagator.Propagate(-kInf, 5.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kInfeasible);
}

TEST(ExactBoundPropagatorTest,
     DualWatcherUnchangedDoesNotSkipLaterWatchersOnSameConstraint) {
  // min 100*x0 - x1 - x2 - x3 + x4 s.t.
  //   c0: x0 + x1 + x2 <= 15   (initially blocks both x1 and x2 for dual LB)
  //   c1: x1 + x3 <= 10        (blocks x1 at lb=0 once c0 loosens, and blocks
  //   x3) c2: x0 + x4 >= 10        (blocks x0 and x4 for dual UB)
  // x0 in [0, 10] integer; x1..x4 in [0, 10].
  // When obj_ub = 70 tightens x0 <= 1 (and cascades to x0 = 0, x4 = 10),
  // c0's dual watchers are revisited. Checking x1 first switches x1's watcher
  // to c1 without tightening x1, which must NOT stop checking x2 (whose LB
  // tightens to 5).
  const MipModelProtoWrapper model(ParseTestProto(R"pb(
    variable {
      lower_bound: 0
      upper_bound: 10
      objective_coefficient: 100
      is_integer: true
    }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: -1 }
    variable { lower_bound: 0 upper_bound: 10 objective_coefficient: 1 }
    constraint {
      var_index: [ 0, 1, 2 ]
      coefficient: [ 1, 1, 1 ]
      lower_bound: -inf
      upper_bound: 15
    }
    constraint {
      var_index: [ 1, 3 ]
      coefficient: [ 1, 1 ]
      lower_bound: -inf
      upper_bound: 10
    }
    constraint {
      var_index: [ 0, 4 ]
      coefficient: [ 1, 1 ]
      lower_bound: 10
      upper_bound: inf
    }
  )pb"));
  auto [lbs, ubs] = ExtractBounds(model);
  BoundPropagator propagator(model, PrimalDualParams(), absl::MakeSpan(lbs),
                             absl::MakeSpan(ubs));
  TimeLimit limit;

  propagator.Propagate(-kInf, kInf, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kUnchanged);
  EXPECT_THAT(propagator.tightened_variables(), IsEmpty());

  propagator.Propagate(-kInf, 70.0, &limit);
  EXPECT_EQ(propagator.status(), MipPresolveStatus::kReduced);
  EXPECT_EQ(ubs[0], 0.0);
  EXPECT_EQ(lbs[1], 0.0);
  EXPECT_EQ(lbs[2], 5.0);
  EXPECT_EQ(lbs[4], 10.0);
}

TEST(ExactBoundPropagatorTest, UsePerConstraintToleranceRelaxesByMaxBudget) {
  // `c0` has a 2.98e-8 residual at `(x=3, y=0)` (exceeding `1e-9` but within
  // `c0.tolerance() = 1e-6`). `c1` and `c2` are empty rows violating their
  // lower and upper bounds by `1e-6` (at the exact `tolerance = 1e-6`
  // boundary, reaching both sides of `PropagateConstraintSide()`'s
  // `only_zero_terms` branch). `c3` has `tolerance = 0.0` and a `5e-10`
  // violation within `constraint_tolerance = 1e-9`.
  const MipModelProtoWrapper model =
      MipModelProtoWrapper::FromMipModelProto(ParseTestProto(R"pb(
        variables { lower_bound: 0 upper_bound: 10 is_integer: true }
        variables { lower_bound: 0 upper_bound: 10 is_integer: true }
        constraints {
          vars: [ 0, 1 ]
          coeffs: [ 100000000.1, 1.0 ]
          lower_bound: 300000000.3
          upper_bound: 300000000.3
          tolerance: 1e-6
        }
        constraints { lower_bound: 1e-6 upper_bound: 1e-6 tolerance: 1e-6 }
        constraints { lower_bound: -1e-6 upper_bound: -1e-6 tolerance: 1e-6 }
        constraints { lower_bound: 5e-10 upper_bound: 5e-10 tolerance: 0.0 }
      )pb"));
  {
    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params =
        PrimalOnlyParams(/*propagation_update_threshold=*/0.0,
                         /*safety_margin=*/1e-9);
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kInfeasible);
  }
  {
    auto [lbs, ubs] = ExtractBounds(model);
    BoundPropagatorParameters params =
        PrimalOnlyParams(/*propagation_update_threshold=*/0.0,
                         /*safety_margin=*/1e-9);
    params.use_per_constraint_tolerance = true;
    EXPECT_EQ(RunPropagateBounds(model, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(lbs, ElementsAre(3.0, 0.0));
    EXPECT_THAT(ubs, ElementsAre(3.0, 0.0));
  }
  // Violations exceeding `std::max(constraint_tolerance, ct.tolerance())` are
  // still proven infeasible, both when `ct.tolerance()` dominates and when
  // `constraint_tolerance` dominates (`tolerance: 0.0`).
  for (const char* over_budget_pb : {
           R"pb(
             variables { lower_bound: 0 upper_bound: 10 is_integer: true }
             constraints { lower_bound: 2e-6 upper_bound: 2e-6 tolerance: 1e-6 }
           )pb",
           R"pb(
             variables { lower_bound: 0 upper_bound: 10 is_integer: true }
             constraints {
               lower_bound: -2e-6
               upper_bound: -2e-6
               tolerance: 1e-6
             }
           )pb",
           R"pb(
             variables { lower_bound: 0 upper_bound: 10 is_integer: true }
             constraints { lower_bound: 2e-9 upper_bound: 2e-9 tolerance: 0.0 }
           )pb",
       }) {
    const MipModelProtoWrapper over_budget =
        MipModelProtoWrapper::FromMipModelProto(ParseTestProto(over_budget_pb));
    auto [lbs, ubs] = ExtractBounds(over_budget);
    BoundPropagatorParameters params =
        PrimalOnlyParams(/*propagation_update_threshold=*/0.0,
                         /*safety_margin=*/1e-9);
    params.use_per_constraint_tolerance = true;
    EXPECT_EQ(RunPropagateBounds(over_budget, absl::MakeSpan(lbs),
                                 absl::MakeSpan(ubs), params),
              MipPresolveStatus::kInfeasible);
  }
}

}  // namespace
}  // namespace operations_research::sat
