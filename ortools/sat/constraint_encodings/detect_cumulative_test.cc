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

#include "ortools/sat/constraint_encodings/detect_cumulative.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

CpModelProto RunDetectCumulativeOnly(const CpModelProto& initial_model) {
  CpModelProto cp_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  SolverLogger logger;
  TimeLimit time_limit;
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  EXPECT_EQ(context.CanonicalizeObjective(), kOk);
  context.RegisterVariablesUsedInAssumptions();
  EXPECT_EQ(DetectCumulativeConstraints(&context, &logger, &time_limit), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.WriteVariableDomainsToProto();
  context.RemoveEmptyConstraints();
  EXPECT_EQ(ValidateCpModel(cp_model, CpModelValidationMode::kPresolvedModel),
            "");
  return cp_model;
}

CpModelProto PresolveForTest(
    const CpModelProto& initial_model,
    const SatParameters& extra_params = SatParameters()) {
  CpModelProto presolved = initial_model;
  CpModelProto mapping;
  std::vector<int> postsolve_mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  params->MergeFrom(extra_params);
  PresolveContext context(&model, &presolved, &mapping);
  PresolveCpModel(&context, &postsolve_mapping);
  return presolved;
}

int CountConstraintType(const CpModelProto& m,
                        ConstraintProto::ConstraintCase type) {
  int count = 0;
  for (const ConstraintProto& ct : m.constraints()) {
    if (ct.constraint_case() == type) ++count;
  }
  return count;
}

void AddMakespan(CpModelProto* m, absl::Span<const int> starts,
                 absl::Span<const int64_t> durs, int makespan) {
  for (int i = 0; i < starts.size(); ++i) {
    ConstraintProto* ct = m->add_constraints();
    ct->mutable_linear()->add_vars(starts[i]);
    ct->mutable_linear()->add_vars(makespan);
    ct->mutable_linear()->add_coeffs(1);
    ct->mutable_linear()->add_coeffs(-1);
    ct->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    ct->mutable_linear()->add_domain(-durs[i]);
  }
  m->mutable_objective()->add_vars(makespan);
  m->mutable_objective()->add_coeffs(1);
}

TEST(DetectCumulativeConstraintsTest,
     DetectCumulativeAndMultiResourceFromPulseEncoding) {
  // 4 tasks with durations [2, 3, 2, 4] sharing two cumulative resources:
  //   R0 (cap = 4): demands [2, 2, 3, 2]
  //   R1 (cap = 5): demands [1, 4, 2, 3]
  const std::vector<int64_t> durs = {2, 3, 2, 4};
  const std::vector<int64_t> dem0 = {2, 2, 3, 2};
  const std::vector<int64_t> dem1 = {1, 4, 2, 3};
  const int horizon = 12;

  CpModelProto m;
  std::vector<int> starts(4);
  for (int i = 0; i < 4; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());

  std::vector<std::vector<int>> x(4);
  for (int i = 0; i < 4; ++i) {
    const int num_t = horizon - durs[i] + 1;
    x[i].resize(num_t);
    ConstraintProto* exo = m.add_constraints();
    ConstraintProto* seq = m.add_constraints();
    seq->mutable_linear()->add_vars(starts[i]);
    seq->mutable_linear()->add_coeffs(-1);
    seq->mutable_linear()->add_domain(0);
    seq->mutable_linear()->add_domain(0);
    for (int t = 0; t < num_t; ++t) {
      x[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      exo->mutable_exactly_one()->add_literals(x[i][t]);
      if (t > 0) {
        seq->mutable_linear()->add_vars(x[i][t]);
        seq->mutable_linear()->add_coeffs(t);
      }
    }
  }
  for (int res = 0; res < 2; ++res) {
    const int64_t cap = res == 0 ? 4 : 5;
    const auto& dem = res == 0 ? dem0 : dem1;
    for (int t = 0; t < horizon; ++t) {
      ConstraintProto* rc = m.add_constraints();
      for (int i = 0; i < 4; ++i) {
        const int num_t = x[i].size();
        for (int s = std::max<int>(0, t - durs[i] + 1);
             s <= std::min(num_t - 1, t); ++s) {
          rc->mutable_linear()->add_vars(x[i][s]);
          rc->mutable_linear()->add_coeffs(dem[i]);
        }
      }
      rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      rc->mutable_linear()->add_domain(cap);
    }
  }
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 2);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kNoOverlap), 0);

  const CpModelProto presolved = PresolveForTest(m);
  EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kCumulative), 2);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest, DetectNoOverlapFromPulseHighDemand) {
  // Demands [3, 3, 4] with capacity 5 => every pair exceeds 5 => kNoOverlap!
  // Uses enforced `[x[i, t]] => S_i == t`.
  const std::vector<int64_t> durs = {2, 3, 2};
  const std::vector<int64_t> dems = {3, 3, 4};
  const int horizon = 9;
  CpModelProto m;
  std::vector<int> starts(3);
  for (int i = 0; i < 3; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());
  std::vector<std::vector<int>> x(3);
  for (int i = 0; i < 3; ++i) {
    const int num_t = horizon - durs[i] + 1;
    x[i].resize(num_t);
    ConstraintProto* exo = m.add_constraints();
    for (int t = 0; t < num_t; ++t) {
      x[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      exo->mutable_exactly_one()->add_literals(x[i][t]);
      ConstraintProto* eq = m.add_constraints();
      eq->add_enforcement_literal(x[i][t]);
      eq->mutable_linear()->add_vars(starts[i]);
      eq->mutable_linear()->add_coeffs(1);
      eq->mutable_linear()->add_domain(t);
      eq->mutable_linear()->add_domain(t);
    }
  }
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    for (int i = 0; i < 3; ++i) {
      const int num_t = x[i].size();
      for (int s = std::max<int>(0, t - durs[i] + 1);
           s <= std::min(num_t - 1, t); ++s) {
        rc->mutable_linear()->add_vars(x[i][s]);
        rc->mutable_linear()->add_coeffs(dems[i]);
      }
    }
    rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    rc->mutable_linear()->add_domain(5);
  }
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kNoOverlap), 1);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 0);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = Solve(m);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 7.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest, DetectCumulativeFromStepEncoding) {
  // Both reified step (`y[i,t] <=> S_i <= t`) for task 0..1 and linear chain
  // + sum (`y[i,t] => y[i,t+1]`, `S_i + sum y == T_max`) for task 2..3!
  const std::vector<int64_t> durs = {2, 3, 2, 2};
  const std::vector<int64_t> dems = {2, 2, 3, 1};
  const int64_t cap = 4;
  const int horizon = 9;
  CpModelProto m;
  std::vector<int> starts(4);
  std::vector<int> max_s(4);
  for (int i = 0; i < 4; ++i) {
    max_s[i] = horizon - durs[i];
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, max_s[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());

  std::vector<std::vector<int>> y(4);
  for (int i = 0; i < 4; ++i) {
    y[i].resize(max_s[i]);
    for (int t = 0; t < max_s[i]; ++t) {
      y[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    if (i < 2) {
      for (int t = 0; t < max_s[i]; ++t) {
        ConstraintProto* le = m.add_constraints();
        le->add_enforcement_literal(y[i][t]);
        le->mutable_linear()->add_vars(starts[i]);
        le->mutable_linear()->add_coeffs(1);
        le->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        le->mutable_linear()->add_domain(t);

        ConstraintProto* gt = m.add_constraints();
        gt->add_enforcement_literal(NegatedRef(y[i][t]));
        gt->mutable_linear()->add_vars(starts[i]);
        gt->mutable_linear()->add_coeffs(1);
        gt->mutable_linear()->add_domain(t + 1);
        gt->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
      }
    } else {
      for (int t = 0; t + 1 < max_s[i]; ++t) {
        ConstraintProto* ch = m.add_constraints();
        ch->mutable_bool_or()->add_literals(NegatedRef(y[i][t]));
        ch->mutable_bool_or()->add_literals(y[i][t + 1]);
      }
      ConstraintProto* eq = m.add_constraints();
      eq->mutable_linear()->add_vars(starts[i]);
      eq->mutable_linear()->add_coeffs(1);
      for (int t = 0; t < max_s[i]; ++t) {
        eq->mutable_linear()->add_vars(y[i][t]);
        eq->mutable_linear()->add_coeffs(1);
      }
      eq->mutable_linear()->add_domain(max_s[i]);
      eq->mutable_linear()->add_domain(max_s[i]);
    }
  }

  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    int64_t rhs_adjust = 0;
    for (int i = 0; i < 4; ++i) {
      // Active iff `t - dur + 1 <= S_i <= t`, which equals:
      // `[S_i <= t]` minus `[S_i <= t - dur]`!
      // When `t >= max_s[i]`, `[S_i <= t]` is constant `1`.
      const int hi_t = t;
      const int lo_t = t - durs[i];
      if (hi_t >= max_s[i]) {
        if (lo_t < 0) {
          rhs_adjust += dems[i];
        } else if (lo_t < max_s[i]) {
          rhs_adjust += dems[i];
          rc->mutable_linear()->add_vars(y[i][lo_t]);
          rc->mutable_linear()->add_coeffs(-dems[i]);
        }
      } else {
        rc->mutable_linear()->add_vars(y[i][hi_t]);
        rc->mutable_linear()->add_coeffs(dems[i]);
        if (lo_t >= 0) {
          rc->mutable_linear()->add_vars(y[i][lo_t]);
          rc->mutable_linear()->add_coeffs(-dems[i]);
        }
      }
    }
    if (rc->mutable_linear()->vars_size() > 0) {
      rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      rc->mutable_linear()->add_domain(cap - rhs_adjust);
    } else {
      m.mutable_constraints()->RemoveLast();
    }
  }
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest, DetectCumulativeFromOnOffEncoding) {
  const std::vector<int64_t> durs = {2, 3, 2, 3};
  const std::vector<int64_t> dems = {2, 2, 1, 3};
  const int64_t cap = 4;
  const int horizon = 10;
  CpModelProto m;
  std::vector<int> starts(4);
  for (int i = 0; i < 4; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());

  std::vector<std::vector<int>> u(4, std::vector<int>(horizon));
  for (int i = 0; i < 4; ++i) {
    ConstraintProto* card = m.add_constraints();
    for (int t = 0; t < horizon; ++t) {
      u[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      card->mutable_linear()->add_vars(u[i][t]);
      card->mutable_linear()->add_coeffs(1);
      // Enforce via big-M linear (for variety, alongside enforced linear):
      // u[i,t] => S_i <= t  (S_i + horizon * u[i,t] <= t + horizon)
      // u[i,t] => S_i >= t - p_i + 1  (S_i - horizon * u[i,t] >= t - p_i + 1 -
      // horizon)
      ConstraintProto* ub = m.add_constraints();
      ub->mutable_linear()->add_vars(starts[i]);
      ub->mutable_linear()->add_vars(u[i][t]);
      ub->mutable_linear()->add_coeffs(1);
      ub->mutable_linear()->add_coeffs(horizon);
      ub->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      ub->mutable_linear()->add_domain(t + horizon);

      ConstraintProto* lb = m.add_constraints();
      lb->mutable_linear()->add_vars(starts[i]);
      lb->mutable_linear()->add_vars(u[i][t]);
      lb->mutable_linear()->add_coeffs(1);
      lb->mutable_linear()->add_coeffs(-horizon);
      lb->mutable_linear()->add_domain(t - durs[i] + 1 - horizon);
      lb->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
    }
    card->mutable_linear()->add_domain(durs[i]);
    card->mutable_linear()->add_domain(durs[i]);
  }
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    for (int i = 0; i < 4; ++i) {
      rc->mutable_linear()->add_vars(u[i][t]);
      rc->mutable_linear()->add_coeffs(dems[i]);
    }
    rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    rc->mutable_linear()->add_domain(cap);
  }
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest,
     DetectCumulativeFromEnforcedClippedOnOffEncoding) {
  // Enforced boundary-clipped On/Off intervals: `CanonicalizeConstraintsLazily`
  // intersects `[t - p_i + 1, t]` with `Domain(S_i) = [0, horizon - p_i]`.
  const std::vector<int64_t> durs = {3, 4, 3, 2};
  const std::vector<int64_t> dems = {2, 2, 2, 3};
  const int64_t cap = 4;
  const int horizon = 11;
  CpModelProto m;
  std::vector<int> starts(4);
  for (int i = 0; i < 4; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());

  std::vector<std::vector<int>> u(4, std::vector<int>(horizon));
  for (int i = 0; i < 4; ++i) {
    ConstraintProto* card = m.add_constraints();
    for (int t = 0; t < horizon; ++t) {
      u[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      card->mutable_linear()->add_vars(u[i][t]);
      card->mutable_linear()->add_coeffs(1);
      ConstraintProto* win = m.add_constraints();
      win->add_enforcement_literal(u[i][t]);
      win->mutable_linear()->add_vars(starts[i]);
      win->mutable_linear()->add_coeffs(1);
      win->mutable_linear()->add_domain(t - durs[i] + 1);
      win->mutable_linear()->add_domain(t);
    }
    card->mutable_linear()->add_domain(durs[i]);
    card->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
  }
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    for (int i = 0; i < 4; ++i) {
      rc->mutable_linear()->add_vars(u[i][t]);
      rc->mutable_linear()->add_coeffs(dems[i]);
    }
    rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    rc->mutable_linear()->add_domain(cap);
  }
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest, NegativeControlsTimeIndexed) {
  // 1. Missing resource row at contested instant t = 2 -> MUST NOT emit!
  {
    const std::vector<int64_t> durs = {2, 2, 2};
    const std::vector<int64_t> dems = {2, 2, 2};
    const int horizon = 6;
    CpModelProto m;
    std::vector<int> starts(3);
    for (int i = 0; i < 3; ++i) {
      starts[i] = m.variables_size();
      FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
    }
    std::vector<std::vector<int>> x(3);
    for (int i = 0; i < 3; ++i) {
      const int num_t = horizon - durs[i] + 1;
      x[i].resize(num_t);
      ConstraintProto* exo = m.add_constraints();
      ConstraintProto* seq = m.add_constraints();
      seq->mutable_linear()->add_vars(starts[i]);
      seq->mutable_linear()->add_coeffs(-1);
      seq->mutable_linear()->add_domain(0);
      seq->mutable_linear()->add_domain(0);
      for (int t = 0; t < num_t; ++t) {
        x[i][t] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        exo->mutable_exactly_one()->add_literals(x[i][t]);
        if (t > 0) {
          seq->mutable_linear()->add_vars(x[i][t]);
          seq->mutable_linear()->add_coeffs(t);
        }
      }
    }
    for (int t = 0; t < horizon; ++t) {
      if (t == 2) continue;  // Skip contested instant t = 2!
      ConstraintProto* rc = m.add_constraints();
      for (int i = 0; i < 3; ++i) {
        for (int s = std::max<int>(0, t - durs[i] + 1);
             s <= std::min<int>(x[i].size() - 1, t); ++s) {
          rc->mutable_linear()->add_vars(x[i][s]);
          rc->mutable_linear()->add_coeffs(dems[i]);
        }
      }
      rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      rc->mutable_linear()->add_domain(4);
    }
    const CpModelProto direct = RunDetectCumulativeOnly(m);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 0);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kNoOverlap), 0);
  }

  // 2. On/Off missing `sum u >= p_i` cardinality -> u can stay 0 -> MUST NOT
  // emit!
  {
    const std::vector<int64_t> durs = {2, 2, 2};
    const int horizon = 6;
    CpModelProto m;
    std::vector<int> starts(3);
    for (int i = 0; i < 3; ++i) {
      starts[i] = m.variables_size();
      FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
    }
    std::vector<std::vector<int>> u(3, std::vector<int>(horizon));
    for (int i = 0; i < 3; ++i) {
      for (int t = 0; t < horizon; ++t) {
        u[i][t] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* ub = m.add_constraints();
        ub->add_enforcement_literal(u[i][t]);
        ub->mutable_linear()->add_vars(starts[i]);
        ub->mutable_linear()->add_coeffs(1);
        ub->mutable_linear()->add_domain(t - durs[i] + 1);
        ub->mutable_linear()->add_domain(t);
      }
    }
    for (int t = 0; t < horizon; ++t) {
      ConstraintProto* rc = m.add_constraints();
      for (int i = 0; i < 3; ++i) {
        rc->mutable_linear()->add_vars(u[i][t]);
        rc->mutable_linear()->add_coeffs(2);
      }
      rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      rc->mutable_linear()->add_domain(4);
    }
    const CpModelProto direct = RunDetectCumulativeOnly(m);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 0);
  }
}

