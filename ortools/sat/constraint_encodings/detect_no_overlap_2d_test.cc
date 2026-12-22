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

#include "ortools/sat/constraint_encodings/detect_no_overlap_2d.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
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

CpModelProto PresolveForTest(
    const CpModelProto& initial_model,
    const SatParameters& extra_params = SatParameters()) {
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  params->set_convert_intervals(false);
  params->MergeFrom(extra_params);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  EXPECT_EQ(PresolveCpModel(&context, &mapping), CpSolverStatus::UNKNOWN);
  return presolved_model;
}

CpModelProto RunDetectNoOverlap2DOnlyWithParams(
    const CpModelProto& initial_model, const SatParameters& params) {
  CpModelProto cp_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  *model.GetOrCreate<SatParameters>() = params;
  PresolveContext context(&model, &cp_model, &mapping_model);
  SolverLogger logger;
  TimeLimit time_limit;
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  EXPECT_EQ(context.CanonicalizeObjective(), kOk);
  context.RegisterVariablesUsedInAssumptions();
  EXPECT_EQ(DetectNoOverlap2DConstraints(&context, &logger, &time_limit), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.WriteVariableDomainsToProto();
  context.RemoveEmptyConstraints();
  EXPECT_EQ(ValidateCpModel(cp_model, CpModelValidationMode::kPresolvedModel),
            "");
  return cp_model;
}

CpModelProto RunDetectNoOverlap2DOnly(const CpModelProto& initial_model) {
  return RunDetectNoOverlap2DOnlyWithParams(initial_model, SatParameters());
}

int CountNoOverlap2DConstraints(const CpModelProto& model) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap2D) ++count;
  }
  return count;
}

int CountBoolVarsUsedInModel(const CpModelProto& model, int var) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    for (const int lit : ct.enforcement_literal()) {
      if (PositiveRef(lit) == var) ++count;
    }
    for (const int v : UsedVariables(ct)) {
      if (v == var) ++count;
    }
  }
  return count;
}

