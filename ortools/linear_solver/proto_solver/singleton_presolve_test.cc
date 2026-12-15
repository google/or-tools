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

#include "ortools/linear_solver/proto_solver/singleton_presolve.h"

#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/glop/parameters.pb.h"
#include "ortools/glop/preprocessor.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/linear_solver/proto_solver/mip_presolve_status.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/proto_utils.h"
#include "ortools/sat/mip_model.pb.h"
#include "ortools/sat/mp_model_wrapper.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace {

using ::operations_research::glop::ColIndex;
using ::operations_research::glop::GlopParameters;
using ::operations_research::glop::kInfinity;
using ::operations_research::glop::LinearProgram;
using ::operations_research::glop::RowIndex;
using ::testing::ElementsAre;
using ::testing::EqualsProto;

const double kTolerance = 1e-6;

struct MipVarSpec {
  double lb = -kInfinity;
  double ub = kInfinity;
  double cost = 0.0;
  bool is_integer = false;
  double max_dist = 0.5;
};

struct MipRowSpec {
  std::vector<std::pair<int, double>> terms;
  double lb = -kInfinity;
  double ub = kInfinity;
  double tolerance = 0.0;
  std::vector<std::pair<int, int>> enforcement;
};

sat::MipModelProto MakeMipModel(absl::Span<const MipVarSpec> vars,
                                absl::Span<const MipRowSpec> rows,
                                const double default_tol = 0.0,
                                const double offset = 0.0,
                                const double scaling = 1.0) {
  sat::MipModelProto proto;
  if (offset != 0.0) proto.set_objective_offset(offset);
  if (scaling != 1.0) proto.set_objective_scaling(scaling);
  for (const MipVarSpec& v : vars) {
    sat::MipVariableProto* vp = proto.add_variables();
    if (std::isfinite(v.lb)) vp->set_lower_bound(v.lb);
    if (std::isfinite(v.ub)) vp->set_upper_bound(v.ub);
    if (v.cost != 0.0) vp->set_objective_coefficient(v.cost);
    if (v.is_integer) vp->set_is_integer(true);
    if (v.max_dist != 0.5) vp->set_maximum_distance_to_integer(v.max_dist);
  }
  for (const MipRowSpec& r : rows) {
    sat::EnforcedLinearConstraintProto* ct = proto.add_constraints();
    for (const auto& [var, coeff] : r.terms) {
      ct->add_vars(var);
      ct->add_coeffs(coeff);
    }
    if (std::isfinite(r.lb)) ct->set_lower_bound(r.lb);
    if (std::isfinite(r.ub)) ct->set_upper_bound(r.ub);
    const double tol = r.tolerance != 0.0 ? r.tolerance : default_tol;
    if (tol != 0.0) ct->set_tolerance(tol);
    for (const auto& [ev, val] : r.enforcement) {
      ct->add_enforcement_vars(ev);
      ct->add_enforcement_values(val);
    }
  }
  return proto;
}

sat::MPModelProtoWrapper MakeWrapper(const sat::MipModelProto& model) {
  return sat::MPModelProtoWrapper::FromMipModelProto(model);
}

// Runs `PresolveSingletons()` with a zero objective budget on a model where no
// column substitution applies, and checks that its postsolve is empty.
MipPresolveStatus PresolveSingletonsWithoutSubstitutions(
    sat::MPModelProtoWrapper* model) {
  SingletonColumnsPostsolve postsolve;
  const MipPresolveStatus status =
      PresolveSingletons(model, /*logger=*/nullptr, &postsolve,
                         /*max_objective_error=*/0.0);
  EXPECT_TRUE(postsolve.empty());
  return status;
}

// Evaluates `offset + sum_j c_j * x_j` in exact `TightSum` arithmetic.
TightSum InnerObjective(const sat::MipModelProto& model,
                        absl::Span<const double> x) {
  CHECK_EQ(x.size(), model.variables_size());
  TightSum inner;
  inner.Add(model.objective_offset());
  for (int j = 0; j < model.variables_size(); ++j) {
    inner.AddProd(model.variables(j).objective_coefficient(), x[j]);
  }
  return inner;
}

// Evaluates `(offset + sum_j c_j * x_j) * scaling` in exact `TightSum`
// arithmetic for test assertions.
double ExactUserObjective(const sat::MipModelProto& model,
                          absl::Span<const double> x) {
  const std::optional<double> value = InnerObjective(model, x).ExactValue();
  CHECK(value.has_value());
  return *value * model.objective_scaling();
}

bool HaveSameExactObjective(const sat::MipModelProto& model_x,
                            absl::Span<const double> x,
                            const sat::MipModelProto& model_y,
                            absl::Span<const double> y) {
  TightSum diff = InnerObjective(model_x, x);
  diff.AddProd(InnerObjective(model_y, y), /*negate=*/true);
  return diff == 0.0;
}

// Returns whether `x` satisfies every variable bound and integrality
// requirement of `model` exactly, and every (unenforced) constraint exactly (or
// within `ct.tolerance()` when `use_tolerance` is true).
bool IsFeasible(const sat::MipModelProto& model, absl::Span<const double> x,
                const bool use_tolerance = false) {
  CHECK_EQ(x.size(), model.variables_size());
  for (int j = 0; j < model.variables_size(); ++j) {
    const sat::MipVariableProto& var = model.variables(j);
    if (x[j] < var.lower_bound() || x[j] > var.upper_bound()) return false;
    if (var.is_integer() && x[j] != std::round(x[j])) return false;
  }
  for (const sat::EnforcedLinearConstraintProto& ct : model.constraints()) {
    CHECK(ct.enforcement_vars().empty());
    TightSum activity;
    for (int k = 0; k < ct.vars_size(); ++k) {
      activity.AddProd(ct.coeffs(k), x[ct.vars(k)]);
    }
    const double tol = use_tolerance ? ct.tolerance() : 0.0;
    if (ct.lower_bound() != -kInfinity) {
      TightSum diff = activity;
      diff.Add(tol).Add(-ct.lower_bound());
      if (diff < 0.0) return false;
    }
    if (ct.upper_bound() != kInfinity) {
      TightSum diff = activity;
      diff.Add(-tol).Add(-ct.upper_bound());
      if (diff > 0.0) return false;
    }
  }
  return true;
}

// Returns an optimal point of `model`, which must have no constraints: each
// variable is set to the bound minimizing its inner objective term (the finite
// lower bound, else the finite upper bound, else `0.0` for zero costs).
std::vector<double> BoxOptimalPoint(const sat::MipModelProto& model) {
  CHECK_EQ(model.constraints_size(), 0);
  std::vector<double> x;
  for (const sat::MipVariableProto& var : model.variables()) {
    const double cost = var.objective_coefficient();
    double value = 0.0;
    if (cost > 0.0) {
      value = var.lower_bound();
    } else if (cost < 0.0) {
      value = var.upper_bound();
    } else if (std::isfinite(var.lower_bound())) {
      value = var.lower_bound();
    } else if (std::isfinite(var.upper_bound())) {
      value = var.upper_bound();
    }
    CHECK(std::isfinite(value));
    x.push_back(value);
  }
  return x;
}

// A row `lb <= sum_k coeff_k * x_{var_k} <= ub` of `MakeLinearProgram()`.
struct TestRow {
  std::vector<std::pair<int, double>> terms;
  double lb;
  double ub;
};

// Builds a minimization LP with variables bounded by `var_bounds`, objective
// coefficients `costs`, and constraints `rows`.
LinearProgram MakeLinearProgram(
    absl::Span<const std::pair<double, double>> var_bounds,
    absl::Span<const double> costs, absl::Span<const TestRow> rows) {
  CHECK_EQ(var_bounds.size(), costs.size());
  LinearProgram lp;
  for (int j = 0; j < var_bounds.size(); ++j) {
    const ColIndex col = lp.CreateNewVariable();
    lp.SetVariableBounds(col, var_bounds[j].first, var_bounds[j].second);
    lp.SetObjectiveCoefficient(col, costs[j]);
  }
  for (const TestRow& test_row : rows) {
    const RowIndex row = lp.CreateNewConstraint();
    lp.SetConstraintBounds(row, test_row.lb, test_row.ub);
    for (const auto& [var, coeff] : test_row.terms) {
      lp.SetCoefficient(row, ColIndex(var), coeff);
    }
  }
  return lp;
}

// Returns the chain `x_i + x_{i+1} == 1` for `i` in `[0, k)`, with `x_0` fixed
// to `1` and `x_1, ..., x_k` in `[0, 1]`, which singleton presolve can only
// reduce one link at a time: each fixed `x_i` turns the next row into a
// singleton row fixing `x_{i+1}`.
LinearProgram MakeSingletonChain(const int k) {
  std::vector<std::pair<double, double>> var_bounds(k + 1, {0.0, 1.0});
  var_bounds[0] = {1.0, 1.0};
  std::vector<TestRow> rows;
  for (int i = 0; i < k; ++i) {
    rows.push_back({.terms = {{i, 1.0}, {i + 1, 1.0}}, .lb = 1.0, .ub = 1.0});
  }
  return MakeLinearProgram(var_bounds, std::vector<double>(k + 1, 0.0), rows);
}

// Converts `lp` to an `MPModelProtoWrapper`.
sat::MPModelProtoWrapper ToWrapper(const LinearProgram& lp) {
  MPModelProto model_proto;
  glop::LinearProgramToMPModelProto(lp, &model_proto);
  return sat::MPModelProtoWrapper(std::move(model_proto), nullptr);
}

TEST(PresolveSingletonsTest, FoldsSingletonRowsAndMatchesExpectedProto) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto input;
    sat::MipModelProto expected;
  };
  const std::vector<Case> cases = {
      // Make the kept 2-term row two-sided so zero-cost singleton-column
      // elimination leaves it intact.
      {"exact_rows_and_kept_two_sided",
       MakeMipModel(
           {{-10, 10}, {-10, 10}, {0, 10}},
           {{{{0, 2}}, -4, 6}, {{{1, -4}}, 2}, {{{0, 1}, {2, 1}}, 0, 5}}),
       MakeMipModel({{-2, 3}, {-10, -0.5}, {0, 10}},
                    {{{{0, 1}, {2, 1}}, 0, 5}})},
      {"weaker_row_deleted", MakeMipModel({{0, 1}}, {{{{0, 1}}, -5, 5}}),
       MakeMipModel({{0, 1}}, {})},
      // `3 * x in [1, 8]` <=> `x in {1, 2}` for integer `x`, and
      // `-2 * y >= 3` <=> `y <= -2` for integer `y`.
      {"integer_exact_rounding",
       MakeMipModel({{-10, 10, 0, true}, {-10, 10, 0, true}},
                    {{{{0, 3}}, 1, 8}, {{{1, -2}}, 3}}),
       MakeMipModel({{1, 2, 0, true}, {-10, -2, 0, true}}, {})},
      // `3 * x <= 1` for integer `x` gives `x <= 0`, and `3 * 0 <= 1` holds,
      // so the row is deleted even with zero tolerance.
      {"integer_bound_makes_fractional_side_redundant",
       MakeMipModel({{-5, 5, 0, true}}, {{{{0, 3}}, -kInfinity, 1}}),
       MakeMipModel({{-5, 0, 0, true}}, {})},
      {"free_singleton_row_deleted", MakeMipModel({{0, 1}}, {{{{0, 7}}}}),
       MakeMipModel({{0, 1}}, {})},
      {"multiple_rows_accumulate",
       MakeMipModel(
           {{}}, {{{{0, 1}}, 1}, {{{0, 1}}, -kInfinity, 4}, {{{0, 0.5}}, 1}}),
       MakeMipModel({{2, 4}}, {})},
      // `x0` and `x1` are zero-cost singleton columns of the 4-term row, fixed
      // at their slack-maximizing bounds (in either order). Their terms are
      // removed from the kept row `x2 + x3 <= 3`, preserving the order of the
      // other terms.
      {"strips_eliminated_terms_preserving_order",
       MakeMipModel({{1, 5}, {-5, 2}, {0, 5}, {0, 5}},
                    {{{{2, 1}, {0, 1}, {3, 1}, {1, -1}}, -kInfinity, 2},
                     {{{2, 1}, {3, -1}}, -1, 4}}),
       MakeMipModel(
           {{1, 1}, {2, 2}, {0, 5}, {0, 5}},
           {{{{2, 1}, {3, 1}}, -kInfinity, 3}, {{{2, 1}, {3, -1}}, -1, 4}})},
      // Row 0 has a single non-zero term, so it is the singleton row `x0 <= 4`
      // despite its zero-coefficient `x1` term, and it is folded and deleted.
      // `x2`'s only non-zero term is in row 1 (its row 2 term is zero), so it
      // is a fixed singleton column of row 1 and is eliminated, shifting row 1
      // to `x0 + x1 <= 8`. Rows 1 and 2 keep two non-zero terms each, and the
      // zero-coefficient input term of row 2 is kept.
      {"ignores_zero_coefficients_when_counting",
       MakeMipModel({{0, 10}, {0, 10}, {2, 2}},
                    {{{{1, 0}, {0, 1}}, -kInfinity, 4},
                     {{{0, 1}, {1, 1}, {2, 1}}, 1, 10},
                     {{{0, 1}, {1, -1}, {2, 0}}, -3, 3}}),
       MakeMipModel(
           {{0, 4}, {0, 10}, {2, 2}},
           {{{{0, 1}, {1, 1}}, -1, 8}, {{{0, 1}, {1, -1}, {2, 0}}, -3, 3}})},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.input);
    ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.expected));
  }
}

