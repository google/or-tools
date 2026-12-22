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

#include "ortools/sat/constraint_encodings/detect_no_overlap.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <random>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/constraint_encodings/constraint_encodings.h"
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

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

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

int CountNoOverlapConstraints(const CpModelProto& model) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) ++count;
  }
  return count;
}

int CountConstraintType(const CpModelProto& model,
                        ConstraintProto::ConstraintCase type) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == type) ++count;
  }
  return count;
}

CpModelProto RunDetectNoOverlapOnlyWithParams(const CpModelProto& initial_model,
                                              const SatParameters& params) {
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
  context.InitializeOriginalAssumptions();
  context.RegisterVariablesUsedInAssumptions();
  EXPECT_EQ(DetectNoOverlapConstraints(&context, &logger, &time_limit), kOk);
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.WriteVariableDomainsToProto();
  context.RemoveEmptyConstraints();
  EXPECT_EQ(ValidateCpModel(cp_model, CpModelValidationMode::kPresolvedModel),
            "");
  return cp_model;
}

CpModelProto RunDetectNoOverlapOnly(const CpModelProto& initial_model) {
  return RunDetectNoOverlapOnlyWithParams(initial_model, SatParameters());
}

void AddMandatoryMakespan(CpModelProto* model, absl::Span<const int> vars,
                          absl::Span<const int64_t> ends_offset,
                          int makespan_var) {
  for (int i = 0; i < vars.size(); ++i) {
    ConstraintProto* ct = model->add_constraints();
    ct->mutable_linear()->add_vars(vars[i]);
    ct->mutable_linear()->add_vars(makespan_var);
    ct->mutable_linear()->add_coeffs(1);
    ct->mutable_linear()->add_coeffs(-1);
    ct->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    ct->mutable_linear()->add_domain(-ends_offset[i]);
  }
  model->mutable_objective()->add_vars(makespan_var);
  model->mutable_objective()->add_coeffs(1);
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromUnconditionalBoolEnforcedLinear) {
  CpModelProto initial_model;
  const std::vector<int64_t> durations = {10, 20, 30, 40};
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 200), initial_model.add_variables());
  }
  const int makespan = 4;
  FillDomainInProto(Domain(0, 200), initial_model.add_variables());
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int b = initial_model.variables_size();
      FillDomainInProto(Domain(0, 1), initial_model.add_variables());
      ConstraintProto* fwd = initial_model.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-durations[i]);

      ConstraintProto* rev = initial_model.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-durations[j]);
    }
  }
  AddMandatoryMakespan(&initial_model, {0, 1, 2, 3}, durations, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  // Direct call test + PresolveForTest (with probing disabled).
  const CpModelProto direct = RunDetectNoOverlapOnly(initial_model);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  std::vector<int64_t> detected_sizes;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      const ConstraintProto& interval = presolved.constraints(idx);
      ASSERT_EQ(interval.constraint_case(), ConstraintProto::kInterval);
      EXPECT_TRUE(interval.enforcement_literal().empty());
      EXPECT_TRUE(interval.interval().size().vars().empty());
      detected_sizes.push_back(interval.interval().size().offset());
    }
  }
  std::sort(detected_sizes.begin(), detected_sizes.end());
  EXPECT_THAT(detected_sizes, testing::ElementsAre(10, 20, 30, 40));

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(pres_resp.objective_value(), 100.0);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromBigMLinear3WithOffsets) {
  // Three intervals: [x0 + 0, x0 + 15), [x1 + 30, x1 + 55), [x2 + 10, x2 + 45).
  // Minimum makespan = 15 + 25 + 35 = 75.
  CpModelProto initial_model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 500), initial_model.add_variables());
  }
  const int makespan = 3;
  FillDomainInProto(Domain(0, 500), initial_model.add_variables());
  const int b01 = 4;
  const int b02 = 5;
  const int b12 = 6;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  }

  // Pair (0, 1): a01 = -15, a10 = 55 as a merged boxed big-M constraint:
  //   b01=1 => x0 - x1 <= 15 (a01 = -15), b01=0 => x0 - x1 >= 55.
  //   x0 - x1 + 600*b01 in [55, 615].
  {
    ConstraintProto* ct = initial_model.add_constraints();
    ct->mutable_linear()->add_vars(0);
    ct->mutable_linear()->add_vars(1);
    ct->mutable_linear()->add_vars(b01);
    ct->mutable_linear()->add_coeffs(1);
    ct->mutable_linear()->add_coeffs(-1);
    ct->mutable_linear()->add_coeffs(600);
    ct->mutable_linear()->add_domain(55);
    ct->mutable_linear()->add_domain(615);
  }
  // Pair (0, 2): a02 = 5, a20 = 45 using mixed enforced 2-var + unboxed
  // big-M 3-var.
  {
    ConstraintProto* ct1 = initial_model.add_constraints();
    ct1->add_enforcement_literal(b02);
    ct1->mutable_linear()->add_vars(0);
    ct1->mutable_linear()->add_vars(2);
    ct1->mutable_linear()->add_coeffs(1);
    ct1->mutable_linear()->add_coeffs(-1);
    ct1->mutable_linear()->add_domain(-500);
    ct1->mutable_linear()->add_domain(-5);

    ConstraintProto* ct2 = initial_model.add_constraints();
    ct2->mutable_linear()->add_vars(0);
    ct2->mutable_linear()->add_vars(2);
    ct2->mutable_linear()->add_vars(b02);
    ct2->mutable_linear()->add_coeffs(1);
    ct2->mutable_linear()->add_coeffs(-1);
    ct2->mutable_linear()->add_coeffs(600);
    ct2->mutable_linear()->add_domain(45);
    ct2->mutable_linear()->add_domain(1200);
  }
  // Pair (1, 2): a12 = 45, a21 = 15 with scaled coefficients g = 2:
  //   2*(x1 - x2) + 1200*b12 in [30, 1110].
  {
    ConstraintProto* ct = initial_model.add_constraints();
    ct->mutable_linear()->add_vars(1);
    ct->mutable_linear()->add_vars(2);
    ct->mutable_linear()->add_vars(b12);
    ct->mutable_linear()->add_coeffs(2);
    ct->mutable_linear()->add_coeffs(-2);
    ct->mutable_linear()->add_coeffs(1200);
    ct->mutable_linear()->add_domain(30);
    ct->mutable_linear()->add_domain(1110);
  }

  AddMandatoryMakespan(&initial_model, {0, 1, 2}, {15, 55, 45}, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  std::vector<std::tuple<int, int64_t, int64_t>> recovered;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      const IntervalConstraintProto& itv =
          presolved.constraints(idx).interval();
      ASSERT_EQ(itv.start().vars_size(), 1);
      recovered.push_back(
          {itv.start().vars(0), itv.start().offset(), itv.size().offset()});
    }
  }
  EXPECT_THAT(recovered,
              testing::UnorderedElementsAre(std::make_tuple(0, 0, 15),
                                            std::make_tuple(1, 30, 25),
                                            std::make_tuple(2, 10, 35)));

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(pres_resp.objective_value(), 75.0);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromTwoBinaryBoolOrAndBoolAnd) {
  CpModelProto initial_model;
  const std::vector<int64_t> durations = {10, 15, 20};
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 200), initial_model.add_variables());
  }
  const int makespan = 3;
  FillDomainInProto(Domain(0, 200), initial_model.add_variables());

  int next_var = 4;
  auto add_pair = [&](int i, int j, int link_mode) {
    const int e1 = next_var++;
    const int e2 = next_var++;
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());

    ConstraintProto* fwd = initial_model.add_constraints();
    fwd->add_enforcement_literal(e1);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-200);
    fwd->mutable_linear()->add_domain(-durations[i]);

    ConstraintProto* rev = initial_model.add_constraints();
    rev->add_enforcement_literal(e2);
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-200);
    rev->mutable_linear()->add_domain(-durations[j]);

    ConstraintProto* link = initial_model.add_constraints();
    if (link_mode == 0) {
      link->mutable_bool_or()->add_literals(e1);
      link->mutable_bool_or()->add_literals(e2);
    } else if (link_mode == 1) {
      link->add_enforcement_literal(NegatedRef(e1));
      link->mutable_bool_and()->add_literals(e2);
    } else {
      link->mutable_exactly_one()->add_literals(e1);
      link->mutable_exactly_one()->add_literals(e2);
    }
  };
  add_pair(0, 1, 0);
  add_pair(0, 2, 1);
  add_pair(1, 2, 2);
  AddMandatoryMakespan(&initial_model, {0, 1, 2}, durations, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(pres_resp.objective_value(), 45.0);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapOptionalSharedLiteral) {
  CpModelProto initial_model;
  const std::vector<int64_t> durations = {10, 20, 30};
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 200), initial_model.add_variables());  // 0..2
  }
  const std::vector<int> presence = {3, 4, 5};
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  }
  const int makespan = 6;
  FillDomainInProto(Domain(0, 200), initial_model.add_variables());

  int next_var = 7;
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int shared = next_var++;
      const int order = next_var++;
      FillDomainInProto(Domain(0, 1), initial_model.add_variables());
      FillDomainInProto(Domain(0, 1), initial_model.add_variables());

      ConstraintProto* fwd = initial_model.add_constraints();
      fwd->add_enforcement_literal(shared);
      fwd->add_enforcement_literal(order);
      fwd->mutable_linear()->add_vars(i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-durations[i]);

      ConstraintProto* rev = initial_model.add_constraints();
      rev->add_enforcement_literal(shared);
      rev->add_enforcement_literal(NegatedRef(order));
      rev->mutable_linear()->add_vars(j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-durations[j]);

      ConstraintProto* guard = initial_model.add_constraints();
      guard->mutable_bool_or()->add_literals(NegatedRef(presence[i]));
      guard->mutable_bool_or()->add_literals(NegatedRef(presence[j]));
      guard->mutable_bool_or()->add_literals(shared);
    }
  }
  // Require at least 2 present tasks and minimize makespan - 5 * sum(p_i)
  // so dropping all tasks is suboptimal and shared guards stay nontrivial.
  {
    ConstraintProto* card = initial_model.add_constraints();
    for (const int p : presence) {
      card->mutable_linear()->add_vars(p);
      card->mutable_linear()->add_coeffs(1);
    }
    card->mutable_linear()->add_domain(2);
    card->mutable_linear()->add_domain(3);
  }
  for (int i = 0; i < 3; ++i) {
    ConstraintProto* ms = initial_model.add_constraints();
    ms->add_enforcement_literal(presence[i]);
    ms->mutable_linear()->add_vars(i);
    ms->mutable_linear()->add_vars(makespan);
    ms->mutable_linear()->add_coeffs(1);
    ms->mutable_linear()->add_coeffs(-1);
    ms->mutable_linear()->add_domain(-200);
    ms->mutable_linear()->add_domain(-durations[i]);
  }
  initial_model.mutable_objective()->add_vars(makespan);
  initial_model.mutable_objective()->add_coeffs(10);
  for (const int p : presence) {
    initial_model.mutable_objective()->add_vars(p);
    initial_model.mutable_objective()->add_coeffs(-100);
  }
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  std::vector<std::tuple<int, int, int64_t>> intervals;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      const ConstraintProto& itv_ct = presolved.constraints(idx);
      ASSERT_EQ(itv_ct.enforcement_literal_size(), 1);
      intervals.push_back({itv_ct.interval().start().vars(0),
                           itv_ct.enforcement_literal(0),
                           itv_ct.interval().size().offset()});
    }
  }
  EXPECT_THAT(intervals,
              testing::UnorderedElementsAre(std::make_tuple(0, 3, 10),
                                            std::make_tuple(1, 4, 20),
                                            std::make_tuple(2, 5, 30)));

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapOptionalSize4ClauseAndIntervalMerge) {
  // Mirrors flowshop-workers: each pair (i, j) has two alternative modes
  // producing forbidden intervals [0, 99] and [-99, 0], which merge to [-99,
  // 99]
  // -> size 100 (instead of 1).
  CpModelProto initial_model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 500), initial_model.add_variables());  // 0..2
  }
  const std::vector<int> presence = {3, 4, 5};
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  }
  const int makespan = 6;
  FillDomainInProto(Domain(0, 500), initial_model.add_variables());

  int next_var = 7;
  auto add_mode_disj = [&](int i, int j, int64_t di, int64_t dj) {
    const int e1 = next_var++;
    const int e2 = next_var++;
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());

    ConstraintProto* fwd = initial_model.add_constraints();
    fwd->add_enforcement_literal(e1);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-500);
    fwd->mutable_linear()->add_domain(-di);

    ConstraintProto* rev = initial_model.add_constraints();
    rev->add_enforcement_literal(e2);
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-500);
    rev->mutable_linear()->add_domain(-dj);

    ConstraintProto* clause = initial_model.add_constraints();
    clause->mutable_bool_or()->add_literals(NegatedRef(presence[i]));
    clause->mutable_bool_or()->add_literals(NegatedRef(presence[j]));
    clause->mutable_bool_or()->add_literals(e1);
    clause->mutable_bool_or()->add_literals(e2);
  };
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      add_mode_disj(i, j, 1, 100);
      add_mode_disj(i, j, 100, 1);
    }
  }
  {
    ConstraintProto* card = initial_model.add_constraints();
    for (const int p : presence) {
      card->mutable_linear()->add_vars(p);
      card->mutable_linear()->add_coeffs(1);
    }
    card->mutable_linear()->add_domain(3);
    card->mutable_linear()->add_domain(3);
  }
  AddMandatoryMakespan(&initial_model, {0, 1, 2}, {100, 100, 100}, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  // Test direct call before presolve folds presence[i] == 1!
  const CpModelProto direct = RunDetectNoOverlapOnly(initial_model);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
  for (const ConstraintProto& ct : direct.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    EXPECT_EQ(ct.no_overlap().intervals_size(), 3);
    for (const int idx : ct.no_overlap().intervals()) {
      EXPECT_EQ(direct.constraints(idx).interval().size().offset(), 100);
    }
  }

  // Also test with presence vars unconstrained to 1 (at least 2 of 3).
  initial_model.mutable_constraints(initial_model.constraints_size() - 4)
      ->mutable_linear()
      ->set_domain(0, 2);
  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      EXPECT_EQ(presolved.constraints(idx).interval().size().offset(), 100);
    }
  }

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapOptionalMultiMachineSameStartVar) {
  // Start variables 0, 1, 2 participate in two machines:
  // - Machine 1: task 0 (optional p0, d=10), task 1 (optional p1, d=20),
  //              task 2 (mandatory, d=30).
  // - Machine 2: task 0 (optional q0, d=15), task 1 (optional q1, d=25),
  //              task 2 (optional q2, d=35).
  CpModelProto initial_model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 300), initial_model.add_variables());  // 0..2
  }
  const int p0 = 3, p1 = 4, q0 = 5, q1 = 6, q2 = 7;
  for (int i = 0; i < 5; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  }
  const int makespan = 8;
  FillDomainInProto(Domain(0, 300), initial_model.add_variables());

  int next_var = 9;
  auto add_disj = [&](int i, int j, int64_t di, int64_t dj,
                      std::optional<int> gi, std::optional<int> gj) {
    const int e1 = next_var++;
    const int e2 = next_var++;
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());

    ConstraintProto* fwd = initial_model.add_constraints();
    fwd->add_enforcement_literal(e1);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-300);
    fwd->mutable_linear()->add_domain(-di);

    ConstraintProto* rev = initial_model.add_constraints();
    rev->add_enforcement_literal(e2);
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-300);
    rev->mutable_linear()->add_domain(-dj);

    ConstraintProto* clause = initial_model.add_constraints();
    if (gi.has_value())
      clause->mutable_bool_or()->add_literals(NegatedRef(*gi));
    if (gj.has_value())
      clause->mutable_bool_or()->add_literals(NegatedRef(*gj));
    clause->mutable_bool_or()->add_literals(e1);
    clause->mutable_bool_or()->add_literals(e2);
  };

  // Machine 1 (task 2 is mandatory!).
  add_disj(0, 1, 10, 20, p0, p1);
  add_disj(0, 2, 10, 30, p0, std::nullopt);
  add_disj(1, 2, 20, 30, p1, std::nullopt);

  // Machine 2 (all 3 optional with q0, q1, q2).
  add_disj(0, 1, 15, 25, q0, q1);
  add_disj(0, 2, 15, 35, q0, q2);
  add_disj(1, 2, 25, 35, q1, q2);

  // Task 0 on M1 or M2 (p0 + q0 >= 1, with objective rewards so dual reduction
  // and SAT BVE do not eliminate p0, p1, q0, q1, q2 before detection).
  {
    ConstraintProto* c0 = initial_model.add_constraints();
    c0->mutable_linear()->add_vars(p0);
    c0->mutable_linear()->add_vars(q0);
    c0->mutable_linear()->add_coeffs(1);
    c0->mutable_linear()->add_coeffs(1);
    c0->mutable_linear()->add_domain(1);
    c0->mutable_linear()->add_domain(2);

    ConstraintProto* c1 = initial_model.add_constraints();
    c1->mutable_linear()->add_vars(p1);
    c1->mutable_linear()->add_vars(q1);
    c1->mutable_linear()->add_coeffs(1);
    c1->mutable_linear()->add_coeffs(1);
    c1->mutable_linear()->add_domain(1);
    c1->mutable_linear()->add_domain(2);
  }
  AddMandatoryMakespan(&initial_model, {0, 1, 2}, {15, 25, 35}, makespan);
  for (const int p : {p0, p1, q0, q1}) {
    initial_model.mutable_objective()->add_vars(p);
    initial_model.mutable_objective()->add_coeffs(-2);
  }
  initial_model.mutable_objective()->add_vars(q2);
  initial_model.mutable_objective()->add_coeffs(-100);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(initial_model);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 2);

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(CountNoOverlapConstraints(presolved), 2);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapTwoLayerUnitAndScheduling) {
  // Variables 0, 1, 2 form a scheduling clique with sizes {76, 64, 50}.
  // Variable 3 has unit disjunctions (a=1, b=1, sum=2) with 0, 1, and 2.
  // Layer 1 must preserve {76, 64, 50} on {0, 1, 2}; Layer 2 adds {0, 1, 2, 3}.
  CpModelProto initial_model;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 500), initial_model.add_variables());
  }
  const int makespan = 4;
  FillDomainInProto(Domain(0, 500), initial_model.add_variables());
  const std::vector<int64_t> machine_durs = {76, 64, 50};

  int next_var = 5;
  auto add_b_not_b = [&](int i, int j, int64_t a, int64_t b) {
    const int lit = next_var++;
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    ConstraintProto* fwd = initial_model.add_constraints();
    fwd->add_enforcement_literal(lit);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-500);
    fwd->mutable_linear()->add_domain(-a);

    ConstraintProto* rev = initial_model.add_constraints();
    rev->add_enforcement_literal(NegatedRef(lit));
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-500);
    rev->mutable_linear()->add_domain(-b);
  };

  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      add_b_not_b(i, j, machine_durs[i], machine_durs[j]);
    }
    add_b_not_b(i, 3, 1, 1);
  }
  AddMandatoryMakespan(&initial_model, {0, 1, 2, 3}, {76, 64, 50, 1}, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(initial_model);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
  bool found_machine = false;
  int num_all_diff = 0;
  bool found_unit_all_diff = false;
  for (const ConstraintProto& ct : direct.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) {
      std::vector<int64_t> sizes;
      for (const int idx : ct.no_overlap().intervals()) {
        sizes.push_back(direct.constraints(idx).interval().size().offset());
      }
      std::sort(sizes.begin(), sizes.end());
      if (sizes == std::vector<int64_t>{50, 64, 76}) found_machine = true;
    } else if (ct.constraint_case() == ConstraintProto::kAllDiff) {
      ++num_all_diff;
      std::vector<int> vars;
      for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
        ASSERT_EQ(expr.vars_size(), 1);
        ASSERT_EQ(expr.coeffs(0), 1);
        vars.push_back(expr.vars(0));
      }
      std::sort(vars.begin(), vars.end());
      if (vars == std::vector<int>{0, 1, 2, 3}) found_unit_all_diff = true;
    }
  }
  EXPECT_TRUE(found_machine);
  EXPECT_EQ(num_all_diff, 1);
  EXPECT_TRUE(found_unit_all_diff);

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  const CpSolverResponse ref_resp = Solve(initial_model);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapSkipsAlreadyCovered) {
  CpModelProto initial_model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 100), initial_model.add_variables());
    ConstraintProto* itv = initial_model.add_constraints();
    itv->mutable_interval()->mutable_start()->add_vars(i);
    itv->mutable_interval()->mutable_start()->add_coeffs(1);
    itv->mutable_interval()->mutable_size()->set_offset(10);
    itv->mutable_interval()->mutable_end()->add_vars(i);
    itv->mutable_interval()->mutable_end()->add_coeffs(1);
    itv->mutable_interval()->mutable_end()->set_offset(10);
  }
  ConstraintProto* no_ov = initial_model.add_constraints();
  no_ov->mutable_no_overlap()->add_intervals(0);
  no_ov->mutable_no_overlap()->add_intervals(1);
  no_ov->mutable_no_overlap()->add_intervals(2);

  // Also add redundant disjunctive linear pairs for the exact same variables.
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int b = initial_model.variables_size();
      FillDomainInProto(Domain(0, 1), initial_model.add_variables());
      ConstraintProto* fwd = initial_model.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-100);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = initial_model.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-100);
      rev->mutable_linear()->add_domain(-10);
    }
  }
  const int makespan = initial_model.variables_size();
  FillDomainInProto(Domain(0, 100), initial_model.add_variables());
  AddMandatoryMakespan(&initial_model, {0, 1, 2}, {10, 10, 10}, makespan);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(initial_model);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapNegativeControls) {
  // 1. Step splits (a + b == 1: b => u - v <= 9, ~b => u - v >= 10).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* c1 = m.add_constraints();
        c1->add_enforcement_literal(b);
        c1->mutable_linear()->add_vars(i);
        c1->mutable_linear()->add_vars(j);
        c1->mutable_linear()->add_coeffs(1);
        c1->mutable_linear()->add_coeffs(-1);
        c1->mutable_linear()->add_domain(-100);
        c1->mutable_linear()->add_domain(9);

        ConstraintProto* c2 = m.add_constraints();
        c2->add_enforcement_literal(NegatedRef(b));
        c2->mutable_linear()->add_vars(i);
        c2->mutable_linear()->add_vars(j);
        c2->mutable_linear()->add_coeffs(1);
        c2->mutable_linear()->add_coeffs(-1);
        c2->mutable_linear()->add_domain(10);
        c2->mutable_linear()->add_domain(100);
      }
    }
    EXPECT_EQ(CountNoOverlapConstraints(RunDetectNoOverlapOnly(m)), 0);
  }

  // 2. Negative lags / ramps (a + b <= 0).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* c1 = m.add_constraints();
        c1->add_enforcement_literal(b);
        c1->mutable_linear()->add_vars(i);
        c1->mutable_linear()->add_vars(j);
        c1->mutable_linear()->add_coeffs(1);
        c1->mutable_linear()->add_coeffs(-1);
        c1->mutable_linear()->add_domain(-20);
        c1->mutable_linear()->add_domain(100);

        ConstraintProto* c2 = m.add_constraints();
        c2->add_enforcement_literal(NegatedRef(b));
        c2->mutable_linear()->add_vars(j);
        c2->mutable_linear()->add_vars(i);
        c2->mutable_linear()->add_coeffs(1);
        c2->mutable_linear()->add_coeffs(-1);
        c2->mutable_linear()->add_domain(-20);
        c2->mutable_linear()->add_domain(100);
      }
    }
    EXPECT_EQ(CountNoOverlapConstraints(RunDetectNoOverlapOnly(m)), 0);
  }

  // 3. Per-pair 2D packing exactly_one(4) (krka pattern) without shared guards.
  {
    CpModelProto m;
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 10), m.add_variables());
    }
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        const int base = m.variables_size();
        for (int k = 0; k < 4; ++k) {
          FillDomainInProto(Domain(0, 1), m.add_variables());
        }
        ConstraintProto* c1 = m.add_constraints();
        c1->add_enforcement_literal(base);
        c1->mutable_linear()->add_vars(i);
        c1->mutable_linear()->add_vars(j);
        c1->mutable_linear()->add_coeffs(1);
        c1->mutable_linear()->add_coeffs(-1);
        c1->mutable_linear()->add_domain(-10);
        c1->mutable_linear()->add_domain(-1);

        ConstraintProto* c2 = m.add_constraints();
        c2->add_enforcement_literal(base + 1);
        c2->mutable_linear()->add_vars(j);
        c2->mutable_linear()->add_vars(i);
        c2->mutable_linear()->add_coeffs(1);
        c2->mutable_linear()->add_coeffs(-1);
        c2->mutable_linear()->add_domain(-10);
        c2->mutable_linear()->add_domain(-1);

        ConstraintProto* exo = m.add_constraints();
        for (int k = 0; k < 4; ++k) {
          exo->mutable_exactly_one()->add_literals(base + k);
        }
      }
    }
    EXPECT_EQ(CountNoOverlapConstraints(RunDetectNoOverlapOnly(m)), 0);
  }

  // 4. Disjoint non-overlapping time windows (sweep-line splits into size 1).
  {
    CpModelProto m;
    FillDomainInProto(Domain(0, 20), m.add_variables());
    FillDomainInProto(Domain(100, 120), m.add_variables());
    FillDomainInProto(Domain(200, 220), m.add_variables());
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* c1 = m.add_constraints();
        c1->add_enforcement_literal(b);
        c1->mutable_linear()->add_vars(i);
        c1->mutable_linear()->add_vars(j);
        c1->mutable_linear()->add_coeffs(1);
        c1->mutable_linear()->add_coeffs(-1);
        c1->mutable_linear()->add_domain(-250);
        c1->mutable_linear()->add_domain(-10);

        ConstraintProto* c2 = m.add_constraints();
        c2->add_enforcement_literal(NegatedRef(b));
        c2->mutable_linear()->add_vars(j);
        c2->mutable_linear()->add_vars(i);
        c2->mutable_linear()->add_coeffs(1);
        c2->mutable_linear()->add_coeffs(-1);
        c2->mutable_linear()->add_domain(-250);
        c2->mutable_linear()->add_domain(-10);
      }
    }
    EXPECT_EQ(CountNoOverlapConstraints(RunDetectNoOverlapOnly(m)), 0);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapUnitCliqueEmitsAllDiffWithoutRedetection) {
  auto collect_all_diffs = [](const CpModelProto& model) {
    std::vector<std::vector<std::pair<int, int64_t>>> out;
    for (const ConstraintProto& ct : model.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kAllDiff) continue;
      std::vector<std::pair<int, int64_t>> terms;
      for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
        EXPECT_EQ(expr.vars_size(), 1);
        EXPECT_EQ(expr.coeffs(0), 1);
        terms.push_back({expr.vars(0), expr.offset()});
      }
      std::sort(terms.begin(), terms.end());
      out.push_back(std::move(terms));
    }
    return out;
  };
  auto add_disj = [](CpModelProto* model, int i, int j, int64_t lag_ij,
                     int64_t lag_ji) {
    const int b = model->variables_size();
    FillDomainInProto(Domain(0, 1), model->add_variables());
    ConstraintProto* fwd = model->add_constraints();
    fwd->add_enforcement_literal(b);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-500);
    fwd->mutable_linear()->add_domain(-lag_ij);

    ConstraintProto* rev = model->add_constraints();
    rev->add_enforcement_literal(NegatedRef(b));
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-500);
    rev->mutable_linear()->add_domain(-lag_ji);
  };

  // 1. Unit-duration mandatory clique with shifted offsets emits kAllDiff
  // directly (0 kNoOverlap, 1 kAllDiff) and does not duplicate across passes.
  {
    CpModelProto initial_model;
    const std::vector<int64_t> offsets = {0, 3, 7, 1};
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 20), initial_model.add_variables());
    }
    const int makespan = 4;
    FillDomainInProto(Domain(0, 50), initial_model.add_variables());
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        // (x_i + offsets[i]) != (x_j + offsets[j]).
        add_disj(&initial_model, i, j, 1 + offsets[i] - offsets[j],
                 1 + offsets[j] - offsets[i]);
      }
    }
    AddMandatoryMakespan(&initial_model, {0, 1, 2, 3}, {1, 4, 8, 2}, makespan);
    ASSERT_EQ(ValidateCpModel(initial_model), "");

    CpModelProto cp_model = initial_model;
    CpModelProto mapping_model;
    Model model;
    PresolveContext context(&model, &cp_model, &mapping_model);
    SolverLogger logger;
    TimeLimit time_limit;
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    ASSERT_EQ(DetectNoOverlapConstraints(&context, &logger, &time_limit), kOk);
    ASSERT_EQ(DetectNoOverlapConstraints(&context, &logger, &time_limit), kOk);
    ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
    context.WriteVariableDomainsToProto();
    context.RemoveEmptyConstraints();
    ASSERT_EQ(ValidateCpModel(cp_model, CpModelValidationMode::kPresolvedModel),
              "");

    EXPECT_EQ(CountNoOverlapConstraints(cp_model), 0);
    const auto all_diffs = collect_all_diffs(cp_model);
    ASSERT_EQ(all_diffs.size(), 1);
    EXPECT_THAT(all_diffs[0], testing::ElementsAre(
                                  std::make_pair(0, 0), std::make_pair(1, 3),
                                  std::make_pair(2, 7), std::make_pair(3, 1)));

    const CpModelProto presolved =
        PresolveForTest(initial_model, SatParameters());
    const CpSolverResponse ref_resp = Solve(initial_model);
    const CpSolverResponse pres_resp = Solve(presolved);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
  }

  // 2a. Existing kAllDiff(x0+10, x1+10, x2+10, x3+10) covers a shifted
  // equivalent unit clique on (x0, x1, x2).
  {
    CpModelProto m;
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 20), m.add_variables());
    }
    ConstraintProto* ad = m.add_constraints();
    for (int i = 0; i < 4; ++i) {
      LinearExpressionProto* expr = ad->mutable_all_diff()->add_exprs();
      expr->add_vars(i);
      expr->add_coeffs(1);
      expr->set_offset(10);
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        add_disj(&m, i, j, 1, 1);
      }
    }
    const CpModelProto out = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(out), 0);
    EXPECT_EQ(collect_all_diffs(out).size(), 1);
  }

  // 2b. Existing non-uniform kAllDiff(x0, x1+10, x2) does NOT falsely suppress
  // uniform unit clique x0 != x1 != x2.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 30), m.add_variables());
    }
    ConstraintProto* ad = m.add_constraints();
    for (int i = 0; i < 3; ++i) {
      LinearExpressionProto* expr = ad->mutable_all_diff()->add_exprs();
      expr->add_vars(i);
      expr->add_coeffs(1);
      if (i == 1) expr->set_offset(10);
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        add_disj(&m, i, j, 1, 1);
      }
    }
    const CpModelProto out = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(out), 0);
    EXPECT_EQ(collect_all_diffs(out).size(), 2);
  }

  // 2c. Existing kAllDiff(x0, x1, x2) NEVER blocks emitting a size >= 2
  // kNoOverlap on (x0, x1, x2).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    ConstraintProto* ad = m.add_constraints();
    for (int i = 0; i < 3; ++i) {
      LinearExpressionProto* expr = ad->mutable_all_diff()->add_exprs();
      expr->add_vars(i);
      expr->add_coeffs(1);
    }
    const std::vector<int64_t> durs = {5, 6, 7};
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        add_disj(&m, i, j, durs[i], durs[j]);
      }
    }
    const CpModelProto out = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(out), 1);
    EXPECT_EQ(collect_all_diffs(out).size(), 1);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapVertexSeededCliqueBounding) {
  auto add_disj = [](CpModelProto* model, int i, int j, int64_t dur) {
    const int b = model->variables_size();
    FillDomainInProto(Domain(0, 1), model->add_variables());
    ConstraintProto* fwd = model->add_constraints();
    fwd->add_enforcement_literal(b);
    fwd->mutable_linear()->add_vars(i);
    fwd->mutable_linear()->add_vars(j);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-200);
    fwd->mutable_linear()->add_domain(-dur);

    ConstraintProto* rev = model->add_constraints();
    rev->add_enforcement_literal(NegatedRef(b));
    rev->mutable_linear()->add_vars(j);
    rev->mutable_linear()->add_vars(i);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-200);
    rev->mutable_linear()->add_domain(-dur);
  };

  // 1. K_6 minus edge (4, 5): two maximal 5-cliques {0,1,2,3,4} and
  // {0,1,2,3,5}. Vertex seeding produces seeds touching both 4 and 5, so both
  // maximal cliques are recovered.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 6;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    for (int i = 0; i < 6; ++i) {
      for (int j = i + 1; j < 6; ++j) {
        if (i == 4 && j == 5) continue;
        add_disj(&m, i, j, 10);
      }
    }
    AddMandatoryMakespan(&m, {0, 1, 2, 3, 4, 5}, {10, 10, 10, 10, 10, 10},
                         makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 2);

    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 2);
    const CpSolverResponse ref_resp = Solve(m);
    const CpSolverResponse pres_resp = Solve(presolved);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), 50.0);
    EXPECT_EQ(pres_resp.objective_value(), 50.0);
  }

  // Same K_6 minus (4, 5) with unit durations emits 2 kAllDiffs.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 20), m.add_variables());
    }
    for (int i = 0; i < 6; ++i) {
      for (int j = i + 1; j < 6; ++j) {
        if (i == 4 && j == 5) continue;
        add_disj(&m, i, j, 1);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    int num_all_diffs = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kAllDiff) ++num_all_diffs;
    }
    EXPECT_EQ(num_all_diffs, 2);
  }

  // 2. K_6 minus edges (0, 5) and (1, 4): four maximal 4-cliques:
  // {0,1,2,3}, {0,2,3,4}, {1,2,3,5}, and {2,3,4,5}. Vertex seeding seeds
  // (0, 1..4) and (1, 5) but not (4, 5) (both endpoints already seeds), so
  // {2,3,4,5} is not recovered -> 3 cliques instead of 4.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 6;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    for (int i = 0; i < 6; ++i) {
      for (int j = i + 1; j < 6; ++j) {
        if ((i == 0 && j == 5) || (i == 1 && j == 4)) continue;
        add_disj(&m, i, j, 10);
      }
    }
    AddMandatoryMakespan(&m, {0, 1, 2, 3, 4, 5}, {10, 10, 10, 10, 10, 10},
                         makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 3);

    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 3);
    const CpSolverResponse ref_resp = Solve(m);
    const CpSolverResponse pres_resp = Solve(presolved);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
  }

  // Same K_6 minus {(0, 5), (1, 4)} with unit durations emits 3 kAllDiffs.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 20), m.add_variables());
    }
    for (int i = 0; i < 6; ++i) {
      for (int j = i + 1; j < 6; ++j) {
        if ((i == 0 && j == 5) || (i == 1 && j == 4)) continue;
        add_disj(&m, i, j, 1);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    int num_all_diffs = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kAllDiff) ++num_all_diffs;
    }
    EXPECT_EQ(num_all_diffs, 3);
  }

  // 3. Octahedron K_6 minus matching {(0,1), (2,3), (4,5)}: 8 maximal
  // triangles, bounded to <= 6 cliques (one per seed) by vertex seeding.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 6;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    for (int i = 0; i < 6; ++i) {
      for (int j = i + 1; j < 6; ++j) {
        if ((i == 0 && j == 1) || (i == 2 && j == 3) || (i == 4 && j == 5)) {
          continue;
        }
        add_disj(&m, i, j, 10);
      }
    }
    AddMandatoryMakespan(&m, {0, 1, 2, 3, 4, 5}, {10, 10, 10, 10, 10, 10},
                         makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    const int count = CountNoOverlapConstraints(direct);
    EXPECT_GT(count, 0);
    EXPECT_LE(count, 6);

    const CpSolverResponse ref_resp = Solve(m);
    const CpSolverResponse direct_resp = Solve(direct);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(direct_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), direct_resp.objective_value());
  }
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapRunsOncePerPresolve) {
  // 4 tasks with all 6 disjunctive pairs plus an unconditional precedence
  // x0 + 10 <= x1. Iter 0 fixes the (0, 1) disjunction and bridges the
  // unconditional one-sided precedence into a single K_4 NoOverlap; subsequent
  // presolve iterations must not re-run detection or emit duplicates.
  CpModelProto m;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = 4;
  FillDomainInProto(Domain(0, 100), m.add_variables());
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int b = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-10);
    }
  }
  ConstraintProto* prec = m.add_constraints();
  prec->mutable_linear()->add_vars(0);
  prec->mutable_linear()->add_vars(1);
  prec->mutable_linear()->add_coeffs(1);
  prec->mutable_linear()->add_coeffs(-1);
  prec->mutable_linear()->add_domain(-200);
  prec->mutable_linear()->add_domain(-10);

  AddMandatoryMakespan(&m, {0, 1, 2, 3}, {10, 10, 10, 10}, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) {
      EXPECT_EQ(ct.no_overlap().intervals_size(), 4);
    }
  }
  const CpSolverResponse ref_resp = Solve(m);
  const CpSolverResponse pres_resp = Solve(presolved);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(pres_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), pres_resp.objective_value());
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapRespectsInferAllDiffsFlag) {
  CpModelProto m;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = 4;
  FillDomainInProto(Domain(0, 100), m.add_variables());
  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int b = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-10);
    }
  }
  AddMandatoryMakespan(&m, {0, 1, 2, 3}, {10, 10, 10, 10}, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  SatParameters disabled_params;
  disabled_params.set_infer_all_diffs(false);
  const CpModelProto direct_disabled =
      RunDetectNoOverlapOnlyWithParams(m, disabled_params);
  EXPECT_EQ(CountNoOverlapConstraints(direct_disabled), 0);
  const CpModelProto presolved_disabled = PresolveForTest(m, disabled_params);
  EXPECT_EQ(CountNoOverlapConstraints(presolved_disabled), 0);

  const CpModelProto direct_enabled = RunDetectNoOverlapOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct_enabled), 1);
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapFromHoledLinear2) {
  // 1. Unit holes `x_i - x_j != 0` (`domain = [-20, -1, 1, 20]`) -> kAllDiff.
  {
    CpModelProto m;
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 10), m.add_variables());
    }
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        ConstraintProto* ct = m.add_constraints();
        ct->mutable_linear()->add_vars(i);
        ct->mutable_linear()->add_vars(j);
        ct->mutable_linear()->add_coeffs(1);
        ct->mutable_linear()->add_coeffs(-1);
        ct->mutable_linear()->add_domain(-20);
        ct->mutable_linear()->add_domain(-1);
        ct->mutable_linear()->add_domain(1);
        ct->mutable_linear()->add_domain(20);
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    int num_all_diffs = 0;
    int all_diff_size = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kAllDiff) {
        ++num_all_diffs;
        all_diff_size = ct.all_diff().exprs_size();
      }
    }
    EXPECT_EQ(num_all_diffs, 1);
    EXPECT_EQ(all_diff_size, 4);

    // Same model with infer_all_diffs = false does not infer kAllDiff.
    SatParameters disabled_params;
    disabled_params.set_infer_all_diffs(false);
    const CpModelProto disabled =
        RunDetectNoOverlapOnlyWithParams(m, disabled_params);
    for (const ConstraintProto& ct : disabled.constraints()) {
      EXPECT_NE(ct.constraint_case(), ConstraintProto::kAllDiff);
    }
  }

  // 2. Non-unit disjunctive holes -> kNoOverlap with exact durations (5, 4, 4)
  // including scaled/negated coefficients `-2 * (x_0 - x_2)`.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 3;
    FillDomainInProto(Domain(0, 100), m.add_variables());

    // x_0 - x_1 in [-200, -5] U [4, 200] -> dur(x_0)=5, dur(x_1)=4.
    ConstraintProto* ct01 = m.add_constraints();
    ct01->mutable_linear()->add_vars(0);
    ct01->mutable_linear()->add_vars(1);
    ct01->mutable_linear()->add_coeffs(1);
    ct01->mutable_linear()->add_coeffs(-1);
    ct01->mutable_linear()->add_domain(-200);
    ct01->mutable_linear()->add_domain(-5);
    ct01->mutable_linear()->add_domain(4);
    ct01->mutable_linear()->add_domain(200);

    // -2 * x_0 + 2 * x_2 in [-400, -8] U [10, 400] ->
    // 2 * (x_0 - x_2) in [-400, -10] U [8, 400] -> dur(x_0)=5, dur(x_2)=4.
    ConstraintProto* ct02 = m.add_constraints();
    ct02->mutable_linear()->add_vars(0);
    ct02->mutable_linear()->add_vars(2);
    ct02->mutable_linear()->add_coeffs(-2);
    ct02->mutable_linear()->add_coeffs(2);
    ct02->mutable_linear()->add_domain(-400);
    ct02->mutable_linear()->add_domain(-8);
    ct02->mutable_linear()->add_domain(10);
    ct02->mutable_linear()->add_domain(400);

    // x_1 - x_2 in [-200, -10] U [-8, -4] U [4, 200] -> picks widest interior
    // hole (-4, 4) -> dur(x_1)=4, dur(x_2)=4.
    ConstraintProto* ct12 = m.add_constraints();
    ct12->mutable_linear()->add_vars(1);
    ct12->mutable_linear()->add_vars(2);
    ct12->mutable_linear()->add_coeffs(1);
    ct12->mutable_linear()->add_coeffs(-1);
    ct12->mutable_linear()->add_domain(-200);
    ct12->mutable_linear()->add_domain(-10);
    ct12->mutable_linear()->add_domain(-8);
    ct12->mutable_linear()->add_domain(-4);
    ct12->mutable_linear()->add_domain(4);
    ct12->mutable_linear()->add_domain(200);

    AddMandatoryMakespan(&m, {0, 1, 2}, {5, 4, 4}, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    std::vector<std::pair<int, int64_t>> var_and_size;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kInterval) {
        ASSERT_EQ(ct.interval().start().vars_size(), 1);
        var_and_size.push_back(
            {ct.interval().start().vars(0), ct.interval().size().offset()});
      }
    }
    EXPECT_THAT(var_and_size, testing::UnorderedElementsAre(
                                  testing::Pair(0, 5), testing::Pair(1, 4),
                                  testing::Pair(2, 4)));

    const CpSolverResponse ref_resp = Solve(m);
    const CpSolverResponse direct_resp = Solve(direct);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(direct_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), 13.0);
    EXPECT_EQ(direct_resp.objective_value(), 13.0);
  }

  // 3. Non-interior hole outside [min_diff, max_diff] does not emit.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(i == 0 ? 0 : 50, i == 0 ? 10 : 60),
                        m.add_variables());
    }
    // x_0 - x_1 <= -40 always holds, so the hole (-5, 4) is non-interior.
    for (int j = 1; j <= 2; ++j) {
      ConstraintProto* ct = m.add_constraints();
      ct->mutable_linear()->add_vars(0);
      ct->mutable_linear()->add_vars(j);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_coeffs(-1);
      ct->mutable_linear()->add_domain(-200);
      ct->mutable_linear()->add_domain(-5);
      ct->mutable_linear()->add_domain(4);
      ct->mutable_linear()->add_domain(200);
    }
    // x_1 - x_2 has an interior hole, alone (not a 3-clique).
    ConstraintProto* ct12 = m.add_constraints();
    ct12->mutable_linear()->add_vars(1);
    ct12->mutable_linear()->add_vars(2);
    ct12->mutable_linear()->add_coeffs(1);
    ct12->mutable_linear()->add_coeffs(-1);
    ct12->mutable_linear()->add_domain(-200);
    ct12->mutable_linear()->add_domain(-5);
    ct12->mutable_linear()->add_domain(4);
    ct12->mutable_linear()->add_domain(200);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromOneSidedAndDisjunctiveLinears) {
  auto extract_var_and_size = [](const CpModelProto& model) {
    std::vector<std::pair<int, int64_t>> result;
    for (const ConstraintProto& ct : model.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kInterval) {
        EXPECT_EQ(ct.interval().start().vars_size(), 1);
        result.push_back(
            {ct.interval().start().vars(0), ct.interval().size().offset()});
      }
    }
    return result;
  };

  // 1a. Exact `InfersNoOverlapFromIncompatibleLinears` model: four
  // unconditional one-sided precedences + two b/~b disjunctions. Pure source
  // `v3` has no two-sided edges and is peeled before shift recovery, emitting
  // the shifted K_3 NoOverlap on {v1, v2, v4} with total area 617 (strictly
  // tighter than unshifted 430).
  const CpModelProto base_incompat = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 91, 905 ] }
    variables { domain: [ 638, 937 ] }
    variables { domain: [ 0, 69 ] }
    variables { domain: [ 575, 930 ] }
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -863, -506 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 569, 909 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -846, -32 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 3 ]
        coeffs: [ -1, 1 ]
        domain: [ -868, -22 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -839, -300 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 310, 330 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ 275, 292 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ -362, -123 ]
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(base_incompat), "");
  {
    const CpModelProto direct = RunDetectNoOverlapOnly(base_incompat);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_THAT(extract_var_and_size(direct),
                testing::UnorderedElementsAre(testing::Pair(1, 219),
                                              testing::Pair(2, 275),
                                              testing::Pair(4, 123)));
    const CpSolverResponse resp = Solve(base_incompat);
    ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(base_incompat, resp.solution()));
  }

  // 1b. Extending v3 to [0, 70] makes v3's time window overlap v1, but v3 still
  // has zero two-sided edges (unconditionally ordered before {v1, v2, v4}) so
  // it is peeled rather than emitted into a clique that
  // SplitNoOverlapAndCumulativeConstraints() would immediately split.
  {
    CpModelProto overlap_all = base_incompat;
    overlap_all.mutable_variables(3)->set_domain(1, 70);
    ASSERT_EQ(ValidateCpModel(overlap_all), "");
    const CpModelProto direct = RunDetectNoOverlapOnly(overlap_all);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_THAT(extract_var_and_size(direct),
                testing::UnorderedElementsAre(testing::Pair(1, 219),
                                              testing::Pair(2, 275),
                                              testing::Pair(4, 123)));
    const CpSolverResponse resp = Solve(overlap_all);
    ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(overlap_all, resp.solution()));
  }

  // 2. Pure sink nodes (like a makespan variable `u + dur <= sink`) are peeled
  // so 0 <-> 1 plus unconditional `0 + 5 <= 2, 1 + 5 <= 2` does not emit a
  // spurious K_3 NoOverlap on only two disjunctive tasks.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 30), m.add_variables());
    }
    const int makespan = 3;
    FillDomainInProto(Domain(0, 40), m.add_variables());
    const int b = 4;
    FillDomainInProto(Domain(0, 1), m.add_variables());

    ConstraintProto* fwd = m.add_constraints();
    fwd->add_enforcement_literal(b);
    fwd->mutable_linear()->add_vars(0);
    fwd->mutable_linear()->add_vars(1);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-40);
    fwd->mutable_linear()->add_domain(-5);

    ConstraintProto* rev = m.add_constraints();
    rev->add_enforcement_literal(NegatedRef(b));
    rev->mutable_linear()->add_vars(1);
    rev->mutable_linear()->add_vars(0);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-40);
    rev->mutable_linear()->add_domain(-5);

    for (const int u : {0, 1}) {
      ConstraintProto* prec = m.add_constraints();
      prec->mutable_linear()->add_vars(u);
      prec->mutable_linear()->add_vars(2);
      prec->mutable_linear()->add_coeffs(1);
      prec->mutable_linear()->add_coeffs(-1);
      prec->mutable_linear()->add_domain(-40);
      prec->mutable_linear()->add_domain(-5);
    }
    AddMandatoryMakespan(&m, {0, 1, 2}, {5, 5, 1}, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    const CpSolverResponse resp = Solve(m);
    ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp.objective_value(), 11.0);
    EXPECT_TRUE(SolutionIsFeasible(m, resp.solution()));
  }

  // 3. Unit AllDiff bridged by a one-sided `<` precedence:
  // x_0 + 1 <= x_1, x_0 != x_2, x_1 != x_2 -> kAllDiff(x_0, x_1, x_2).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 5), m.add_variables());
    }
    ConstraintProto* lt = m.add_constraints();
    lt->mutable_linear()->add_vars(0);
    lt->mutable_linear()->add_vars(1);
    lt->mutable_linear()->add_coeffs(1);
    lt->mutable_linear()->add_coeffs(-1);
    lt->mutable_linear()->add_domain(-10);
    lt->mutable_linear()->add_domain(-1);

    for (const int u : {0, 1}) {
      ConstraintProto* neq = m.add_constraints();
      neq->mutable_linear()->add_vars(u);
      neq->mutable_linear()->add_vars(2);
      neq->mutable_linear()->add_coeffs(1);
      neq->mutable_linear()->add_coeffs(-1);
      neq->mutable_linear()->add_domain(-10);
      neq->mutable_linear()->add_domain(-1);
      neq->mutable_linear()->add_domain(1);
      neq->mutable_linear()->add_domain(10);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    int num_all_diffs = 0;
    int all_diff_size = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kAllDiff) {
        ++num_all_diffs;
        all_diff_size = ct.all_diff().exprs_size();
      }
    }
    EXPECT_EQ(num_all_diffs, 1);
    EXPECT_EQ(all_diff_size, 3);
  }

  // 4. Negative test: pure total-order DAG (zero two-sided edges) emits
  // neither kNoOverlap nor kAllDiff.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    const std::vector<std::tuple<int, int, int64_t>> precs = {
        {0, 1, 5}, {1, 2, 5}, {0, 2, 10}};
    for (const auto [u, v, lag] : precs) {
      ConstraintProto* ct = m.add_constraints();
      ct->mutable_linear()->add_vars(u);
      ct->mutable_linear()->add_vars(v);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_coeffs(-1);
      ct->mutable_linear()->add_domain(-100);
      ct->mutable_linear()->add_domain(-lag);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
    for (const ConstraintProto& ct : direct.constraints()) {
      EXPECT_NE(ct.constraint_case(), ConstraintProto::kAllDiff);
    }
  }

  // 5. Same-direction opposite-literal precedence (`[b0] => 0 + 5 <= 1` and
  // `[~b0] => 0 + 10 <= 1`) bridges two-sided pairs (0, 2) and (1, 2).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    const int b0 = 3;
    const int b1 = 4;
    const int b2 = 5;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    ConstraintProto* s1 = m.add_constraints();
    s1->add_enforcement_literal(b0);
    s1->mutable_linear()->add_vars(0);
    s1->mutable_linear()->add_vars(1);
    s1->mutable_linear()->add_coeffs(1);
    s1->mutable_linear()->add_coeffs(-1);
    s1->mutable_linear()->add_domain(-100);
    s1->mutable_linear()->add_domain(-5);

    ConstraintProto* s2 = m.add_constraints();
    s2->add_enforcement_literal(NegatedRef(b0));
    s2->mutable_linear()->add_vars(0);
    s2->mutable_linear()->add_vars(1);
    s2->mutable_linear()->add_coeffs(1);
    s2->mutable_linear()->add_coeffs(-1);
    s2->mutable_linear()->add_domain(-100);
    s2->mutable_linear()->add_domain(-10);

    for (const auto [u, b] : {std::make_pair(0, b1), std::make_pair(1, b2)}) {
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(2);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-100);
      fwd->mutable_linear()->add_domain(-5);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(2);
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-100);
      rev->mutable_linear()->add_domain(-5);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_THAT(
        extract_var_and_size(direct),
        testing::UnorderedElementsAre(testing::Pair(0, 5), testing::Pair(1, 5),
                                      testing::Pair(2, 5)));
  }

  // 6. Single [0, 1] shifted task variable (`y_0 = t_0 - 10 in [0, 1]`)
  // participating in a K_3 NoOverlap with integer tasks t_1, t_2 in [0, 30].
  {
    CpModelProto m;
    FillDomainInProto(Domain(0, 1), m.add_variables());   // y_0 (shift 10)
    FillDomainInProto(Domain(0, 30), m.add_variables());  // t_1 (shift 0)
    FillDomainInProto(Domain(0, 30), m.add_variables());  // t_2 (shift 0)
    const int64_t r[3] = {10, 0, 0};
    const int64_t p[3] = {5, 5, 5};
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(b);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-100);
        fwd->mutable_linear()->add_domain(r[j] - r[i] - p[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(NegatedRef(b));
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(r[j] - r[i] + p[j]);
        rev->mutable_linear()->add_domain(100);
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_THAT(
        extract_var_and_size(direct),
        testing::UnorderedElementsAre(testing::Pair(0, 5), testing::Pair(1, 5),
                                      testing::Pair(2, 5)));
    const CpSolverResponse resp = Solve(m);
    ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(m, resp.solution()));
  }

  // 7. Pure source + pure sink around a single disjunctive pair (1, 2):
  // 0 -> {1, 2, 3}, {1, 2} -> 3, 1 <-> 2. Only {1, 2} are incomparable, so
  // no size >= 3 NoOverlap is emitted and the big-M Boolean is preserved.
  {
    CpModelProto m;
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 40), m.add_variables());
    }
    const int b = 4;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    const auto add_prec = [&](int u, int v, int64_t lag, int enf) {
      ConstraintProto* ct = m.add_constraints();
      if (enf != -1) ct->add_enforcement_literal(enf);
      ct->mutable_linear()->add_vars(u);
      ct->mutable_linear()->add_vars(v);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_coeffs(-1);
      ct->mutable_linear()->add_domain(-100);
      ct->mutable_linear()->add_domain(-lag);
    };
    add_prec(0, 1, 5, -1);
    add_prec(0, 2, 5, -1);
    add_prec(0, 3, 10, -1);
    add_prec(1, 3, 5, -1);
    add_prec(2, 3, 5, -1);
    add_prec(1, 2, 5, b);
    add_prec(2, 1, 5, NegatedRef(b));
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }

  // 8. Exact 2-value equality (`[b01] => t0 - t1 == -10`,
  // `[~b01] => t0 - t1 == 10`) inside a K_3 NoOverlap must NOT be removed by
  // RemoveCoveredBigMConstraints, while genuine big-M pairs are still removed.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int b01 = 3;
    const int b02 = 4;
    const int b12 = 5;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    // Exact 2-value equality on (0, 1).
    {
      ConstraintProto* eq1 = m.add_constraints();
      eq1->add_enforcement_literal(b01);
      eq1->mutable_linear()->add_vars(0);
      eq1->mutable_linear()->add_vars(1);
      eq1->mutable_linear()->add_coeffs(1);
      eq1->mutable_linear()->add_coeffs(-1);
      eq1->mutable_linear()->add_domain(-10);
      eq1->mutable_linear()->add_domain(-10);

      ConstraintProto* eq0 = m.add_constraints();
      eq0->add_enforcement_literal(NegatedRef(b01));
      eq0->mutable_linear()->add_vars(0);
      eq0->mutable_linear()->add_vars(1);
      eq0->mutable_linear()->add_coeffs(1);
      eq0->mutable_linear()->add_coeffs(-1);
      eq0->mutable_linear()->add_domain(10);
      eq0->mutable_linear()->add_domain(10);
    }
    // Genuine big-M disjunctions on (0, 2) and (1, 2).
    for (const auto [u, b] : {std::make_pair(0, b02), std::make_pair(1, b12)}) {
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(2);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-100);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_vars(2);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(10);
      rev->mutable_linear()->add_domain(100);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    int b01_enforced_count = 0;
    int b02_or_b12_enforced_count = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      for (const int lit : ct.enforcement_literal()) {
        if (PositiveRef(lit) == b01) ++b01_enforced_count;
        if (PositiveRef(lit) == b02 || PositiveRef(lit) == b12) {
          ++b02_or_b12_enforced_count;
        }
      }
    }
    EXPECT_EQ(b01_enforced_count, 2);
    EXPECT_EQ(b02_or_b12_enforced_count, 0);
  }

  // 9. Big-M ordering Booleans explicitly listed in `search_strategy` (either
  // via `variables` or `exprs`) must NOT be removed by
  // RemoveCoveredBigMConstraints, while sibling big-M Booleans not in
  // `search_strategy` are still removed.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int b01 = 3;
    const int b02 = 4;
    const int b12 = 5;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    for (const auto [u, v, b] : {std::tuple<int, int, int>{0, 1, b01},
                                 std::tuple<int, int, int>{0, 2, b02},
                                 std::tuple<int, int, int>{1, 2, b12}}) {
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(v);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-100);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_vars(v);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(10);
      rev->mutable_linear()->add_domain(100);
    }
    m.add_search_strategy()->add_variables(b01);
    LinearExpressionProto* expr = m.add_search_strategy()->add_exprs();
    expr->add_vars(b02);
    expr->add_coeffs(1);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    int b01_enforced_count = 0;
    int b02_enforced_count = 0;
    int b12_enforced_count = 0;
    for (const ConstraintProto& ct : direct.constraints()) {
      for (const int lit : ct.enforcement_literal()) {
        if (PositiveRef(lit) == b01) ++b01_enforced_count;
        if (PositiveRef(lit) == b02) ++b02_enforced_count;
        if (PositiveRef(lit) == b12) ++b12_enforced_count;
      }
    }
    EXPECT_EQ(b01_enforced_count, 2);
    EXPECT_EQ(b02_enforced_count, 2);
    EXPECT_EQ(b12_enforced_count, 0);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapRemovesCoveredBigMAndPostsolves) {
  auto count_var_occurrences = [](const CpModelProto& model, int var) {
    int count = 0;
    for (const ConstraintProto& ct : model.constraints()) {
      const auto used = UsedVariables(ct);
      if (absl::c_linear_search(used, var)) ++count;
    }
    return count;
  };

  // 1. 4-task b / ~b clique: all 12 enf2 constraints and 6 b_vars removed.
  {
    CpModelProto m;
    const std::vector<int64_t> durations = {10, 15, 20, 25};
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 4;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    std::vector<int> bool_vars;
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        const int b = m.variables_size();
        bool_vars.push_back(b);
        FillDomainInProto(Domain(0, 1), m.add_variables());

        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(b);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-200);
        fwd->mutable_linear()->add_domain(-durations[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(NegatedRef(b));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-200);
        rev->mutable_linear()->add_domain(-durations[j]);
      }
    }
    AddMandatoryMakespan(&m, {0, 1, 2, 3}, durations, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    for (const int b : bool_vars) {
      EXPECT_EQ(count_var_occurrences(direct, b), 0);
    }

    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);
    EXPECT_EQ(presolved.variables_size(), 5);

    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse resp_no_probe = SolveWithParameters(m, no_probe);
    ASSERT_EQ(resp_no_probe.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp_no_probe.objective_value(), 70.0);
    EXPECT_TRUE(SolutionIsFeasible(m, resp_no_probe.solution()));

    const CpSolverResponse resp_default = Solve(m);
    ASSERT_EQ(resp_default.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp_default.objective_value(), 70.0);
    EXPECT_TRUE(SolutionIsFeasible(m, resp_default.solution()));
  }

  // 2. Mixed boxed kLinear3 + unboxed kLinear3 + enf2 with tight outer bounds
  // (paira100 pattern): b_vars removed, residual 2-var outer bounds kept,
  // and postsolve reconstructs feasible b_vars.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 3;
    FillDomainInProto(Domain(0, 150), m.add_variables());
    const int b0 = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    const int b1 = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    const int b2 = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());

    // Pair (0, 1): boxed kLinear3 -> b0=0: [-90, -10], b0=1: [15, 95].
    // Tight outer bounds: L_outer = -90 > -100 and U_outer = 95 < 100.
    ConstraintProto* ct01 = m.add_constraints();
    ct01->mutable_linear()->add_vars(0);
    ct01->mutable_linear()->add_vars(1);
    ct01->mutable_linear()->add_vars(b0);
    ct01->mutable_linear()->add_coeffs(1);
    ct01->mutable_linear()->add_coeffs(-1);
    ct01->mutable_linear()->add_coeffs(-105);
    ct01->mutable_linear()->add_domain(-90);
    ct01->mutable_linear()->add_domain(-10);

    // Pair (0, 2): mixed kLinear3 + enf2 -> b1=0: [-90, -10], b1=1: [20, 100].
    // Tight lower outer bound: L_outer = -90 > -100, U_outer = 100 == max_diff.
    ConstraintProto* ct02_lin3 = m.add_constraints();
    ct02_lin3->mutable_linear()->add_vars(0);
    ct02_lin3->mutable_linear()->add_vars(2);
    ct02_lin3->mutable_linear()->add_vars(b1);
    ct02_lin3->mutable_linear()->add_coeffs(1);
    ct02_lin3->mutable_linear()->add_coeffs(-1);
    ct02_lin3->mutable_linear()->add_coeffs(-110);
    ct02_lin3->mutable_linear()->add_domain(-90);
    ct02_lin3->mutable_linear()->add_domain(100);

    ConstraintProto* ct02_enf = m.add_constraints();
    ct02_enf->add_enforcement_literal(NegatedRef(b1));
    ct02_enf->mutable_linear()->add_vars(0);
    ct02_enf->mutable_linear()->add_vars(2);
    ct02_enf->mutable_linear()->add_coeffs(1);
    ct02_enf->mutable_linear()->add_coeffs(-1);
    ct02_enf->mutable_linear()->add_domain(-100);
    ct02_enf->mutable_linear()->add_domain(-10);

    // Pair (1, 2): standard enf2, no tight outer bounds.
    ConstraintProto* ct12_fwd = m.add_constraints();
    ct12_fwd->add_enforcement_literal(b2);
    ct12_fwd->mutable_linear()->add_vars(1);
    ct12_fwd->mutable_linear()->add_vars(2);
    ct12_fwd->mutable_linear()->add_coeffs(1);
    ct12_fwd->mutable_linear()->add_coeffs(-1);
    ct12_fwd->mutable_linear()->add_domain(-100);
    ct12_fwd->mutable_linear()->add_domain(-15);

    ConstraintProto* ct12_rev = m.add_constraints();
    ct12_rev->add_enforcement_literal(NegatedRef(b2));
    ct12_rev->mutable_linear()->add_vars(2);
    ct12_rev->mutable_linear()->add_vars(1);
    ct12_rev->mutable_linear()->add_coeffs(1);
    ct12_rev->mutable_linear()->add_coeffs(-1);
    ct12_rev->mutable_linear()->add_domain(-100);
    ct12_rev->mutable_linear()->add_domain(-20);

    AddMandatoryMakespan(&m, {0, 1, 2}, {10, 15, 20}, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(count_var_occurrences(direct, b0), 0);
    EXPECT_EQ(count_var_occurrences(direct, b1), 0);
    EXPECT_EQ(count_var_occurrences(direct, b2), 0);

    // Residual outer bounds are preserved: forcing x0 = 0, x1 = 98 satisfies
    // NoOverlap(10, 15, 20) + M <= 150, but violates x0 - x1 >= -90.
    CpModelProto direct_violated = direct;
    FillDomainInProto(Domain(0), direct_violated.mutable_variables(0));
    FillDomainInProto(Domain(98), direct_violated.mutable_variables(1));
    EXPECT_EQ(Solve(direct_violated).status(), CpSolverStatus::INFEASIBLE);

    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);
    EXPECT_EQ(presolved.variables_size(), 4);

    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse resp_no_probe = SolveWithParameters(m, no_probe);
    ASSERT_EQ(resp_no_probe.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp_no_probe.objective_value(), 45.0);
    EXPECT_TRUE(SolutionIsFeasible(m, resp_no_probe.solution()));

    const CpSolverResponse resp_default = Solve(m);
    ASSERT_EQ(resp_default.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(resp_default.objective_value(), 45.0);
    EXPECT_TRUE(SolutionIsFeasible(m, resp_default.solution()));
  }
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapKeepsUncoveredOrUsedBigM) {
  auto count_var_occurrences = [](const CpModelProto& model, int var) {
    int count = 0;
    for (const ConstraintProto& ct : model.constraints()) {
      const auto used = UsedVariables(ct);
      if (absl::c_linear_search(used, var)) ++count;
    }
    return count;
  };
  auto build_3task_model = [](int64_t a01, int64_t b10,
                              std::vector<int>* bool_vars) {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 3;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    bool_vars->clear();
    const std::vector<std::pair<int, int>> pairs = {{0, 1}, {0, 2}, {1, 2}};
    for (const auto [u, v] : pairs) {
      const int b = m.variables_size();
      bool_vars->push_back(b);
      FillDomainInProto(Domain(0, 1), m.add_variables());
      const int64_t a = (u == 0 && v == 1) ? a01 : 10;
      const int64_t b_lag = (u == 0 && v == 1) ? b10 : 10;

      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(v);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-a);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(v);
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-b_lag);
    }
    AddMandatoryMakespan(&m, {0, 1, 2}, {10, 10, 10}, makespan);
    return m;
  };

  // (a) b_var appears in objective -> kept, while other b_vars are removed.
  {
    std::vector<int> bool_vars;
    CpModelProto m = build_3task_model(10, 10, &bool_vars);
    m.mutable_objective()->add_vars(bool_vars[0]);
    m.mutable_objective()->add_coeffs(5);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[0]), 2);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[1]), 0);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[2]), 0);
  }

  // (b1) b_var appears in an extra bool_or constraint -> kept.
  {
    std::vector<int> bool_vars;
    CpModelProto m = build_3task_model(10, 10, &bool_vars);
    const int extra_b = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    ConstraintProto* clause = m.add_constraints();
    clause->mutable_bool_or()->add_literals(bool_vars[0]);
    clause->mutable_bool_or()->add_literals(extra_b);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[0]), 3);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[1]), 0);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[2]), 0);
  }

  // (b2) Single b_var couples two distinct pairs (0, 1) and (1, 2) -> kept.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int makespan = 3;
    FillDomainInProto(Domain(0, 100), m.add_variables());
    const int shared_b = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    const int b02 = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    struct PairSpec {
      int u;
      int v;
      int b;
    };
    for (const auto [u, v, b] : std::vector<PairSpec>{
             {0, 1, shared_b}, {1, 2, shared_b}, {0, 2, b02}}) {
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(b);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(v);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(-10);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(b));
      rev->mutable_linear()->add_vars(v);
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(-10);
    }
    AddMandatoryMakespan(&m, {0, 1, 2}, {10, 10, 10}, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(count_var_occurrences(direct, shared_b), 4);
    EXPECT_EQ(count_var_occurrences(direct, b02), 0);
  }

  // (c) Setup slack a_01 = 20 > a_cov = 10 -> (0, 1) big-M kept, others
  // removed.
  {
    std::vector<int> bool_vars;
    CpModelProto m = build_3task_model(20, 10, &bool_vars);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[0]), 2);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[1]), 0);
    EXPECT_EQ(count_var_occurrences(direct, bool_vars[2]), 0);
  }

  // (d) Global preservation flags keep all big-M constraints and b_vars.
  for (int mode = 0; mode < 3; ++mode) {
    std::vector<int> bool_vars;
    CpModelProto m = build_3task_model(10, 10, &bool_vars);
    ASSERT_EQ(ValidateCpModel(m), "");
    SatParameters params;
    if (mode == 0) params.set_keep_all_feasible_solutions_in_presolve(true);
    if (mode == 1) params.set_keep_symmetry_in_presolve(true);
    if (mode == 2) params.set_search_branching(SatParameters::FIXED_SEARCH);

    const CpModelProto direct = RunDetectNoOverlapOnlyWithParams(m, params);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    for (const int b : bool_vars) {
      EXPECT_EQ(count_var_occurrences(direct, b), 2);
    }
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapRemovesPreExistingAndAllDiffBigM) {
  auto count_var_occurrences = [](const CpModelProto& model, int var) {
    int count = 0;
    for (const ConstraintProto& ct : model.constraints()) {
      const auto used = UsedVariables(ct);
      if (absl::c_linear_search(used, var)) ++count;
    }
    return count;
  };

  // 1. Pre-existing mandatory no_overlap + redundant b/~b big-Ms (mspsp_e1).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
      ConstraintProto* itv = m.add_constraints();
      itv->mutable_interval()->mutable_start()->add_vars(i);
      itv->mutable_interval()->mutable_start()->add_coeffs(1);
      itv->mutable_interval()->mutable_size()->set_offset(10);
      itv->mutable_interval()->mutable_end()->add_vars(i);
      itv->mutable_interval()->mutable_end()->add_coeffs(1);
      itv->mutable_interval()->mutable_end()->set_offset(10);
    }
    ConstraintProto* no_ov = m.add_constraints();
    no_ov->mutable_no_overlap()->add_intervals(0);
    no_ov->mutable_no_overlap()->add_intervals(1);
    no_ov->mutable_no_overlap()->add_intervals(2);

    std::vector<int> bool_vars;
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        bool_vars.push_back(b);
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(b);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-100);
        fwd->mutable_linear()->add_domain(-10);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(NegatedRef(b));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-100);
        rev->mutable_linear()->add_domain(-10);
      }
    }
    const int makespan = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
    AddMandatoryMakespan(&m, {0, 1, 2}, {10, 10, 10}, makespan);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    for (const int b : bool_vars) {
      EXPECT_EQ(count_var_occurrences(direct, b), 0);
    }
    const CpSolverResponse ref_resp = Solve(m);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse no_probe_resp = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(no_probe_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), no_probe_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, no_probe_resp.solution()));
  }

  // 2. Pre-existing all_diff + unit b/~b big-Ms (echosched pattern).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 10), m.add_variables());
    }
    ConstraintProto* ad = m.add_constraints();
    for (int i = 0; i < 3; ++i) {
      LinearExpressionProto* expr = ad->mutable_all_diff()->add_exprs();
      expr->add_vars(i);
      expr->add_coeffs(1);
    }
    std::vector<int> bool_vars;
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int b = m.variables_size();
        bool_vars.push_back(b);
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(b);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-20);
        fwd->mutable_linear()->add_domain(-1);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(NegatedRef(b));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-20);
        rev->mutable_linear()->add_domain(-1);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    for (const int b : bool_vars) {
      EXPECT_EQ(count_var_occurrences(direct, b), 0);
    }
  }

  // 3. Negative control: pre-existing OPTIONAL no_overlap does NOT remove an
  // unguarded 1-Bool b/~b big-M pair because b/~b enforces disjunction even
  // when the optional interval is absent.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    const int p0 = 3;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* itv = m.add_constraints();
      if (i == 0) itv->add_enforcement_literal(p0);
      itv->mutable_interval()->mutable_start()->add_vars(i);
      itv->mutable_interval()->mutable_start()->add_coeffs(1);
      itv->mutable_interval()->mutable_size()->set_offset(10);
      itv->mutable_interval()->mutable_end()->add_vars(i);
      itv->mutable_interval()->mutable_end()->add_coeffs(1);
      itv->mutable_interval()->mutable_end()->set_offset(10);
    }
    ConstraintProto* no_ov = m.add_constraints();
    no_ov->mutable_no_overlap()->add_intervals(0);
    no_ov->mutable_no_overlap()->add_intervals(1);
    no_ov->mutable_no_overlap()->add_intervals(2);

    const int b01 = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
    ConstraintProto* fwd = m.add_constraints();
    fwd->add_enforcement_literal(b01);
    fwd->mutable_linear()->add_vars(0);
    fwd->mutable_linear()->add_vars(1);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-100);
    fwd->mutable_linear()->add_domain(-10);

    ConstraintProto* rev = m.add_constraints();
    rev->add_enforcement_literal(NegatedRef(b01));
    rev->mutable_linear()->add_vars(1);
    rev->mutable_linear()->add_vars(0);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-100);
    rev->mutable_linear()->add_domain(-10);

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(count_var_occurrences(direct, b01), 2);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapRemovesTwoBoolClauseDisjunctionAndPostsolves) {
  auto count_var_occurrences = [](const CpModelProto& model, int var) {
    int count = 0;
    for (const ConstraintProto& ct : model.constraints()) {
      const auto used = UsedVariables(ct);
      if (absl::c_linear_search(used, var)) ++count;
    }
    return count;
  };

  // 1. Optional size-4 bool_or + optional mutex (flowshop-workers pattern)
  // across default Probe() and probing_level(0): all (e1, e2) and
  // bool_or/bool_and disjunction clauses are eliminated while keeping exact
  // optimum + postsolve.
  {
    CpModelProto m;
    const std::vector<int64_t> durations = {10, 15, 20};
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 200), m.add_variables());  // starts 0..2
    }
    const std::vector<int> pres = {3, 4, 5};
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    const int makespan = 6;
    FillDomainInProto(Domain(0, 200), m.add_variables());

    std::vector<int> disj_bools;
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int e1 = m.variables_size();
        const int e2 = e1 + 1;
        FillDomainInProto(Domain(0, 1), m.add_variables());
        FillDomainInProto(Domain(0, 1), m.add_variables());
        disj_bools.push_back(e1);
        disj_bools.push_back(e2);

        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(e1);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-200);
        fwd->mutable_linear()->add_domain(-durations[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(e2);
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-200);
        rev->mutable_linear()->add_domain(-durations[j]);

        ConstraintProto* clause = m.add_constraints();
        clause->mutable_bool_or()->add_literals(NegatedRef(pres[i]));
        clause->mutable_bool_or()->add_literals(NegatedRef(pres[j]));
        clause->mutable_bool_or()->add_literals(e1);
        clause->mutable_bool_or()->add_literals(e2);

        if (i == 0 && j == 1) {
          // Extra pairwise mutex at_most_one { e1, e2 } must also be removed.
          ConstraintProto* amo = m.add_constraints();
          amo->mutable_at_most_one()->add_literals(e1);
          amo->mutable_at_most_one()->add_literals(e2);
        }
      }
    }
    // Force >= 2 of 3 active (with positive cost on ~pres so pres stay
    // optional).
    ConstraintProto* card = m.add_constraints();
    for (const int p : pres) {
      card->mutable_linear()->add_vars(p);
      card->mutable_linear()->add_coeffs(1);
    }
    card->mutable_linear()->add_domain(2);
    card->mutable_linear()->add_domain(3);
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* end_ct = m.add_constraints();
      end_ct->add_enforcement_literal(pres[i]);
      end_ct->mutable_linear()->add_vars(i);
      end_ct->mutable_linear()->add_vars(makespan);
      end_ct->mutable_linear()->add_coeffs(1);
      end_ct->mutable_linear()->add_coeffs(-1);
      end_ct->mutable_linear()->add_domain(-200);
      end_ct->mutable_linear()->add_domain(-durations[i]);
    }
    m.mutable_objective()->add_vars(makespan);
    m.mutable_objective()->add_coeffs(1);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
    for (const int b : disj_bools) {
      EXPECT_EQ(count_var_occurrences(direct, b), 0);
    }

    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
    for (const ConstraintProto& ct : presolved.constraints()) {
      EXPECT_NE(ct.constraint_case(), ConstraintProto::kBoolOr);
    }
    EXPECT_LE(presolved.variables_size(), 7);

    const CpSolverResponse ref_resp = Solve(m);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse no_probe_resp = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(no_probe_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(no_probe_resp.objective_value(), 25.0);
    EXPECT_EQ(ref_resp.objective_value(), no_probe_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, ref_resp.solution()));
    EXPECT_TRUE(SolutionIsFeasible(m, no_probe_resp.solution()));
  }

  // 2. Negative control: when the 2-Bool disjunction encodes a STRICTLY
  // tighter lag than an already-present / detected no_overlap interval (like
  // setup time `x0 - x1 >= 25` vs size 15), do NOT remove (e1, e2).
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* itv = m.add_constraints();
      itv->mutable_interval()->mutable_start()->add_vars(i);
      itv->mutable_interval()->mutable_start()->add_coeffs(1);
      itv->mutable_interval()->mutable_size()->set_offset(10);
      itv->mutable_interval()->mutable_end()->add_vars(i);
      itv->mutable_interval()->mutable_end()->add_coeffs(1);
      itv->mutable_interval()->mutable_end()->set_offset(10);
    }
    ConstraintProto* no_ov = m.add_constraints();
    no_ov->mutable_no_overlap()->add_intervals(0);
    no_ov->mutable_no_overlap()->add_intervals(1);
    no_ov->mutable_no_overlap()->add_intervals(2);

    const int e1 = m.variables_size();
    const int e2 = e1 + 1;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    FillDomainInProto(Domain(0, 1), m.add_variables());
    ConstraintProto* fwd = m.add_constraints();
    fwd->add_enforcement_literal(e1);
    fwd->mutable_linear()->add_vars(0);
    fwd->mutable_linear()->add_vars(1);
    fwd->mutable_linear()->add_coeffs(1);
    fwd->mutable_linear()->add_coeffs(-1);
    fwd->mutable_linear()->add_domain(-100);
    fwd->mutable_linear()->add_domain(-25);  // Tighter than size 10.
    ConstraintProto* rev = m.add_constraints();
    rev->add_enforcement_literal(e2);
    rev->mutable_linear()->add_vars(1);
    rev->mutable_linear()->add_vars(0);
    rev->mutable_linear()->add_coeffs(1);
    rev->mutable_linear()->add_coeffs(-1);
    rev->mutable_linear()->add_domain(-100);
    rev->mutable_linear()->add_domain(-10);
    ConstraintProto* link = m.add_constraints();
    link->mutable_bool_or()->add_literals(e1);
    link->mutable_bool_or()->add_literals(e2);

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_GT(count_var_occurrences(direct, e1), 0);
    EXPECT_GT(count_var_occurrences(direct, e2), 0);
  }
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromThreeLiteralEnforcedAndMixedBigMLinear) {
  // Three tasks on optional machine indicators `a[i]` (`a0, a1, a2`) encoded
  // with mixed 3-literal enforced linear2 and 4-variable enforced+big-M linear
  // constraints, requiring sum(a[i]) >= 2.
  CpModelProto m;
  const std::vector<int64_t> durations = {10, 15, 20};
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = 3;
  FillDomainInProto(Domain(0, 100), m.add_variables());
  std::vector<int> pres(3);
  for (int i = 0; i < 3; ++i) {
    pres[i] = m.variables_size();
    FillDomainInProto(Domain(0, 1), m.add_variables());
  }

  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int y = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      if (i == 0 && j == 1) {
        // Pure 3-literal enforced kLinear2 in both directions.
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(pres[i]);
        fwd->add_enforcement_literal(pres[j]);
        fwd->add_enforcement_literal(y);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-200);
        fwd->mutable_linear()->add_domain(-durations[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(pres[i]);
        rev->add_enforcement_literal(pres[j]);
        rev->add_enforcement_literal(NegatedRef(y));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-200);
        rev->mutable_linear()->add_domain(-durations[j]);
      } else {
        // Mixed 1 outer enforcement (`pres[i]`) + 2 big-M Bools (`pres[j]`,
        // `y`) with M = 300.
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(pres[i]);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_vars(pres[j]);
        fwd->mutable_linear()->add_vars(y);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_coeffs(300);
        fwd->mutable_linear()->add_coeffs(300);
        fwd->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        fwd->mutable_linear()->add_domain(600 - durations[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(pres[i]);
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_vars(pres[j]);
        rev->mutable_linear()->add_vars(y);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_coeffs(300);
        rev->mutable_linear()->add_coeffs(-300);
        rev->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        rev->mutable_linear()->add_domain(300 - durations[j]);
      }
    }
  }
  ConstraintProto* card = m.add_constraints();
  for (const int p : pres) {
    card->mutable_linear()->add_vars(p);
    card->mutable_linear()->add_coeffs(1);
  }
  card->mutable_linear()->add_domain(2);
  card->mutable_linear()->add_domain(3);
  for (int i = 0; i < 3; ++i) {
    ConstraintProto* end_ct = m.add_constraints();
    end_ct->add_enforcement_literal(pres[i]);
    end_ct->mutable_linear()->add_vars(i);
    end_ct->mutable_linear()->add_vars(makespan);
    end_ct->mutable_linear()->add_coeffs(1);
    end_ct->mutable_linear()->add_coeffs(-1);
    end_ct->mutable_linear()->add_domain(-200);
    end_ct->mutable_linear()->add_domain(-durations[i]);
  }
  m.mutable_objective()->add_vars(makespan);
  m.mutable_objective()->add_coeffs(1);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(m);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  std::vector<int64_t> detected_sizes;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      const ConstraintProto& itv = presolved.constraints(idx);
      ASSERT_EQ(itv.enforcement_literal().size(), 1);
      detected_sizes.push_back(itv.interval().size().offset());
    }
  }
  std::sort(detected_sizes.begin(), detected_sizes.end());
  EXPECT_THAT(detected_sizes, testing::ElementsAre(10, 15, 20));

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 25.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapFromFjsspFiveVarBigM) {
  // Four tasks scheduled across two flexible machines m0 and m1 (each task
  // assigned to exactly one machine). Uses Ozguven / Ku-Beck 5-variable big-M
  // linear constraints:
  //   S_i - S_j + M * a[i,m] + M * a[j,m] + M * y[i,j] <= 3M - d[i]
  //   S_j - S_i + M * a[i,m] + M * a[j,m] - M * y[i,j] <= 2M - d[j]
  CpModelProto m;
  const std::vector<int64_t> durations = {6, 8, 10, 12};
  const int64_t big_m = 500;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = 4;
  FillDomainInProto(Domain(0, 100), m.add_variables());
  std::vector<int> a[2];
  for (int i = 0; i < 4; ++i) {
    const int a0 = m.variables_size();
    const int a1 = a0 + 1;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    FillDomainInProto(Domain(0, 1), m.add_variables());
    a[0].push_back(a0);
    a[1].push_back(a1);
    ConstraintProto* exo = m.add_constraints();
    exo->mutable_exactly_one()->add_literals(a0);
    exo->mutable_exactly_one()->add_literals(a1);
  }
  for (int mach = 0; mach < 2; ++mach) {
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        const int y = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());

        ConstraintProto* fwd = m.add_constraints();
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_vars(a[mach][i]);
        fwd->mutable_linear()->add_vars(a[mach][j]);
        fwd->mutable_linear()->add_vars(y);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_coeffs(big_m);
        fwd->mutable_linear()->add_coeffs(big_m);
        fwd->mutable_linear()->add_coeffs(big_m);
        fwd->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        fwd->mutable_linear()->add_domain(3 * big_m - durations[i]);

        ConstraintProto* rev = m.add_constraints();
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_vars(a[mach][i]);
        rev->mutable_linear()->add_vars(a[mach][j]);
        rev->mutable_linear()->add_vars(y);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_coeffs(big_m);
        rev->mutable_linear()->add_coeffs(big_m);
        rev->mutable_linear()->add_coeffs(-big_m);
        rev->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        rev->mutable_linear()->add_domain(2 * big_m - durations[j]);
      }
    }
  }
  AddMandatoryMakespan(&m, {0, 1, 2, 3}, durations, makespan);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 2);

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 2);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 18.0);  // {6, 12} on m0, {8, 10} on m1.
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlapConstraintsTest,
     DetectNoOverlapFromCompletionTimeVariableProjection) {
  // Four tasks with start variables `S_i` (0..3), separate completion variables
  // `C_i` (4..7) satisfying inequality `S_i + d_i <= C_i` (not equality, so
  // affine substitution cannot merge `C_i` into `S_i`), makespan `C_i <= M`,
  // and disjunctive constraints written across proxy variables:
  //   [y] => C_i <= S_j,   [~y] => C_j <= S_i.
  CpModelProto m;
  const std::vector<int64_t> durations = {7, 9, 11, 13};
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 200), m.add_variables());  // S_i
  }
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, 200), m.add_variables());  // C_i
    ConstraintProto* comp = m.add_constraints();
    comp->mutable_linear()->add_vars(i);
    comp->mutable_linear()->add_vars(4 + i);
    comp->mutable_linear()->add_coeffs(1);
    comp->mutable_linear()->add_coeffs(-1);
    comp->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    comp->mutable_linear()->add_domain(-durations[i]);
  }
  const int makespan = 8;
  FillDomainInProto(Domain(0, 200), m.add_variables());
  AddMandatoryMakespan(&m, {4, 5, 6, 7}, {0, 0, 0, 0}, makespan);

  for (int i = 0; i < 4; ++i) {
    for (int j = i + 1; j < 4; ++j) {
      const int y = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(y);
      fwd->mutable_linear()->add_vars(4 + i);
      fwd->mutable_linear()->add_vars(j);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-200);
      fwd->mutable_linear()->add_domain(0);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(NegatedRef(y));
      rev->mutable_linear()->add_vars(4 + j);
      rev->mutable_linear()->add_vars(i);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-200);
      rev->mutable_linear()->add_domain(0);
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(m);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);

  const CpModelProto presolved = PresolveForTest(m, SatParameters());
  ASSERT_EQ(CountNoOverlapConstraints(presolved), 1);
  std::vector<int64_t> detected_sizes;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
    for (const int idx : ct.no_overlap().intervals()) {
      detected_sizes.push_back(
          presolved.constraints(idx).interval().size().offset());
    }
  }
  std::sort(detected_sizes.begin(), detected_sizes.end());
  EXPECT_THAT(detected_sizes, testing::ElementsAre(7, 9, 11, 13));

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 40.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlapConstraintsTest,
     NegativeControlsMultiBoolAndCompletionVars) {
  // 1. Weaker zero-duration proxy `C_i >= S_i` (`p_i = 0`) does NOT create a
  // positive-duration clique from `[y] => C_i <= S_j`.
  {
    CpModelProto m;
    for (int i = 0; i < 6; ++i) {
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* comp = m.add_constraints();
      comp->mutable_linear()->add_vars(i);
      comp->mutable_linear()->add_vars(3 + i);
      comp->mutable_linear()->add_coeffs(1);
      comp->mutable_linear()->add_coeffs(-1);
      comp->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      comp->mutable_linear()->add_domain(0);  // p_i = 0 (not >= 1).
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int y = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(y);
        fwd->mutable_linear()->add_vars(3 + i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-50);
        fwd->mutable_linear()->add_domain(0);
        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(NegatedRef(y));
        rev->mutable_linear()->add_vars(3 + j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-50);
        rev->mutable_linear()->add_domain(0);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }

  // 2. Unmatched machine guards (no 3 tasks share the same guard literal) must
  // not emit any no_overlap constraint.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 100), m.add_variables());
    }
    std::vector<int> a0(3), a1(3);
    for (int i = 0; i < 3; ++i) {
      a0[i] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      a1[i] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      for (int j = i + 1; j < 3; ++j) {
        const int y = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        // Intentionally mismatch guards on edge (0, 2) so no machine clique
        // has size >= 3.
        const int g_j = (i == 0 && j == 2) ? a1[j] : a0[j];
        ConstraintProto* fwd = m.add_constraints();
        fwd->add_enforcement_literal(a0[i]);
        fwd->add_enforcement_literal(g_j);
        fwd->add_enforcement_literal(y);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-100);
        fwd->mutable_linear()->add_domain(-10);

        ConstraintProto* rev = m.add_constraints();
        rev->add_enforcement_literal(a0[i]);
        rev->add_enforcement_literal(g_j);
        rev->add_enforcement_literal(NegatedRef(y));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-100);
        rev->mutable_linear()->add_domain(-10);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }
}