TEST(DetectNoOverlap2DConstraintsTest,
     DetectNoOverlap2DFromQuadrantBigMWithRotation) {
  // 4 rotatable rectangles packed into a minimum-side square [0, W]^2 using
  // Chen-Lee-Shen 2-Boolean quadrant big-M rows matching mip_liu.
  CpModelProto m;
  const int side = 0;
  FillDomainInProto(Domain(0, 100), m.add_variables());
  m.mutable_objective()->add_vars(side);
  m.mutable_objective()->add_coeffs(1);

  const std::vector<int64_t> w0 = {4, 5, 3, 6};
  const std::vector<int64_t> h0 = {7, 2, 5, 3};
  const int64_t big_m = 200;

  std::vector<int> x(4), y(4), r(4);
  for (int i = 0; i < 4; ++i) {
    x[i] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
    y[i] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
    r[i] = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());

    // side >= x[i] + w0[i] + (h0[i] - w0[i]) * r[i].
    ConstraintProto* bx = m.add_constraints();
    bx->mutable_linear()->add_vars(side);
    bx->mutable_linear()->add_vars(x[i]);
    bx->mutable_linear()->add_vars(r[i]);
    bx->mutable_linear()->add_coeffs(1);
    bx->mutable_linear()->add_coeffs(-1);
    bx->mutable_linear()->add_coeffs(w0[i] - h0[i]);
    bx->mutable_linear()->add_domain(w0[i]);
    bx->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

    // side >= y[i] + h0[i] + (w0[i] - h0[i]) * r[i].
    ConstraintProto* by = m.add_constraints();
    by->mutable_linear()->add_vars(side);
    by->mutable_linear()->add_vars(y[i]);
    by->mutable_linear()->add_vars(r[i]);
    by->mutable_linear()->add_coeffs(1);
    by->mutable_linear()->add_coeffs(-1);
    by->mutable_linear()->add_coeffs(h0[i] - w0[i]);
    by->mutable_linear()->add_domain(h0[i]);
    by->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
  }

  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int p = m.variables_size();
      const int q = p + 1;
      FillDomainInProto(Domain(0, 1), m.add_variables());
      FillDomainInProto(Domain(0, 1), m.add_variables());

      // (p=0, q=0) => x[i] + w[i](r[i]) <= x[j]
      ConstraintProto* c0 = m.add_constraints();
      c0->mutable_linear()->add_vars(x[i]);
      c0->mutable_linear()->add_vars(x[j]);
      c0->mutable_linear()->add_vars(r[i]);
      c0->mutable_linear()->add_vars(p);
      c0->mutable_linear()->add_vars(q);
      c0->mutable_linear()->add_coeffs(-1);
      c0->mutable_linear()->add_coeffs(1);
      c0->mutable_linear()->add_coeffs(w0[i] - h0[i]);
      c0->mutable_linear()->add_coeffs(big_m);
      c0->mutable_linear()->add_coeffs(big_m);
      c0->mutable_linear()->add_domain(w0[i]);
      c0->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

      // (p=1, q=0) => x[j] + w[j](r[j]) <= x[i]
      ConstraintProto* c1 = m.add_constraints();
      c1->mutable_linear()->add_vars(x[i]);
      c1->mutable_linear()->add_vars(x[j]);
      c1->mutable_linear()->add_vars(r[j]);
      c1->mutable_linear()->add_vars(p);
      c1->mutable_linear()->add_vars(q);
      c1->mutable_linear()->add_coeffs(1);
      c1->mutable_linear()->add_coeffs(-1);
      c1->mutable_linear()->add_coeffs(w0[j] - h0[j]);
      c1->mutable_linear()->add_coeffs(-big_m);
      c1->mutable_linear()->add_coeffs(big_m);
      c1->mutable_linear()->add_domain(w0[j] - big_m);
      c1->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

      // (p=0, q=1) => y[i] + h[i](r[i]) <= y[j]
      ConstraintProto* c2 = m.add_constraints();
      c2->mutable_linear()->add_vars(y[i]);
      c2->mutable_linear()->add_vars(y[j]);
      c2->mutable_linear()->add_vars(r[i]);
      c2->mutable_linear()->add_vars(p);
      c2->mutable_linear()->add_vars(q);
      c2->mutable_linear()->add_coeffs(-1);
      c2->mutable_linear()->add_coeffs(1);
      c2->mutable_linear()->add_coeffs(h0[i] - w0[i]);
      c2->mutable_linear()->add_coeffs(big_m);
      c2->mutable_linear()->add_coeffs(-big_m);
      c2->mutable_linear()->add_domain(h0[i] - big_m);
      c2->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

      // (p=1, q=1) => y[j] + h[j](r[j]) <= y[i]
      ConstraintProto* c3 = m.add_constraints();
      c3->mutable_linear()->add_vars(y[i]);
      c3->mutable_linear()->add_vars(y[j]);
      c3->mutable_linear()->add_vars(r[j]);
      c3->mutable_linear()->add_vars(p);
      c3->mutable_linear()->add_vars(q);
      c3->mutable_linear()->add_coeffs(1);
      c3->mutable_linear()->add_coeffs(-1);
      c3->mutable_linear()->add_coeffs(h0[j] - w0[j]);
      c3->mutable_linear()->add_coeffs(-big_m);
      c3->mutable_linear()->add_coeffs(-big_m);
      c3->mutable_linear()->add_domain(h0[j] - 2 * big_m);
      c3->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlap2DOnly(m);
  ASSERT_EQ(CountNoOverlap2DConstraints(direct), 1);
  // Idempotent on a second call.
  const CpModelProto second = RunDetectNoOverlap2DOnly(direct);
  EXPECT_EQ(CountNoOverlap2DConstraints(second), 1);

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlap2DConstraints(presolved), 1);
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap2D) continue;
    EXPECT_EQ(ct.no_overlap_2d().x_intervals_size(), 4);
    EXPECT_EQ(ct.no_overlap_2d().y_intervals_size(), 4);
  }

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