TEST(DetectCumulativeConstraintsTest, RandomizedTimeIndexedFuzzer) {
  std::mt19937 rng(20261215);
  for (int trial = 0; trial < 18; ++trial) {
    const int n = 3 + (trial % 2);
    const int kind = trial % 3;  // 0: Pulse, 1: Step, 2: On/Off
    const bool disjunctive = (trial % 4 == 0);
    const int64_t cap = disjunctive ? (trial % 8 == 0 ? 1 : 3) : 5;
    std::vector<int64_t> durs(n);
    std::vector<int64_t> dems(n);
    for (int i = 0; i < n; ++i) {
      durs[i] = std::uniform_int_distribution<int64_t>(2, 4)(rng);
      dems[i] = disjunctive ? (cap == 1 ? 1 : 2)
                            : std::uniform_int_distribution<int64_t>(2, 3)(rng);
    }
    if (!disjunctive) {
      // Force at least two tasks to demand 2 so 2 + 2 <= cap (5) and the
      // cumulative cannot degenerate into a disjunctive no_overlap regardless
      // of standard library RNG differences.
      dems[0] = 2;
      dems[1] = 2;
    }
    const int horizon = 13;
    const int t_offset = (trial % 2 == 0) ? 0 : 10;

    CpModelProto m;
    std::vector<int> starts(n);
    for (int i = 0; i < n; ++i) {
      starts[i] = m.variables_size();
      FillDomainInProto(Domain(t_offset, t_offset + horizon - durs[i]),
                        m.add_variables());
    }
    const int makespan = m.variables_size();
    FillDomainInProto(Domain(t_offset, t_offset + horizon), m.add_variables());

    if (kind == 0) {
      std::vector<std::vector<int>> x(n);
      for (int i = 0; i < n; ++i) {
        const int num_t = horizon - durs[i] + 1;
        x[i].resize(num_t);
        ConstraintProto* exo = m.add_constraints();
        ConstraintProto* seq = m.add_constraints();
        seq->mutable_linear()->add_vars(starts[i]);
        seq->mutable_linear()->add_coeffs(-1);
        seq->mutable_linear()->add_domain(0);
        seq->mutable_linear()->add_domain(0);
        for (int t = 0; t < num_t; ++t) {
          x[i][t] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
          exo->mutable_exactly_one()->add_literals(x[i][t]);
          if (t + t_offset != 0) {
            seq->mutable_linear()->add_vars(x[i][t]);
            seq->mutable_linear()->add_coeffs(t + t_offset);
          }
        }
      }
      for (int t = 0; t < horizon; ++t) {
        ConstraintProto* rc = m.add_constraints();
        for (int i = 0; i < n; ++i) {
          for (int s = std::max<int>(0, t - durs[i] + 1);
               s <= std::min<int>(x[i].size() - 1, t); ++s) {
            rc->mutable_linear()->add_vars(x[i][s]);
            rc->mutable_linear()->add_coeffs(dems[i]);
          }
        }
        rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        rc->mutable_linear()->add_domain(cap);
      }
    } else if (kind == 1) {
      std::vector<std::vector<int>> y(n);
      for (int i = 0; i < n; ++i) {
        const int max_local = horizon - durs[i];
        y[i].resize(max_local);
        for (int t = 0; t < max_local; ++t) {
          y[i][t] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
          ConstraintProto* le = m.add_constraints();
          le->add_enforcement_literal(y[i][t]);
          le->mutable_linear()->add_vars(starts[i]);
          le->mutable_linear()->add_coeffs(1);
          le->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
          le->mutable_linear()->add_domain(t_offset + t);

          ConstraintProto* gt = m.add_constraints();
          gt->add_enforcement_literal(NegatedRef(y[i][t]));
          gt->mutable_linear()->add_vars(starts[i]);
          gt->mutable_linear()->add_coeffs(1);
          gt->mutable_linear()->add_domain(t_offset + t + 1);
          gt->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
        }
      }
      for (int t = 0; t < horizon; ++t) {
        ConstraintProto* rc = m.add_constraints();
        int64_t rhs_adj = 0;
        for (int i = 0; i < n; ++i) {
          const int max_local = y[i].size();
          const int lo_t = t - durs[i];
          if (t >= max_local) {
            if (lo_t < 0) {
              rhs_adj += dems[i];
            } else if (lo_t < max_local) {
              rhs_adj += dems[i];
              rc->mutable_linear()->add_vars(y[i][lo_t]);
              rc->mutable_linear()->add_coeffs(-dems[i]);
            }
          } else {
            rc->mutable_linear()->add_vars(y[i][t]);
            rc->mutable_linear()->add_coeffs(dems[i]);
            if (lo_t >= 0) {
              rc->mutable_linear()->add_vars(y[i][lo_t]);
              rc->mutable_linear()->add_coeffs(-dems[i]);
            }
          }
        }
        if (rc->mutable_linear()->vars_size() > 0) {
          rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
          rc->mutable_linear()->add_domain(cap - rhs_adj);
        } else {
          m.mutable_constraints()->RemoveLast();
        }
      }
    } else {
      std::vector<std::vector<int>> u(n, std::vector<int>(horizon));
      for (int i = 0; i < n; ++i) {
        ConstraintProto* card = m.add_constraints();
        for (int t = 0; t < horizon; ++t) {
          u[i][t] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
          card->mutable_linear()->add_vars(u[i][t]);
          card->mutable_linear()->add_coeffs(1);
          ConstraintProto* b = m.add_constraints();
          b->add_enforcement_literal(u[i][t]);
          b->mutable_linear()->add_vars(starts[i]);
          b->mutable_linear()->add_coeffs(1);
          b->mutable_linear()->add_domain(t_offset + t - durs[i] + 1);
          b->mutable_linear()->add_domain(t_offset + t);
        }
        card->mutable_linear()->add_domain(durs[i]);
        card->mutable_linear()->add_domain(durs[i]);
      }
      for (int t = 0; t < horizon; ++t) {
        ConstraintProto* rc = m.add_constraints();
        for (int i = 0; i < n; ++i) {
          rc->mutable_linear()->add_vars(u[i][t]);
          rc->mutable_linear()->add_coeffs(dems[i]);
        }
        rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        rc->mutable_linear()->add_domain(cap);
      }
    }
    AddMakespan(&m, starts, durs, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectCumulativeOnly(m);
    if (disjunctive) {
      EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kNoOverlap), 1);
    } else {
      EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);
    }

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse probe0_resp = SolveWithParameters(m, no_probe);
    const CpSolverResponse full_resp = Solve(m);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(probe0_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(full_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), probe0_resp.objective_value());
    EXPECT_EQ(ref_resp.objective_value(), full_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, probe0_resp.solution()));
    EXPECT_TRUE(SolutionIsFeasible(m, full_resp.solution()));
  }
}