TEST(DetectNoOverlapConstraintsTest, RandomizedFjsspAndCompletionTimeFuzzer) {
  std::mt19937 rng(20261212);
  for (int trial = 0; trial < 20; ++trial) {
    CpModelProto m;
    const int n = 3 + (trial % 2);  // 3 or 4 tasks.
    const int mode = trial % 3;  // 0: 5-var big-M, 1: 2-bool Ku-Beck, 2: comp
    std::vector<int64_t> dur(n);
    std::vector<int> start_vars(n), comp_vars(n), pres_m0(n), pres_m1(n);
    for (int i = 0; i < n; ++i) {
      dur[i] = std::uniform_int_distribution<int64_t>(2, 9)(rng);
      start_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
    }
    const int makespan = m.variables_size();
    FillDomainInProto(Domain(0, 60), m.add_variables());

    if (mode == 2) {
      for (int i = 0; i < n; ++i) {
        comp_vars[i] = m.variables_size();
        FillDomainInProto(Domain(0, 80), m.add_variables());
        ConstraintProto* c_ineq = m.add_constraints();
        c_ineq->mutable_linear()->add_vars(start_vars[i]);
        c_ineq->mutable_linear()->add_vars(comp_vars[i]);
        c_ineq->mutable_linear()->add_coeffs(1);
        c_ineq->mutable_linear()->add_coeffs(-1);
        c_ineq->mutable_linear()->add_domain(
            std::numeric_limits<int64_t>::min());
        c_ineq->mutable_linear()->add_domain(-dur[i]);
      }
      AddMandatoryMakespan(&m, comp_vars, std::vector<int64_t>(n, 0), makespan);
    } else {
      AddMandatoryMakespan(&m, start_vars, dur, makespan);
      for (int i = 0; i < n; ++i) {
        pres_m0[i] = m.variables_size();
        pres_m1[i] = pres_m0[i] + 1;
        FillDomainInProto(Domain(0, 1), m.add_variables());
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ConstraintProto* exo = m.add_constraints();
        exo->mutable_exactly_one()->add_literals(pres_m0[i]);
        exo->mutable_exactly_one()->add_literals(pres_m1[i]);
      }
    }

    const int64_t big_m = 200;
    for (int i = 0; i < n; ++i) {
      for (int j = i + 1; j < n; ++j) {
        const bool flip_vars = std::bernoulli_distribution(0.5)(rng);
        const bool flip_sign = std::bernoulli_distribution(0.5)(rng);
        if (mode == 2) {
          const int gap = std::uniform_int_distribution<int>(0, 2)(rng);
          const int y = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
          ConstraintProto* fwd = m.add_constraints();
          fwd->add_enforcement_literal(y);
          fwd->mutable_linear()->add_vars(comp_vars[i]);
          fwd->mutable_linear()->add_vars(start_vars[j]);
          fwd->mutable_linear()->add_coeffs(flip_sign ? -1 : 1);
          fwd->mutable_linear()->add_coeffs(flip_sign ? 1 : -1);
          if (flip_sign) {
            fwd->mutable_linear()->add_domain(gap);
            fwd->mutable_linear()->add_domain(big_m);
          } else {
            fwd->mutable_linear()->add_domain(-big_m);
            fwd->mutable_linear()->add_domain(-gap);
          }
          ConstraintProto* rev = m.add_constraints();
          rev->add_enforcement_literal(NegatedRef(y));
          rev->mutable_linear()->add_vars(comp_vars[j]);
          rev->mutable_linear()->add_vars(start_vars[i]);
          rev->mutable_linear()->add_coeffs(1);
          rev->mutable_linear()->add_coeffs(-1);
          rev->mutable_linear()->add_domain(-big_m);
          rev->mutable_linear()->add_domain(-gap);
        } else {
          for (int mach = 0; mach < 2; ++mach) {
            const int ai = mach == 0 ? pres_m0[i] : pres_m1[i];
            const int aj = mach == 0 ? pres_m0[j] : pres_m1[j];
            const int si = flip_vars ? start_vars[j] : start_vars[i];
            const int sj = flip_vars ? start_vars[i] : start_vars[j];
            const int64_t di = flip_vars ? dur[j] : dur[i];
            const int64_t dj = flip_vars ? dur[i] : dur[j];
            if (mode == 0) {
              const int y = m.variables_size();
              FillDomainInProto(Domain(0, 1), m.add_variables());
              ConstraintProto* fwd = m.add_constraints();
              fwd->mutable_linear()->add_vars(si);
              fwd->mutable_linear()->add_vars(sj);
              fwd->mutable_linear()->add_vars(ai);
              fwd->mutable_linear()->add_vars(aj);
              fwd->mutable_linear()->add_vars(y);
              fwd->mutable_linear()->add_coeffs(1);
              fwd->mutable_linear()->add_coeffs(-1);
              fwd->mutable_linear()->add_coeffs(big_m);
              fwd->mutable_linear()->add_coeffs(big_m);
              fwd->mutable_linear()->add_coeffs(big_m);
              fwd->mutable_linear()->add_domain(
                  std::numeric_limits<int64_t>::min());
              fwd->mutable_linear()->add_domain(3 * big_m - di);

              ConstraintProto* rev = m.add_constraints();
              rev->mutable_linear()->add_vars(sj);
              rev->mutable_linear()->add_vars(si);
              rev->mutable_linear()->add_vars(ai);
              rev->mutable_linear()->add_vars(aj);
              rev->mutable_linear()->add_vars(y);
              rev->mutable_linear()->add_coeffs(1);
              rev->mutable_linear()->add_coeffs(-1);
              rev->mutable_linear()->add_coeffs(big_m);
              rev->mutable_linear()->add_coeffs(big_m);
              rev->mutable_linear()->add_coeffs(-big_m);
              rev->mutable_linear()->add_domain(
                  std::numeric_limits<int64_t>::min());
              rev->mutable_linear()->add_domain(2 * big_m - dj);
            } else {
              // Mode 1: Ku-Beck 2-Boolean disjunction guarded by (ai, aj).
              const int w1 = m.variables_size();
              const int w2 = w1 + 1;
              FillDomainInProto(Domain(0, 1), m.add_variables());
              FillDomainInProto(Domain(0, 1), m.add_variables());
              ConstraintProto* disj = m.add_constraints();
              disj->mutable_bool_or()->add_literals(w1);
              disj->mutable_bool_or()->add_literals(w2);
              ConstraintProto* fwd = m.add_constraints();
              fwd->add_enforcement_literal(ai);
              fwd->add_enforcement_literal(aj);
              fwd->add_enforcement_literal(w1);
              fwd->mutable_linear()->add_vars(si);
              fwd->mutable_linear()->add_vars(sj);
              fwd->mutable_linear()->add_coeffs(1);
              fwd->mutable_linear()->add_coeffs(-1);
              fwd->mutable_linear()->add_domain(-big_m);
              fwd->mutable_linear()->add_domain(-di);
              ConstraintProto* rev = m.add_constraints();
              rev->add_enforcement_literal(ai);
              rev->add_enforcement_literal(aj);
              rev->add_enforcement_literal(w2);
              rev->mutable_linear()->add_vars(sj);
              rev->mutable_linear()->add_vars(si);
              rev->mutable_linear()->add_coeffs(1);
              rev->mutable_linear()->add_coeffs(-1);
              rev->mutable_linear()->add_domain(-big_m);
              rev->mutable_linear()->add_domain(-dj);
            }
          }
        }
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto presolved = PresolveForTest(m, SatParameters());
    EXPECT_GE(CountNoOverlapConstraints(presolved), mode == 2 ? 1 : 2);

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

int CountAllDiffConstraints(const CpModelProto& model) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) ++count;
  }
  return count;
}

TEST(DetectNoOverlapConstraintsTest, DetectNoOverlapFromPositionalScheduling) {
  // Wagner / Wilson single-machine positional scheduling:
  // 4 jobs assigned to 4 chronological slots s = 0..3 via x[j, s] in {0, 1}.
  // Slot start times S_s satisfy S_s + sum_j p_j x[j, s] <= S_{s+1}, and
  // makespan M >= S_{3} + sum_j p_j x[j, 3]. Weight objective prefers earlier
  // slots/small makespan.
  CpModelProto m;
  const int n = 4;
  const std::vector<int64_t> durations = {5, 9, 4, 7};
  std::vector<int> slot_starts(n);
  std::vector<int> job_starts(n);
  for (int s = 0; s < n; ++s) {
    slot_starts[s] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  for (int j = 0; j < n; ++j) {
    job_starts[j] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, 100), m.add_variables());
  std::vector<std::vector<int>> x(n, std::vector<int>(n));
  for (int j = 0; j < n; ++j) {
    ConstraintProto* row = m.add_constraints();
    for (int s = 0; s < n; ++s) {
      x[j][s] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      row->mutable_exactly_one()->add_literals(x[j][s]);
      ConstraintProto* link = m.add_constraints();
      link->add_enforcement_literal(x[j][s]);
      link->mutable_linear()->add_vars(job_starts[j]);
      link->mutable_linear()->add_vars(slot_starts[s]);
      link->mutable_linear()->add_coeffs(1);
      link->mutable_linear()->add_coeffs(-1);
      link->mutable_linear()->add_domain(0);
      link->mutable_linear()->add_domain(0);
    }
  }
  for (int s = 0; s < n; ++s) {
    ConstraintProto* col = m.add_constraints();
    for (int j = 0; j < n; ++j) {
      col->mutable_at_most_one()->add_literals(x[j][s]);
    }
    ConstraintProto* chain = m.add_constraints();
    chain->mutable_linear()->add_vars(slot_starts[s]);
    chain->mutable_linear()->add_vars(s + 1 < n ? slot_starts[s + 1]
                                                : makespan);
    chain->mutable_linear()->add_coeffs(1);
    chain->mutable_linear()->add_coeffs(-1);
    for (int j = 0; j < n; ++j) {
      chain->mutable_linear()->add_vars(x[j][s]);
      chain->mutable_linear()->add_coeffs(durations[j]);
    }
    chain->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    chain->mutable_linear()->add_domain(0);
  }
  // Force makespan + slot 2 start lower bound to break ties cleanly.
  m.mutable_objective()->add_vars(makespan);
  m.mutable_objective()->add_coeffs(1);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);

  const CpModelProto presolved = PresolveForTest(m);
  EXPECT_EQ(CountNoOverlapConstraints(presolved), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 25.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlapConstraintsTest, RemovesRedundantPositionalEncoding) {
  const std::vector<int64_t> durations = {4, 7, 5, 9};
  const int n = durations.size();
  const int64_t horizon = 30;
  CpModelProto m;
  std::vector<int> job_starts(n);
  std::vector<int> slot_starts(n);
  for (int j = 0; j < n; ++j) {
    job_starts[j] = m.variables_size();
    FillDomainInProto(Domain(0, horizon), m.add_variables());
  }
  for (int s = 0; s < n; ++s) {
    slot_starts[s] = m.variables_size();
    FillDomainInProto(Domain(0, horizon), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, horizon + 10), m.add_variables());

  std::vector<std::vector<int>> x(n, std::vector<int>(n));
  for (int j = 0; j < n; ++j) {
    ConstraintProto* row = m.add_constraints();
    for (int s = 0; s < n; ++s) {
      x[j][s] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      row->mutable_exactly_one()->add_literals(x[j][s]);
      ConstraintProto* link = m.add_constraints();
      link->add_enforcement_literal(x[j][s]);
      link->mutable_linear()->add_vars(job_starts[j]);
      link->mutable_linear()->add_vars(slot_starts[s]);
      link->mutable_linear()->add_coeffs(1);
      link->mutable_linear()->add_coeffs(-1);
      link->mutable_linear()->add_domain(0);
      link->mutable_linear()->add_domain(0);
    }
    ConstraintProto* mk = m.add_constraints();
    mk->mutable_linear()->add_vars(makespan);
    mk->mutable_linear()->add_vars(job_starts[j]);
    mk->mutable_linear()->add_coeffs(1);
    mk->mutable_linear()->add_coeffs(-1);
    mk->mutable_linear()->add_domain(durations[j]);
    mk->mutable_linear()->add_domain(horizon + 10);
  }
  for (int s = 0; s < n; ++s) {
    ConstraintProto* col = m.add_constraints();
    for (int j = 0; j < n; ++j) {
      col->mutable_at_most_one()->add_literals(x[j][s]);
    }
    if (s + 1 < n) {
      ConstraintProto* chain = m.add_constraints();
      chain->mutable_linear()->add_vars(slot_starts[s]);
      chain->mutable_linear()->add_vars(slot_starts[s + 1]);
      chain->mutable_linear()->add_coeffs(1);
      chain->mutable_linear()->add_coeffs(-1);
      for (int j = 0; j < n; ++j) {
        chain->mutable_linear()->add_vars(x[j][s]);
        chain->mutable_linear()->add_coeffs(durations[j]);
      }
      chain->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      chain->mutable_linear()->add_domain(0);
    }
  }
  m.mutable_objective()->add_vars(makespan);
  m.mutable_objective()->add_coeffs(1);
  ASSERT_EQ(ValidateCpModel(m), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(m);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
  for (const ConstraintProto& ct : direct.constraints()) {
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kExactlyOne);
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kAtMostOne);
  }

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 25.0);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectNoOverlapConstraintsTest, DetectAllDiffFromBipartiteAssignment) {
  // Part 1: Linear value-assignment `P_i = c0 + sum_k (v_k - c0) * x[i, k]`
  // over rectangular 4 x 5 bipartite assignment -> kAllDiff(P_0..P_3).
  {
    CpModelProto m;
    const int n_items = 4;
    const int n_vals = 5;
    const std::vector<int64_t> values = {10, 15, 22, 30, 35};
    std::vector<int> p_vars(n_items);
    for (int i = 0; i < n_items; ++i) {
      p_vars[i] = m.variables_size();
      FillDomainInProto(Domain(10, 40), m.add_variables());
    }
    std::vector<std::vector<int>> x(n_items, std::vector<int>(n_vals));
    for (int i = 0; i < n_items; ++i) {
      ConstraintProto* row = m.add_constraints();
      ConstraintProto* val_eq = m.add_constraints();
      val_eq->mutable_linear()->add_vars(p_vars[i]);
      val_eq->mutable_linear()->add_coeffs(-1);
      val_eq->mutable_linear()->add_domain(0);
      val_eq->mutable_linear()->add_domain(0);
      for (int k = 0; k < n_vals; ++k) {
        x[i][k] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        row->mutable_exactly_one()->add_literals(x[i][k]);
        val_eq->mutable_linear()->add_vars(x[i][k]);
        val_eq->mutable_linear()->add_coeffs(values[k]);
      }
      // Shift one row with c0 = 10 on LHS and (v_k - 10) on RHS.
      if (i == 0) {
        val_eq->mutable_linear()->set_domain(0, -values[0]);
        val_eq->mutable_linear()->set_domain(1, -values[0]);
        for (int k = 0; k < n_vals; ++k) {
          val_eq->mutable_linear()->set_coeffs(1 + k, values[k] - values[0]);
        }
      }
    }
    for (int k = 0; k < n_vals; ++k) {
      ConstraintProto* col = m.add_constraints();
      for (int i = 0; i < n_items; ++i) {
        col->mutable_at_most_one()->add_literals(x[i][k]);
      }
    }
    for (int i = 0; i < n_items; ++i) {
      m.mutable_objective()->add_vars(p_vars[i]);
      m.mutable_objective()->add_coeffs(1);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountAllDiffConstraints(direct), 1);

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(opt_resp.objective_value(), 77.0);  // 10 + 15 + 22 + 30.
    EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
  }

  // Part 2: Enforced equality form `[x[i, k]] => P_i == v_k` over 4 x 4
  // square matrix.
  {
    CpModelProto m;
    const int n = 4;
    const std::vector<int64_t> values = {3, 7, 11, 17};
    std::vector<int> p_vars(n);
    for (int i = 0; i < n; ++i) {
      p_vars[i] = m.variables_size();
      FillDomainInProto(Domain(0, 20), m.add_variables());
    }
    std::vector<std::vector<int>> x(n, std::vector<int>(n));
    for (int i = 0; i < n; ++i) {
      ConstraintProto* row = m.add_constraints();
      for (int k = 0; k < n; ++k) {
        x[i][k] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        row->mutable_exactly_one()->add_literals(x[i][k]);
        ConstraintProto* eq = m.add_constraints();
        eq->add_enforcement_literal(x[i][k]);
        eq->mutable_linear()->add_vars(p_vars[i]);
        eq->mutable_linear()->add_coeffs(1);
        eq->mutable_linear()->add_domain(values[k]);
        eq->mutable_linear()->add_domain(values[k]);
      }
    }
    for (int k = 0; k < n; ++k) {
      ConstraintProto* col = m.add_constraints();
      for (int i = 0; i < n; ++i) {
        col->mutable_linear()->add_vars(x[i][k]);
        col->mutable_linear()->add_coeffs(1);
      }
      col->mutable_linear()->add_domain(1);
      col->mutable_linear()->add_domain(1);
    }
    for (int i = 0; i < n; ++i) {
      m.mutable_objective()->add_vars(p_vars[i]);
      m.mutable_objective()->add_coeffs(i + 1);
    }
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountAllDiffConstraints(direct), 1);

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse opt_resp = Solve(m);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
  }
}