TEST(DetectNoOverlap2DConstraintsTest,
     DetectNoOverlap2DFromFourBoolBeasleyClauseAndCleanup) {
  // 4 fixed-orientation boxes packed into square [0, W]^2 using Beasley
  // 4-Boolean relative-position clauses `bool_or(L, R, B, T)`.
  CpModelProto m;
  const int side = 0;
  FillDomainInProto(Domain(0, 50), m.add_variables());
  m.mutable_objective()->add_vars(side);
  m.mutable_objective()->add_coeffs(1);

  const std::vector<int64_t> w = {3, 4, 5, 2};
  const std::vector<int64_t> h = {4, 5, 2, 5};
  std::vector<int> x(4), y(4), disj_bools;
  for (int i = 0; i < 4; ++i) {
    x[i] = m.variables_size();
    FillDomainInProto(Domain(0, 50), m.add_variables());
    y[i] = m.variables_size();
    FillDomainInProto(Domain(0, 50), m.add_variables());

    ConstraintProto* bx = m.add_constraints();
    bx->mutable_linear()->add_vars(side);
    bx->mutable_linear()->add_vars(x[i]);
    bx->mutable_linear()->add_coeffs(1);
    bx->mutable_linear()->add_coeffs(-1);
    bx->mutable_linear()->add_domain(w[i]);
    bx->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

    ConstraintProto* by = m.add_constraints();
    by->mutable_linear()->add_vars(side);
    by->mutable_linear()->add_vars(y[i]);
    by->mutable_linear()->add_coeffs(1);
    by->mutable_linear()->add_coeffs(-1);
    by->mutable_linear()->add_domain(h[i]);
    by->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
  }

  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int l = m.variables_size();
      const int r = l + 1;
      const int b = l + 2;
      const int t = l + 3;
      for (int k = 0; k < 4; ++k) {
        disj_bools.push_back(l + k);
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
      ConstraintProto* clause = m.add_constraints();
      clause->mutable_bool_or()->add_literals(l);
      clause->mutable_bool_or()->add_literals(r);
      clause->mutable_bool_or()->add_literals(b);
      clause->mutable_bool_or()->add_literals(t);

      const auto add_enf = [&](int lit, int va, int vb, int64_t sz) {
        ConstraintProto* ct = m.add_constraints();
        ct->add_enforcement_literal(lit);
        ct->mutable_linear()->add_vars(va);
        ct->mutable_linear()->add_vars(vb);
        ct->mutable_linear()->add_coeffs(1);
        ct->mutable_linear()->add_coeffs(-1);
        ct->mutable_linear()->add_domain(-100);
        ct->mutable_linear()->add_domain(-sz);
      };
      add_enf(l, x[i], x[j], w[i]);
      add_enf(r, x[j], x[i], w[j]);
      add_enf(b, y[i], y[j], h[i]);
      add_enf(t, y[j], y[i], h[j]);
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  // All 24 disjunction Booleans should be removed along with their clauses.
  const CpModelProto direct = RunDetectNoOverlap2DOnly(m);
  ASSERT_EQ(CountNoOverlap2DConstraints(direct), 1);
  for (const int b : disj_bools) {
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, b), 0);
  }

  // keep_all_feasible_solutions_in_presolve preserves the Booleans.
  SatParameters keep_all;
  keep_all.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto kept = RunDetectNoOverlap2DOnlyWithParams(m, keep_all);
  ASSERT_EQ(CountNoOverlap2DConstraints(kept), 1);
  EXPECT_GT(CountBoolVarsUsedInModel(kept, disj_bools.front()), 0);

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlap2DConstraints(presolved), 1);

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