TEST(DetectCumulativeConstraintsTest, RespectsConvertEncodedConstraintsFlag) {
  CpModelProto m;
  const int n = 3;
  const int horizon = 4;
  std::vector<int> starts(n);
  for (int i = 0; i < n; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - 2), m.add_variables());
  }
  std::vector<std::vector<int>> x(n, std::vector<int>(horizon - 1));
  for (int i = 0; i < n; ++i) {
    ConstraintProto* exo = m.add_constraints();
    ConstraintProto* eq = m.add_constraints();
    eq->mutable_linear()->add_vars(starts[i]);
    eq->mutable_linear()->add_coeffs(1);
    for (int t = 0; t <= horizon - 2; ++t) {
      x[i][t] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      exo->mutable_exactly_one()->add_literals(x[i][t]);
      eq->mutable_linear()->add_vars(x[i][t]);
      eq->mutable_linear()->add_coeffs(-t);
    }
    eq->mutable_linear()->add_domain(0);
    eq->mutable_linear()->add_domain(0);
  }
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    for (int i = 0; i < n; ++i) {
      for (int s = std::max(0, t - 1); s <= std::min(horizon - 2, t); ++s) {
        rc->mutable_linear()->add_vars(x[i][s]);
        rc->mutable_linear()->add_coeffs(1);
      }
    }
    rc->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    rc->mutable_linear()->add_domain(2);
  }
  SatParameters disabled;
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto skipped = PresolveForTest(m, disabled);
  EXPECT_EQ(CountConstraintType(skipped, ConstraintProto::kCumulative), 0);

  const CpModelProto converted = PresolveForTest(m);
  EXPECT_EQ(CountConstraintType(converted, ConstraintProto::kCumulative), 1);
}