TEST(DetectNoOverlapConstraintsTest, NegativeControlsPositionalAndAssignment) {
  // 1. Positional matrix without slot chain monotonicity -> 0 no_overlap.
  {
    CpModelProto m;
    std::vector<int> starts(3);
    for (int s = 0; s < 3; ++s) {
      starts[s] = m.variables_size();
      FillDomainInProto(Domain(0, 50), m.add_variables());
    }
    std::vector<std::vector<int>> x(3, std::vector<int>(3));
    for (int j = 0; j < 3; ++j) {
      ConstraintProto* row = m.add_constraints();
      for (int s = 0; s < 3; ++s) {
        x[j][s] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        row->mutable_exactly_one()->add_literals(x[j][s]);
      }
    }
    for (int s = 0; s < 3; ++s) {
      ConstraintProto* col = m.add_constraints();
      for (int j = 0; j < 3; ++j)
        col->mutable_exactly_one()->add_literals(x[j][s]);
    }
    // Missing S_{s} + ... <= S_{s+1} chain links.
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 0);
  }

  // 2. Value assignment missing column at_most_one -> P_i can take duplicates,
  // MUST NOT emit kAllDiff!
  {
    CpModelProto m;
    const std::vector<int64_t> values = {1, 2, 3};
    std::vector<int> p(3);
    for (int i = 0; i < 3; ++i) {
      p[i] = m.variables_size();
      FillDomainInProto(Domain(1, 3), m.add_variables());
    }
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* row = m.add_constraints();
      ConstraintProto* eq = m.add_constraints();
      eq->mutable_linear()->add_vars(p[i]);
      eq->mutable_linear()->add_coeffs(-1);
      eq->mutable_linear()->add_domain(0);
      eq->mutable_linear()->add_domain(0);
      for (int k = 0; k < 3; ++k) {
        const int x = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        row->mutable_exactly_one()->add_literals(x);
        eq->mutable_linear()->add_vars(x);
        eq->mutable_linear()->add_coeffs(values[k]);
      }
    }
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountAllDiffConstraints(direct), 0);
  }

  // 3. Several value rows channeled by the SAME `exactly_one` (e.g. the mode
  // literals of one MRCPSP task defining both its duration and its resource
  // usage): equal values are encoded by the same literal, which is not
  // mutually exclusive with itself. `P_0 == P_1 == P_2` is feasible, so this
  // MUST NOT emit kAllDiff (regression: wrongly proved INFEASIBLE).
  {
    CpModelProto m;
    const std::vector<int64_t> values = {1, 2, 3};
    std::vector<int> p(3);
    for (int i = 0; i < 3; ++i) {
      p[i] = m.variables_size();
      FillDomainInProto(Domain(1, 3), m.add_variables());
    }
    std::vector<int> x(3);
    ConstraintProto* modes = m.add_constraints();
    for (int k = 0; k < 3; ++k) {
      x[k] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      modes->mutable_exactly_one()->add_literals(x[k]);
    }
    for (int i = 0; i < 3; ++i) {
      ConstraintProto* eq = m.add_constraints();
      eq->mutable_linear()->add_vars(p[i]);
      eq->mutable_linear()->add_coeffs(-1);
      eq->mutable_linear()->add_domain(0);
      eq->mutable_linear()->add_domain(0);
      for (int k = 0; k < 3; ++k) {
        eq->mutable_linear()->add_vars(x[k]);
        eq->mutable_linear()->add_coeffs(values[k]);
      }
    }
    // Two unrelated `exactly_one` so that the pass does not bail out early.
    for (int e = 0; e < 2; ++e) {
      ConstraintProto* other = m.add_constraints();
      for (int k = 0; k < 2; ++k) {
        other->mutable_exactly_one()->add_literals(m.variables_size());
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountAllDiffConstraints(direct), 0);
    const CpSolverResponse resp = Solve(m);
    EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
  }
}