TEST(DetectNoOverlap2DConstraintsTest,
     DetectNoOverlap2DWithTwoLitEnforcedAndAxisRelabeling) {
  // Box 0 intentionally swaps x and y variable ordering relative to Box 1 and
  // Box 2 (`c0[0] > c1[0]`), and uses 2-literal enforced quadrant constraints.
  CpModelProto m;
  const std::vector<int> x = {3, 4, 6};
  const std::vector<int> y = {1, 5, 7};
  for (int i = 0; i < 8; ++i) {
    FillDomainInProto(Domain(0, 40), m.add_variables());
  }
  const int side = 0;
  m.mutable_objective()->add_vars(side);
  m.mutable_objective()->add_coeffs(1);
  for (int i = 0; i < 3; ++i) {
    ConstraintProto* bx = m.add_constraints();
    bx->mutable_linear()->add_vars(side);
    bx->mutable_linear()->add_vars(x[i]);
    bx->mutable_linear()->add_coeffs(1);
    bx->mutable_linear()->add_coeffs(-1);
    bx->mutable_linear()->add_domain(4);
    bx->mutable_linear()->add_domain(100);
    ConstraintProto* by = m.add_constraints();
    by->mutable_linear()->add_vars(side);
    by->mutable_linear()->add_vars(y[i]);
    by->mutable_linear()->add_coeffs(1);
    by->mutable_linear()->add_coeffs(-1);
    by->mutable_linear()->add_domain(5);
    by->mutable_linear()->add_domain(100);
  }
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int p = m.variables_size();
      const int q = p + 1;
      FillDomainInProto(Domain(0, 1), m.add_variables());
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const auto add2 = [&](int l1, int l2, int va, int vb, int64_t sz) {
        ConstraintProto* ct = m.add_constraints();
        ct->add_enforcement_literal(l1);
        ct->add_enforcement_literal(l2);
        ct->mutable_linear()->add_vars(va);
        ct->mutable_linear()->add_vars(vb);
        ct->mutable_linear()->add_coeffs(1);
        ct->mutable_linear()->add_coeffs(-1);
        ct->mutable_linear()->add_domain(-100);
        ct->mutable_linear()->add_domain(-sz);
      };
      add2(NegatedRef(p), NegatedRef(q), x[i], x[j], 4);
      add2(p, NegatedRef(q), x[j], x[i], 4);
      add2(NegatedRef(p), q, y[i], y[j], 5);
      add2(p, q, y[j], y[i], 5);
    }
  }
  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlap2DConstraints(presolved), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = Solve(m);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 10.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlap2DConstraintsTest, NegativeControls2DPacking) {
  // 1. Only 3 of 4 corners covered (no y[j] + h <= y[i] edge) -> no detection.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i)
      FillDomainInProto(Domain(0, 50), m.add_variables());
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int p = m.variables_size();
        const int q = p + 1;
        FillDomainInProto(Domain(0, 1), m.add_variables());
        FillDomainInProto(Domain(0, 1), m.add_variables());
        const auto add2 = [&](int l1, int l2, int va, int vb, int64_t sz) {
          ConstraintProto* ct = m.add_constraints();
          ct->add_enforcement_literal(l1);
          ct->add_enforcement_literal(l2);
          ct->mutable_linear()->add_vars(va);
          ct->mutable_linear()->add_vars(vb);
          ct->mutable_linear()->add_coeffs(1);
          ct->mutable_linear()->add_coeffs(-1);
          ct->mutable_linear()->add_domain(-100);
          ct->mutable_linear()->add_domain(-sz);
        };
        add2(NegatedRef(p), NegatedRef(q), i, j, 5);
        add2(p, NegatedRef(q), j, i, 5);
        add2(NegatedRef(p), q, 3 + i, 3 + j, 5);
        // Missing (p, q) -> only 3 corners.
      }
    }
    EXPECT_EQ(CountNoOverlap2DConstraints(RunDetectNoOverlap2DOnly(m)), 0);
  }

  // 2. Only 2 boxes (not a clique of size >= 3) -> no detection.
  {
    CpModelProto m;
    for (int i = 0; i < 4; ++i)
      FillDomainInProto(Domain(0, 50), m.add_variables());
    const int p = 4, q = 5;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    FillDomainInProto(Domain(0, 1), m.add_variables());
    const auto add2 = [&](int l1, int l2, int va, int vb, int64_t sz) {
      ConstraintProto* ct = m.add_constraints();
      ct->add_enforcement_literal(l1);
      ct->add_enforcement_literal(l2);
      ct->mutable_linear()->add_vars(va);
      ct->mutable_linear()->add_vars(vb);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_coeffs(-1);
      ct->mutable_linear()->add_domain(-100);
      ct->mutable_linear()->add_domain(-sz);
    };
    add2(NegatedRef(p), NegatedRef(q), 0, 1, 5);
    add2(p, NegatedRef(q), 1, 0, 5);
    add2(NegatedRef(p), q, 2, 3, 5);
    add2(p, q, 3, 2, 5);
    EXPECT_EQ(CountNoOverlap2DConstraints(RunDetectNoOverlap2DOnly(m)), 0);
  }

  // 3. `exactly_one` (mutex + bool_or) emits `kNoOverlap2D` but must NOT delete
  // the 4 mutex Booleans cleanly (unlike pure `bool_or`).
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i)
      FillDomainInProto(Domain(0, 50), m.add_variables());
    std::vector<int> bools;
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int base = m.variables_size();
        for (int k = 0; k < 4; ++k) {
          bools.push_back(base + k);
          FillDomainInProto(Domain(0, 1), m.add_variables());
        }
        ConstraintProto* exo = m.add_constraints();
        for (int k = 0; k < 4; ++k)
          exo->mutable_exactly_one()->add_literals(base + k);
        const auto add1 = [&](int l, int va, int vb) {
          ConstraintProto* ct = m.add_constraints();
          ct->add_enforcement_literal(l);
          ct->mutable_linear()->add_vars(va);
          ct->mutable_linear()->add_vars(vb);
          ct->mutable_linear()->add_coeffs(1);
          ct->mutable_linear()->add_coeffs(-1);
          ct->mutable_linear()->add_domain(-100);
          ct->mutable_linear()->add_domain(-5);
        };
        add1(base, i, j);
        add1(base + 1, j, i);
        add1(base + 2, 3 + i, 3 + j);
        add1(base + 3, 3 + j, 3 + i);
      }
    }
    const CpModelProto direct = RunDetectNoOverlap2DOnly(m);
    ASSERT_EQ(CountNoOverlap2DConstraints(direct), 1);
    for (const int b : bools) {
      EXPECT_GT(CountBoolVarsUsedInModel(direct, b), 0);
    }
  }
}