// Pulse model (Lemma 1(b)): `S_i - Σ_t t * x_{i, t} = 0` with
// `exactly_one(x_i)` and one resource row per instant `t`, written as `Σ ≤ cap`
// or, when `geq_rows` is true, as `-Σ ≥ -cap`.
CpModelProto BuildLinearPulseModel(absl::Span<const int64_t> durs,
                                   absl::Span<const int64_t> dems, int horizon,
                                   int64_t cap, bool geq_rows) {
  const int n = durs.size();
  CpModelProto m;
  std::vector<int> starts(n);
  std::vector<std::vector<int>> x(n);
  for (int i = 0; i < n; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
  }
  for (int i = 0; i < n; ++i) {
    ConstraintProto* exo = m.add_constraints();
    LinearConstraintProto* eq = m.add_constraints()->mutable_linear();
    eq->add_vars(starts[i]);
    eq->add_coeffs(1);
    eq->add_domain(0);
    eq->add_domain(0);
    for (int t = 0; t <= horizon - durs[i]; ++t) {
      x[i].push_back(m.variables_size());
      FillDomainInProto(Domain(0, 1), m.add_variables());
      exo->mutable_exactly_one()->add_literals(x[i][t]);
      if (t == 0) continue;
      eq->add_vars(x[i][t]);
      eq->add_coeffs(-t);
    }
  }
  for (int t = 0; t < horizon; ++t) {
    LinearConstraintProto* row = m.add_constraints()->mutable_linear();
    const int64_t sign = geq_rows ? -1 : 1;
    for (int i = 0; i < n; ++i) {
      for (int s = std::max<int>(0, t - durs[i] + 1);
           s <= std::min<int>(x[i].size() - 1, t); ++s) {
        row->add_vars(x[i][s]);
        row->add_coeffs(sign * dems[i]);
      }
    }
    if (geq_rows) {
      row->add_domain(-cap);
      row->add_domain(std::numeric_limits<int64_t>::max());
    } else {
      row->add_domain(std::numeric_limits<int64_t>::min());
      row->add_domain(cap);
    }
  }
  return m;
}