TEST(DetectNoOverlapConstraintsTest, RandomizedPositionalAndAssignmentFuzzer) {
  std::mt19937 rng(20261213);
  for (int trial = 0; trial < 20; ++trial) {
    CpModelProto m;
    const bool is_assignment = (trial % 2 == 0);
    const int n_rows = 3 + (trial % 3);
    const int n_cols =
        is_assignment ? (n_rows + (trial % 2)) : n_rows;  // Test m <= n.
    std::vector<std::vector<int>> x(n_rows, std::vector<int>(n_cols));
    for (int i = 0; i < n_rows; ++i) {
      for (int k = 0; k < n_cols; ++k) {
        x[i][k] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int i = 0; i < n_rows; ++i) {
      ConstraintProto* row = m.add_constraints();
      if (trial % 4 == 0) {
        row->mutable_exactly_one();
        for (int k = 0; k < n_cols; ++k)
          row->mutable_exactly_one()->add_literals(x[i][k]);
      } else {
        for (int k = 0; k < n_cols; ++k) {
          row->mutable_linear()->add_vars(x[i][k]);
          row->mutable_linear()->add_coeffs(1);
        }
        row->mutable_linear()->add_domain(1);
        row->mutable_linear()->add_domain(1);
      }
    }
    for (int k = 0; k < n_cols; ++k) {
      ConstraintProto* col = m.add_constraints();
      if (!is_assignment && n_rows == n_cols && trial % 3 == 0) {
        col->mutable_exactly_one();
        for (int i = 0; i < n_rows; ++i) {
          col->mutable_exactly_one()->add_literals(x[i][k]);
        }
      } else if (trial % 3 == 1) {
        // Negated linear form `-sum x >= -1`.
        for (int i = 0; i < n_rows; ++i) {
          col->mutable_linear()->add_vars(x[i][k]);
          col->mutable_linear()->add_coeffs(-1);
        }
        col->mutable_linear()->add_domain(-1);
        col->mutable_linear()->add_domain(std::numeric_limits<int64_t>::max());
      } else {
        for (int i = 0; i < n_rows; ++i) {
          col->mutable_at_most_one()->add_literals(x[i][k]);
        }
      }
    }

    if (is_assignment) {
      std::vector<int> p_vars(n_rows);
      for (int i = 0; i < n_rows; ++i) {
        p_vars[i] = m.variables_size();
        FillDomainInProto(Domain(-10, 40), m.add_variables());
      }
      int64_t base_v = -3;
      std::vector<int64_t> values(n_cols);
      for (int k = 0; k < n_cols; ++k) {
        base_v += std::uniform_int_distribution<int64_t>(2, 6)(rng);
        values[k] = base_v;
      }
      std::shuffle(values.begin(), values.end(), rng);
      for (int i = 0; i < n_rows; ++i) {
        const int64_t c0 = std::uniform_int_distribution<int64_t>(-5, 5)(rng);
        ConstraintProto* eq = m.add_constraints();
        eq->mutable_linear()->add_vars(p_vars[i]);
        eq->mutable_linear()->add_coeffs(-1);
        eq->mutable_linear()->add_domain(-c0);
        eq->mutable_linear()->add_domain(-c0);
        for (int k = 0; k < n_cols; ++k) {
          eq->mutable_linear()->add_vars(x[i][k]);
          eq->mutable_linear()->add_coeffs(values[k] - c0);
        }
        m.mutable_objective()->add_vars(p_vars[i]);
        m.mutable_objective()->add_coeffs(i + 1);
      }
      ASSERT_EQ(ValidateCpModel(m), "");
      EXPECT_GE(CountAllDiffConstraints(RunDetectNoOverlapOnly(m)), 1);
    } else {
      const bool unit_durs = (trial % 4 == 3);
      std::vector<int64_t> durs(n_rows);
      for (int j = 0; j < n_rows; ++j) {
        durs[j] =
            unit_durs ? 1 : std::uniform_int_distribution<int64_t>(2, 8)(rng);
      }
      std::vector<int> starts(n_rows);
      std::vector<int> job_starts(n_rows);
      for (int s = 0; s < n_rows; ++s) {
        starts[s] = m.variables_size();
        FillDomainInProto(Domain(0, 60), m.add_variables());
      }
      for (int j = 0; j < n_rows; ++j) {
        job_starts[j] = m.variables_size();
        FillDomainInProto(Domain(0, 60), m.add_variables());
        for (int s = 0; s < n_rows; ++s) {
          ConstraintProto* link = m.add_constraints();
          link->add_enforcement_literal(x[j][s]);
          link->mutable_linear()->add_vars(job_starts[j]);
          link->mutable_linear()->add_vars(starts[s]);
          link->mutable_linear()->add_coeffs(1);
          link->mutable_linear()->add_coeffs(-1);
          link->mutable_linear()->add_domain(0);
          link->mutable_linear()->add_domain(0);
        }
      }
      const int makespan = m.variables_size();
      FillDomainInProto(Domain(0, 60), m.add_variables());
      for (int s = 0; s < n_rows; ++s) {
        ConstraintProto* chain = m.add_constraints();
        chain->mutable_linear()->add_vars(starts[s]);
        chain->mutable_linear()->add_vars(s + 1 < n_rows ? starts[s + 1]
                                                         : makespan);
        chain->mutable_linear()->add_coeffs(1);
        chain->mutable_linear()->add_coeffs(-1);
        for (int j = 0; j < n_rows; ++j) {
          chain->mutable_linear()->add_vars(x[j][s]);
          chain->mutable_linear()->add_coeffs(durs[j]);
        }
        chain->mutable_linear()->add_domain(
            std::numeric_limits<int64_t>::min());
        chain->mutable_linear()->add_domain(0);
      }
      m.mutable_objective()->add_vars(makespan);
      m.mutable_objective()->add_coeffs(1);
      ASSERT_EQ(ValidateCpModel(m), "");
      const CpModelProto direct = RunDetectNoOverlapOnly(m);
      if (unit_durs) {
        EXPECT_GE(CountAllDiffConstraints(direct), 1);
      } else {
        EXPECT_GE(CountNoOverlapConstraints(direct), 1);
      }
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

TEST(DetectNoOverlapConstraintsTest, RemovesCoveredGuardedFjsspDisjunctions) {
  // 1. Positive case: 3 optional tasks + 1 mandatory task on a shared machine
  // with both 3-literal (`[g1, g2, ord]`) and 2-literal (`[g1, ord]`) big-M
  // disjunctions. Also check postsolve and optimality parity with probing=0.
  {
    CpModelProto m;
    // Start variables s0, s1, s2, s3 in [0, 30].
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 30), m.add_variables());
    }
    // Machine assignment Booleans m0, m1, m2 (vars 4, 5, 6); s3 is mandatory.
    const int m0 = 4;
    const int m1 = 5;
    const int m2 = 6;
    for (int i = 0; i < 3; ++i) {
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
    // Add an extra dummy alternative so each m_k is optional (`sum >= 1` via
    // an unconstrained dummy alt variable).
    const int alt_dummy = 7;
    FillDomainInProto(Domain(0, 1), m.add_variables());
    for (const int mk : {m0, m1, m2}) {
      ConstraintProto* eo = m.add_constraints();
      eo->mutable_bool_or()->add_literals(mk);
      eo->mutable_bool_or()->add_literals(alt_dummy);
    }

    const std::vector<int> presences = {m0, m1, m2, -1};
    const std::vector<int64_t> durs = {4, 5, 3, 2};
    std::vector<int> ord_vars;
    for (int i = 0; i < 4; ++i) {
      for (int j = i + 1; j < 4; ++j) {
        const int ord = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        ord_vars.push_back(ord);

        ConstraintProto* fwd = m.add_constraints();
        if (presences[i] >= 0) fwd->add_enforcement_literal(presences[i]);
        if (presences[j] >= 0) fwd->add_enforcement_literal(presences[j]);
        fwd->add_enforcement_literal(ord);
        fwd->mutable_linear()->add_vars(i);
        fwd->mutable_linear()->add_vars(j);
        fwd->mutable_linear()->add_coeffs(1);
        fwd->mutable_linear()->add_coeffs(-1);
        fwd->mutable_linear()->add_domain(-30);
        fwd->mutable_linear()->add_domain(-durs[i]);

        ConstraintProto* rev = m.add_constraints();
        if (presences[i] >= 0) rev->add_enforcement_literal(presences[i]);
        if (presences[j] >= 0) rev->add_enforcement_literal(presences[j]);
        rev->add_enforcement_literal(NegatedRef(ord));
        rev->mutable_linear()->add_vars(j);
        rev->mutable_linear()->add_vars(i);
        rev->mutable_linear()->add_coeffs(1);
        rev->mutable_linear()->add_coeffs(-1);
        rev->mutable_linear()->add_domain(-30);
        rev->mutable_linear()->add_domain(-durs[j]);
      }
    }
    const int makespan = m.variables_size();
    FillDomainInProto(Domain(0, 40), m.add_variables());
    m.mutable_objective()->add_vars(makespan);
    m.mutable_objective()->add_coeffs(1);
    for (int i = 0; i < 4; ++i) {
      ConstraintProto* c_end = m.add_constraints();
      if (presences[i] >= 0) c_end->add_enforcement_literal(presences[i]);
      c_end->mutable_linear()->add_vars(i);
      c_end->mutable_linear()->add_vars(makespan);
      c_end->mutable_linear()->add_coeffs(1);
      c_end->mutable_linear()->add_coeffs(-1);
      c_end->mutable_linear()->add_domain(-40);
      c_end->mutable_linear()->add_domain(-durs[i]);
    }
    // Force alt_dummy == 0 in a feasible optimum where tasks take m0, m1, m2 by
    // penalizing alt_dummy in the objective with coefficient 100.
    m.mutable_objective()->add_vars(alt_dummy);
    m.mutable_objective()->add_coeffs(100);
    ASSERT_EQ(ValidateCpModel(m), "");

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kLinear) {
        EXPECT_LE(ct.enforcement_literal_size(), 1);
        // No linear constraint should reference any ordering Boolean.
        for (const int enf : ct.enforcement_literal()) {
          EXPECT_EQ(
              std::find(ord_vars.begin(), ord_vars.end(), PositiveRef(enf)),
              ord_vars.end());
        }
      }
    }

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref = SolveWithParameters(m, no_presolve);
    const CpSolverResponse opt = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref.objective_value(), opt.objective_value());
    EXPECT_EQ(opt.objective_value(), 14.0);
    EXPECT_TRUE(SolutionIsFeasible(m, opt.solution()));
  }

  // 2. Outer bound preservation when `[g1, g2, ord]` enforces a tighter max
  // difference (`s0 - s1 >= 5` or `s0 - s1 <= -4`, with `s0 - s1 <= 15 < 30`)
  // while keeping `[g1, g2] => s0 - s1 <= 15`.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i)
      FillDomainInProto(Domain(0, 30), m.add_variables());
    const int g0 = 3;
    const int g1 = 4;
    const int g2 = 5;
    for (int i = 0; i < 3; ++i)
      FillDomainInProto(Domain(0, 1), m.add_variables());
    const int ord01 = 6;
    const int ord02 = 7;
    const int ord12 = 8;
    for (int i = 0; i < 3; ++i)
      FillDomainInProto(Domain(0, 1), m.add_variables());

    const auto add_pair = [&](int u, int v, int eu, int ev, int ord, int64_t du,
                              int64_t dv, int64_t tight_ub) {
      ConstraintProto* fwd = m.add_constraints();
      fwd->add_enforcement_literal(eu);
      fwd->add_enforcement_literal(ev);
      fwd->add_enforcement_literal(ord);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(v);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-30);
      fwd->mutable_linear()->add_domain(-du);

      ConstraintProto* rev = m.add_constraints();
      rev->add_enforcement_literal(eu);
      rev->add_enforcement_literal(ev);
      rev->add_enforcement_literal(NegatedRef(ord));
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_vars(v);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(dv);
      rev->mutable_linear()->add_domain(tight_ub);
    };
    add_pair(0, 1, g0, g1, ord01, 4, 5, 15);
    add_pair(0, 2, g0, g2, ord02, 4, 3, 30);
    add_pair(1, 2, g1, g2, ord12, 5, 3, 30);

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
    bool found_guarded_outer_box = false;
    for (const ConstraintProto& ct : direct.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kLinear) continue;
      for (const int enf : ct.enforcement_literal()) {
        EXPECT_NE(PositiveRef(enf), ord01);
        EXPECT_NE(PositiveRef(enf), ord02);
        EXPECT_NE(PositiveRef(enf), ord12);
      }
      if (ct.enforcement_literal_size() == 2 &&
          ct.linear().domain_size() == 2 && ct.linear().domain(1) == 15) {
        found_guarded_outer_box = true;
      }
    }
    EXPECT_TRUE(found_guarded_outer_box);
  }

  // 3. Negative controls:
  // (a) Mixed guard sets on the same `ord` Boolean (`[g0, g1, ord]` and
  // `[g0, g2, ~ord]`) must NOT eliminate `ord`.
  // (b) Guard `G` missing one interval's presence literal must NOT eliminate.
  {
    CpModelProto m;
    for (int i = 0; i < 3; ++i)
      FillDomainInProto(Domain(0, 30), m.add_variables());
    const int g0 = 3;
    const int g1 = 4;
    const int g2 = 5;
    for (int i = 0; i < 3; ++i)
      FillDomainInProto(Domain(0, 1), m.add_variables());
    const int ord01 = 6;
    const int ord02 = 7;
    const int ord12 = 8;
    const int ord_mixed = 9;
    for (int i = 0; i < 4; ++i)
      FillDomainInProto(Domain(0, 1), m.add_variables());

    const auto add_disj = [&](int u, int v, std::vector<int> e_f,
                              std::vector<int> e_r, int64_t du, int64_t dv) {
      ConstraintProto* fwd = m.add_constraints();
      for (const int e : e_f) fwd->add_enforcement_literal(e);
      fwd->mutable_linear()->add_vars(u);
      fwd->mutable_linear()->add_vars(v);
      fwd->mutable_linear()->add_coeffs(1);
      fwd->mutable_linear()->add_coeffs(-1);
      fwd->mutable_linear()->add_domain(-30);
      fwd->mutable_linear()->add_domain(-du);

      ConstraintProto* rev = m.add_constraints();
      for (const int e : e_r) rev->add_enforcement_literal(e);
      rev->mutable_linear()->add_vars(v);
      rev->mutable_linear()->add_vars(u);
      rev->mutable_linear()->add_coeffs(1);
      rev->mutable_linear()->add_coeffs(-1);
      rev->mutable_linear()->add_domain(-30);
      rev->mutable_linear()->add_domain(-dv);
    };
    add_disj(0, 1, {g0, g1, ord01}, {g0, g1, NegatedRef(ord01)}, 4, 5);
    add_disj(0, 2, {g0, g2, ord02}, {g0, g2, NegatedRef(ord02)}, 4, 3);
    add_disj(1, 2, {g1, g2, ord12}, {g1, g2, NegatedRef(ord12)}, 5, 3);
    // Extra constraints reusing `ord_mixed` across mismatched guards.
    add_disj(0, 1, {g0, g1, ord_mixed}, {g0, g2, NegatedRef(ord_mixed)}, 2, 2);

    const CpModelProto direct = RunDetectNoOverlapOnly(m);
    bool ord_mixed_still_used = false;
    for (const ConstraintProto& ct : direct.constraints()) {
      for (const int enf : ct.enforcement_literal()) {
        if (PositiveRef(enf) == ord_mixed) ord_mixed_still_used = true;
      }
    }
    EXPECT_TRUE(ord_mixed_still_used);
  }
}