TEST(DetectNoOverlap2DConstraintsTest, Randomized2DPackingFuzzer) {
  std::mt19937 rng(20261213);
  for (int trial = 0; trial < 20; ++trial) {
    CpModelProto m;
    const int n = 3 + (trial % 2);
    const int mode =
        trial % 3;  // 0: 2-bool big-M + rot, 1: 4-bool, 2: 2-lit enf
    const int side = 0;
    FillDomainInProto(Domain(0, 80), m.add_variables());
    m.mutable_objective()->add_vars(side);
    m.mutable_objective()->add_coeffs(1);

    std::vector<int64_t> w0(n), h0(n);
    std::vector<int> x(n), y(n), r(n, -1);
    for (int i = 0; i < n; ++i) {
      w0[i] = std::uniform_int_distribution<int64_t>(2, 6)(rng);
      h0[i] = std::uniform_int_distribution<int64_t>(2, 6)(rng);
      if (mode == 0 && w0[i] == h0[i]) ++h0[i];
      x[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      y[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      if (mode == 0) {
        r[i] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }

      const int64_t dw = (r[i] >= 0) ? (h0[i] - w0[i]) : 0;
      const int64_t dh = (r[i] >= 0) ? (w0[i] - h0[i]) : 0;
      ConstraintProto* bx = m.add_constraints();
      bx->mutable_linear()->add_vars(side);
      bx->mutable_linear()->add_vars(x[i]);
      bx->mutable_linear()->add_coeffs(1);
      bx->mutable_linear()->add_coeffs(-1);
      if (r[i] >= 0) {
        bx->mutable_linear()->add_vars(r[i]);
        bx->mutable_linear()->add_coeffs(-dw);
      }
      bx->mutable_linear()->add_domain(w0[i]);
      bx->mutable_linear()->add_domain(100);

      ConstraintProto* by = m.add_constraints();
      by->mutable_linear()->add_vars(side);
      by->mutable_linear()->add_vars(y[i]);
      by->mutable_linear()->add_coeffs(1);
      by->mutable_linear()->add_coeffs(-1);
      if (r[i] >= 0) {
        by->mutable_linear()->add_vars(r[i]);
        by->mutable_linear()->add_coeffs(-dh);
      }
      by->mutable_linear()->add_domain(h0[i]);
      by->mutable_linear()->add_domain(100);
    }

    const int64_t big_m = (trial % 4 == 0) ? 35 : 150;
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        if (mode == 1) {
          const int base = m.variables_size();
          for (int k = 0; k < 4; ++k)
            FillDomainInProto(Domain(0, 1), m.add_variables());
          ConstraintProto* cl = m.add_constraints();
          for (int k = 0; k < 4; ++k)
            cl->mutable_bool_or()->add_literals(base + k);
          const auto add_beasley = [&](int lit, int va, int vb, int64_t sz) {
            ConstraintProto* ct = m.add_constraints();
            if (std::bernoulli_distribution(0.5)(rng)) {
              ct->add_enforcement_literal(lit);
              ct->mutable_linear()->add_vars(va);
              ct->mutable_linear()->add_vars(vb);
              ct->mutable_linear()->add_coeffs(1);
              ct->mutable_linear()->add_coeffs(-1);
              ct->mutable_linear()->add_domain(-100);
              ct->mutable_linear()->add_domain(-sz);
            } else {
              // 1-Boolean big-M: va + sz <= vb + big_m * (1 - lit).
              ct->mutable_linear()->add_vars(va);
              ct->mutable_linear()->add_vars(vb);
              ct->mutable_linear()->add_vars(lit);
              ct->mutable_linear()->add_coeffs(1);
              ct->mutable_linear()->add_coeffs(-1);
              ct->mutable_linear()->add_coeffs(big_m);
              ct->mutable_linear()->add_domain(-big_m);
              ct->mutable_linear()->add_domain(big_m - sz);
            }
          };
          add_beasley(base, x[i], x[j], w0[i]);
          add_beasley(base + 1, x[j], x[i], w0[j]);
          add_beasley(base + 2, y[i], y[j], h0[i]);
          add_beasley(base + 3, y[j], y[i], h0[j]);
        } else {
          const int p = m.variables_size();
          const int q = p + 1;
          FillDomainInProto(Domain(0, 1), m.add_variables());
          FillDomainInProto(Domain(0, 1), m.add_variables());
          const bool flip_p = std::bernoulli_distribution(0.5)(rng);
          const int lp = flip_p ? NegatedRef(p) : p;
          const bool flip_q = std::bernoulli_distribution(0.5)(rng);
          const int lq = flip_q ? NegatedRef(q) : q;
          const auto add_quad = [&](bool p_pos, bool q_pos, int va, int vb,
                                    int64_t base_s, int ra, int64_t delta) {
            if (mode == 2) {
              ConstraintProto* ct = m.add_constraints();
              ct->add_enforcement_literal(p_pos ? lp : NegatedRef(lp));
              ct->add_enforcement_literal(q_pos ? lq : NegatedRef(lq));
              ct->mutable_linear()->add_vars(va);
              ct->mutable_linear()->add_vars(vb);
              ct->mutable_linear()->add_coeffs(1);
              ct->mutable_linear()->add_coeffs(-1);
              ct->mutable_linear()->add_domain(-100);
              ct->mutable_linear()->add_domain(-base_s);
            } else {
              // va + base_s + delta * ra <= vb + big_m * (active_sum == 0 ->
              // relax)
              const int gp = p_pos ? p : NegatedRef(p);
              const int gq = q_pos ? q : NegatedRef(q);
              ConstraintProto* ct = m.add_constraints();
              ct->mutable_linear()->add_vars(va);
              ct->mutable_linear()->add_vars(vb);
              ct->mutable_linear()->add_vars(ra);
              ct->mutable_linear()->add_coeffs(1);
              ct->mutable_linear()->add_coeffs(-1);
              ct->mutable_linear()->add_coeffs(delta);
              int64_t rhs = -base_s;
              const auto add_guard = [&](int lit) {
                ct->mutable_linear()->add_vars(PositiveRef(lit));
                if (RefIsPositive(lit)) {
                  // Holds when var = 1; relax when var = 0 (+big_m*(1 - var)).
                  ct->mutable_linear()->add_coeffs(big_m);
                  rhs += big_m;
                } else {
                  // Holds when var = 0; relax when var = 1 (+big_m*var).
                  ct->mutable_linear()->add_coeffs(-big_m);
                }
              };
              add_guard(gp);
              add_guard(gq);
              ct->mutable_linear()->add_domain(-1000);
              ct->mutable_linear()->add_domain(rhs);
            }
          };
          add_quad(false, false, x[i], x[j], w0[i], r[i], h0[i] - w0[i]);
          add_quad(true, false, x[j], x[i], w0[j], r[j], h0[j] - w0[j]);
          add_quad(false, true, y[i], y[j], h0[i], r[i], w0[i] - h0[i]);
          add_quad(true, true, y[j], y[i], h0[j], r[j], w0[j] - h0[j]);
        }
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_GE(CountNoOverlap2DConstraints(presolved), 1);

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

TEST(DetectNoOverlap2DConstraintsTest,
     RemovesCoveredQuadrantDisjunctionsAndNegativeControls) {
  // 4 rotatable rectangles packed into [0, W]^2 with Chen-Lee-Shen quadrants.
  // Pair (0, 1): clean redundant quadrant -> must be removed.
  // Pair (0, 2): tight opposite bound on one corner -> must NOT be removed.
  // Pair (0, 3): extra constraint reusing `p_{0,3}` -> must NOT be removed.
  auto build_model = [](bool add_tight_opposite, bool add_extra_use) {
    CpModelProto m;
    const int side = 0;
    FillDomainInProto(Domain(0, 60), m.add_variables());
    m.mutable_objective()->add_vars(side);
    m.mutable_objective()->add_coeffs(1);

    const std::vector<int64_t> w0 = {4, 5, 3, 6};
    const std::vector<int64_t> h0 = {7, 2, 5, 3};
    const int64_t big_m = 200;

    std::vector<int> x(4), y(4), r(4);
    for (int i = 0; i < 4; ++i) {
      x[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      y[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      r[i] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());

      ConstraintProto* bx = m.add_constraints();
      bx->mutable_linear()->add_vars(side);
      bx->mutable_linear()->add_vars(x[i]);
      bx->mutable_linear()->add_vars(r[i]);
      bx->mutable_linear()->add_coeffs(1);
      bx->mutable_linear()->add_coeffs(-1);
      bx->mutable_linear()->add_coeffs(w0[i] - h0[i]);
      bx->mutable_linear()->add_domain(w0[i]);
      bx->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

      ConstraintProto* by = m.add_constraints();
      by->mutable_linear()->add_vars(side);
      by->mutable_linear()->add_vars(y[i]);
      by->mutable_linear()->add_vars(r[i]);
      by->mutable_linear()->add_coeffs(1);
      by->mutable_linear()->add_coeffs(-1);
      by->mutable_linear()->add_coeffs(h0[i] - w0[i]);
      by->mutable_linear()->add_domain(h0[i]);
      by->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
    }

    int p01 = -1;
    int p02 = -1;
    int p03 = -1;
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        const int p = m.variables_size();
        const int q = p + 1;
        FillDomainInProto(Domain(0, 1), m.add_variables());
        FillDomainInProto(Domain(0, 1), m.add_variables());
        if (i == 0 && j == 1) p01 = p;
        if (i == 0 && j == 2) p02 = p;
        if (i == 0 && j == 3) p03 = p;

        // Corner (0, 0): x[i] + w[i](r[i]) <= x[j] + big_m * (p + q).
        ConstraintProto* c0 = m.add_constraints();
        c0->mutable_linear()->add_vars(x[i]);
        c0->mutable_linear()->add_vars(x[j]);
        c0->mutable_linear()->add_vars(r[i]);
        c0->mutable_linear()->add_vars(p);
        c0->mutable_linear()->add_vars(q);
        c0->mutable_linear()->add_coeffs(-1);
        c0->mutable_linear()->add_coeffs(1);
        c0->mutable_linear()->add_coeffs(w0[i] - h0[i]);
        c0->mutable_linear()->add_coeffs(big_m);
        c0->mutable_linear()->add_coeffs(big_m);
        c0->mutable_linear()->add_domain(w0[i]);
        if (add_tight_opposite && i == 0 && j == 2) {
          // Constrains (x[2] - x[0] + (w0[0]-h0[0])*r[0] + M*(p+q)) <= 250,
          // which is non-redundant on the opposite side.
          c0->mutable_linear()->add_domain(250);
        } else {
          c0->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
        }

        // Corner (1, 0): x[j] + w[j](r[j]) <= x[i] + big_m * (1 - p + q).
        ConstraintProto* c1 = m.add_constraints();
        c1->mutable_linear()->add_vars(x[i]);
        c1->mutable_linear()->add_vars(x[j]);
        c1->mutable_linear()->add_vars(r[j]);
        c1->mutable_linear()->add_vars(p);
        c1->mutable_linear()->add_vars(q);
        c1->mutable_linear()->add_coeffs(1);
        c1->mutable_linear()->add_coeffs(-1);
        c1->mutable_linear()->add_coeffs(w0[j] - h0[j]);
        c1->mutable_linear()->add_coeffs(-big_m);
        c1->mutable_linear()->add_coeffs(big_m);
        c1->mutable_linear()->add_domain(w0[j] - big_m);
        c1->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

        // Corner (0, 1): y[i] + h[i](r[i]) <= y[j] + big_m * (p + 1 - q).
        ConstraintProto* c2 = m.add_constraints();
        c2->mutable_linear()->add_vars(y[i]);
        c2->mutable_linear()->add_vars(y[j]);
        c2->mutable_linear()->add_vars(r[i]);
        c2->mutable_linear()->add_vars(p);
        c2->mutable_linear()->add_vars(q);
        c2->mutable_linear()->add_coeffs(-1);
        c2->mutable_linear()->add_coeffs(1);
        c2->mutable_linear()->add_coeffs(h0[i] - w0[i]);
        c2->mutable_linear()->add_coeffs(big_m);
        c2->mutable_linear()->add_coeffs(-big_m);
        c2->mutable_linear()->add_domain(h0[i] - big_m);
        c2->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());

        // Corner (1, 1): y[j] + h[j](r[j]) <= y[i] + big_m * (2 - p - q).
        ConstraintProto* c3 = m.add_constraints();
        c3->mutable_linear()->add_vars(y[i]);
        c3->mutable_linear()->add_vars(y[j]);
        c3->mutable_linear()->add_vars(r[j]);
        c3->mutable_linear()->add_vars(p);
        c3->mutable_linear()->add_vars(q);
        c3->mutable_linear()->add_coeffs(1);
        c3->mutable_linear()->add_coeffs(-1);
        c3->mutable_linear()->add_coeffs(h0[j] - w0[j]);
        c3->mutable_linear()->add_coeffs(-big_m);
        c3->mutable_linear()->add_coeffs(-big_m);
        c3->mutable_linear()->add_domain(h0[j] - 2 * big_m);
        c3->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
      }
    }
    if (add_extra_use) {
      ConstraintProto* extra = m.add_constraints();
      extra->mutable_bool_or()->add_literals(p03);
      extra->mutable_bool_or()->add_literals(p03 + 1);
    }
    return std::tuple{m, p01, p02, p03};
  };

  {
    // All 6 quadrant pairs clean: DetectNoOverlap2D removes every (p, q) pair
    // directly, preserves postsolve feasibility & objective with probing off.
    const auto [m, p01, p02, p03] = build_model(false, false);
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectNoOverlap2DOnly(m);
    EXPECT_EQ(CountNoOverlap2DConstraints(direct), 1);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p01), 0);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p01 + 1), 0);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p02), 0);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p03), 0);

    // Must preserve all feasible solutions when flag is set.
    SatParameters keep_all;
    keep_all.set_keep_all_feasible_solutions_in_presolve(true);
    const CpModelProto kept = RunDetectNoOverlap2DOnlyWithParams(m, keep_all);
    EXPECT_EQ(CountBoolVarsUsedInModel(kept, p01), 4);

    // Solve + postsolve check with probing disabled.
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

  {
    // Negative controls: tight opposite bound on (0, 2) and extra clause on
    // (0, 3) keep their quadrant Booleans while clean (0, 1) is still removed.
    const auto [m, p01, p02, p03] = build_model(true, true);
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectNoOverlap2DOnly(m);
    EXPECT_EQ(CountNoOverlap2DConstraints(direct), 1);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p01), 0);
    EXPECT_EQ(CountBoolVarsUsedInModel(direct, p02), 4);
    EXPECT_GT(CountBoolVarsUsedInModel(direct, p03), 0);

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