TEST(PresolveSingletonsTest,
     InexactContinuousBoundTightensAndDeletesOnlyWithinTolerance) {
  // `3 * x <= 1` has the non-representable implied bound `1 / 3`; the nearest
  // double is below `1 / 3`, so `ExactQuotientUb(1, 3)` equals its upward
  // neighbor `FastStepUp(1.0 / 3.0)`, which does not make the row redundant
  // without tolerance. Symmetrically, `5 * y >= 1` has `1 / 5` rounding up, so
  // `ExactQuotientLb(1, 5)` equals `FastStepDown(1.0 / 5.0)`. Non-zero costs
  // blocked by each row's finite bound prevent singleton-column elimination.
  sat::MPModelProtoWrapper wrapper = MakeWrapper(MakeMipModel(
      {{0, 1, -1}, {0, 1, 1}}, {{{{0, 3}}, -kInfinity, 1}, {{{1, 5}}, 1}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  const double certified_ub = FastStepUp(1.0 / 3.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), certified_ub);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), ExactQuotientUb(1.0, 3.0));
  EXPECT_EQ(wrapper.variables(1).lower_bound(), FastStepDown(1.0 / 5.0));
  EXPECT_EQ(wrapper.variables(1).lower_bound(), ExactQuotientLb(1.0, 5.0));
  ASSERT_EQ(wrapper.num_constraints(), 2);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 0.0);
  EXPECT_EQ(wrapper.constraints(1).tolerance(), 0.0);

  const double exact_violation =
      TightSum().AddProd(3.0, certified_ub).Add(-1.0).TightUpperBound();
  const double insufficient_tol = FastStepDown(exact_violation);
  // Give `x0` a negative cost blocked by `3 * x0 <= 1` so singleton-column
  // elimination does not drop the kept row.
  sat::MPModelProtoWrapper kept = MakeWrapper(MakeMipModel(
      {{0, 1, -1}}, {{{{0, 3}}, -kInfinity, 1, insufficient_tol}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&kept),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(kept.variables(0).upper_bound(), certified_ub);
  ASSERT_EQ(kept.num_constraints(), 1);
  EXPECT_EQ(kept.constraints(0).tolerance(), insufficient_tol);

  sat::MPModelProtoWrapper deleted = MakeWrapper(
      MakeMipModel({{0, 1, -1}}, {{{{0, 3}}, -kInfinity, 1, 1e-9}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&deleted),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(deleted.variables(0).upper_bound(), certified_ub);
  EXPECT_EQ(deleted.num_constraints(), 0);
}

TEST(PresolveSingletonsTest, DetectsInfeasibleAndUnboundedCases) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto model;
    MipPresolveStatus expected;
  };
  const std::vector<Case> cases = {
      {"continuous_crossing", MakeMipModel({{0, 1}}, {{{{0, 1}}, 2}}),
       MipPresolveStatus::kInfeasible},
      {"integer_gap", MakeMipModel({{-5, 5, 0, true}}, {{{{0, 4}}, 1, 3}}),
       MipPresolveStatus::kInfeasible},
      {"crossing_row", MakeMipModel({{}}, {{{{0, 1}}, 1, 0}}),
       MipPresolveStatus::kInfeasible},
      // `0.3333333333333333` (`0x1.5555555555555p-2`) is strictly below `1/3`,
      // with `1 - 3 * 0.3333333333333333 == 2^-54`. With tolerance `0`,
      // `ProcessRow()` rounds `1 / 3` downward to
      // `[0.3333333333333333, 0.3333333333333333]`, sees the row is not
      // redundant, checks its exact max activity against `row_lb`, and returns
      // `kInfeasible` before `EliminateColAtWitness()`.
      {"kept_singleton_row_infeasible_in_process_row",
       MakeMipModel({{0, 0.3333333333333333}}, {{{{0, 3}}, 1}}),
       MipPresolveStatus::kInfeasible},
      // 2-row case where row 0 (`3 * x >= 1`, tolerance `0`) is satisfiable
      // when `ProcessRow()` keeps it (`x in [0, 1]`), and row 1
      // (`x <= 0.3333333333333333`) then tightens `x` to `0.3333333333333333`
      // and removes itself without re-queuing row 0. `ProcessCol()` detects
      // the infeasible kept singleton row before `EliminateColAtWitness()`.
      {"kept_singleton_row_then_fixed_col_in_process_col",
       MakeMipModel({{0, 1}}, {{{{0, 3}}, 1},
                               {{{0, 1}}, -kInfinity, 0.3333333333333333}}),
       MipPresolveStatus::kInfeasible},
      // `x0` is fixed at `2.0` in a 2-term row with crossing bounds `[5.0,
      // 4.0]`; shifting by `2.0` leaves crossing bounds `[3.0, 2.0]`, which is
      // detected as infeasible. `x1` and `x2` appear in two additional rows so
      // only `x0` is a singleton column.
      {"crossing_row_on_singleton_col",
       MakeMipModel({{2, 2}, {0, 5}, {0, 5}},
                    {{{{0, 1}, {1, 1}}, 5, 4},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}}),
       MipPresolveStatus::kInfeasible},
      // Continuous `x0` unbounded above with `cost = -2` in `x0 + x1 >= 0`
      // (`row_ub = +inf`): increasing `x0 -> +inf` stays feasible and drives
      // the inner objective to `-inf`.
      {"lp_unbounded_ray",
       MakeMipModel({{0, kInfinity, -2}, {0, 5, 1}}, {{{{0, 1}, {1, 1}}, 0}}),
       MipPresolveStatus::kInfeasibleOrUnbounded},
      // Integer maximization (`objective_scaling = -1.0`, `cost = 3.0 > 0`
      // means decreasing `x0 -> -inf` improves the inner objective) with
      // `a = 2.0 > 0` and `row_lb = -inf` (`2 * x0 + x1 <= 10`). `x1` and `x2`
      // appear in two more rows so `x0` is the only singleton column, and the
      // result does not depend on the processing order.
      {"mip_max_unbounded_ray",
       MakeMipModel(
           {{-kInfinity, 0, 3, true}, {0, 5, 0, true}, {0, 5, 0, true}},
           {{{{0, 2}, {1, 1}}, -kInfinity, 10},
            {{{1, 1}, {2, 1}}, -kInfinity, 8},
            {{{1, 1}, {2, -1}}, -kInfinity, 2}},
           /*default_tol=*/0.0, /*offset=*/0.0, /*scaling=*/-1.0),
       MipPresolveStatus::kInfeasibleOrUnbounded},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.model);
    EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper), tc.expected);
  }
}

TEST(PresolveSingletonsTest, ExactIntegerRoundingTighterThanFloatDivision) {
  // For `coeff = 1 + 2^-52` and `rhs = 3 + 2^-50`, exact `3 * coeff = 3 + 3 *
  // 2^-52 < rhs`, so `rhs / coeff` lies strictly above `3` and exact `ceil` is
  // `4` (and `-rhs / coeff` lies strictly below `-3`, so exact `floor` is
  // `-4`). IEEE-754 division `rhs / coeff` rounds down to `3.0` (`-3.0`), so
  // `std::ceil(ExactQuotientUb)` / `std::floor(ExactQuotientLb)` is 1 tighter
  // than `std::ceil(rhs / coeff)` / `std::floor(-rhs / coeff)` and makes both
  // rows redundant even with zero tolerance.
  const double coeff = 1.0 + std::ldexp(1.0, -52);
  const double rhs = 3.0 + std::ldexp(1.0, -50);
  ASSERT_EQ(rhs / coeff, 3.0);
  ASSERT_EQ(-rhs / coeff, -3.0);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(
      MakeMipModel({{-10, 10, 0, true}, {-10, 10, 0, true}},
                   {{{{0, coeff}}, rhs}, {{{1, coeff}}, -kInfinity, -rhs}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 4.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), -4.0);
  EXPECT_EQ(wrapper.num_constraints(), 0);
}

TEST(PresolveSingletonsTest, LargeIntegerImpliedBoundDoesNotCutNonDoubleInt) {
  // When `|rhs / coeff| > 2^53`, consecutive doubles differ by `>= 2` and
  // non-double integers lie strictly between `q_lb` and `q_ub`:
  // - `3 * x0 >= 3 * 2^54 + 8` (`q = 2^54 + 8/3`, valid integer `2^54 + 3`):
  //   must not tighten to `q_ub = 2^54 + 4`.
  // - `3 * x1 <= 3 * 2^53 + 4` (`q = 2^53 + 4/3`, valid integer `2^53 + 1`):
  //   must not tighten to `q_lb = 2^53`.
  // - `3 * x2 >= -(3 * 2^53 + 4)` (`q = -2^53 - 4/3`, valid integer
  //   `-2^53 - 1`): must not tighten to `q_ub = -2^53`.
  const double two_53 = std::ldexp(1.0, 53);
  const double two_54 = std::ldexp(1.0, 54);
  sat::MPModelProtoWrapper wrapper =
      MakeWrapper(MakeMipModel({{-kInfinity, kInfinity, 0, true},
                                {-kInfinity, kInfinity, 0, true},
                                {-kInfinity, kInfinity, 0, true}},
                               {{{{0, 3}}, 3.0 * two_54 + 8.0},
                                {{{1, 3}}, -kInfinity, 3.0 * two_53 + 4.0},
                                {{{2, 3}}, -(3.0 * two_53 + 4.0)}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), two_54);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), two_53 + 2.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), -two_53 - 2.0);
  EXPECT_EQ(wrapper.num_constraints(), 3);
}

TEST(PresolveSingletonsTest, OverflowingImpliedBoundIsNotInfeasible) {
  // `1e-300 * x0 >= 1e300` has `QuotientBounds = {DBL_MAX, +inf}`, so `x0`'s
  // lower bound tightens to `DBL_MAX` while keeping the row (it is satisfiable
  // by a huge rational `x0`). `1e-300 * x1 <= 1e300` and `1e-300 * x2 >=
  // -1e300` yield infinite outward bounds and are skipped (keeping their rows).
  sat::MPModelProtoWrapper wrapper = MakeWrapper(
      MakeMipModel({{}, {}, {}}, {{{{0, 1e-300}}, 1e300, kInfinity, 1e-6},
                                  {{{1, 1e-300}}, -kInfinity, 1e300, 1e-6},
                                  {{{2, 1e-300}}, -1e300, kInfinity, 1e-6}}));
  EXPECT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 3);
  EXPECT_EQ(wrapper.constraints(0).tolerance(), 1e-6);
  EXPECT_EQ(wrapper.variables(0).lower_bound(),
            std::numeric_limits<double>::max());
  EXPECT_EQ(wrapper.variables(1).upper_bound(), kInfinity);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), -kInfinity);
}

TEST(PresolveSingletonsTest, LeavesUnreducibleModelsUnchanged) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto model;
  };
  const std::vector<Case> cases = {
      {"enforced_zero_coeff_and_longer_rows",
       MakeMipModel({{0, 10}, {0, 1, 0, true}},
                    {{{{0, 1}}, -kInfinity, 5, 0, {{1, 1}}},
                     {{{0, 0}}, -kInfinity, 5},
                     {{{0, 1}, {1, 1}}, -kInfinity, 5}})},
      // `3 * x0 + x1 == 1` (`tolerance = 0`): `x1 = 0` would require
      // `x0 = 1/3`, which is not representable in IEEE-754 double precision.
      {"non_fixed_equality_without_postsolve",
       MakeMipModel({{0, 1, 1}, {0, 1, 1}, {0, 1, 1}},
                    {{{{0, 3}, {1, 1}}, 1, 1},
                     {{{1, 1}, {2, 1}}, -kInfinity, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 0.5}})},
      // `x0` appears in only one linear expression (free row 0), so without
      // checking `enforcement_vars` it would look like a removable zero-cost
      // singleton column, but row 1 uses `x0` as an enforcement literal.
      {"variable_used_in_enforcement_vars",
       MakeMipModel(
           {{0, 1, 0, true}, {0, 10, -1}},
           {{{{0, 1}, {1, 1}}}, {{{1, 1}}, -kInfinity, 2, 0, {{0, 1}}}})},
      // `x0` is a singleton column in constraint 0 with a fractional
      // `maximum_distance_to_integer` restriction, so it must be skipped. `x1`
      // and `x2` each appear in at least two constraints so neither is a
      // singleton column.
      {"near_integer_continuous_variable",
       MakeMipModel({{0, 10, -1, false, 0.25}, {0, 5}, {0, 5}},
                    {{{{0, 1}, {1, 1}}, 1},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}})},
      // Shifting `upper_bound = 1.0` by `-1e-100 * 1.0` is not representable
      // in IEEE-754 double precision, so eliminating `x0` is skipped and
      // `ct.tolerance()` remains intact. `x1` and `x2` appear in a second
      // constraint so only `x0` is a singleton column.
      {"inexact_shift_preserves_tolerance",
       MakeMipModel({{1, 1}, {0, 5}, {0, 5}},
                    {{{{0, 1e-100}, {1, 1}, {2, 1}}, -kInfinity, 1, 1e-6},
                     {{{1, 1}, {2, 1}}, 0.5}})},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.model);
    ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.model));
  }
}

TEST(PresolveSingletonsTest,
     EliminatesFixedDualDominatedAndCascadingSingletonColumns) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto input;
    sat::MipModelProto expected;
    std::vector<double> point;
  };
  const std::vector<Case> cases = {
      // Row 0 fixes `x0 == 3` (`2 * x0 == 6`), making `x0` a fixed singleton
      // column in row 1 (`x0 + 2 * x1 <= 11`), which becomes `2 * x1 <= 8`,
      // folding `x1 <= 4` and deleting row 1 as well.
      {"fixed_col_cascades_to_singleton_row",
       MakeMipModel({{0, 10, 5}, {0, 10, -1}},
                    {{{{0, 2}}, 6, 6}, {{{0, 1}, {1, 2}}, -kInfinity, 11}}, 0.0,
                    2.0),
       MakeMipModel({{3, 3}, {0, 4, -1}}, {}, 0.0, 17.0),
       {3.0, 4.0}},
      // Integer `x0 in [1.2, 4.8]` (rounded to `[2, 4]`) with `cost = -3.0`
      // (improving up to `b = 4.0`) in one-sided `2 * x0 + x1 >= 5`
      // (`row_ub = +inf`, `a = 2.0 > 0`): fixing `x0 = 4` both minimizes
      // `-3 * x0` and maximizes `2 * x0`, shifting the row to `x1 >= -3` and
      // `objective_offset` by `-12.0`. Then singleton row `x1 >= -3` is folded.
      {"dual_dominated_mip_col",
       MakeMipModel({{1.2, 4.8, -3, true}, {-10, 10, 2}},
                    {{{{0, 2}, {1, 1}}, 5}}, 0.0, 1.0),
       MakeMipModel({{4, 4, 0, true}, {-3, 10, 2}}, {}, 0.0, -11.0),
       {4.0, -3.0}},
      // Both `x0 in [1, 5]` and `x1 in [2, 5]` are zero-cost singleton columns
      // in `x0 + x1 + x2 <= 6`. Both are fixed at their lower bounds (`1` and
      // `2`), in either order, and removed from the row. The row is then the
      // singleton row `x2 <= 3`, which is folded into `x2`'s bounds and
      // deleted.
      {"two_zero_cost_cols_in_three_term_row",
       MakeMipModel(
           {{1, 5, 0, true}, {2, 5, 0, true}, {0, 5, 5, true}, {0, 5, 1, true}},
           {{{{0, 1}, {1, 1}, {2, 1}}, -kInfinity, 6},
            {{{2, 1}, {3, 1}}, -kInfinity, 5},
            {{{2, 1}, {3, -1}}, -kInfinity, 2}}),
       MakeMipModel(
           {{1, 1, 0, true}, {2, 2, 0, true}, {0, 3, 5, true}, {0, 5, 1, true}},
           {{{{2, 1}, {3, 1}}, -kInfinity, 5},
            {{{2, 1}, {3, -1}}, -kInfinity, 2}}),
       {1.0, 2.0, 1.0, 1.0}},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.input);
    ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.expected));
    EXPECT_EQ(ExactUserObjective(tc.input, tc.point),
              ExactUserObjective(wrapper.proto(), tc.point));
  }
}

