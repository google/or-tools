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

#include "ortools/sat/constraint_encodings/detect_linear_ordering.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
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

CpModelProto PresolveForTest(
    const CpModelProto& initial_model,
    const SatParameters& extra_params = SatParameters()) {
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_cp_model_probing_level(0);
  params->set_convert_intervals(false);
  params->MergeFrom(extra_params);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  EXPECT_EQ(PresolveCpModel(&context, &mapping), CpSolverStatus::UNKNOWN);
  return presolved_model;
}

int CountConstraintType(const CpModelProto& model,
                        ConstraintProto::ConstraintCase type) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == type) ++count;
  }
  return count;
}

int CountNoOverlapConstraints(const CpModelProto& model) {
  return CountConstraintType(model, ConstraintProto::kNoOverlap);
}

int CountAllDiffConstraints(const CpModelProto& model) {
  return CountConstraintType(model, ConstraintProto::kAllDiff);
}

CpModelProto RunDetectLinearOrderingOnly(const CpModelProto& initial_model) {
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
  EXPECT_EQ(
      DetectLinearOrderingNoOverlapConstraints(&context, &logger, &time_limit),
      kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.WriteVariableDomainsToProto();
  context.RemoveEmptyConstraints();
  EXPECT_EQ(ValidateCpModel(cp_model, CpModelValidationMode::kPresolvedModel),
            "");
  return cp_model;
}

TEST(DetectLinearOrderingNoOverlapTest,
     DetectNoOverlapFromDyerWolseyLinearOrdering) {
  // Part 1: Dyer-Wolsey / Potts completion-time linear ordering with weighted
  // completion objective:
  //   C_i == r_0 + p_i + sum_{j != i} p_j * delta[j, i]
  //   delta[i, j] + delta[j, i] == 1
  //   delta[i, j] + delta[j, k] - delta[i, k] <= 1  (all ordered triples)
  {
    CpModelProto m;
    const int n = 4;
    const int64_t r0 = 3;
    const std::vector<int64_t> durs = {4, 7, 2, 5};
    const std::vector<int64_t> weights = {5, 1, 8, 2};
    std::vector<int> c_vars(n);
    for (int i = 0; i < n; ++i) {
      c_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 50), m.add_variables());
      m.mutable_objective()->add_vars(c_vars[i]);
      m.mutable_objective()->add_coeffs(weights[i]);
    }
    std::vector<std::vector<int>> delta(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        delta[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        ConstraintProto* exo = m.add_constraints();
        exo->mutable_exactly_one()->add_literals(delta[i][j]);
        exo->mutable_exactly_one()->add_literals(delta[j][i]);
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        for (int k = 0; k < n; ++k) {
          if (k == i || k == j) continue;
          ConstraintProto* tr = m.add_constraints();
          tr->mutable_linear()->add_vars(delta[i][j]);
          tr->mutable_linear()->add_vars(delta[j][k]);
          tr->mutable_linear()->add_vars(delta[i][k]);
          tr->mutable_linear()->add_coeffs(1);
          tr->mutable_linear()->add_coeffs(1);
          tr->mutable_linear()->add_coeffs(-1);
          tr->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
          tr->mutable_linear()->add_domain(1);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* ceq = m.add_constraints();
      ceq->mutable_linear()->add_vars(c_vars[i]);
      ceq->mutable_linear()->add_coeffs(1);
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        ceq->mutable_linear()->add_vars(delta[j][i]);
        ceq->mutable_linear()->add_coeffs(-durs[j]);
      }
      ceq->mutable_linear()->add_domain(r0 + durs[i]);
      ceq->mutable_linear()->add_domain(r0 + durs[i]);
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kLinear), n);
    const CpModelProto presolved = PresolveForTest(m);
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kBoolOr), 0);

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

  // Part 2: Start-time form with complementary substituted `delta[j, i] = 1 -
  // delta[i, j]` (`bool_or` transitivity) -> emits `kNoOverlap`.
  {
    CpModelProto m;
    const int n = 4;
    const std::vector<int64_t> durs = {5, 3, 6, 4};
    std::vector<int> s_vars(n);
    for (int i = 0; i < n; ++i) {
      s_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 40), m.add_variables());
      m.mutable_objective()->add_vars(s_vars[i]);
      m.mutable_objective()->add_coeffs(n - i);
    }
    std::vector<std::vector<int>> lit(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        lit[i][j] = b;
        lit[j][i] = NegatedRef(b);
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        for (int k = 0; k < n; ++k) {
          if (k == i || k == j) continue;
          ConstraintProto* cl = m.add_constraints();
          cl->mutable_bool_or()->add_literals(NegatedRef(lit[i][j]));
          cl->mutable_bool_or()->add_literals(NegatedRef(lit[j][k]));
          cl->mutable_bool_or()->add_literals(lit[i][k]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* seq = m.add_constraints();
      seq->mutable_linear()->add_vars(s_vars[i]);
      seq->mutable_linear()->add_coeffs(1);
      int64_t rhs = 0;
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        if (RefIsPositive(lit[j][i])) {
          seq->mutable_linear()->add_vars(lit[j][i]);
          seq->mutable_linear()->add_coeffs(-durs[j]);
        } else {
          // -durs[j] * (1 - ~lit) = -durs[j] + durs[j] * (~lit)
          seq->mutable_linear()->add_vars(PositiveRef(lit[j][i]));
          seq->mutable_linear()->add_coeffs(durs[j]);
          rhs += durs[j];
        }
      }
      seq->mutable_linear()->add_domain(rhs);
      seq->mutable_linear()->add_domain(rhs);
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 0);
    const CpModelProto presolved = PresolveForTest(m);
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kBoolOr), 0);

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
}