TEST(DetectNoOverlapConstraintsTest, RespectsConvertEncodedConstraintsFlag) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 3 ]
        coeffs: [ 1, -1, 25 ]
        domain: [ -25, 20 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 0, 3 ]
        coeffs: [ 1, -1, -25 ]
        domain: [ -25, -5 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 4 ]
        coeffs: [ 1, -1, 25 ]
        domain: [ -25, 20 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 0, 4 ]
        coeffs: [ 1, -1, -25 ]
        domain: [ -25, -5 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 5 ]
        coeffs: [ 1, -1, 25 ]
        domain: [ -25, 20 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 1, 5 ]
        coeffs: [ 1, -1, -25 ]
        domain: [ -25, -5 ]
      }
    }
  )pb");
  SatParameters disabled;
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto skipped = PresolveForTest(model, disabled);
  EXPECT_EQ(CountNoOverlapConstraints(skipped), 0);

  const CpModelProto converted = PresolveForTest(model);
  EXPECT_EQ(CountNoOverlapConstraints(converted), 1);
}

TEST(DetectNoOverlapConstraintsTest, RandomizedDisjunctiveAndPositionalFuzzer) {
  std::mt19937 rng(20260405);
  for (int trial = 0; trial < 40; ++trial) {
    const int mode = trial % 5;
    const int n = std::uniform_int_distribution<int>(3, 6)(rng);
    CpModelProto model;
    if (mode == 4) {
      // Positional unit assignment encoding -> all_diff.
      std::vector<int> pos_vars(n);
      for (int i = 0; i < n; ++i) {
        pos_vars[i] = model.variables_size();
        FillDomainInProto(Domain(0, n - 1), model.add_variables());
      }
      for (int i = 0; i < n; ++i) {
        for (int p = 0; p < n; ++p) {
          const int b = model.variables_size();
          FillDomainInProto(Domain(0, 1), model.add_variables());
          // b == 1 <=> pos_vars[i] == p
          auto* eq = model.add_constraints();
          eq->add_enforcement_literal(b);
          eq->mutable_linear()->add_vars(pos_vars[i]);
          eq->mutable_linear()->add_coeffs(1);
          eq->mutable_linear()->add_domain(p);
          eq->mutable_linear()->add_domain(p);
          auto* neq = model.add_constraints();
          neq->add_enforcement_literal(NegatedRef(b));
          neq->mutable_linear()->add_vars(pos_vars[i]);
          neq->mutable_linear()->add_coeffs(1);
          neq->mutable_linear()->add_domain(kint64min);
          neq->mutable_linear()->add_domain(p - 1);
          neq->mutable_linear()->add_domain(p + 1);
          neq->mutable_linear()->add_domain(kint64max);
          if (p == 0 || i == 0) {
            // Keep objective nontrivial.
            model.mutable_objective()->add_vars(pos_vars[i]);
            model.mutable_objective()->add_coeffs(i + 1);
          }
        }
      }
      // At least one item per position & each item assigned to one position.
      for (int i = 0; i < n; ++i) {
        auto* exactly_one = model.add_constraints()->mutable_exactly_one();
        for (int p = 0; p < n; ++p) {
          exactly_one->add_literals(n + i * n + p);
        }
      }
      for (int p = 0; p < n; ++p) {
        auto* amo = model.add_constraints()->mutable_at_most_one();
        for (int i = 0; i < n; ++i) {
          amo->add_literals(n + i * n + p);
        }
      }
    } else if (mode == 3) {
      // Equal-duration |u_i - u_j| >= d holes -> no_overlap.
      const int64_t d = std::uniform_int_distribution<int64_t>(2, 6)(rng);
      const int64_t horizon = d * n + 6;
      for (int i = 0; i < n; ++i) {
        FillDomainInProto(Domain(0, horizon), model.add_variables());
        model.mutable_objective()->add_vars(i);
        model.mutable_objective()->add_coeffs(1);
      }
      for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
          if (std::uniform_int_distribution<int>(0, 99)(rng) < 15) continue;
          auto* lin = model.add_constraints()->mutable_linear();
          lin->add_vars(i);
          lin->add_coeffs(1);
          lin->add_vars(j);
          lin->add_coeffs(-1);
          lin->add_domain(kint64min);
          lin->add_domain(-d);
          lin->add_domain(d);
          lin->add_domain(kint64max);
        }
      }
    } else {
      // Shifted / multi-bool / completion-projected / optional-presence big-M.
      std::vector<int64_t> durs(n);
      std::vector<int64_t> shifts(n, 0);
      int64_t sum_d = 0;
      for (int i = 0; i < n; ++i) {
        durs[i] = std::uniform_int_distribution<int64_t>(1, 7)(rng);
        if (mode == 1) {
          shifts[i] = std::uniform_int_distribution<int64_t>(0, 3)(rng);
        }
        sum_d += durs[i] + shifts[i];
      }
      const int64_t horizon = sum_d + 6;
      std::vector<int> start_vars(n);
      std::vector<int> comp_vars(n);
      std::vector<int> pres_lits(n, -1);
      for (int i = 0; i < n; ++i) {
        start_vars[i] = model.variables_size();
        FillDomainInProto(Domain(0, horizon), model.add_variables());
        comp_vars[i] = start_vars[i];
        model.mutable_objective()->add_vars(start_vars[i]);
        model.mutable_objective()->add_coeffs(1);
      }
      if (mode == 2) {
        // Project completion variables c_i = s_i + d_i (or s_i + d_i <= c_i).
        for (int i = 0; i < n; ++i) {
          comp_vars[i] = model.variables_size();
          FillDomainInProto(Domain(durs[i], horizon + durs[i]),
                            model.add_variables());
          auto* lin = model.add_constraints()->mutable_linear();
          lin->add_vars(start_vars[i]);
          lin->add_coeffs(1);
          lin->add_vars(comp_vars[i]);
          lin->add_coeffs(-1);
          lin->add_domain(kint64min);
          lin->add_domain(-durs[i]);
        }
      }
      for (int i = 0; i < n; ++i) {
        if (mode == 1 && i < 2) {
          pres_lits[i] = model.variables_size();
          FillDomainInProto(Domain(0, 1), model.add_variables());
        }
      }
      const int64_t big_m = horizon + 20;
      for (int i = 0; i < n; ++i) {
        for (int j = i + 1; j < n; ++j) {
          const int b = model.variables_size();
          FillDomainInProto(Domain(0, 1), model.add_variables());
          const int64_t gap_ij = (mode == 2) ? 0 : durs[i];
          const int64_t gap_ji = (mode == 2) ? 0 : durs[j];
          auto* c1 = model.add_constraints();
          c1->mutable_linear()->add_vars(comp_vars[i]);
          c1->mutable_linear()->add_coeffs(1);
          c1->mutable_linear()->add_vars(start_vars[j]);
          c1->mutable_linear()->add_coeffs(-1);
          c1->mutable_linear()->add_vars(b);
          c1->mutable_linear()->add_coeffs(big_m);
          c1->mutable_linear()->add_domain(kint64min);
          c1->mutable_linear()->add_domain(big_m - gap_ij - shifts[i]);

          auto* c2 = model.add_constraints();
          c2->mutable_linear()->add_vars(comp_vars[j]);
          c2->mutable_linear()->add_coeffs(1);
          c2->mutable_linear()->add_vars(start_vars[i]);
          c2->mutable_linear()->add_coeffs(-1);
          c2->mutable_linear()->add_vars(b);
          c2->mutable_linear()->add_coeffs(-big_m);
          c2->mutable_linear()->add_domain(kint64min);
          c2->mutable_linear()->add_domain(-gap_ji - shifts[j]);

          if (pres_lits[i] >= 0 && pres_lits[j] >= 0) {
            auto* cl = model.add_constraints()->mutable_bool_or();
            cl->add_literals(NegatedRef(pres_lits[i]));
            cl->add_literals(b);
            cl->add_literals(NegatedRef(b));
          }
        }
      }
      // Random extra noise linear constraint.
      auto* noise = model.add_constraints()->mutable_linear();
      noise->add_vars(start_vars[0]);
      noise->add_coeffs(1);
      noise->add_domain(0);
      noise->add_domain(horizon);
    }

    const CpModelProto presolved = PresolveForTest(model);
    EXPECT_EQ(ValidateCpModel(presolved), "");
    const CpSolverResponse orig_resp = Solve(model);
    const CpSolverResponse pres_resp = Solve(presolved);
    EXPECT_EQ(orig_resp.status(), pres_resp.status());
    if (orig_resp.status() == CpSolverStatus::OPTIMAL) {
      EXPECT_NEAR(orig_resp.objective_value(), pres_resp.objective_value(),
                  1e-6);
    }
  }
}