TEST(PresolveSingletonsTest,
     MakesInequalityRowEqualityWhenContinuousSingletonUnboundedInImprovingDir) {
  // Minimize `-x0 + x1 + x2` subject to `-2 <= x0 + x1 <= 5`, `x0 >= 0`
  // (`upper_bound = +inf`), `x1 in [0, 3]`: increasing `x0` improves the
  // objective and is unblocked by `x0`'s upper bound, so row 0 tightens to
  // `x0 + x1 == 5`.
  sat::MipModelProto model =
      MakeMipModel({{0, kInfinity, -1}, {0, 3, 1}, {0, 3, 1}},
                   {{{{0, 1}, {1, 1}}, -2, 5},
                    {{{1, 1}, {2, 1}}, -kInfinity, 4},
                    {{{1, 1}, {2, -1}}, -kInfinity, 2}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.constraints(0).upper_bound(), 5.0);

  // With a finite upper bound on `x0`, the two-sided row stays an inequality.
  model.mutable_variables(0)->set_upper_bound(3.0);
  sat::MPModelProtoWrapper finite_ub = MakeWrapper(model);
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&finite_ub),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(finite_ub.constraints(0).lower_bound(), -2.0);
}

TEST(PresolveSingletonsTest,
     EliminatesZeroCostSingletonColumnsFreeAndOneSided) {
  // `x0` in free row (`x0 + x2` free), `x1` in 1-sided `<=` row
  // (`2 * x1 + x2 <= 10`, `x1 in [1, 5]`). Eliminating `x0` drops the free row,
  // after which `x2` is also a singleton column of row 1. Depending on the
  // processing order, either `x1` is fixed to `1` and row 1 folds into
  // `x2 <= 8`, or the dual-dominated `x2` is fixed to `-5` and row 1 folds into
  // `x1 <= 7.5`. Either way every row is removed and the optimum `-5` is kept.
  const sat::MipModelProto original =
      MakeMipModel({{}, {1, 5}, {-5, 20, 1, true}},
                   {{{{0, 1}, {2, 1}}}, {{{1, 2}, {2, 1}}, -kInfinity, 10}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  ASSERT_EQ(wrapper.num_constraints(), 0);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
  const std::vector<double> x = BoxOptimalPoint(wrapper.proto());
  EXPECT_TRUE(IsFeasible(original, x));
  EXPECT_EQ(ExactUserObjective(original, x), -5.0);
  EXPECT_EQ(ExactUserObjective(wrapper.proto(), x), -5.0);
}

TEST(PresolveSingletonsTest,
     ZeroCostOneSidedSingletonSignCasesAndInfiniteSlack) {
  // Cover the remaining zero-cost one-sided branches:
  // - `x0 in [1, 5]` in `-2 * x0 + y <= 10` (`lb_free`, `a < 0`): fixes to `5`,
  //   shifting `y <= 20`.
  // - `x1 in [1, 5]` in `2 * x1 + y >= 4` (`ub_free`, `a > 0`): fixes to `5`,
  //   shifting `y >= -6`.
  // - `x2 in [1, 5]` in `-2 * x2 + y >= 0` (`ub_free`, `a < 0`): fixes to `1`,
  //   shifting `y >= 2`.
  // - `x3 in [-inf, 3.7]` (integer) in `x3 + y <= 10` (`lb_free`, `a > 0`):
  //   the slack-maximizing lower bound is infinite, so the row is dropped and
  //   `x3` (a fixed placeholder) is restored by the postsolve.
  // `y` (var 4) and `z` (var 5) appear in multiple constraints so neither is a
  // singleton column.
  sat::MPModelProtoWrapper wrapper =
      MakeWrapper(MakeMipModel({{1, 5},
                                {1, 5},
                                {1, 5},
                                {-kInfinity, 3.7, 0, true},
                                {-100, 100, 1},
                                {0, 10, 1}},
                               {{{{0, -2}, {4, 1}}, -kInfinity, 10},
                                {{{1, 2}, {4, 1}}, 4},
                                {{{2, -2}, {4, 1}}, 0},
                                {{{3, 1}, {4, 1}}, -kInfinity, 10},
                                {{{4, 1}, {5, 1}}, -kInfinity, 50},
                                {{{4, 1}, {5, -1}}, -kInfinity, 50}}));
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 5.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 1.0);
  EXPECT_EQ(wrapper.variables(3).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(3).upper_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(4).lower_bound(), 2.0);
  EXPECT_EQ(wrapper.variables(4).upper_bound(), 20.0);
  EXPECT_EQ(wrapper.num_constraints(), 2);
}

TEST(PresolveSingletonsTest,
     FixesDominatedSingletonColumnBoundsEvenWhenShiftIsInexact) {
  // `x0 in [0, 1e40]` (cost -1) is a dominated singleton column in
  // `x0 + x1 >= 1`. `1.0 - 1e40` is not representable in IEEE-754 double, so
  // `x0` cannot be folded out of the row, but its bounds are still fixed to
  // `[1e40, 1e40]` while keeping the row and objective coefficient unchanged.
  sat::MPModelProtoWrapper wrapper = MakeWrapper(
      MakeMipModel({{0, 1e40, -1}, {0, 3, 1, true}}, {{{{0, 1}, {1, 1}}, 1}}));
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(0).lower_bound(), 1e40);
  EXPECT_EQ(wrapper.variables(0).upper_bound(), 1e40);
  EXPECT_EQ(wrapper.variables(0).objective_coefficient(), -1.0);
  ASSERT_EQ(wrapper.num_constraints(), 1);
  EXPECT_EQ(wrapper.constraints(0).lower_bound(), 1.0);
}

TEST(PresolveSingletonsTest, LongChainOfSingletonsIsFullyReduced) {
  // Only one reduction is possible at a time along the chain, so the result
  // does not depend on the processing order: `x_i` is fixed to `1` for even `i`
  // and to `0` for odd `i`, and every row is removed.
  constexpr int kChainLength = 100;
  sat::MPModelProtoWrapper wrapper =
      ToWrapper(MakeSingletonChain(kChainLength));
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.num_constraints(), 0);
  ASSERT_EQ(wrapper.num_variables(), kChainLength + 1);
  for (int i = 0; i <= kChainLength; ++i) {
    const double expected = i % 2 == 0 ? 1.0 : 0.0;
    EXPECT_EQ(wrapper.variables(i).lower_bound(), expected) << "x" << i;
    EXPECT_EQ(wrapper.variables(i).upper_bound(), expected) << "x" << i;
  }
}

TEST(PresolveSingletonsTest,
     RemovesAtLeastAsManyRowsAsGlopSingletonPreprocessor) {
  std::vector<LinearProgram> lps;
  // Chain of 2-term equalities, reduced one link at a time.
  lps.push_back(MakeSingletonChain(100));
  // Staircase `x_i + x_{i+1} <= 10` of zero-cost `x_i in [0, 5]`: eliminating
  // the end columns at their lower bounds cascades from both ends. Any fixed
  // point has no rows left: the first remaining row would contain a singleton
  // column.
  {
    constexpr int kLength = 50;
    std::vector<TestRow> rows;
    for (int i = 0; i < kLength; ++i) {
      rows.push_back(
          {.terms = {{i, 1.0}, {i + 1, 1.0}}, .lb = -kInfinity, .ub = 10.0});
    }
    lps.push_back(MakeLinearProgram(
        std::vector<std::pair<double, double>>(kLength + 1, {0.0, 5.0}),
        std::vector<double>(kLength + 1, 0.0), rows));
  }
  // Two zero-cost singleton columns `x1, x2` in the 3-term row
  // `x0 + x1 + x2 <= 6` leave the singleton row `x0 <= 3`. `x0` and `x3` share
  // two other rows so they are not singleton columns.
  lps.push_back(MakeLinearProgram(
      {{0.0, 5.0}, {1.0, 5.0}, {2.0, 5.0}, {0.0, 5.0}}, {1.0, 0.0, 0.0, 1.0},
      {{.terms = {{0, 1.0}, {1, 1.0}, {2, 1.0}}, .lb = -kInfinity, .ub = 6.0},
       {.terms = {{0, 1.0}, {3, 1.0}}, .lb = -kInfinity, .ub = 5.0},
       {.terms = {{0, 1.0}, {3, -1.0}}, .lb = -kInfinity, .ub = 2.0}}));
  lps.push_back(MakeLinearProgram(
      {{0.0, 10.0}, {0.0, 10.0}, {0.0, 2.0}}, {1.0, 2.0, 0.0},
      {{.terms = {{0, 1.0}, {1, 1.0}, {2, 1.0}}, .lb = 5.0, .ub = 5.0},
       {.terms = {{0, 1.0}, {1, -1.0}}, .lb = -kInfinity, .ub = 3.0},
       {.terms = {{0, 1.0}, {1, 1.0}}, .lb = 1.0, .ub = kInfinity}}));
  lps.push_back(MakeLinearProgram(
      {{-kInfinity, kInfinity}, {0.0, 4.0}, {0.0, 4.0}}, {1.0, 0.0, 0.0},
      {{.terms = {{0, 1.0}, {1, -1.0}, {2, -1.0}}, .lb = 0.0, .ub = 0.0},
       {.terms = {{1, 1.0}, {2, 1.0}}, .lb = 1.0, .ub = kInfinity},
       {.terms = {{1, 1.0}, {2, -1.0}}, .lb = -kInfinity, .ub = 2.0}}));
  // Eliminating `x0` at `0` makes `x0 + y + z <= 4` redundant, releasing `y`
  // and `z` as singleton columns whose eliminations make the next two rows
  // redundant as well.
  lps.push_back(MakeLinearProgram(
      {{0.0, 10.0}, {0.0, 2.0}, {0.0, 2.0}, {0.0, 5.0}, {0.0, 5.0}},
      {1.0, 1.0, 1.0, 1.0, 1.0},
      {{.terms = {{0, 1.0}, {1, 1.0}, {2, 1.0}}, .lb = -kInfinity, .ub = 4.0},
       {.terms = {{1, 1.0}, {3, 1.0}, {4, 1.0}}, .lb = -kInfinity, .ub = 10.0},
       {.terms = {{2, 1.0}, {3, 1.0}, {4, -1.0}}, .lb = -kInfinity, .ub = 5.0},
       {.terms = {{3, 1.0}, {4, 1.0}}, .lb = 1.0, .ub = kInfinity},
       {.terms = {{3, 1.0}, {4, -1.0}}, .lb = -kInfinity, .ub = 2.0}}));
  // Substituting zero-cost `s in [0, 4]` relaxes `s + y + z == 4` to the
  // redundant row `0 <= y + z <= 4`, cascading through `y` and `z`.
  lps.push_back(MakeLinearProgram(
      {{0.0, 4.0}, {0.0, 2.0}, {0.0, 2.0}, {0.0, 5.0}, {0.0, 5.0}},
      {0.0, 1.0, 1.0, 1.0, 1.0},
      {{.terms = {{0, 1.0}, {1, 1.0}, {2, 1.0}}, .lb = 4.0, .ub = 4.0},
       {.terms = {{1, 1.0}, {3, 1.0}, {4, 1.0}}, .lb = -kInfinity, .ub = 10.0},
       {.terms = {{2, 1.0}, {3, 1.0}, {4, -1.0}}, .lb = -kInfinity, .ub = 5.0},
       {.terms = {{3, 1.0}, {4, 1.0}}, .lb = 1.0, .ub = kInfinity},
       {.terms = {{3, 1.0}, {4, -1.0}}, .lb = -kInfinity, .ub = 2.0}}));

  for (int i = 0; i < lps.size(); ++i) {
    SCOPED_TRACE(absl::StrCat("LP #", i));
    LinearProgram glop_lp;
    glop_lp.PopulateFromLinearProgram(lps[i]);
    GlopParameters params;
    glop::SingletonPreprocessor glop_singletons(&params);
    std::unique_ptr<TimeLimit> time_limit = TimeLimit::Infinite();
    glop_singletons.SetTimeLimit(time_limit.get());
    ASSERT_FALSE(glop_singletons.Run(&glop_lp).solve_status.has_value());

    sat::MPModelProtoWrapper wrapper = ToWrapper(lps[i]);
    wrapper.SetAllConstraintToleranceBudget(kTolerance);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_LE(wrapper.num_constraints(), glop_lp.num_constraints().value());
    int num_unfixed_variables = 0;
    for (int j = 0; j < wrapper.num_variables(); ++j) {
      if (wrapper.variables(j).lower_bound() <
          wrapper.variables(j).upper_bound()) {
        ++num_unfixed_variables;
      }
    }
    EXPECT_LE(num_unfixed_variables, glop_lp.num_variables().value());
    EXPECT_LT(num_unfixed_variables, lps[i].num_variables().value());
  }
}

TEST(PresolveSingletonsTest, SubstitutesZeroCostSingletonColumnInEquality) {
  const sat::MipModelProto original =
      MakeMipModel({{0, 10, 1}, {0, 10, 2}, {0, 2}},
                   {{{{0, 1}, {1, 1}, {2, 1}}, 5, 5},
                    {{{0, 1}, {1, -1}}, -kInfinity, 3},
                    {{{0, 1}, {1, 1}}, 1}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  const sat::MipModelProto& presolved = wrapper.proto();
  ASSERT_EQ(presolved.constraints_size(), 3);
  const sat::EnforcedLinearConstraintProto& row = presolved.constraints(0);
  EXPECT_THAT(row.vars(), ElementsAre(0, 1));
  EXPECT_EQ(row.lower_bound(), 3.0);
  EXPECT_EQ(row.upper_bound(), 5.0);
  EXPECT_GT(row.tolerance(), 0.0);
  EXPECT_LT(row.tolerance(), kTolerance);
  const double s_fixed = presolved.variables(2).lower_bound();
  EXPECT_EQ(s_fixed, presolved.variables(2).upper_bound());
  EXPECT_EQ(presolved.variables(2).objective_coefficient(), 0.0);

  for (const std::vector<double>& presolved_sol :
       std::vector<std::vector<double>>{
           {2.0, 1.5, s_fixed},
           {2.0, 1.0 - row.tolerance() / 2, s_fixed},
           {3.0, 2.0, s_fixed}}) {
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, presolved, presolved_sol));
  }

  // Infeasible candidate (`x + y == 0 < 3`) clamps `s` to its nearest bound.
  std::vector<double> candidate = {0.0, 0.0, s_fixed};
  postsolve.Postsolve(absl::MakeSpan(candidate));
  EXPECT_THAT(candidate, ElementsAre(0.0, 0.0, 2.0));
  EXPECT_FALSE(IsFeasible(original, candidate, /*use_tolerance=*/true));
}