TEST(DetectLinearOrderingNoOverlapTest,
     NegativeControlsDyerWolseyLinearOrdering) {
  // 1. Missing transitivity clauses allows a 3-cycle `d01=d12=d20=1` where
  // C_0 = C_1 = C_2 = 20 overlaps completely -> MUST NOT emit kNoOverlap!
  {
    CpModelProto m;
    const int n = 3;
    std::vector<int> c_vars(n);
    for (int i = 0; i < n; ++i) {
      c_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    std::vector<std::vector<int>> lit(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        lit[i][j] = b;
        lit[j][i] = NegatedRef(b);
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* ceq = m.add_constraints();
      ceq->mutable_linear()->add_vars(c_vars[i]);
      ceq->mutable_linear()->add_coeffs(1);
      int64_t rhs = 10;
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        if (RefIsPositive(lit[j][i])) {
          ceq->mutable_linear()->add_vars(lit[j][i]);
          ceq->mutable_linear()->add_coeffs(-10);
        } else {
          ceq->mutable_linear()->add_vars(PositiveRef(lit[j][i]));
          ceq->mutable_linear()->add_coeffs(10);
          rhs += 10;
        }
      }
      ceq->mutable_linear()->add_domain(rhs);
      ceq->mutable_linear()->add_domain(rhs);
    }
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }

  // 2. Inequality (`>=`) instead of equality (`==`) allows slack overlaps like
  // C_0 = 25, C_1 = 25 even with transitivity -> MUST NOT emit kNoOverlap!
  {
    CpModelProto m;
    const int n = 3;
    std::vector<int> c_vars(n);
    for (int i = 0; i < n; ++i) {
      c_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    std::vector<std::vector<int>> lit(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        lit[i][j] = b;
        lit[j][i] = NegatedRef(b);
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        for (int k = 0; k < n; ++k) {
          if (k == i || k == j) continue;
          ConstraintProto* cl = m.add_constraints();
          cl->mutable_bool_or()->add_literals(NegatedRef(lit[i][j]));
          cl->mutable_bool_or()->add_literals(NegatedRef(lit[j][k]));
          cl->mutable_bool_or()->add_literals(lit[i][k]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* cing = m.add_constraints();
      cing->mutable_linear()->add_vars(c_vars[i]);
      cing->mutable_linear()->add_coeffs(1);
      int64_t lb = 10;
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        if (RefIsPositive(lit[j][i])) {
          cing->mutable_linear()->add_vars(lit[j][i]);
          cing->mutable_linear()->add_coeffs(-10);
        } else {
          cing->mutable_linear()->add_vars(PositiveRef(lit[j][i]));
          cing->mutable_linear()->add_coeffs(10);
          lb += 10;
        }
      }
      cing->mutable_linear()->add_domain(lb);
      cing->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
    }
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }

  // 3. Two-sided bounded 3-var linear transitivity (`0 <= d01 + d12 - d02 <=
  // 1`) imposes an extra lower bound (`>= 0`) and must NOT be deleted when
  // `kNoOverlap` is emitted.
  {
    CpModelProto m;
    const int n = 3;
    const std::vector<int64_t> durs = {4, 7, 2};
    std::vector<int> c_vars(n);
    for (int i = 0; i < n; ++i) {
      c_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    std::vector<std::vector<int>> lit(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        lit[i][j] = b;
        lit[j][i] = NegatedRef(b);
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        for (int k = 0; k < n; ++k) {
          if (k == i || k == j) continue;
          ConstraintProto* tr = m.add_constraints();
          int64_t lb = (i == 0 && j == 1 && k == 2)
                           ? 0
                           : std::numeric_limits<int64_t>::min();
          int64_t ub = 1;
          tr->mutable_linear()->add_vars(PositiveRef(lit[i][j]));
          if (RefIsPositive(lit[i][j])) {
            tr->mutable_linear()->add_coeffs(1);
          } else {
            tr->mutable_linear()->add_coeffs(-1);
            lb -= 1;
            ub -= 1;
          }
          tr->mutable_linear()->add_vars(PositiveRef(lit[j][k]));
          if (RefIsPositive(lit[j][k])) {
            tr->mutable_linear()->add_coeffs(1);
          } else {
            tr->mutable_linear()->add_coeffs(-1);
            lb -= 1;
            ub -= 1;
          }
          tr->mutable_linear()->add_vars(PositiveRef(lit[i][k]));
          if (RefIsPositive(lit[i][k])) {
            tr->mutable_linear()->add_coeffs(-1);
          } else {
            tr->mutable_linear()->add_coeffs(1);
            lb += 1;
            ub += 1;
          }
          if (i == 0 && j == 1 && k == 2) {
            tr->mutable_linear()->add_domain(lb);
          } else {
            tr->mutable_linear()->add_domain(
                std::numeric_limits<int64_t>::min());
          }
          tr->mutable_linear()->add_domain(ub);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* ceq = m.add_constraints();
      ceq->mutable_linear()->add_vars(c_vars[i]);
      ceq->mutable_linear()->add_coeffs(1);
      int64_t rhs = durs[i];
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        if (RefIsPositive(lit[j][i])) {
          ceq->mutable_linear()->add_vars(lit[j][i]);
          ceq->mutable_linear()->add_coeffs(-durs[j]);
        } else {
          ceq->mutable_linear()->add_vars(PositiveRef(lit[j][i]));
          ceq->mutable_linear()->add_coeffs(durs[j]);
          rhs += durs[j];
        }
      }
      ceq->mutable_linear()->add_domain(rhs);
      ceq->mutable_linear()->add_domain(rhs);
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kLinear), n + 1);
  }
}

// Builds the 3-job tournament model `S_a = sum_b w_{b,a} * lit` given by
// `eqs`, plus the 6 transitivity clauses over `delta_{01} = x`,
// `delta_{02} = y`, `delta_{12} = w` (vars 3, 4, 5).
CpModelProto BuildThreeJobTournament(
    const std::vector<std::vector<std::pair<int, int64_t>>>& eqs,
    const std::vector<int64_t>& rhs, const std::vector<Domain>& start_domains,
    int num_extra_bools) {
  CpModelProto m;
  for (int a = 0; a < 3; ++a) {
    FillDomainInProto(start_domains[a], m.add_variables());
  }
  for (int i = 0; i < 3 + num_extra_bools; ++i) {
    FillDomainInProto(Domain(0, 1), m.add_variables());
  }
  for (int a = 0; a < 3; ++a) {
    LinearConstraintProto* lin = m.add_constraints()->mutable_linear();
    lin->add_vars(a);
    lin->add_coeffs(1);
    for (const auto& [var, coeff] : eqs[a]) {
      lin->add_vars(var);
      lin->add_coeffs(coeff);
    }
    lin->add_domain(rhs[a]);
    lin->add_domain(rhs[a]);
  }
  // delta_{a,b} as a literal: x = d01, y = d02, w = d12.
  const auto delta = [](int a, int b) {
    if (a == 0 && b == 1) return 3;
    if (a == 0 && b == 2) return 4;
    if (a == 1 && b == 2) return 5;
    if (a == 1 && b == 0) return NegatedRef(3);
    if (a == 2 && b == 0) return NegatedRef(4);
    return NegatedRef(5);  // (2, 1).
  };
  for (int a = 0; a < 3; ++a) {
    for (int b = 0; b < 3; ++b) {
      for (int c = 0; c < 3; ++c) {
        if (a == b || b == c || a == c) continue;
        BoolArgumentProto* clause = m.add_constraints()->mutable_bool_or();
        clause->add_literals(NegatedRef(delta(a, b)));
        clause->add_literals(NegatedRef(delta(b, c)));
        clause->add_literals(delta(a, c));
      }
    }
  }
  return m;
}

TEST(DetectLinearOrderingNoOverlapTest, ExtraTermInEqualityIsRejected) {
  // Unit durations. `S0 = ~x + ~y + z`, `S1 = x + ~w`, `S2 = y + w` where `z`
  // (var 6) is an extra Boolean that is not a tournament literal. With
  // `x = y = w = z = 1` we get `S = (1, 1, 2)`: S0 == S1 is feasible, so no
  // `all_diff` may be emitted (regression: Lemma 1 ignored extra terms).
  CpModelProto m = BuildThreeJobTournament(
      {{{3, 1}, {4, 1}, {6, -1}}, {{3, -1}, {5, 1}}, {{4, -1}, {5, -1}}},
      {2, 1, 0}, {Domain(0, 10), Domain(0, 10), Domain(0, 10)},
      /*num_extra_bools=*/1);
  LinearConstraintProto* same_start = m.add_constraints()->mutable_linear();
  same_start->add_vars(0);
  same_start->add_coeffs(1);
  same_start->add_vars(1);
  same_start->add_coeffs(-1);
  same_start->add_domain(0);
  same_start->add_domain(0);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectLinearOrderingOnly(m);
  EXPECT_EQ(CountAllDiffConstraints(direct), 0);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  EXPECT_EQ(Solve(m).status(), CpSolverStatus::OPTIMAL);
}

TEST(DetectLinearOrderingNoOverlapTest, WeakerExistingNoOverlapKeepsClauses) {
  // Durations (1, 2, 3): `S0 = 2 ~x + 3 ~y`, `S1 = x + 3 ~w`, `S2 = y + 2 w`,
  // with S0 in [3, 4] and S1 in [0, 2]. S0 = 3 forces x = 1, y = 0 and S1 <= 2
  // forces w = 1: the cycle 0 -> 1 -> 2 -> 0 forbidden by transitivity, so the
  // model is INFEASIBLE. An existing no_overlap on size-1 intervals "covers"
  // the clique but is weaker: the transitivity clauses must be kept
  // (regression: they were removed, making the model feasible).
  CpModelProto m = BuildThreeJobTournament(
      {{{3, 2}, {4, 3}}, {{3, -1}, {5, 3}}, {{4, -1}, {5, -2}}}, {5, 3, 0},
      {Domain(3, 4), Domain(0, 2), Domain(0, 10)}, /*num_extra_bools=*/0);
  NoOverlapConstraintProto* no_overlap = nullptr;
  std::vector<int> intervals;
  for (int a = 0; a < 3; ++a) {
    intervals.push_back(m.constraints_size());
    IntervalConstraintProto* interval = m.add_constraints()->mutable_interval();
    interval->mutable_start()->add_vars(a);
    interval->mutable_start()->add_coeffs(1);
    interval->mutable_size()->set_offset(1);
    interval->mutable_end()->add_vars(a);
    interval->mutable_end()->add_coeffs(1);
    interval->mutable_end()->set_offset(1);
  }
  no_overlap = m.add_constraints()->mutable_no_overlap();
  for (const int i : intervals) no_overlap->add_intervals(i);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectLinearOrderingOnly(m);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 6);
  EXPECT_EQ(Solve(m).status(), CpSolverStatus::INFEASIBLE);
}

// Durations `d = (1, 2, 3)`, start form, `B = 0` (header Example 4 without the
// existing size-1 no_overlap): `S0 = 2 ~x + 3 ~y`, `S1 = x + 3 ~w`,
// `S2 = y + 2 w`.
CpModelProto BuildDurations123Tournament() {
  return BuildThreeJobTournament(
      {{{3, 2}, {4, 3}}, {{3, -1}, {5, 3}}, {{4, -1}, {5, -2}}}, {5, 3, 0},
      {Domain(0, 10), Domain(0, 10), Domain(0, 10)}, /*num_extra_bools=*/0);
}

// Multiplies every coefficient and the domain of the linear constraint `c`
// of `m` by `factor`.
void ScaleLinear(int c, int64_t factor, CpModelProto* m) {
  LinearConstraintProto* lin = m->mutable_constraints(c)->mutable_linear();
  for (int64_t& coeff : *lin->mutable_coeffs()) coeff *= factor;
  const int64_t lb = lin->domain(0) * factor;
  const int64_t ub = lin->domain(1) * factor;
  lin->set_domain(0, std::min(lb, ub));
  lin->set_domain(1, std::max(lb, ub));
}

TEST(DetectLinearOrderingNoOverlapTest, ScaledEqualitiesAreNormalized) {
  // `2 S0 + 4 x + 6 y == 10` and `-S1 + x - 3 w == -3` are the same
  // equalities as in `BuildDurations123Tournament()` (negative `alpha`).
  CpModelProto m = BuildDurations123Tournament();
  ScaleLinear(0, 2, &m);
  ScaleLinear(1, -1, &m);
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectLinearOrderingOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 0);
}