// Emitted all_diff constraints as sorted variable lists, in emission order.
std::vector<std::vector<int>> EmittedAllDiffVars(const CpModelProto& model) {
  std::vector<std::vector<int>> result;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kAllDiff) continue;
    std::vector<int> vars;
    for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
      vars.push_back(expr.vars(0));
    }
    std::sort(vars.begin(), vars.end());
    result.push_back(std::move(vars));
  }
  return result;
}

// Regression: the assignment-matrix rows (`[lit] => P_r == val` grouped per
// `P_r`) used to be scanned in `flat_hash_map` iteration order, which varies
// between hash tables. That order numbers the rows, hence fixes the cliques
// picked by the greedy clique finder. On the row graph `K_5 \ {(0, 3), (1,
// 4)}` (4 maximal triangles, only 3 of which are emitted) the emitted all_diff
// constraints must not depend on it.
TEST(DetectNoOverlapConstraintsTest, AssignmentAllDiffCliquesAreDeterministic) {
  // One value per edge of `K_5 \ {(0, 3), (1, 4)}`, shared by its two rows.
  const std::vector<std::pair<int, int>> edges = {
      {0, 1}, {0, 2}, {0, 4}, {1, 2}, {1, 3}, {2, 3}, {2, 4}, {3, 4}};
  const int num_rows = 5;
  CpModelProto m;
  std::vector<int> p(num_rows);
  for (int r = 0; r < num_rows; ++r) {
    p[r] = m.variables_size();
    FillDomainInProto(Domain(0, 10), m.add_variables());
  }
  std::vector<std::vector<int>> row_lits(num_rows);
  for (int value = 0; value < edges.size(); ++value) {
    std::vector<int> column;
    for (const int r : {edges[value].first, edges[value].second}) {
      const int lit = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      row_lits[r].push_back(lit);
      column.push_back(lit);
      // lit => P_r == value.
      ConstraintProto* ct = m.add_constraints();
      ct->add_enforcement_literal(lit);
      ct->mutable_linear()->add_vars(p[r]);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_domain(value);
      ct->mutable_linear()->add_domain(value);
    }
    ConstraintProto* amo = m.add_constraints();
    for (const int lit : column) amo->mutable_at_most_one()->add_literals(lit);
  }
  for (int r = 0; r < num_rows; ++r) {
    ConstraintProto* exo = m.add_constraints();
    for (const int lit : row_lits[r]) {
      exo->mutable_exactly_one()->add_literals(lit);
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  const std::vector<std::vector<int>> first =
      EmittedAllDiffVars(RunDetectNoOverlapOnly(m));
  ASSERT_EQ(first.size(), 3);
  for (int run = 0; run < 30; ++run) {
    EXPECT_EQ(EmittedAllDiffVars(RunDetectNoOverlapOnly(m)), first)
        << "run " << run;
  }
}

// Same regression for the positional (Wagner) encoding: the jobs used to be
// collected in `flat_hash_map` iteration order (and the slot chains scanned in
// hash order), which numbers the jobs of the job graph `K_5 \ {(0, 3), (1,
// 4)}` and hence fixes the emitted no_overlap cliques.
TEST(DetectNoOverlapConstraintsTest,
     PositionalNoOverlapCliquesAreDeterministic) {
  const std::vector<std::pair<int, int>> edges = {
      {0, 1}, {0, 2}, {0, 4}, {1, 2}, {1, 3}, {2, 3}, {2, 4}, {3, 4}};
  CpModelProto m;
  const int n = 5;
  const std::vector<int64_t> durations = {5, 9, 4, 7, 3};
  std::vector<int> slot_starts(n);
  std::vector<int> job_starts(n);
  for (int s = 0; s < n; ++s) {
    slot_starts[s] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  for (int j = 0; j < n; ++j) {
    job_starts[j] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  const int makespan = m.variables_size();
  FillDomainInProto(Domain(0, 100), m.add_variables());
  std::vector<std::vector<int>> x(n, std::vector<int>(n));
  for (int j = 0; j < n; ++j) {
    ConstraintProto* row = m.add_constraints();
    for (int s = 0; s < n; ++s) {
      x[j][s] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
      row->mutable_exactly_one()->add_literals(x[j][s]);
      ConstraintProto* link = m.add_constraints();
      link->add_enforcement_literal(x[j][s]);
      link->mutable_linear()->add_vars(job_starts[j]);
      link->mutable_linear()->add_vars(slot_starts[s]);
      link->mutable_linear()->add_coeffs(1);
      link->mutable_linear()->add_coeffs(-1);
      link->mutable_linear()->add_domain(0);
      link->mutable_linear()->add_domain(0);
    }
  }
  for (int s = 0; s < n; ++s) {
    // Slot exclusivity only between the job pairs of `edges`.
    for (const auto& [a, b] : edges) {
      ConstraintProto* amo = m.add_constraints();
      amo->mutable_at_most_one()->add_literals(x[a][s]);
      amo->mutable_at_most_one()->add_literals(x[b][s]);
    }
    ConstraintProto* chain = m.add_constraints();
    chain->mutable_linear()->add_vars(slot_starts[s]);
    chain->mutable_linear()->add_vars(s + 1 < n ? slot_starts[s + 1]
                                                : makespan);
    chain->mutable_linear()->add_coeffs(1);
    chain->mutable_linear()->add_coeffs(-1);
    for (int j = 0; j < n; ++j) {
      chain->mutable_linear()->add_vars(x[j][s]);
      chain->mutable_linear()->add_coeffs(durations[j]);
    }
    chain->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
    chain->mutable_linear()->add_domain(0);
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  // Emitted no_overlap constraints as sorted start variable lists.
  const auto emitted_no_overlaps = [](const CpModelProto& model) {
    std::vector<std::vector<int>> result;
    for (const ConstraintProto& ct : model.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kNoOverlap) continue;
      std::vector<int> vars;
      for (const int itv : ct.no_overlap().intervals()) {
        vars.push_back(model.constraints(itv).interval().start().vars(0));
      }
      std::sort(vars.begin(), vars.end());
      result.push_back(std::move(vars));
    }
    return result;
  };
  const std::vector<std::vector<int>> first =
      emitted_no_overlaps(RunDetectNoOverlapOnly(m));
  ASSERT_GE(first.size(), 3);
  for (int run = 0; run < 30; ++run) {
    EXPECT_EQ(emitted_no_overlaps(RunDetectNoOverlapOnly(m)), first)
        << "run " << run;
  }
}

// ---------------------------------------------------------------------------
// Review test gaps: guards, blocked removals, folding, reverse 3-literal
// pairing, and coverage by a weaker existing constraint.
// ---------------------------------------------------------------------------

int CountVarOccurrences(const CpModelProto& model, int var) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (absl::c_linear_search(UsedVariables(ct), var)) ++count;
  }
  return count;
}

// Adds `[enfs] => x_a + lag <= x_b` and returns its constraint index.
int AddDiffRow(CpModelProto* model, absl::Span<const int> enfs, int a, int b,
               int64_t lag) {
  const int index = model->constraints_size();
  ConstraintProto* ct = model->add_constraints();
  for (const int enf : enfs) ct->add_enforcement_literal(enf);
  ct->mutable_linear()->add_vars(a);
  ct->mutable_linear()->add_vars(b);
  ct->mutable_linear()->add_coeffs(1);
  ct->mutable_linear()->add_coeffs(-1);
  ct->mutable_linear()->add_domain(-1000);
  ct->mutable_linear()->add_domain(-lag);
  return index;
}

// Adds the mandatory interval `[var, var + size)` and returns its constraint
// index.
int AddFixedSizeInterval(CpModelProto* model, int var, int64_t size) {
  const int index = model->constraints_size();
  ConstraintProto* ct = model->add_constraints();
  IntervalConstraintProto* itv = ct->mutable_interval();
  itv->mutable_start()->add_vars(var);
  itv->mutable_start()->add_coeffs(1);
  itv->mutable_size()->set_offset(size);
  itv->mutable_end()->add_vars(var);
  itv->mutable_end()->add_coeffs(1);
  itv->mutable_end()->set_offset(size);
  return index;
}

int AddBoolVar(CpModelProto* model) {
  const int var = model->variables_size();
  FillDomainInProto(Domain(0, 1), model->add_variables());
  return var;
}

// Three mandatory tasks `x_0, x_1, x_2 ∈ [0, 100]` with an existing
// `no_overlap` of intervals of size `size`.
CpModelProto ThreeTasksWithExistingNoOverlap(int64_t size) {
  CpModelProto model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 100), model.add_variables());
  }
  std::vector<int> intervals;
  for (int i = 0; i < 3; ++i) {
    intervals.push_back(AddFixedSizeInterval(&model, i, size));
  }
  ConstraintProto* no_overlap = model.add_constraints();
  for (const int itv : intervals) {
    no_overlap->mutable_no_overlap()->add_intervals(itv);
  }
  return model;
}