TEST(PresolveSingletonsTest, SubstitutesZeroCostSingletonColumnInOneSidedRow) {
  // `x + y + s <= 10` with zero-cost `s` in `[-inf, 5]`: `s` cannot be fixed at
  // a finite witness, but it can be substituted since Postsolve() targets the
  // finite upper side.
  const sat::MipModelProto original =
      MakeMipModel({{0, 10, 1}, {0, 10, 2}, {-kInfinity, 5}},
                   {{{{0, 1}, {1, 1}, {2, 1}}, -kInfinity, 10},
                    {{{0, 1}, {1, -1}}, -kInfinity, 3},
                    {{{0, 1}, {1, 1}}, 1}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  const sat::MipModelProto& presolved = wrapper.proto();
  const double s_fixed = presolved.variables(2).lower_bound();
  EXPECT_EQ(s_fixed, presolved.variables(2).upper_bound());

  for (const std::vector<double>& presolved_sol :
       std::vector<std::vector<double>>{
           {1.0, 0.0, s_fixed}, {6.0, 4.0, s_fixed}, {10.0, 10.0, s_fixed}}) {
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, presolved, presolved_sol));
  }
}

TEST(PresolveSingletonsTest, SubstitutesCostedSingletonColumns) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto original;
    sat::MipModelProto expected_base;
    bool root_in_col_domain;
    std::vector<double> presolved_sol;
    std::vector<double> expected_sol;
  };
  const std::vector<Case> cases = {
      {"free_objective_defining",
       MakeMipModel({{-kInfinity, kInfinity, 1}, {0, 4}, {0, 4}},
                    {{{{0, 1}, {1, -1}, {2, -1}}, 0, 0},
                     {{{1, 1}, {2, 1}}, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       MakeMipModel({{0, 0}, {0, 4, 1}, {0, 4, 1}},
                    {{{{1, 1}, {2, 1}}, 1}, {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       /*root_in_col_domain=*/true,
       {0.0, 1.0, 0.5},
       {1.5, 1.0, 0.5}},
      {"blocked_by_row_before_bound",
       MakeMipModel({{0, 100, -1}, {0, 3, 1}, {0, 3}},
                    {{{{0, 1}, {1, 1}}, -kInfinity, 4},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    kTolerance),
       MakeMipModel({{0, 0}, {0, 3, 2}, {0, 3}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    kTolerance, /*offset=*/-4.0),
       /*root_in_col_domain=*/true,
       {0.0, 1.0, 1.0},
       {3.0, 1.0, 1.0}},
      {"blocked_by_row_with_unbounded_non_improving_side",
       MakeMipModel({{-kInfinity, 100, -1}, {0, 3, 1}, {0, 3}},
                    {{{{0, 1}, {1, 1}}, -kInfinity, 4},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    kTolerance),
       MakeMipModel({{0, 0}, {0, 3, 2}, {0, 3}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    kTolerance, /*offset=*/-4.0),
       /*root_in_col_domain=*/true,
       {0.0, 1.0, 1.0},
       {3.0, 1.0, 1.0}},
      // `min -x0 + x1` with `x0 + x1 == 10` and `x0 in [0, 5]`: the improving
      // bound `x0 <= 5` can bind (at `x1 = 5`), but in an equality the row
      // relaxes by both column bounds to `x1 in [5, 10]`, which is folded.
      {"equality_improving_bound_can_bind",
       MakeMipModel({{0, 5, -1}, {0, 10, 1}, {0, 3}},
                    {{{{0, 1}, {1, 1}}, 10, 10},
                     {{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}},
                    kTolerance),
       MakeMipModel({{0, 0}, {5, 10, 2}, {0, 3}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}},
                    kTolerance, /*offset=*/-10.0),
       /*root_in_col_domain=*/false,
       {0.0, 6.0, 1.0},
       {4.0, 6.0, 1.0}},
      // Same with a negative coefficient and a decreasing improving direction:
      // `min 2 * x0 + x1` with `-2 * x0 + x1 == -1` and `x0 in [1, 4]` relaxes
      // to `x1 in [1, 7]`.
      {"equality_improving_lower_bound_can_bind_negative_coeff",
       MakeMipModel({{1, 4, 2}, {0, 10, 1}, {0, 3}},
                    {{{{0, -2}, {1, 1}}, -1, -1},
                     {{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}},
                    kTolerance),
       MakeMipModel({{1, 1}, {1, 7, 2}, {0, 3}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}},
                    kTolerance, /*offset=*/1.0),
       /*root_in_col_domain=*/false,
       {1.0, 3.0, 1.0},
       {2.0, 3.0, 1.0}},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    // With zero objective error budget, costed substitution is skipped.
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0),
                MipPresolveStatus::kReduced);
      EXPECT_TRUE(postsolve.empty());
      EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);
      EXPECT_THAT(wrapper.proto(), EqualsProto(tc.original));
    }
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    const double obj_err = wrapper.objective_max_rounding_error();
    if (tc.root_in_col_domain) {
      EXPECT_GT(obj_err, 0.0);
      EXPECT_LT(obj_err, kTolerance);
    } else {
      EXPECT_GT(obj_err, kTolerance);
      EXPECT_LE(obj_err, 1e-3);
    }
    sat::MipModelProto expected = tc.expected_base;
    expected.set_objective_max_rounding_error(obj_err);
    EXPECT_THAT(wrapper.proto(), EqualsProto(expected));

    std::vector<double> sol = tc.presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol, tc.expected_sol);
    EXPECT_TRUE(IsFeasible(tc.original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(HaveSameExactObjective(tc.original, sol, wrapper.proto(),
                                       tc.presolved_sol));
  }
}

TEST(PresolveSingletonsTest, SkipsIneligibleSubstitutions) {
  const double two_1023 = std::ldexp(1.0, 1023);
  const sat::MipModelProto zero_tol = MakeMipModel(
      {{0, 10, 1}, {0, 10, 2}, {0, 2}}, {{{{0, 1}, {1, 1}, {2, 1}}, 5, 5},
                                         {{{0, 1}, {1, -1}}, -kInfinity, 3},
                                         {{{0, 1}, {1, 1}}, 1}});
  struct Case {
    absl::string_view name;
    sat::MipModelProto model;
    double max_obj_err;
  };
  const std::vector<Case> cases = {
      {"zero_tolerance", zero_tol, 0.0},
      {"costed_not_blocked_by_row",
       MakeMipModel({{0, 2, -1}, {0, 3, 1}, {0, 3}},
                    {{{{0, 1}, {1, 1}}, -kInfinity, 4},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    kTolerance),
       1e-3},
      {"coeff_times_max_abs_overflows_double",
       MakeMipModel(
           {{-3.0 * std::ldexp(1.0, 991), 0}, {0, two_1023, 1}, {0, 1, 1}},
           {{{{0, std::ldexp(1.0, 32)}, {1, 1}},
             -1.5 * two_1023,
             -1.25 * two_1023,
             std::ldexp(1.0, 990)},
            {{{1, 1}, {2, 1}}, -1, two_1023},
            {{{1, 1}, {2, -1}}, -1, two_1023}}),
       0.0},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 tc.max_obj_err),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    EXPECT_EQ(postsolve.num_variables(), tc.model.variables_size());
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.model));
  }
}

TEST(PresolveSingletonsTest,
     RecomputesNonDyadicSubstitutedColumnWithinTolerance) {
  const sat::MipModelProto original =
      MakeMipModel({{0, 1}, {0, 1, 1}, {0, 1}},
                   {{{{0, 3}, {1, 1}}, 1, 1},
                    {{{1, 1}, {2, 1}}, -kInfinity, 2},
                    {{{1, 1}, {2, -1}}, -1}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  EXPECT_EQ(wrapper.num_constraints(), 2);
  for (const double y : {0.0, 0.25, 1.0}) {
    std::vector<double> sol = {0.0, y, 0.0};
    ASSERT_TRUE(IsFeasible(wrapper.proto(), sol, /*use_tolerance=*/true));
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true)) << "y=" << y;
    EXPECT_NEAR(sol[0], (1.0 - y) / 3.0, 1e-15) << "y=" << y;
  }
}

TEST(PresolveSingletonsTest, CascadesSubstitutionsInTheSameRow) {
  const sat::MipModelProto original =
      MakeMipModel({{0, 10, 1}, {0, 1}, {0, 2}, {0, 10}},
                   {{{{0, 1}, {1, 1}, {2, 1}}, 4, 4},
                    {{{0, 1}, {3, 1}}, -kInfinity, 12},
                    {{{0, 1}, {3, -1}}, -5}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 2);
  const sat::MipModelProto& presolved = wrapper.proto();
  EXPECT_EQ(presolved.constraints_size(), 2);
  EXPECT_EQ(presolved.variables(0).lower_bound(), 1.0);
  EXPECT_EQ(presolved.variables(0).upper_bound(), 4.0);
  for (const double x : {1.0, 2.5, 4.0}) {
    std::vector<double> sol = {x, presolved.variables(1).lower_bound(),
                               presolved.variables(2).lower_bound(), 0.0};
    ASSERT_TRUE(IsFeasible(presolved, sol, /*use_tolerance=*/true));
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true)) << "x=" << x;
  }
}

TEST(PresolveSingletonsTest,
     SharedRowPostsolveInterleavesEliminationsCostedSubstAndRemoval) {
  // Interleave zero-cost substitutions (`s1`, `s2`) with fixed-column
  // eliminations (`w`, `u`) in the same kept row: `s1 + w + s2 + u + x + y ==
  // 10`, with `x, y` anchored in two other rows.
  {
    const sat::MipModelProto original = MakeMipModel(
        {{0, 1}, {2, 2}, {0, 2}, {1, 1}, {0, 10, 1}, {0, 10, 2}},
        {{{{0, 1}, {1, 1}, {2, 1}, {3, 1}, {4, 1}, {5, 1}}, 10, 10},
         {{{4, 1}, {5, 1}}, 1},
         {{{4, 1}, {5, -1}}, -kInfinity, 4}},
        kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 2);
    const sat::MipModelProto& presolved = wrapper.proto();
    ASSERT_EQ(presolved.constraints_size(), 3);
    EXPECT_EQ(presolved.constraints(0).lower_bound(), 4.0);
    EXPECT_EQ(presolved.constraints(0).upper_bound(), 7.0);
    for (const auto& [x, y] : std::vector<std::pair<double, double>>{
             {2.0, 2.0}, {3.5, 2.0}, {4.0, 3.0}}) {
      const std::vector<double> presolved_sol = {
          presolved.variables(0).lower_bound(),
          2.0,
          presolved.variables(2).lower_bound(),
          1.0,
          x,
          y};
      ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
      std::vector<double> sol = presolved_sol;
      postsolve.Postsolve(absl::MakeSpan(sol));
      EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
      EXPECT_TRUE(
          HaveSameExactObjective(original, sol, presolved, presolved_sol));
    }
  }
  // Zero-cost substitution followed by a free costed substitution in the same
  // row, relaxing the row to free (marked removed before `Finalize()`).
  {
    const sat::MipModelProto original =
        MakeMipModel({{0, 2}, {-kInfinity, kInfinity, 1}, {0, 5}, {0, 5}},
                     {{{{0, 1}, {1, 1}, {2, -1}, {3, -1}}, 0, 0},
                      {{{2, 1}, {3, 1}}, 1},
                      {{{2, 1}, {3, -1}}, -kInfinity, 3}},
                     kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 2);
    EXPECT_EQ(wrapper.num_constraints(), 2);
    const std::vector<double> presolved_sol = {
        wrapper.variables(0).lower_bound(), wrapper.variables(1).lower_bound(),
        2.0, 1.5};
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    TightSum obj_diff = InnerObjective(original, sol);
    obj_diff.AddProd(InnerObjective(wrapper.proto(), presolved_sol),
                     /*negate=*/true);
    const double allowed = wrapper.objective_max_rounding_error();
    EXPECT_LE(obj_diff.TightUpperBound(), allowed);
    EXPECT_GE(obj_diff.TightLowerBound(), -allowed);
  }
}

TEST(PresolveSingletonsTest, SubstitutesManyZeroCostSingletonColumnsInLongRow) {
  // O(k * L) storage/time would require ~1.25e9 entries (~15 GB) here; shared
  // row storage and incremental row activity keep both presolve and postsolve
  // O(L + k).
  constexpr int kNumSingletons = 50000;
  std::vector<MipVarSpec> vars;
  vars.reserve(kNumSingletons + 2);
  std::vector<std::pair<int, double>> terms;
  terms.reserve(kNumSingletons + 2);
  for (int i = 0; i < kNumSingletons; ++i) {
    if (i % 2 == 0) {
      vars.push_back({0.0, 1.0});
      terms.push_back({i, 1.0});
    } else {
      vars.push_back({-1.0, 0.0});
      terms.push_back({i, -1.0});
    }
  }
  const int x = kNumSingletons;
  const int y = kNumSingletons + 1;
  vars.push_back({0.0, 10.0, 1.0});
  vars.push_back({0.0, 10.0, 2.0});
  terms.push_back({x, 1.0});
  terms.push_back({y, 1.0});
  const sat::MipModelProto original =
      MakeMipModel(vars,
                   {{std::move(terms), 5.0, 5.0},
                    {{{x, 1.0}, {y, 1.0}}, 1.0},
                    {{{x, 1.0}, {y, -1.0}}, -kInfinity, 4.0}},
                   /*default_tol=*/1e-2);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), kNumSingletons);
  const sat::MipModelProto& presolved = wrapper.proto();
  ASSERT_EQ(presolved.constraints_size(), 3);
  EXPECT_THAT(presolved.constraints(0).vars(), ElementsAre(x, y));
  EXPECT_EQ(presolved.constraints(0).lower_bound(), 5.0 - kNumSingletons);
  EXPECT_EQ(presolved.constraints(0).upper_bound(), 5.0);

  // Verify two distinct postsolve calls on the same const postsolve object.
  for (const auto& [xv, yv] :
       std::vector<std::pair<double, double>>{{2.0, 1.5}, {3.0, 2.0}}) {
    std::vector<double> presolved_sol(kNumSingletons + 2, 0.0);
    presolved_sol[x] = xv;
    presolved_sol[y] = yv;
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, presolved, presolved_sol));
  }
}

TEST(PresolveSingletonsTest, RemovesRowMadeRedundantByElimination) {
  auto make_model = [](const double ub, const double tolerance,
                       const double y_ub = 4.0) {
    return MakeMipModel({{0, 10, 1}, {0, y_ub, 1}, {0, 4, 1}},
                        {{{{0, 1}, {1, 1}, {2, 1}}, -kInfinity, ub, tolerance},
                         {{{1, 1}, {2, 1}}, 1},
                         {{{1, 1}, {2, -1}}, -kInfinity, 2}});
  };
  struct Case {
    absl::string_view name;
    double ub;
    double tol;
    double y_ub;
    int expected_rows;
  };
  for (const Case& tc : std::vector<Case>{
           {"zero_tol_redundant", 10.0, 0.0, 4.0, 2},
           {"within_tol_redundant", 8.0 - 0.5 * kTolerance, kTolerance, 4.0, 2},
           {"beyond_tol_kept", 8.0 - 2.0 * kTolerance, kTolerance, 4.0, 3},
           {"infinite_var_bound_kept", 10.0, kTolerance, kInfinity, 3},
       }) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper =
        MakeWrapper(make_model(tc.ub, tc.tol, tc.y_ub));
    ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 0.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 0.0);
    EXPECT_EQ(wrapper.num_constraints(), tc.expected_rows);
  }
}