TEST(DetectLinearOrderingNoOverlapTest, InconsistentEqualitiesAreRejected) {
  // (H2) violated: `S0 = 1 + 2 ~x + 3 ~y` has base 1, the others base 0.
  {
    CpModelProto m = BuildDurations123Tournament();
    m.mutable_constraints(0)->mutable_linear()->set_domain(0, 6);
    m.mutable_constraints(0)->mutable_linear()->set_domain(1, 6);
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 6);
  }
  // Non-uniform durations: `S2 = 2 y + 2 w` gives job 0 the weight 2 in `S2`
  // but 1 in `S1`.
  {
    CpModelProto m = BuildDurations123Tournament();
    m.mutable_constraints(2)->mutable_linear()->set_coeffs(1, -2);
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 6);
  }
}

TEST(DetectLinearOrderingNoOverlapTest,
     ExistingEquivalentAllDiffAllowsCleanup) {
  // Unit durations: `S0 = ~x + ~y`, `S1 = x + ~w`, `S2 = y + w`, and an
  // existing `all_diff(S_i + 5)`, equivalent to the one of Lemma 1: no new
  // `all_diff` is added, but (H5) holds so the transitivity clauses go.
  CpModelProto m = BuildThreeJobTournament(
      {{{3, 1}, {4, 1}}, {{3, -1}, {5, 1}}, {{4, -1}, {5, -1}}}, {2, 1, 0},
      {Domain(0, 10), Domain(0, 10), Domain(0, 10)}, /*num_extra_bools=*/0);
  AllDifferentConstraintProto* all_diff =
      m.add_constraints()->mutable_all_diff();
  for (int a = 0; a < 3; ++a) {
    LinearExpressionProto* expr = all_diff->add_exprs();
    expr->add_vars(a);
    expr->add_coeffs(1);
    expr->set_offset(5);
  }
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectLinearOrderingOnly(m);
  EXPECT_EQ(CountAllDiffConstraints(direct), 1);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 0);
}