TEST(DetectCumulativeConstraintsTest, DetectCumulativeFromGreaterEqualRows) {
  const CpModelProto m =
      BuildLinearPulseModel(/*durs=*/{2, 3, 2}, /*dems=*/{2, 2, 1},
                            /*horizon=*/8, /*cap=*/3, /*geq_rows=*/true);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectCumulativeOnly(m);
  ASSERT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);
  for (const ConstraintProto& ct : direct.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kCumulative) continue;
    EXPECT_EQ(ct.cumulative().capacity().offset(), 3);
    ASSERT_EQ(ct.cumulative().intervals_size(), 3);
    for (int k = 0; k < 3; ++k) {
      const IntervalConstraintProto& interval =
          direct.constraints(ct.cumulative().intervals(k)).interval();
      const int64_t size = interval.size().offset();
      const int64_t demand = ct.cumulative().demands(k).offset();
      // Tasks are `(p, d) ∈ {(2, 2), (3, 2), (2, 1)}`.
      EXPECT_TRUE((size == 2 && demand == 2) || (size == 3 && demand == 2) ||
                  (size == 2 && demand == 1));
    }
  }
}

TEST(DetectCumulativeConstraintsTest, DisabledWhenInferAllDiffsIsFalse) {
  const CpModelProto m =
      BuildLinearPulseModel(/*durs=*/{2, 2, 2}, /*dems=*/{1, 1, 1},
                            /*horizon=*/5, /*cap=*/2, /*geq_rows=*/false);
  ASSERT_EQ(ValidateCpModel(m), "");
  EXPECT_EQ(CountConstraintType(RunDetectCumulativeOnly(m),
                                ConstraintProto::kCumulative),
            1);
  SatParameters disabled;
  disabled.set_infer_all_diffs(false);
  EXPECT_EQ(CountConstraintType(PresolveForTest(m, disabled),
                                ConstraintProto::kCumulative),
            0);
}