// Lemma 4(b) negative control: the 2-Boolean linear rows are guarded by `g`,
// so the clause `bool_or(b1, b2)` must be kept (the mapping rows
// `[b_i] => dom_i` would ignore `g`). Pins the explicit guard check in
// `TryRemoveCoveredTwoBoolClause()`.
TEST(DetectNoOverlapConstraintsTest, GuardedTwoBoolClauseIsKept) {
  CpModelProto model = ThreeTasksWithExistingNoOverlap(/*size=*/10);
  const int g = AddBoolVar(&model);
  const int b1 = AddBoolVar(&model);
  const int b2 = AddBoolVar(&model);
  AddDiffRow(&model, {g, b1}, 0, 1, 10);
  AddDiffRow(&model, {g, b2}, 1, 0, 10);
  BoolArgumentProto* clause = model.add_constraints()->mutable_bool_or();
  clause->add_literals(b1);
  clause->add_literals(b2);
  ASSERT_EQ(ValidateCpModel(model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(model);
  EXPECT_EQ(CountConstraintType(direct, ConstraintProto::kBoolOr), 1);
  EXPECT_EQ(CountVarOccurrences(direct, b1), 2);
  EXPECT_EQ(CountVarOccurrences(direct, b2), 2);
  EXPECT_EQ(CountVarOccurrences(direct, g), 2);
}

// Lemma 4(a): a covered big-M Boolean is removed, unless it is used by the
// assumptions or the objective.
TEST(DetectNoOverlapConstraintsTest,
     CoveredBigMBoolInAssumptionsOrObjectiveIsKept) {
  const auto build = [](int* b) {
    CpModelProto model = ThreeTasksWithExistingNoOverlap(/*size=*/10);
    *b = AddBoolVar(&model);
    AddDiffRow(&model, {*b}, 0, 1, 10);
    AddDiffRow(&model, {NegatedRef(*b)}, 1, 0, 10);
    return model;
  };
  int b = -1;
  {
    const CpModelProto model = build(&b);
    ASSERT_EQ(ValidateCpModel(model), "");
    EXPECT_EQ(CountVarOccurrences(RunDetectNoOverlapOnly(model), b), 0);
  }
  {
    CpModelProto model = build(&b);
    model.add_assumptions(b);
    ASSERT_EQ(ValidateCpModel(model), "");
    EXPECT_EQ(CountVarOccurrences(RunDetectNoOverlapOnly(model), b), 2);
  }
  {
    CpModelProto model = build(&b);
    model.mutable_objective()->add_vars(b);
    model.mutable_objective()->add_coeffs(1);
    ASSERT_EQ(ValidateCpModel(model), "");
    const CpModelProto direct = RunDetectNoOverlapOnly(model);
    EXPECT_EQ(CountVarOccurrences(direct, b), 2);
  }
}

// Returns the largest `no_overlap` size of `model`.
int MaxNoOverlapSize(const CpModelProto& model) {
  int max_size = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) {
      max_size = std::max(max_size, ct.no_overlap().intervals_size());
    }
  }
  return max_size;
}