TEST(DetectNoOverlap2DConstraintsTest, RespectsConvertEncodedConstraintsFlag) {
  CpModelProto m;
  const int n = 3;
  std::vector<int> x(n), y(n);
  for (int i = 0; i < n; ++i) {
    x[i] = m.variables_size();
    FillDomainInProto(Domain(0, 20), m.add_variables());
    y[i] = m.variables_size();
    FillDomainInProto(Domain(0, 20), m.add_variables());
  }
  const int w = 5;
  const int h = 5;
  const int big_m = 30;
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      const int p = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const int q = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const auto add_row = [&](int a, int b, int64_t sz, int64_t cp, int64_t cq,
                               int64_t ub) {
        ConstraintProto* ct = m.add_constraints();
        ct->mutable_linear()->add_vars(a);
        ct->mutable_linear()->add_coeffs(1);
        ct->mutable_linear()->add_vars(b);
        ct->mutable_linear()->add_coeffs(-1);
        if (cp != 0) {
          ct->mutable_linear()->add_vars(p);
          ct->mutable_linear()->add_coeffs(cp);
        }
        if (cq != 0) {
          ct->mutable_linear()->add_vars(q);
          ct->mutable_linear()->add_coeffs(cq);
        }
        ct->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        ct->mutable_linear()->add_domain(ub - sz);
      };
      add_row(x[i], x[j], w, big_m, big_m, 2 * big_m);
      add_row(x[j], x[i], w, -big_m, big_m, big_m);
      add_row(y[i], y[j], h, big_m, -big_m, big_m);
      add_row(y[j], y[i], h, -big_m, -big_m, 0);
    }
  }
  SatParameters disabled;
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto skipped = PresolveForTest(m, disabled);
  EXPECT_EQ(CountNoOverlap2DConstraints(skipped), 0);

  const CpModelProto converted = PresolveForTest(m);
  EXPECT_EQ(CountNoOverlap2DConstraints(converted), 1);
}