// Adds `[S_i, S_i + sizes[i])` intervals and a `no_overlap` over them.
void AddFixedSizeNoOverlap(absl::Span<const int> starts,
                           absl::Span<const int64_t> sizes, CpModelProto* m) {
  std::vector<int> intervals;
  for (int i = 0; i < starts.size(); ++i) {
    intervals.push_back(m->constraints_size());
    IntervalConstraintProto* interval =
        m->add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(starts[i]);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_size()->set_offset(sizes[i]);
    interval->mutable_end()->add_vars(starts[i]);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(sizes[i]);
  }
  NoOverlapConstraintProto* no_overlap =
      m->add_constraints()->mutable_no_overlap();
  for (const int interval : intervals) no_overlap->add_intervals(interval);
}

TEST(DetectCumulativeConstraintsTest, SkipsResourceCoveredByExistingNoOverlap) {
  // `d = (3, 3, 4)`, `Cap = 5`: the detector would emit a `no_overlap` on the
  // intervals `[S_i, S_i + p_i)` with `p = (2, 3, 2)`.
  const std::vector<int64_t> durs = {2, 3, 2};
  const CpModelProto base =
      BuildLinearPulseModel(durs, /*dems=*/{3, 3, 4}, /*horizon=*/9,
                            /*cap=*/5, /*geq_rows=*/false);
  const std::vector<int> starts = {0, 1, 2};
  ASSERT_EQ(CountConstraintType(RunDetectCumulativeOnly(base),
                                ConstraintProto::kNoOverlap),
            1);

  // An existing `no_overlap` with sizes `q_i ≥ p_i` implies it (Lemma 7(a)).
  CpModelProto covered = base;
  AddFixedSizeNoOverlap(starts, /*sizes=*/{2, 4, 2}, &covered);
  ASSERT_EQ(ValidateCpModel(covered), "");
  EXPECT_EQ(CountConstraintType(RunDetectCumulativeOnly(covered),
                                ConstraintProto::kNoOverlap),
            1);

  // With one smaller size, it does not.
  CpModelProto not_covered = base;
  AddFixedSizeNoOverlap(starts, /*sizes=*/{2, 2, 2}, &not_covered);
  ASSERT_EQ(ValidateCpModel(not_covered), "");
  EXPECT_EQ(CountConstraintType(RunDetectCumulativeOnly(not_covered),
                                ConstraintProto::kNoOverlap),
            2);
}