// Lemma 1(1): `[l] => x_2 + 3 <= x_3` and `[~l] => x_2 + 5 <= x_3` fold into
// the unconditional `x_2 + 3 <= x_3`, which completes the 4-clique
// `{x_0, x_1, x_2, x_3}` (the other pairs are `b / ~b` disjunctions). Without
// the `[~l]` row there is no edge between `x_2` and `x_3`.
TEST(DetectNoOverlapConstraintsTest, ComplementaryFoldingCompletesClique) {
  const auto build = [](bool with_complement) {
    CpModelProto model;
    for (int i = 0; i < 4; ++i) {
      FillDomainInProto(Domain(0, 100), model.add_variables());
    }
    for (const auto [i, j] : std::vector<std::pair<int, int>>{
             {0, 1}, {0, 2}, {1, 2}, {0, 3}, {1, 3}}) {
      const int b = AddBoolVar(&model);
      AddDiffRow(&model, {b}, i, j, 10);
      AddDiffRow(&model, {NegatedRef(b)}, j, i, 10);
    }
    const int l = AddBoolVar(&model);
    AddDiffRow(&model, {l}, 2, 3, 3);
    if (with_complement) AddDiffRow(&model, {NegatedRef(l)}, 2, 3, 5);
    return model;
  };
  const CpModelProto folded = build(/*with_complement=*/true);
  ASSERT_EQ(ValidateCpModel(folded), "");
  EXPECT_EQ(MaxNoOverlapSize(RunDetectNoOverlapOnly(folded)), 4);

  const CpModelProto control = build(/*with_complement=*/false);
  ASSERT_EQ(ValidateCpModel(control), "");
  EXPECT_EQ(MaxNoOverlapSize(RunDetectNoOverlapOnly(control)), 3);
}

// Lemma 1(3), reverse direction: the backward 3-literal precedence
// `[l ∧ p_i ∧ p_j] => x_j + 10 <= x_i` pairs with the forward 1-literal
// `[~l] => x_i + 10 <= x_j` under guards `(p_i, p_j)` (only the backward pass
// `PairBackward3LitWithForward12()` finds it), giving an optional
// `no_overlap` over the 3 tasks.
TEST(DetectNoOverlapConstraintsTest, ThreeLiteralBackwardPairsWithOneLiteral) {
  CpModelProto model;
  for (int i = 0; i < 3; ++i) {
    FillDomainInProto(Domain(0, 100), model.add_variables());
  }
  std::vector<int> presence;
  for (int i = 0; i < 3; ++i) presence.push_back(AddBoolVar(&model));
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int l = AddBoolVar(&model);
      AddDiffRow(&model, {NegatedRef(l)}, i, j, 10);
      AddDiffRow(&model, {l, presence[i], presence[j]}, j, i, 10);
    }
  }
  ASSERT_EQ(ValidateCpModel(model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(model);
  ASSERT_EQ(CountNoOverlapConstraints(direct), 1);
  EXPECT_EQ(MaxNoOverlapSize(direct), 3);
  int num_optional_intervals = 0;
  for (const ConstraintProto& ct : direct.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kInterval &&
        ct.enforcement_literal_size() == 1) {
      ++num_optional_intervals;
    }
  }
  EXPECT_EQ(num_optional_intervals, 3);
}

// Documents a missed strengthening: `NoOverlapCoverageIndex` ignores offsets
// and sizes, so an existing weaker `no_overlap` (size-1 intervals) on the
// same variables suppresses the recovered size-10 clique, and the big-M
// Booleans, not covered by the size-1 clique, are kept.
TEST(DetectNoOverlapConstraintsTest, WeakerExistingNoOverlapBlocksEmission) {
  CpModelProto model = ThreeTasksWithExistingNoOverlap(/*size=*/1);
  std::vector<int> bools;
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int b = AddBoolVar(&model);
      bools.push_back(b);
      AddDiffRow(&model, {b}, i, j, 10);
      AddDiffRow(&model, {NegatedRef(b)}, j, i, 10);
    }
  }
  ASSERT_EQ(ValidateCpModel(model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(model);
  EXPECT_EQ(CountNoOverlapConstraints(direct), 1);
  for (const int b : bools) {
    EXPECT_EQ(CountVarOccurrences(direct, b), 2);
  }
}

// Regression test for multi-mode RCPSP/max: multiple attributes (duration and
// demands) of the same task driven by the same `exactly_one` mode selector
// must not be turned into a spurious `all_diff`, even when they share values
// under different modes.
TEST(DetectNoOverlapConstraintsTest,
     DoesNotEmitAllDiffForSameExactlyOneAttributes) {
  CpModelProto model;
  const int dur = model.variables_size();
  FillDomainInProto(Domain(1, 10), model.add_variables());
  const int d1 = model.variables_size();
  FillDomainInProto(Domain(1, 10), model.add_variables());
  const int d2 = model.variables_size();
  FillDomainInProto(Domain(1, 10), model.add_variables());

  std::vector<int> modes;
  for (int m = 0; m < 3; ++m) {
    modes.push_back(AddBoolVar(&model));
  }
  ConstraintProto* exo = model.add_constraints();
  for (const int m : modes) exo->mutable_exactly_one()->add_literals(m);

  // Mode values for (dur, d1, d2) are pairwise distinct per attribute and
  // share values across attributes in different modes (forming a K3 if
  // same-exo pairs were not excluded).
  const int64_t vals[3][3] = {
      {1, 2, 3},  // dur
      {2, 3, 1},  // d1
      {3, 1, 2},  // d2
  };
  const int vars[3] = {dur, d1, d2};
  for (int vi = 0; vi < 3; ++vi) {
    for (int m = 0; m < 3; ++m) {
      ConstraintProto* eq = model.add_constraints();
      eq->add_enforcement_literal(modes[m]);
      eq->mutable_linear()->add_vars(vars[vi]);
      eq->mutable_linear()->add_coeffs(1);
      eq->mutable_linear()->add_domain(vals[vi][m]);
      eq->mutable_linear()->add_domain(vals[vi][m]);
    }
  }
  ASSERT_EQ(ValidateCpModel(model), "");

  const CpModelProto direct = RunDetectNoOverlapOnly(model);
  int num_all_diff = 0;
  for (const ConstraintProto& ct : direct.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) ++num_all_diff;
  }
  EXPECT_EQ(num_all_diff, 0);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