// Regression: the 2-Boolean quadrant buckets used to be scanned in
// `flat_hash_map` iteration order, which varies between hash tables (and
// processes). That order fixes the order of the box-pair links, hence the BFS
// box numbering of the component and the cliques picked by the greedy clique
// finder. On `K_5 \ {(0, 3), (1, 4)}` (4 maximal triangles, only 3 of which
// are emitted) the emitted no_overlap_2d constraints must not depend on it.
TEST(DetectNoOverlap2DConstraintsTest, CliquesAreDeterministic) {
  CpModelProto m;
  const int n = 5;
  std::vector<int> x(n), y(n);
  for (int i = 0; i < n; ++i) {
    x[i] = m.variables_size();
    FillDomainInProto(Domain(0, 40), m.add_variables());
    y[i] = m.variables_size();
    FillDomainInProto(Domain(0, 40), m.add_variables());
  }
  const int w = 5;
  const int h = 5;
  const int big_m = 50;
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      if ((i == 0 && j == 3) || (i == 1 && j == 4)) continue;
      const int p = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const int q = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const auto add_row = [&](int a, int b, int64_t sz, int64_t cp, int64_t cq,
                               int64_t ub) {
        ConstraintProto* ct = m.add_constraints();
        ct->mutable_linear()->add_vars(a);
        ct->mutable_linear()->add_coeffs(1);
        ct->mutable_linear()->add_vars(b);
        ct->mutable_linear()->add_coeffs(-1);
        ct->mutable_linear()->add_vars(p);
        ct->mutable_linear()->add_coeffs(cp);
        ct->mutable_linear()->add_vars(q);
        ct->mutable_linear()->add_coeffs(cq);
        ct->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        ct->mutable_linear()->add_domain(ub - sz);
      };
      add_row(x[i], x[j], w, big_m, big_m, 2 * big_m);
      add_row(x[j], x[i], w, -big_m, big_m, big_m);
      add_row(y[i], y[j], h, big_m, -big_m, big_m);
      add_row(y[j], y[i], h, -big_m, -big_m, 0);
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  // Emitted cliques, as the x start variables of each no_overlap_2d.
  const auto emitted_cliques = [](const CpModelProto& model) {
    std::vector<std::vector<int>> cliques;
    for (const ConstraintProto& ct : model.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kNoOverlap2D) continue;
      std::vector<int> clique;
      for (const int itv : ct.no_overlap_2d().x_intervals()) {
        clique.push_back(model.constraints(itv).interval().start().vars(0));
      }
      std::sort(clique.begin(), clique.end());
      cliques.push_back(std::move(clique));
    }
    return cliques;
  };
  const std::vector<std::vector<int>> first =
      emitted_cliques(RunDetectNoOverlap2DOnly(m));
  ASSERT_EQ(first.size(), 3);
  for (int run = 0; run < 30; ++run) {
    EXPECT_EQ(emitted_cliques(RunDetectNoOverlap2DOnly(m)), first)
        << "run " << run;
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