TEST(DetectLinearOrderingNoOverlapTest, TournamentFromLinearSumIsDetected) {
  // Explicit `delta[i][j] + delta[j][i] == 1` rows (size-2 linear) instead of
  // `exactly_one` or negations.
  CpModelProto m;
  const int n = 3;
  const std::vector<int64_t> durs = {2, 3, 4};
  for (int i = 0; i < n; ++i) {
    FillDomainInProto(Domain(0, 30), m.add_variables());
  }
  std::vector<std::vector<int>> delta(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      delta[i][j] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
  }
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      LinearConstraintProto* lin = m.add_constraints()->mutable_linear();
      lin->add_vars(delta[i][j]);
      lin->add_coeffs(1);
      lin->add_vars(delta[j][i]);
      lin->add_coeffs(1);
      lin->add_domain(1);
      lin->add_domain(1);
    }
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      for (int k = 0; k < n; ++k) {
        if (i == j || j == k || i == k) continue;
        BoolArgumentProto* clause = m.add_constraints()->mutable_bool_or();
        clause->add_literals(NegatedRef(delta[i][j]));
        clause->add_literals(NegatedRef(delta[j][k]));
        clause->add_literals(delta[i][k]);
      }
    }
  }
  for (int i = 0; i < n; ++i) {
    LinearConstraintProto* lin = m.add_constraints()->mutable_linear();
    lin->add_vars(i);
    lin->add_coeffs(1);
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      lin->add_vars(delta[j][i]);
      lin->add_coeffs(-durs[j]);
    }
    lin->add_domain(0);
    lin->add_domain(0);
  }
  ASSERT_EQ(ValidateCpModel(m), "");
  const CpModelProto direct = RunDetectLinearOrderingOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 0);
}