// Adds `coeff * lit` to `lin`. A negated literal `¬v` contributes `coeff -
// coeff * v`, and its constant is added to `*constant`.
void AddLiteralTerm(int lit, int64_t coeff, LinearConstraintProto* lin,
                    int64_t* constant) {
  if (RefIsPositive(lit)) {
    lin->add_vars(lit);
    lin->add_coeffs(coeff);
    return;
  }
  lin->add_vars(PositiveRef(lit));
  lin->add_coeffs(-coeff);
  *constant += coeff;
}

// Step chain encoding (Lemma 2(b)) where every step literal is the negation
// `y_{i, t} = ¬z_{i, t}` of a model variable, so the value equation has
// coefficients `-alpha`. When `break_chains` is true, the first link
// `y_{i, 0} ⇒ y_{i, 1}` of every chain is missing, so no chain is unique.
CpModelProto BuildNegatedStepChainModel(bool break_chains) {
  const std::vector<int64_t> durs = {2, 3, 2};
  const std::vector<int64_t> dems = {2, 2, 3};
  const int64_t cap = 4;
  const int horizon = 9;
  const int n = durs.size();
  CpModelProto m;
  std::vector<int> starts(n);
  std::vector<int> max_s(n);
  for (int i = 0; i < n; ++i) {
    max_s[i] = horizon - durs[i];
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, max_s[i]), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon), m.add_variables());

  std::vector<std::vector<int>> y(n);
  for (int i = 0; i < n; ++i) {
    for (int t = 0; t < max_s[i]; ++t) {
      y[i].push_back(NegatedRef(m.variables_size()));
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    for (int t = 0; t + 1 < max_s[i]; ++t) {
      if (break_chains && t == 0) continue;
      BoolArgumentProto* chain = m.add_constraints()->mutable_bool_or();
      chain->add_literals(NegatedRef(y[i][t]));
      chain->add_literals(y[i][t + 1]);
    }
    // `S_i + Σ_t y_{i, t} = max_s[i]`.
    LinearConstraintProto* eq = m.add_constraints()->mutable_linear();
    eq->add_vars(starts[i]);
    eq->add_coeffs(1);
    int64_t constant = 0;
    for (const int lit : y[i]) AddLiteralTerm(lit, 1, eq, &constant);
    eq->add_domain(max_s[i] - constant);
    eq->add_domain(max_s[i] - constant);
  }
  // Task `i` is active at `t` iff `y_{i, t} ∧ ¬y_{i, t - p_i}`, with
  // `y_{i, t} = 1` for `t ≥ max_s[i]`.
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* ct = m.add_constraints();
    LinearConstraintProto* row = ct->mutable_linear();
    int64_t constant = 0;
    for (int i = 0; i < n; ++i) {
      const int lo_t = t - durs[i];
      if (t >= max_s[i]) {
        constant += dems[i];
      } else {
        AddLiteralTerm(y[i][t], dems[i], row, &constant);
      }
      if (lo_t >= 0 && lo_t < max_s[i]) {
        AddLiteralTerm(y[i][lo_t], -dems[i], row, &constant);
      } else if (lo_t >= max_s[i]) {
        constant -= dems[i];
      }
    }
    if (row->vars().empty()) {
      m.mutable_constraints()->RemoveLast();
      continue;
    }
    row->add_domain(std::numeric_limits<int64_t>::min());
    row->add_domain(cap - constant);
  }
  AddMakespan(&m, starts, durs, makespan);
  return m;
}