TEST(PresolveSingletonsTest, RedundantRowRemovalCascadesIntoNewSingletonCols) {
  sat::MPModelProtoWrapper wrapper = MakeWrapper(MakeMipModel(
      {{0, 10, 1}, {0, 10, 1}, {0, 2, 1}, {0, 2, 1}, {0, 5, 1}, {0, 5, 1}},
      {{{{0, 1}, {1, 1}, {2, 1}, {3, 1}}, -kInfinity, 4},
       {{{2, 1}, {4, 1}, {5, 1}}, -kInfinity, 10},
       {{{3, 1}, {4, 1}, {5, -1}}, -kInfinity, 5},
       {{{4, 1}, {5, 1}}, 1},
       {{{4, 1}, {5, -1}}, -kInfinity, 2}}));
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  for (const int col : {0, 1, 2, 3}) {
    EXPECT_EQ(wrapper.variables(col).lower_bound(), 0.0) << "col " << col;
    EXPECT_EQ(wrapper.variables(col).upper_bound(), 0.0) << "col " << col;
  }
  EXPECT_EQ(wrapper.num_constraints(), 2);
}

TEST(PresolveSingletonsTest,
     RedundantRowCheckRecomputesCacheAfterSingletonRowTightensBound) {
  sat::MPModelProtoWrapper wrapper = MakeWrapper(
      MakeMipModel({{0, 10, 1}, {0, 0}, {0, 10, 1}, {0, 20, 1}, {0, 3, 1}},
                   {{{{0, 1}, {2, 1}, {3, 1}, {4, 1}}, -kInfinity, 7},
                    {{{1, 1}, {3, 1}}, -kInfinity, 3},
                    {{{3, 1}, {4, 1}}, 1},
                    {{{3, 1}, {4, -1}}, -kInfinity, 2}}));
  ASSERT_EQ(PresolveSingletonsWithoutSubstitutions(&wrapper),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(wrapper.variables(3).upper_bound(), 3.0);
  EXPECT_EQ(wrapper.num_constraints(), 2);
}

TEST(PresolveSingletonsTest, RemovesRowMadeRedundantBySubstitutionAndCascades) {
  const sat::MipModelProto original =
      MakeMipModel({{0, 4}, {0, 2, 1}, {0, 2, 1}, {0, 5, 1}, {0, 5, 1}},
                   {{{{0, 1}, {1, 1}, {2, 1}}, 4, 4},
                    {{{1, 1}, {3, 1}, {4, 1}}, -kInfinity, 10},
                    {{{2, 1}, {3, 1}, {4, -1}}, -kInfinity, 5},
                    {{{3, 1}, {4, 1}}, 1},
                    {{{3, 1}, {4, -1}}, -kInfinity, 2}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  EXPECT_EQ(wrapper.variables(1).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(1).upper_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(2).lower_bound(), 0.0);
  EXPECT_EQ(wrapper.variables(2).upper_bound(), 0.0);
  EXPECT_EQ(wrapper.num_constraints(), 2);

  std::vector<double> sol = {wrapper.variables(0).lower_bound(), 0.0, 0.0, 1.0,
                             0.0};
  ASSERT_TRUE(IsFeasible(wrapper.proto(), sol, /*use_tolerance=*/true));
  const std::vector<double> presolved_sol = sol;
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
  EXPECT_TRUE(
      HaveSameExactObjective(original, sol, wrapper.proto(), presolved_sol));
}

TEST(PresolveSingletonsTest,
     SubstitutionPostsolveIsFeasibleAtExtremeSolutions) {
  const std::vector<double> coeffs = {1.0,  -1.0, 3.0, -3.0, 0.1,
                                      -0.1, 1e-3, 7.5, -7.5, 1e4};
  const std::vector<std::pair<double, double>> col_bounds = {
      {0.0, 1.0},        {-2.5, 1.0 / 3.0}, {0.0, 1e3},
      {-kInfinity, 0.7}, {0.3, kInfinity},  {-kInfinity, kInfinity}};
  const std::vector<std::pair<double, double>> row_bounds = {
      {1.0, 1.0}, {-0.3, 0.4}, {1e3 / 3.0, kInfinity}, {-kInfinity, 0.1}};
  const std::vector<double> costs = {0.0, 1.0, -2.0};
  std::mt19937 random(12345);
  int num_substitutions = 0;
  for (int trial = 0; trial < 2000; ++trial) {
    const double a = coeffs[random() % coeffs.size()];
    const double c = coeffs[random() % coeffs.size()];
    const auto [x_lb, x_ub] = col_bounds[random() % col_bounds.size()];
    const auto [row_lb, row_ub] = row_bounds[random() % row_bounds.size()];
    const double cost = costs[random() % costs.size()];
    const sat::MipModelProto original =
        MakeMipModel({{x_lb, x_ub, cost}, {-10.0, 10.0, 1.0}, {0.0, 1.0}},
                     {{{{0, a}, {1, c}}, row_lb, row_ub},
                      {{{1, 1.0}, {2, 1.0}}, -100.0, 100.0},
                      {{{1, 1.0}, {2, -1.0}}, -100.0, 100.0}},
                     kTolerance);
    SCOPED_TRACE(absl::StrCat("trial ", trial, ": ", original));

    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    const MipPresolveStatus status = PresolveSingletons(
        &wrapper, /*logger=*/nullptr, &postsolve, /*max_objective_error=*/1.0);
    if (status != MipPresolveStatus::kReduced || postsolve.empty()) continue;
    ++num_substitutions;
    const sat::MipModelProto& presolved = wrapper.proto();
    EXPECT_LE(presolved.objective_max_rounding_error(), 1.0);

    std::vector<double> candidates = {presolved.variables(1).lower_bound(),
                                      presolved.variables(1).upper_bound()};
    for (const sat::EnforcedLinearConstraintProto& ct :
         presolved.constraints()) {
      if (ct.vars_size() != 1 || ct.vars(0) != 1) continue;
      for (const double rhs : {ct.lower_bound() - ct.tolerance(),
                               ct.upper_bound() + ct.tolerance()}) {
        if (!std::isfinite(rhs)) continue;
        const auto [lo, hi] = QuotientBounds(rhs, ct.coeffs(0));
        for (const double cand : {lo, hi, FastStepDown(lo), FastStepUp(hi)}) {
          candidates.push_back(cand);
        }
      }
    }
    int num_feasible_candidates = 0;
    for (const double cand : candidates) {
      std::vector<double> sol = {presolved.variables(0).lower_bound(), cand, 0};
      if (!IsFeasible(presolved, sol, /*use_tolerance=*/true)) continue;
      ++num_feasible_candidates;
      const std::vector<double> presolved_sol = sol;
      postsolve.Postsolve(absl::MakeSpan(sol));
      EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true))
          << "y = " << cand << ", x = " << sol[0];
      TightSum obj_diff = InnerObjective(original, sol);
      obj_diff.AddProd(InnerObjective(presolved, presolved_sol),
                       /*negate=*/true);
      const double allowed = presolved.objective_max_rounding_error();
      EXPECT_FALSE(TightSum(obj_diff).Add(-allowed) > 0.0)
          << "y = " << cand << ", x = " << sol[0];
      EXPECT_FALSE(TightSum(obj_diff).Add(allowed) < 0.0)
          << "y = " << cand << ", x = " << sol[0];
    }
    EXPECT_GT(num_feasible_candidates, 0);
  }
  EXPECT_GT(num_substitutions, 100);
}

TEST(PresolveSingletonsTest, DefaultConstructedPostsolveIsNoOp) {
  SingletonColumnsPostsolve postsolve;
  EXPECT_TRUE(postsolve.empty());
  std::vector<double> sol = {1.5, -2.0, 3.25};
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_THAT(sol, ElementsAre(1.5, -2.0, 3.25));
}

TEST(PresolveSingletonsTest, PostsolveClampsOverflowingCandidateToFinite) {
  // `s1 + s2 + x + y == 0` with bounded `s1`, free `s2`, and anchored `x, y`.
  // Both `s1` and `s2` are substituted; an infeasible candidate with `x = y =
  // ±1e308` overflows `target_term` for `s2` and must clamp `s2` to `±DBL_MAX`
  // rather than leaving `±inf` for `s1`'s postsolve step.
  const sat::MipModelProto original =
      MakeMipModel({{0, 1}, {-kInfinity, kInfinity}, {0, 1, 1}, {0, 1, 2}},
                   {{{{0, 1}, {1, 1}, {2, 1}, {3, 1}}, 0, 0},
                    {{{2, 1}, {3, 1}}, 0, 2},
                    {{{2, 1}, {3, -1}}, -1, 1}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  ASSERT_EQ(postsolve.num_substituted_columns(), 2);

  constexpr double kMaxFinite = std::numeric_limits<double>::max();
  for (const double extreme : {1e308, -1e308}) {
    std::vector<double> sol = {0.0, 0.0, extreme, extreme};
    postsolve.Postsolve(absl::MakeSpan(sol));
    for (const double v : sol) {
      EXPECT_TRUE(std::isfinite(v));
    }
    EXPECT_EQ(sol[1], extreme > 0.0 ? -kMaxFinite : kMaxFinite);
    EXPECT_GE(sol[0], 0.0);
    EXPECT_LE(sol[0], 1.0);
  }
}

TEST(PresolveSingletonsTest, TightensAndSubstitutesFreeEpigraphColumns) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto original;
    sat::MipModelProto expected_zero_budget;
    sat::MipModelProto expected_substituted;
    std::vector<double> presolved_sol;
    std::vector<double> expected_sol;
  };
  const std::vector<Case> cases = {
      {"min_z_ge_x_plus_y",
       MakeMipModel({{-kInfinity, kInfinity, 1}, {0, 4}, {0, 4}},
                    {{{{0, 1}, {1, -1}, {2, -1}}, 0, kInfinity},
                     {{{1, 1}, {2, 1}}, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       MakeMipModel({{-kInfinity, kInfinity, 1}, {0, 4}, {0, 4}},
                    {{{{0, 1}, {1, -1}, {2, -1}}, 0, 0},
                     {{{1, 1}, {2, 1}}, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       MakeMipModel({{0, 0}, {0, 4, 1}, {0, 4, 1}},
                    {{{{1, 1}, {2, 1}}, 1}, {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       {0.0, 1.5, 0.75},
       {2.25, 1.5, 0.75}},
      {"max_z_le_5_minus_x_minus_y",
       MakeMipModel({{-kInfinity, kInfinity, -1}, {0, 4}, {0, 4}},
                    {{{{0, 1}, {1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, 1}}, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       MakeMipModel({{-kInfinity, kInfinity, -1}, {0, 4}, {0, 4}},
                    {{{{0, 1}, {1, 1}, {2, 1}}, 5, 5},
                     {{{1, 1}, {2, 1}}, 1},
                     {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance),
       MakeMipModel({{0, 0}, {0, 4, 1}, {0, 4, 1}},
                    {{{{1, 1}, {2, 1}}, 1}, {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                    kTolerance, /*offset=*/-5.0),
       {0.0, 1.5, 0.75},
       {2.75, 1.5, 0.75}},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    // With zero objective error budget, the inequality is tightened to an
    // equality, while substitution is skipped.
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0),
                MipPresolveStatus::kReduced);
      EXPECT_TRUE(postsolve.empty());
      EXPECT_THAT(wrapper.proto(), EqualsProto(tc.expected_zero_budget));
    }
    // With positive objective error budget, tightening to equality enables
    // substitution in the same column step.
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    const double obj_err = wrapper.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LT(obj_err, kTolerance);
    sat::MipModelProto expected = tc.expected_substituted;
    expected.set_objective_max_rounding_error(obj_err);
    EXPECT_THAT(wrapper.proto(), EqualsProto(expected));

    std::vector<double> sol = tc.presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol, tc.expected_sol);
    EXPECT_TRUE(IsFeasible(tc.original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(HaveSameExactObjective(tc.original, sol, wrapper.proto(),
                                       tc.presolved_sol));
  }
}

TEST(PresolveSingletonsTest, UpdatesCachedRowActivityOnBoundTightening) {
  // Exercises all incremental RowActivity bound-update paths on a small row
  // (also cross-checked against from-scratch recomputation in debug builds):
  // - `s1` (col 0) populates row 0's cached activity;
  // - `w1` (col 1) makes `w1 + v1 == 5` a singleton row tightening `v1` from
  //   `[-inf, +inf]` to `[3, 3]` (infinite-to-finite);
  // - `w2` (col 2) makes `w2 + v2 == 4` a singleton row tightening `v2` from
  //   `[0, 10]` to `[3, 3]` (finite-to-finite);
  // - integer `u` (col 3) has bounds `[0.5, 2.5]` rounded to `[1, 2]` in
  //   `ProcessCol()`;
  // - free `s2` (col 4) is then substituted, which only succeeds once `v1`'s
  //   infinite-bound counts are decremented to zero.
  {
    const sat::MipModelProto original = MakeMipModel(
        {{0, 1},
         {2, 2},
         {1, 1},
         {0.5, 2.5, 0.0, /*is_int=*/true},
         {-kInfinity, kInfinity},
         {-kInfinity, kInfinity},
         {0, 10},
         {0, 2, 1},
         {0, 2, 2}},
        {{{{0, 1}, {3, 1}, {4, 1}, {5, 1}, {6, 1}, {7, 1}, {8, 1}}, 10, 10},
         {{{1, 1}, {5, 1}}, 5, 5},
         {{{2, 1}, {6, 1}}, 4, 4},
         {{{5, 1}, {7, 1}}, -kInfinity, 20},
         {{{6, 1}, {8, 1}}, -kInfinity, 20},
         {{{7, 1}, {8, 1}}, 1},
         {{{7, 1}, {8, -1}}, -kInfinity, 1}},
        kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 2);
    const sat::MipModelProto& presolved = wrapper.proto();
    std::vector<double> presolved_sol = {presolved.variables(0).lower_bound(),
                                         2.0,
                                         1.0,
                                         1.0,
                                         presolved.variables(4).lower_bound(),
                                         3.0,
                                         3.0,
                                         1.0,
                                         0.5};
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, presolved, presolved_sol));
  }
  // Exercises `EliminateColAtWitness()` tightening bounds in place on an
  // inexact shift (`1.0 - (-1e-20) * 2.0`) while row 0's activity is cached:
  // - `s1` (col 0, `[0, +inf]`) is substituted from the equality, populating
  //   row 0's cached activity and relaxing row 0 to `<= 1.0`;
  // - `t` (col 1, `[1, 2]`, coeff `-1e-20`) fails exact shifting at witness
  //   `2.0` and tightens to `[2, 2]` in place, updating the cached activity;
  // - `s2` (col 2, `[0, 100]`, cost `-1`) then calls `GetRowActivity(0)`
  //   (cross-checked from scratch in debug builds) and is substituted.
  {
    const sat::MipModelProto original = MakeMipModel(
        {{0, kInfinity}, {1, 2}, {0, 100, -1}, {0, 2, 1}, {0, 2, 2}},
        {{{{0, 1}, {1, -1e-20}, {2, 1}, {3, 1}, {4, 1}}, 1.0, 1.0},
         {{{3, 1}, {4, 1}}, 0.0, 0.5},
         {{{3, 1}, {4, -1}}, -1.0, 1.0}},
        kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 2);
    EXPECT_EQ(wrapper.variables(1).lower_bound(), 2.0);
    EXPECT_EQ(wrapper.variables(1).upper_bound(), 2.0);
  }
}

TEST(PresolveSingletonsTest, InterleavedBoundTighteningInLongRowStaysLinear) {
  // Mirrors a long row with `k` zero-cost singleton columns interleaved with
  // variables tightened from `[-inf, +inf]` to `[1, 1]` by 2-term rows.
  // Invalidating cached row activity on each bound change would rescan the long
  // row `k` times (`O(k * L)`); incremental updates keep it `O(L + k)` and
  // allow the trailing free singleton `z` to be substituted once all `v_i` are
  // bounded.
  constexpr int kNumPairs = 10000;
  std::vector<MipVarSpec> vars;
  vars.reserve(3 * kNumPairs + 3);
  std::vector<std::pair<int, double>> long_row_terms;
  long_row_terms.reserve(2 * kNumPairs + 3);
  std::vector<MipRowSpec> cts;
  cts.reserve(kNumPairs + 3);
  cts.push_back({});  // Placeholder for the long row at index 0.
  for (int i = 0; i < kNumPairs; ++i) {
    const int s_i = 3 * i;
    const int w_i = 3 * i + 1;
    const int v_i = 3 * i + 2;
    vars.push_back({0.0, 1.0});
    vars.push_back({1.0, 1.0});
    vars.push_back({-kInfinity, kInfinity});
    long_row_terms.push_back({s_i, 1.0});
    long_row_terms.push_back({v_i, 1.0});
    cts.push_back({{{w_i, 1.0}, {v_i, 1.0}}, 2.0, 2.0});
  }
  const int z = 3 * kNumPairs;
  const int x = 3 * kNumPairs + 1;
  const int y = 3 * kNumPairs + 2;
  vars.push_back({-kInfinity, kInfinity});
  vars.push_back({0.0, 5.0, 1.0});
  vars.push_back({0.0, 5.0, 2.0});
  long_row_terms.push_back({z, 1.0});
  long_row_terms.push_back({x, 1.0});
  long_row_terms.push_back({y, 1.0});
  cts[0] = {std::move(long_row_terms), 5.0, 5.0};
  cts.push_back({{{x, 1.0}, {y, 1.0}}, 1.0});
  cts.push_back({{{x, 1.0}, {y, -1.0}}, -kInfinity, 4.0});

  const sat::MipModelProto original =
      MakeMipModel(vars, cts, /*default_tol=*/1e-2);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), kNumPairs + 1);
  const sat::MipModelProto& presolved = wrapper.proto();
  ASSERT_EQ(presolved.constraints_size(), 2);

  std::vector<double> presolved_sol(3 * kNumPairs + 3, 0.0);
  for (int i = 0; i < kNumPairs; ++i) {
    presolved_sol[3 * i] = presolved.variables(3 * i).lower_bound();
    presolved_sol[3 * i + 1] = 1.0;
    presolved_sol[3 * i + 2] = 1.0;
  }
  presolved_sol[z] = presolved.variables(z).lower_bound();
  presolved_sol[x] = 2.0;
  presolved_sol[y] = 1.5;
  ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
  std::vector<double> sol = presolved_sol;
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
  EXPECT_TRUE(HaveSameExactObjective(original, sol, presolved, presolved_sol));
}

// Returns every integer point of `model`'s variable box, which must be finite.
std::vector<std::vector<double>> IntegerBoxPoints(
    const sat::MipModelProto& model) {
  std::vector<std::vector<double>> points = {{}};
  for (const sat::MipVariableProto& var : model.variables()) {
    CHECK(std::isfinite(var.lower_bound()));
    CHECK(std::isfinite(var.upper_bound()));
    std::vector<std::vector<double>> next;
    for (const std::vector<double>& point : points) {
      for (double v = std::ceil(var.lower_bound()); v <= var.upper_bound();
           v += 1.0) {
        next.push_back(point);
        next.back().push_back(v);
      }
    }
    points = std::move(next);
  }
  return points;
}

// Checks that every exactly-feasible integer point of `presolved` maps back
// through `postsolve` to an exactly-feasible point of `original` with the same
// exact objective, and returns the number of such points.
int ExpectExactIntegerPostsolve(const sat::MipModelProto& original,
                                const sat::MipModelProto& presolved,
                                const SingletonColumnsPostsolve& postsolve) {
  int num_feasible = 0;
  for (const std::vector<double>& presolved_sol : IntegerBoxPoints(presolved)) {
    if (!IsFeasible(presolved, presolved_sol)) continue;
    ++num_feasible;
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol)) << absl::StrJoin(presolved_sol, ",")
                                           << " -> " << absl::StrJoin(sol, ",");
    EXPECT_TRUE(HaveSameExactObjective(original, sol, presolved, presolved_sol))
        << absl::StrJoin(presolved_sol, ",");
  }
  return num_feasible;
}

TEST(PresolveSingletonsTest, SubstitutesIntegerSingletonColumnsExactly) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto original;
    sat::MipModelProto expected;
  };
  // In every case, `x0` is the only singleton column, all row variables are
  // integer, and every coefficient and finite bound of row 0 is an integer
  // multiple of `x0`'s coefficient. Rows have zero tolerance and there is no
  // objective error budget.
  const std::vector<Case> cases = {
      // `2 * x0 + 4 * x1 - 2 * x2 in [2, 8]` with `x0 in [0, 3]` relaxes to
      // `4 * x1 - 2 * x2 in [-4, 8]`.
      {"zero_cost_two_sided",
       MakeMipModel({{0, 3, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
                    {{{{0, 2}, {1, 4}, {2, -2}}, 2, 8},
                     {{{1, 1}, {2, 1}}, -kInfinity, 10},
                     {{{1, 1}, {2, -1}}, -kInfinity, 10}}),
       MakeMipModel({{0, 0, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
                    {{{{1, 4}, {2, -2}}, -4, 8},
                     {{{1, 1}, {2, 1}}, -kInfinity, 10},
                     {{{1, 1}, {2, -1}}, -kInfinity, 10}})},
      // `-3 * x0 + 6 * x1 - 3 * x2 in [-9, 3]` with `x0 in [-1, 2]` relaxes to
      // `6 * x1 - 3 * x2 in [-12, 9]`.
      {"zero_cost_negative_coeff",
       MakeMipModel({{-1, 2, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
                    {{{{0, -3}, {1, 6}, {2, -3}}, -9, 3},
                     {{{1, 1}, {2, 1}}, -kInfinity, 10},
                     {{{1, 1}, {2, -1}}, -kInfinity, 10}}),
       MakeMipModel({{0, 0, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
                    {{{{1, 6}, {2, -3}}, -12, 9},
                     {{{1, 1}, {2, 1}}, -kInfinity, 10},
                     {{{1, 1}, {2, -1}}, -kInfinity, 10}})},
      // `min -x0 + x1` with `x0 + x1 == 10` relaxes to `x1 in [5, 10]` (folded)
      // and moves `x0`'s cost onto `x1` without any objective error.
      {"costed_equality",
       MakeMipModel({{0, 5, -1, true}, {0, 10, 1, true}, {0, 3, 0, true}},
                    {{{{0, 1}, {1, 1}}, 10, 10},
                     {{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}}),
       MakeMipModel({{0, 0, 0, true}, {5, 10, 2, true}, {0, 3, 0, true}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 12},
                     {{{1, 1}, {2, -1}}, -kInfinity, 9}},
                    /*default_tol=*/0.0, /*offset=*/-10.0)},
      // `min -x0 + x1` with `x0 + x1 <= 4` blocking `x0 <= 100`.
      {"costed_blocked_inequality",
       MakeMipModel({{0, 100, -1, true}, {0, 3, 1, true}, {0, 3, 0, true}},
                    {{{{0, 1}, {1, 1}}, -kInfinity, 4},
                     {{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}}),
       MakeMipModel({{0, 0, 0, true}, {0, 3, 2, true}, {0, 3, 0, true}},
                    {{{{1, 1}, {2, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1}},
                    /*default_tol=*/0.0, /*offset=*/-4.0)},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.expected));
    EXPECT_GT(
        ExpectExactIntegerPostsolve(tc.original, wrapper.proto(), postsolve),
        0);
  }
}

TEST(PresolveSingletonsTest,
     SkipsIntegerSingletonColumnsWithoutIntegralRatios) {
  struct Case {
    absl::string_view name;
    std::vector<MipVarSpec> vars;
    MipRowSpec row;
  };
  // `x0` is the only singleton column, in row 0.
  const std::vector<Case> cases = {
      {"non_integral_coeff_ratio",
       {{0, 3, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
       {{{0, 2}, {1, 3}, {2, -2}}, 2, 8}},
      {"non_integral_bound_ratio",
       {{0, 3, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
       {{{0, 2}, {1, 4}, {2, -2}}, 1, 8}},
      {"coeff_not_smallest",
       {{0, 3, 0, true}, {0, 5, 0, true}, {0, 5, 0, true}},
       {{{0, 2}, {1, 1}, {2, -2}}, 2, 8}},
      {"continuous_row_variable",
       {{0, 3, 0, true}, {0, 5, 0, true}, {0, 5}},
       {{{0, 2}, {1, 4}, {2, -2}}, 2, 8}},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    // Positive tolerance would allow substituting a continuous column, but not
    // an integer one.
    for (const double tolerance : {0.0, kTolerance}) {
      const sat::MipModelProto model =
          MakeMipModel(tc.vars,
                       {tc.row,
                        {{{1, 1}, {2, 1}}, -kInfinity, 10},
                        {{{1, 1}, {2, -1}}, -kInfinity, 10}},
                       tolerance);
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/1e-3),
                MipPresolveStatus::kReduced);
      EXPECT_TRUE(postsolve.empty());
      EXPECT_THAT(wrapper.proto(), EqualsProto(model));
    }
  }
}

TEST(PresolveSingletonsTest, IntegerSubstitutionKeepsOptimumAndPostsolves) {
  // Random small pure-integer models, checked by enumeration: the presolved
  // optimum equals the original one, and every feasible presolved point maps
  // back to a feasible original point with the same objective (within the
  // charged objective error for positive-tolerance rows).
  const std::vector<double> coeffs = {1.0, -1.0, 1.0, 2.0, -2.0, 3.0, 4.0};
  const std::vector<double> costs = {0.0, 0.0, 1.0, -1.0, 2.0};
  std::mt19937 random(4321);
  int num_substitutions = 0;
  for (int trial = 0; trial < 600; ++trial) {
    const double tolerance = trial % 2 == 0 ? 0.0 : kTolerance;
    std::vector<MipVarSpec> vars;
    for (int j = 0; j < 4; ++j) {
      const double lb = -static_cast<double>(random() % 3);
      vars.push_back(
          {lb, lb + 1.0 + random() % 3, costs[random() % costs.size()], true});
    }
    std::vector<MipRowSpec> rows;
    for (int i = 0; i < 3; ++i) {
      MipRowSpec row;
      const int first = random() % 4;
      const int num_terms = 2 + random() % 2;
      for (int t = 0; t < num_terms; ++t) {
        row.terms.push_back(
            {(first + t) % 4, coeffs[random() % coeffs.size()]});
      }
      const double scale = 1.0 + random() % 2;
      const double lb = scale * (static_cast<double>(random() % 7) - 4.0);
      const double ub = lb + scale * (random() % 4);
      if (random() % 4 != 0) row.lb = lb;
      if (random() % 4 != 0) row.ub = ub;
      rows.push_back(std::move(row));
    }
    const sat::MipModelProto original = MakeMipModel(vars, rows, tolerance);
    SCOPED_TRACE(absl::StrCat("trial ", trial, ": ", original));

    std::optional<double> original_min;
    for (const std::vector<double>& x : IntegerBoxPoints(original)) {
      if (!IsFeasible(original, x)) continue;
      const double obj = ExactUserObjective(original, x);
      if (!original_min.has_value() || obj < *original_min) original_min = obj;
    }

    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    const MipPresolveStatus status = PresolveSingletons(
        &wrapper, /*logger=*/nullptr, &postsolve, /*max_objective_error=*/1e-3);
    if (status == MipPresolveStatus::kInfeasible) {
      EXPECT_FALSE(original_min.has_value());
      continue;
    }
    ASSERT_EQ(status, MipPresolveStatus::kReduced);
    num_substitutions += postsolve.num_substituted_columns();
    const sat::MipModelProto& presolved = wrapper.proto();
    const double allowed = presolved.objective_max_rounding_error();
    if (tolerance == 0.0) EXPECT_EQ(allowed, 0.0);

    std::optional<double> presolved_min;
    for (const std::vector<double>& presolved_sol :
         IntegerBoxPoints(presolved)) {
      if (!IsFeasible(presolved, presolved_sol)) continue;
      const double obj = ExactUserObjective(presolved, presolved_sol);
      if (!presolved_min.has_value() || obj < *presolved_min) {
        presolved_min = obj;
      }
      std::vector<double> sol = presolved_sol;
      postsolve.Postsolve(absl::MakeSpan(sol));
      EXPECT_TRUE(IsFeasible(original, sol))
          << absl::StrJoin(presolved_sol, ",") << " -> "
          << absl::StrJoin(sol, ",");
      TightSum obj_diff = InnerObjective(original, sol);
      obj_diff.AddProd(InnerObjective(presolved, presolved_sol),
                       /*negate=*/true);
      EXPECT_FALSE(TightSum(obj_diff).Add(-allowed) > 0.0);
      EXPECT_FALSE(TightSum(obj_diff).Add(allowed) < 0.0);
    }
    EXPECT_EQ(presolved_min, original_min);
  }
  EXPECT_GT(num_substitutions, 100);
}

TEST(PresolveSingletonsTest, SubstitutesManyIntegerSingletonColumnsInLongRow) {
  // Rescanning the long row for the integrality check of each of its `k`
  // integer singleton columns would take `O(k * L)` time; the cached row
  // integrality summary keeps it `O(L + k)`.
  constexpr int kNumSingletons = 50000;
  std::vector<MipVarSpec> vars;
  vars.reserve(kNumSingletons + 2);
  std::vector<std::pair<int, double>> terms;
  terms.reserve(kNumSingletons + 2);
  for (int i = 0; i < kNumSingletons; ++i) {
    vars.push_back({0.0, 1.0, 0.0, true});
    terms.push_back({i, i % 2 == 0 ? 1.0 : -1.0});
  }
  const int x = kNumSingletons;
  const int y = kNumSingletons + 1;
  // The wide bounds of `x` and `y` keep the relaxed long row from becoming
  // implied by variable bounds, so it is never removed as trivial.
  vars.push_back({0.0, 1e6, 1.0, true});
  vars.push_back({0.0, 1e6, 2.0, true});
  terms.push_back({x, 2.0});
  terms.push_back({y, 3.0});
  const sat::MipModelProto original =
      MakeMipModel(vars, {{std::move(terms), 5.0, 6.0},
                          {{{x, 1.0}, {y, 1.0}}, 1.0},
                          {{{x, 1.0}, {y, -1.0}}, -kInfinity, 4.0}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), kNumSingletons);
  const sat::MipModelProto& presolved = wrapper.proto();
  ASSERT_EQ(presolved.constraints_size(), 3);
  EXPECT_THAT(presolved.constraints(0).vars(), ElementsAre(x, y));
  EXPECT_EQ(presolved.constraints(0).lower_bound(), 5.0 - kNumSingletons / 2);
  EXPECT_EQ(presolved.constraints(0).upper_bound(), 6.0 + kNumSingletons / 2);

  for (const auto& [xv, yv] :
       std::vector<std::pair<double, double>>{{1.0, 1.0}, {4.0, 3.0}}) {
    std::vector<double> presolved_sol(kNumSingletons + 2, 0.0);
    presolved_sol[x] = xv;
    presolved_sol[y] = yv;
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_TRUE(IsFeasible(original, sol));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, presolved, presolved_sol));
  }
}

TEST(PresolveSingletonsTest, DropsOneSidedRowOfSlackUnboundedZeroCostColumn) {
  struct Case {
    absl::string_view name;
    sat::MipModelProto original;
    sat::MipModelProto expected;
    // Values of `x1` in presolved solutions, and the expected restored `x0`.
    std::vector<std::pair<double, double>> x1_and_x0;
  };
  // In every case, `x0` is the only singleton column, has zero cost, and is
  // unbounded in the direction adding slack to the only finite side of row 0.
  // Rows have zero tolerance, and no integrality ratio condition holds.
  const std::vector<Case> cases = {
      // `x0 + x1 >= 3` with continuous `x0 >= 0`: `x0 = max(0, 3 - x1)`.
      {"continuous",
       MakeMipModel({{0, kInfinity}, {-100, 10}, {0, 5}},
                    {{{{0, 1}, {1, 1}}, 3},
                     {{{1, 1}, {2, 1}}, -1000},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       MakeMipModel(
           {{0, 0}, {-100, 10}, {0, 5}},
           {{{{1, 1}, {2, 1}}, -1000}, {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       {{0.5, 2.5}, {5.0, 0.0}, {-100.0, 103.0}}},
      // `2 * x0 + 3 * x1 >= 7` with integer `x0 >= 0` and continuous `x1`:
      // `x0 = max(0, ceil((7 - 3 * x1) / 2))`.
      {"integer",
       MakeMipModel({{0, kInfinity, 0, true}, {-100, 10}, {0, 5}},
                    {{{{0, 2}, {1, 3}}, 7},
                     {{{1, 1}, {2, 1}}, -1000},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       MakeMipModel(
           {{0, 0, 0, true}, {-100, 10}, {0, 5}},
           {{{{1, 1}, {2, 1}}, -1000}, {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       {{0.1, 4.0}, {1.0, 2.0}, {3.0, 0.0}, {-100.0, 154.0}}},
      // `-3 * x0 + x1 <= 5` with integer `x0 >= -4`:
      // `x0 = max(-4, ceil((x1 - 5) / 3))`.
      {"integer_negative_coeff_upper_side",
       MakeMipModel({{-4, kInfinity, 0, true}, {-100, 100}, {0, 5}},
                    {{{{0, -3}, {1, 1}}, -kInfinity, 5},
                     {{{1, 1}, {2, 1}}, -1000},
                     {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       MakeMipModel(
           {{0, 0, 0, true}, {-100, 100}, {0, 5}},
           {{{{1, 1}, {2, 1}}, -1000}, {{{1, 1}, {2, -1}}, -kInfinity, 1000}}),
       {{6.0, 1.0}, {8.0, 1.0}, {9.0, 2.0}, {-100.0, -4.0}}},
  };
  for (const Case& tc : cases) {
    SCOPED_TRACE(tc.name);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(tc.original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    EXPECT_THAT(wrapper.proto(), EqualsProto(tc.expected));
    for (const auto& [x1, x0] : tc.x1_and_x0) {
      SCOPED_TRACE(absl::StrCat("x1 = ", x1));
      const std::vector<double> presolved_sol = {0.0, x1, 0.0};
      ASSERT_TRUE(IsFeasible(wrapper.proto(), presolved_sol));
      std::vector<double> sol = presolved_sol;
      postsolve.Postsolve(absl::MakeSpan(sol));
      EXPECT_EQ(sol[0], x0);
      EXPECT_TRUE(IsFeasible(tc.original, sol));
      EXPECT_TRUE(HaveSameExactObjective(tc.original, sol, wrapper.proto(),
                                         presolved_sol));
    }
  }
}

TEST(PresolveSingletonsTest, KeepsOneSidedRowWhenRestIsUnbounded) {
  // Zero-cost `x0 >= 0` in `x0 + x1 >= 3` is unbounded on the slack side, but
  // for free `x1` restoring the row could require an arbitrarily large `x0`,
  // so the zero-tolerance row is kept.
  const sat::MipModelProto model = MakeMipModel(
      {{0, kInfinity}, {}, {0, 5}}, {{{{0, 1}, {1, 1}}, 3},
                                     {{{1, 1}, {2, 1}}, -1000},
                                     {{{1, 1}, {2, -1}}, -kInfinity, 1000}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(postsolve.empty());
  EXPECT_THAT(wrapper.proto(), EqualsProto(model));
}

TEST(PresolveSingletonsTest,
     KeepsOneSidedRowWhenSlackUnboundedProductOverflows) {
  // `-1e300 * x0 + y1 + y2 + y3 >= 0` with `x0 <= 1e15` and
  // `y_i in [0, 0.7 * DBL_MAX]` has `max_abs = 1e15 <= 2^53`, but
  // `|a| * max_abs = 1e315` overflows `double`. Dropping the row would allow
  // `y1 + y2 + y3 = 2.1 * DBL_MAX` to underflow `target_term` in Postsolve()
  // and clamp `x0` to `1e15`, leaving the row violated. Both continuous and
  // integer `x0` must keep the row.
  const double large_ub = 0.7 * std::numeric_limits<double>::max();
  for (const bool is_int : {false, true}) {
    SCOPED_TRACE(is_int ? "integer" : "continuous");
    const sat::MipModelProto model =
        MakeMipModel({{-kInfinity, 1e15, 0.0, is_int},
                      {0, large_ub},
                      {0, large_ub},
                      {0, large_ub}},
                     {{{{0, -1e300}, {1, 1}, {2, 1}, {3, 1}}, 0},
                      {{{1, 1}, {2, -1}}, -kInfinity, 1},
                      {{{2, 1}, {3, -1}}, -kInfinity, 1},
                      {{{3, 1}, {1, -1}}, -kInfinity, 1}});
    sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    EXPECT_THAT(wrapper.proto(), EqualsProto(model));
  }
}

TEST(PresolveSingletonsTest,
     PostsolvesDroppedOneSidedRowWithSubnormalTargetTermExactly) {
  // `2^-1000 * x0 + 2^-500 * y + 2^-500 * z >= 0` with continuous `x0 >= 0`,
  // `y in [-2^-574, 0]`, and `z in [-2^-575, 0]`. At `y = -2^-574`,
  // `z = -2^-575`, `target_term = 1.5 * 2^-1074` is subnormal, and Postsolve()
  // must still restore a finite `x0 >= 0` satisfying the row exactly.
  const double c_x = std::ldexp(1.0, -1000);
  const double c_yz = std::ldexp(1.0, -500);
  const double y_lb = -std::ldexp(1.0, -574);
  const double z_lb = -std::ldexp(1.0, -575);
  const sat::MipModelProto original =
      MakeMipModel({{0, kInfinity}, {y_lb, 0.0}, {z_lb, 0.0}},
                   {{{{0, c_x}, {1, c_yz}, {2, c_yz}}, 0.0},
                    {{{1, 1.0}, {2, -1.0}}, -kInfinity, 0.0},
                    {{{1, 1.0}, {2, 1.0}}, -kInfinity, z_lb}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  EXPECT_EQ(wrapper.num_constraints(), 2);

  const std::vector<double> presolved_sol = {0.0, y_lb, z_lb};
  ASSERT_TRUE(IsFeasible(wrapper.proto(), presolved_sol));
  std::vector<double> sol = presolved_sol;
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_TRUE(std::isfinite(sol[0]));
  EXPECT_GE(sol[0], 0.0);
  EXPECT_TRUE(IsFeasible(original, sol));
  EXPECT_TRUE(
      HaveSameExactObjective(original, sol, wrapper.proto(), presolved_sol));
}

TEST(PresolveSingletonsTest, SubstitutesCostedColumnWithInexactCostTransfer) {
  // Continuous row with non-dyadic `cost / a = 1 / 3`:
  // `min x0`, `3 * x0 + x1 + 2 * x2 == 5`, free `x0`, bounded `x1, x2`.
  {
    const sat::MipModelProto original =
        MakeMipModel({{-kInfinity, kInfinity, 1}, {0, 4}, {0, 4}},
                     {{{{0, 3}, {1, 1}, {2, 2}}, 5, 5},
                      {{{1, 1}, {2, 1}}, 1},
                      {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                     kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    const sat::MipModelProto& presolved = wrapper.proto();
    EXPECT_EQ(presolved.constraints_size(), 2);
    EXPECT_DOUBLE_EQ(presolved.variables(1).objective_coefficient(),
                     -1.0 / 3.0);
    EXPECT_DOUBLE_EQ(presolved.variables(2).objective_coefficient(),
                     -2.0 / 3.0);
    EXPECT_DOUBLE_EQ(presolved.objective_offset(), 5.0 / 3.0);
    const double obj_err = presolved.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LE(obj_err, 1e-3);

    for (const std::vector<double>& presolved_sol :
         std::vector<std::vector<double>>{
             {0.0, 1.0, 0.5}, {0.0, 2.0, 1.0}, {0.0, 0.0, 4.0}}) {
      ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
      std::vector<double> sol = presolved_sol;
      postsolve.Postsolve(absl::MakeSpan(sol));
      EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
      TightSum diff = InnerObjective(original, sol);
      diff.AddProd(InnerObjective(presolved, presolved_sol), /*negate=*/true);
      TightSum lo = diff;
      lo.Add(obj_err);
      TightSum hi = diff;
      hi.Add(-obj_err);
      EXPECT_GE(lo, 0.0);
      EXPECT_LE(hi, 0.0);
    }
  }

  // Integer row with `HasIntegralRatios()` and inexact shifted cost/offset
  // (`a = 3, cost = 0.1`, `3 * x0 + 3 * x1 + 6 * x2 == 9`).
  {
    const sat::MipModelProto original =
        MakeMipModel({{0, 5, 0.1, true}, {0, 4, 1.0, true}, {0, 4, 0.0, true}},
                     {{{{0, 3}, {1, 3}, {2, 6}}, 9, 9},
                      {{{1, 1}, {2, 1}}, 1},
                      {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                     kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-3),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    const sat::MipModelProto& presolved = wrapper.proto();
    const double obj_err = presolved.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LE(obj_err, 1e-3);

    const std::vector<double> presolved_sol = {0.0, 1.0, 1.0};
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol[0], 0.0);
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    TightSum diff = InnerObjective(original, sol);
    diff.AddProd(InnerObjective(presolved, presolved_sol), /*negate=*/true);
    TightSum lo = diff;
    lo.Add(obj_err);
    TightSum hi = diff;
    hi.Add(-obj_err);
    EXPECT_GE(lo, 0.0);
    EXPECT_LE(hi, 0.0);
  }
}

TEST(PresolveSingletonsTest,
     ExactCancellationUnderNonDyadicMultiplierAllowsUnboundedOtherVar) {
  // `a = 3, cost = 1`, `coeff_1 = 3, old_cost_1 = 1` gives exact cancellation
  // `1 - (1 / 3) * 3 == 0`, so substitution succeeds even with unbounded `x1`
  // and charges zero cost-transfer error.
  const sat::MipModelProto original =
      MakeMipModel({{0, 5, 1.0, true},
                    {-kInfinity, kInfinity, 1.0, true},
                    {0, 4, 1.0, true}},
                   {{{{0, 3}, {1, 3}, {2, 3}}, 6, 6},
                    {{{1, 1}, {2, 1}}, 0},
                    {{{1, 1}, {2, -1}}, -kInfinity, 4}});
  sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/0.0),
            MipPresolveStatus::kReduced);
  EXPECT_EQ(postsolve.num_substituted_columns(), 1);
  const sat::MipModelProto& presolved = wrapper.proto();
  EXPECT_EQ(presolved.variables(1).objective_coefficient(), 0.0);
  EXPECT_EQ(presolved.variables(2).objective_coefficient(), 0.0);
  EXPECT_DOUBLE_EQ(presolved.objective_offset(), 2.0);
  EXPECT_EQ(presolved.objective_max_rounding_error(), 0.0);

  const std::vector<double> presolved_sol = {0.0, 0.0, 1.0};
  ASSERT_TRUE(IsFeasible(presolved, presolved_sol));
  std::vector<double> sol = presolved_sol;
  postsolve.Postsolve(absl::MakeSpan(sol));
  EXPECT_EQ(sol[0], 1.0);
  EXPECT_TRUE(IsFeasible(original, sol));
  EXPECT_TRUE(HaveSameExactObjective(original, sol, presolved, presolved_sol));
}

TEST(PresolveSingletonsTest, RefusesInexactCostTransferOnUnboundedOtherVar) {
  // `a = 3, cost = 1`, `coeff_1 = 1, old_cost_1 = 0` has non-zero rounding
  // error on unbounded `x1`, so the substitution must be refused.
  const sat::MipModelProto model =
      MakeMipModel({{0, 5, 1.0}, {-kInfinity, kInfinity, 0.0}, {0, 4, 1.0}},
                   {{{{0, 3}, {1, 1}, {2, 3}}, 6, 6},
                    {{{1, 1}, {2, 1}}, 0},
                    {{{1, 1}, {2, -1}}, -kInfinity, 4}},
                   kTolerance);
  sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
  SingletonColumnsPostsolve postsolve;
  ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                               /*max_objective_error=*/1.0),
            MipPresolveStatus::kReduced);
  EXPECT_TRUE(postsolve.empty());
  EXPECT_THAT(wrapper.proto(), EqualsProto(model));
}

TEST(PresolveSingletonsTest,
     RefusesCostedSubstitutionWhenCostOrOffsetRoundingExceedsBudget) {
  const double two_54 = std::ldexp(1.0, 54);
  // Inexact cost update `2^54 - 1.0` on `x1 in [0, 1000]` charges `1000.0` to
  // `objective_max_rounding_error` (with zero-tolerance integer row).
  {
    const sat::MipModelProto model = MakeMipModel(
        {{0, 5, 1.0, true}, {0, 1000, two_54, true}, {0, 4, 0.0, true}},
        {{{{0, 1}, {1, 1}, {2, 1}}, 5, 5},
         {{{1, 1}, {2, 1}}, 0},
         {{{1, 1}, {2, -1}}, -kInfinity, 1000}});
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/999.0),
                MipPresolveStatus::kReduced);
      EXPECT_TRUE(postsolve.empty());
      EXPECT_THAT(wrapper.proto(), EqualsProto(model));
    }
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/1000.0),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(postsolve.num_substituted_columns(), 1);
      EXPECT_DOUBLE_EQ(wrapper.objective_max_rounding_error(), 1000.0);
    }
  }

  // Inexact offset update `2^54 + 1.0` charges `1.0` to
  // `objective_max_rounding_error` (with zero-tolerance integer row).
  {
    const sat::MipModelProto model =
        MakeMipModel({{0, 5, 1.0, true}, {0, 4, 0.0, true}, {0, 4, 0.0, true}},
                     {{{{0, 1}, {1, 1}, {2, 1}}, 1, 1},
                      {{{1, 1}, {2, 1}}, 0},
                      {{{1, 1}, {2, -1}}, -kInfinity, 4}},
                     /*default_tol=*/0.0, /*offset=*/two_54);
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.5),
                MipPresolveStatus::kReduced);
      EXPECT_TRUE(postsolve.empty());
      EXPECT_THAT(wrapper.proto(), EqualsProto(model));
    }
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/1.0),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(postsolve.num_substituted_columns(), 1);
      EXPECT_DOUBLE_EQ(wrapper.objective_max_rounding_error(), 1.0);
    }
  }
}

TEST(PresolveSingletonsTest,
     DeletedRowCostedSubstitutionChargesOnlyTwiceMargin) {
  // Continuous free `x0` in `x0 - x1 - x2 == 0` with large tolerance `1e-3`
  // and small objective budget `1e-6`: `|cost / a| * tolerance > budget`, but
  // since the row is deleted, only `|cost / a| * 2 * margin <= budget` is
  // charged.
  {
    const sat::MipModelProto original =
        MakeMipModel({{-kInfinity, kInfinity, 1}, {0, 4}, {0, 4}},
                     {{{{0, 1}, {1, -1}, {2, -1}}, 0, 0},
                      {{{1, 1}, {2, 1}}, 1},
                      {{{1, 1}, {2, -1}}, -kInfinity, 2}},
                     /*default_tol=*/1e-3);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-6),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    EXPECT_EQ(wrapper.num_constraints(), 2);
    const double obj_err = wrapper.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LE(obj_err, 1e-6);

    const std::vector<double> presolved_sol = {0.0, 1.5, 0.5};
    ASSERT_TRUE(
        IsFeasible(wrapper.proto(), presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol[0], 2.0);
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, wrapper.proto(), presolved_sol));
  }

  // Integer free `x0` in `x0 - x1 - x2 == 0` with `tolerance = 1e-3`, exact
  // cost transfer, and `max_objective_error = 0.0`: since the row is deleted
  // and `margin == 0`, zero error is charged and the substitution succeeds.
  {
    const sat::MipModelProto original = MakeMipModel(
        {{-kInfinity, kInfinity, 1, true}, {0, 4, 0, true}, {0, 4, 0, true}},
        {{{{0, 1}, {1, -1}, {2, -1}}, 0, 0},
         {{{1, 1}, {2, 1}}, 1},
         {{{1, 1}, {2, -1}}, -kInfinity, 2}},
        /*default_tol=*/1e-3);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    EXPECT_EQ(wrapper.num_constraints(), 2);
    EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);

    const std::vector<double> presolved_sol = {0.0, 2.0, 1.0};
    ASSERT_TRUE(
        IsFeasible(wrapper.proto(), presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol[0], 3.0);
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, wrapper.proto(), presolved_sol));
  }
}

TEST(PresolveSingletonsTest,
     ZeroToleranceIntegerInexactCostTransferUpdatesObjectiveError) {
  // Zero-tolerance integer row where `1.0 - 1e-16` rounds to `1.0` on `x1`:
  // refused when `max_objective_error == 0.0`, accepted with positive
  // `objective_max_rounding_error` when `max_objective_error > 0.0`.
  const sat::MipModelProto original =
      MakeMipModel({{0, 5, 1e-16, true}, {0, 4, 1.0, true}, {0, 4, 0.0, true}},
                   {{{{0, 1}, {1, 1}, {2, 1}}, 3, 3},
                    {{{1, 1}, {2, 1}}, 1},
                    {{{1, 1}, {2, -1}}, -kInfinity, 2}});
  {
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);
    EXPECT_THAT(wrapper.proto(), EqualsProto(original));
  }
  {
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-12),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    const sat::MipModelProto& presolved = wrapper.proto();
    const double obj_err = presolved.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LE(obj_err, 1e-12);

    const std::vector<double> presolved_sol = {0.0, 2.0, 1.0};
    ASSERT_TRUE(IsFeasible(presolved, presolved_sol));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol[0], 0.0);
    EXPECT_TRUE(IsFeasible(original, sol));
    TightSum diff = InnerObjective(original, sol);
    diff.AddProd(InnerObjective(presolved, presolved_sol), /*negate=*/true);
    TightSum lo = diff;
    lo.Add(obj_err);
    TightSum hi = diff;
    hi.Add(-obj_err);
    EXPECT_GE(lo, 0.0);
    EXPECT_LE(hi, 0.0);
  }
}

TEST(PresolveSingletonsTest,
     ImpliedFreeBoundedCostedColumnChargesOnlyTwiceMargin) {
  // Finite bounds `x0 in [0, 20000]` with `cost = 1` in
  // `-x0 + 500 * x1 + 500 * x2 == 0` where `x1, x2 in [0, 5]` (`rest in
  // [0, 5000]`). The exact postsolve root `x0 = rest` always lies in
  // `[0, 20000]`, so only `2 * margin << 1e-8` is charged (even with
  // `tolerance = 1e-6`), and `MaybeRemoveTrivialRow()` deletes the relaxed row.
  {
    const sat::MipModelProto original =
        MakeMipModel({{0, 20000, 1.0}, {0, 5}, {0, 5}},
                     {{{{0, -1}, {1, 500}, {2, 500}}, 0, 0},
                      {{{1, 1}, {2, 1}}, 1},
                      {{{1, 1}, {2, -1}}, -kInfinity, 3}},
                     kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(original);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(postsolve.num_substituted_columns(), 1);
    EXPECT_EQ(wrapper.num_constraints(), 2);
    const double obj_err = wrapper.objective_max_rounding_error();
    EXPECT_GT(obj_err, 0.0);
    EXPECT_LE(obj_err, 1e-8);

    const std::vector<double> presolved_sol = {0.0, 2.0, 1.0};
    ASSERT_TRUE(
        IsFeasible(wrapper.proto(), presolved_sol, /*use_tolerance=*/true));
    std::vector<double> sol = presolved_sol;
    postsolve.Postsolve(absl::MakeSpan(sol));
    EXPECT_EQ(sol[0], 1500.0);
    EXPECT_TRUE(IsFeasible(original, sol, /*use_tolerance=*/true));
    EXPECT_TRUE(
        HaveSameExactObjective(original, sol, wrapper.proto(), presolved_sol));
  }

  // Negative case: shrink `x0`'s upper bound to `4000 < 5000` so `rest` can
  // escape `[0, 4000]`. Now Postsolve() may clamp, so `tolerance + margin >
  // 1e-6` is charged and `max_objective_error = 1e-8` refuses substitution.
  {
    const sat::MipModelProto model =
        MakeMipModel({{0, 4000, 1.0}, {0, 5}, {0, 5}},
                     {{{{0, -1}, {1, 500}, {2, 500}}, 0, 0},
                      {{{1, 1}, {2, 1}}, 1},
                      {{{1, 1}, {2, -1}}, -kInfinity, 3}},
                     kTolerance);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_TRUE(postsolve.empty());
    EXPECT_EQ(wrapper.objective_max_rounding_error(), 0.0);
    EXPECT_THAT(wrapper.proto(), EqualsProto(model));
  }
}

TEST(PresolveSingletonsTest,
     ConstraintToleranceAvoidsFalseInfeasibilityOnRoundingNoise) {
  // 16 * x >= 48 + 1 ULP with integer x in [2, 3] (as produced by substituting
  // 1.12 * 100 in floating point): infeasible with zero constraint_tolerance,
  // but feasible and folded to x == 3 when constraint_tolerance = 1e-8 <=
  // ct.tolerance().
  {
    const double noisy_rhs = std::nextafter(48.0, kInfinity);
    const sat::MipModelProto model = MakeMipModel(
        {{2, 3, 0.0, /*is_integer=*/true}}, {{{{0, 16.0}}, noisy_rhs}},
        /*default_tol=*/1e-6);
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      EXPECT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0,
                                   /*constraint_tolerance=*/0.0),
                MipPresolveStatus::kInfeasible);
    }
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0,
                                   /*constraint_tolerance=*/1e-8),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(wrapper.num_constraints(), 0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 3.0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 3.0);
      EXPECT_TRUE(IsFeasible(model, {3.0}, /*use_tolerance=*/true));
    }
  }

  // Non-integer coefficient `0.1 * x == 0.3` with integer x in [0, 10]: in
  // IEEE-754 double, `0.3 / 0.1 < 3`, so exact zero-tolerance folding proves
  // F_in empty, while constraint_tolerance = 1e-8 folds it to x == 3.
  {
    const sat::MipModelProto model = MakeMipModel(
        {{0, 10, 0.0, /*is_integer=*/true}}, {{{{0, 0.1}}, 0.3, 0.3}},
        /*default_tol=*/1e-6);
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      EXPECT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0,
                                   /*constraint_tolerance=*/0.0),
                MipPresolveStatus::kInfeasible);
    }
    {
      sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
      SingletonColumnsPostsolve postsolve;
      ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                   /*max_objective_error=*/0.0,
                                   /*constraint_tolerance=*/1e-8),
                MipPresolveStatus::kReduced);
      EXPECT_EQ(wrapper.num_constraints(), 0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 3.0);
      EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 3.0);
      EXPECT_TRUE(IsFeasible(model, {3.0}, /*use_tolerance=*/true));
    }
  }

  // A violation strictly larger than `constraint_tolerance` is still proven
  // infeasible even when it fits inside `ct.tolerance()`.
  {
    const sat::MipModelProto model = MakeMipModel(
        {{2, 3, 0.0, /*is_integer=*/true}}, {{{{0, 16.0}}, 48.0 + 1e-5}},
        /*default_tol=*/1e-4);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(model);
    SingletonColumnsPostsolve postsolve;
    EXPECT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kInfeasible);
  }

  // Slightly inverted row bounds (`lb > ub` by `1e-12 <= 2 * 1e-8`) stay
  // feasible on both singleton and multi-term rows without crashing.
  {
    const sat::MipModelProto singleton_model = MakeMipModel(
        {{0, 10, 0.0, /*is_integer=*/true}}, {{{{0, 1.0}}, 5.0 + 1e-12, 5.0}},
        /*default_tol=*/1e-6);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(singleton_model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
    EXPECT_DOUBLE_EQ(wrapper.variables(0).lower_bound(), 5.0);
    EXPECT_DOUBLE_EQ(wrapper.variables(0).upper_bound(), 5.0);
    EXPECT_TRUE(IsFeasible(singleton_model, {5.0}, /*use_tolerance=*/true));
  }
  {
    const sat::MipModelProto multi_model = MakeMipModel(
        {{0, 10, 0.0, /*is_integer=*/true}, {0, 10, 0.0, /*is_integer=*/true}},
        {{{{0, 1.0}, {1, 1.0}}, 5.0 + 1e-12, 5.0}},
        /*default_tol=*/1e-6);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(multi_model);
    SingletonColumnsPostsolve postsolve;
    EXPECT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kReduced);
  }

  // Continuous singleton rows with `constraint_tolerance > 0` keep exact
  // unrelaxed bounds when they do not cross the variable domain (preserving
  // exact integer bounds like `x >= 90` instead of `90 - 1e-8`), while still
  // falling back to relaxed bounds when rounding noise crosses the domain.
  {
    const sat::MipModelProto exact_model = MakeMipModel(
        {{0, 1000, 0.0, /*is_integer=*/false}}, {{{{0, 1.0}}, 90.0}},
        /*default_tol=*/1e-6);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(exact_model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 90.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 1000.0);
  }
  {
    const sat::MipModelProto neg_coeff_model =
        MakeMipModel({{0, 1000, 0.0, /*is_integer=*/false}},
                     {{{{0, -1.0}}, -kInfinity, -20.0}}, /*default_tol=*/1e-6);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(neg_coeff_model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
    EXPECT_EQ(wrapper.variables(0).lower_bound(), 20.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 1000.0);
  }
  {
    const sat::MipModelProto noisy_crossing_model = MakeMipModel(
        {{0, 10, 0.0, /*is_integer=*/false}}, {{{{0, 1.0}}, 10.0 + 1e-12}},
        /*default_tol=*/1e-6);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(noisy_crossing_model);
    SingletonColumnsPostsolve postsolve;
    ASSERT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kReduced);
    EXPECT_EQ(wrapper.num_constraints(), 0);
    EXPECT_LE(wrapper.variables(0).lower_bound(), 10.0);
    EXPECT_EQ(wrapper.variables(0).upper_bound(), 10.0);
    EXPECT_TRUE(IsFeasible(noisy_crossing_model, {10.0},
                           /*use_tolerance=*/true));
  }
  {
    const sat::MipModelProto infeasible_model = MakeMipModel(
        {{0, 10, 0.0, /*is_integer=*/false}}, {{{{0, 1.0}}, 10.0 + 1e-5}},
        /*default_tol=*/1e-4);
    sat::MPModelProtoWrapper wrapper = MakeWrapper(infeasible_model);
    SingletonColumnsPostsolve postsolve;
    EXPECT_EQ(PresolveSingletons(&wrapper, /*logger=*/nullptr, &postsolve,
                                 /*max_objective_error=*/0.0,
                                 /*constraint_tolerance=*/1e-8),
              MipPresolveStatus::kInfeasible);
  }
}

}  // namespace
}  // namespace operations_research