TEST(DetectLinearOrderingNoOverlapTest, RandomizedDyerWolseyFuzzer) {
  std::mt19937 rng(20261216);
  for (int trial = 0; trial < 12; ++trial) {
    CpModelProto m;
    const int n = 3 + (trial % 2);
    const bool comp_form = (trial % 2 == 0);
    const bool unit_durs = (trial % 4 == 3);
    const int64_t r0 = std::uniform_int_distribution<int64_t>(0, 5)(rng);
    std::vector<int64_t> durs(n);
    std::vector<int> vars(n);
    for (int i = 0; i < n; ++i) {
      durs[i] =
          unit_durs ? 1 : std::uniform_int_distribution<int64_t>(2, 8)(rng);
      vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      m.mutable_objective()->add_vars(vars[i]);
      m.mutable_objective()->add_coeffs(
          std::uniform_int_distribution<int64_t>(1, 5)(rng));
    }
    std::vector<std::vector<int>> delta(n, std::vector<int>(n, -1));
    if (trial % 3 == 0) {
      for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
          const int b = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
          delta[i][j] = b;
          delta[j][i] = NegatedRef(b);
        }
      }
    } else {
      for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) {
          if (i == j) continue;
          delta[i][j] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
        }
      }
      for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
          ConstraintProto* exo = m.add_constraints();
          exo->mutable_exactly_one()->add_literals(delta[i][j]);
          exo->mutable_exactly_one()->add_literals(delta[j][i]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        for (int k = 0; k < n; ++k) {
          if (k == i || k == j) continue;
          ConstraintProto* cl = m.add_constraints();
          cl->mutable_bool_or()->add_literals(NegatedRef(delta[i][j]));
          cl->mutable_bool_or()->add_literals(NegatedRef(delta[j][k]));
          cl->mutable_bool_or()->add_literals(delta[i][k]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* eq = m.add_constraints();
      eq->mutable_linear()->add_vars(vars[i]);
      eq->mutable_linear()->add_coeffs(1);
      int64_t rhs = r0 + (comp_form ? durs[i] : 0);
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        if (RefIsPositive(delta[j][i])) {
          eq->mutable_linear()->add_vars(delta[j][i]);
          eq->mutable_linear()->add_coeffs(-durs[j]);
        } else {
          eq->mutable_linear()->add_vars(PositiveRef(delta[j][i]));
          eq->mutable_linear()->add_coeffs(durs[j]);
          rhs += durs[j];
        }
      }
      eq->mutable_linear()->add_domain(rhs);
      eq->mutable_linear()->add_domain(rhs);
    }

    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectLinearOrderingOnly(m);
    if (unit_durs) {
      EXPECT_GE(CountAllDiffConstraints(direct), 1);
    } else {
      EXPECT_GE(CountNoOverlapConstraints(direct), 1);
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

TEST(DetectLinearOrderingNoOverlapTest, RespectsConvertEncodedConstraintsFlag) {
  CpModelProto m;
  const int n = 3;
  const std::vector<int64_t> durs = {4, 7, 2};
  std::vector<int> c_vars(n);
  for (int i = 0; i < n; ++i) {
    c_vars[i] = m.variables_size();
    FillDomainInProto(Domain(0, 50), m.add_variables());
  }
  std::vector<std::vector<int>> lit(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      const int b = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      lit[i][j] = b;
      lit[j][i] = NegatedRef(b);
    }
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      for (int k = 0; k < n; ++k) {
        if (k == i || k == j) continue;
        ConstraintProto* cl = m.add_constraints();
        cl->mutable_bool_or()->add_literals(NegatedRef(lit[i][j]));
        cl->mutable_bool_or()->add_literals(NegatedRef(lit[j][k]));
        cl->mutable_bool_or()->add_literals(lit[i][k]);
      }
    }
  }
  for (int i = 0; i < n; ++i) {
    ConstraintProto* ceq = m.add_constraints();
    ceq->mutable_linear()->add_vars(c_vars[i]);
    ceq->mutable_linear()->add_coeffs(1);
    int64_t rhs = durs[i];
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      if (RefIsPositive(lit[j][i])) {
        ceq->mutable_linear()->add_vars(lit[j][i]);
        ceq->mutable_linear()->add_coeffs(-durs[j]);
      } else {
        ceq->mutable_linear()->add_vars(PositiveRef(lit[j][i]));
        ceq->mutable_linear()->add_coeffs(durs[j]);
        rhs += durs[j];
      }
    }
    ceq->mutable_linear()->add_domain(rhs);
    ceq->mutable_linear()->add_domain(rhs);
  }
  SatParameters disabled;
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto skipped = PresolveForTest(m, disabled);
  EXPECT_EQ(CountNoOverlapConstraints(skipped), 0);

  const CpModelProto converted = PresolveForTest(m);
  EXPECT_EQ(CountNoOverlapConstraints(converted), 1);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