TEST(DetectCumulativeConstraintsTest, DetectCumulativeFromNegatedStepChain) {
  const CpModelProto m = BuildNegatedStepChainModel(/*break_chains=*/false);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectCumulativeConstraintsTest, RejectsNonUniqueStepChain) {
  const CpModelProto m = BuildNegatedStepChainModel(/*break_chains=*/true);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 0);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kNoOverlap), 0);
}

TEST(DetectCumulativeConstraintsTest,
     RemovesRedundantTimeIndexedEncodingAndHandlesGcdRows) {
  const std::vector<int64_t> durs = {2, 2, 2};
  const std::vector<int64_t> dems = {4, 4, 2};
  const int64_t cap = 6;
  const int horizon = 6;
  CpModelProto m;
  std::vector<int> starts(3);
  std::vector<std::vector<int>> pulse(3, std::vector<int>(horizon + 1));
  for (int i = 0; i < 3; ++i) {
    starts[i] = m.variables_size();
    FillDomainInProto(Domain(0, horizon - durs[i]), m.add_variables());
    ConstraintProto* exo = m.add_constraints();
    for (int t = 0; t <= horizon - durs[i]; ++t) {
      const int b = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      pulse[i][t] = b;
      exo->mutable_exactly_one()->add_literals(b);
      ConstraintProto* eq = m.add_constraints();
      eq->add_enforcement_literal(b);
      eq->mutable_linear()->add_vars(starts[i]);
      eq->mutable_linear()->add_coeffs(1);
      eq->mutable_linear()->add_domain(t);
      eq->mutable_linear()->add_domain(t);
    }
  }
  for (int t = 0; t < horizon; ++t) {
    ConstraintProto* rc = m.add_constraints();
    int64_t gcd = cap;
    std::vector<std::pair<int, int64_t>> terms;
    for (int i = 0; i < 3; ++i) {
      for (int s = std::max<int>(0, t - durs[i] + 1);
           s <= std::min<int>(horizon - durs[i], t); ++s) {
        terms.push_back({pulse[i][s], dems[i]});
        gcd = std::gcd(gcd, dems[i]);
      }
    }
    // Divide the first instant's row by its GCD (2) to simulate presolve.
    const int64_t div = (t == 0 && gcd > 1) ? gcd : 1;
    for (const auto& [b, d] : terms) {
      rc->mutable_linear()->add_vars(b);
      rc->mutable_linear()->add_coeffs(d / div);
    }
    rc->mutable_linear()->add_domain(0);
    rc->mutable_linear()->add_domain(cap / div);
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon + 2), m.add_variables());
  AddMakespan(&m, starts, durs, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectCumulativeOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kCumulative), 1);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kExactlyOne), 0);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kLinear), 3);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
