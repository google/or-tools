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

#include "ortools/sat/ls/scheduling_subsolver.h"

#include <cstdint>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/sat_parameters.pb.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

CpModelProto BuildSmallJsp() {
  CpModelBuilder cp;
  const int64_t H = 80;
  const int m[3][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}};
  const int d[3][3] = {{3, 2, 2}, {2, 1, 4}, {4, 3, 1}};
  std::vector<std::vector<IntervalVar>> mach(3);
  IntVar mk = cp.NewIntVar(Domain(0, H));
  for (int j = 0; j < 3; ++j) {
    IntVar prev_e;
    for (int o = 0; o < 3; ++o) {
      IntVar s = cp.NewIntVar(Domain(0, H - d[j][o]));
      IntVar e = cp.NewIntVar(Domain(d[j][o], H));
      mach[m[j][o]].push_back(cp.NewIntervalVar(s, d[j][o], e));
      if (o > 0) cp.AddGreaterOrEqual(s, prev_e);
      prev_e = e;
    }
    cp.AddGreaterOrEqual(mk, prev_e);
  }
  for (int k = 0; k < 3; ++k) cp.AddNoOverlap(mach[k]);
  cp.Minimize(mk);
  return cp.Build();
}

TEST(SchedulingSubSolverTest, ParallelSolveWithDedicatedWorkerFindsOptimal) {
  const CpModelProto model = BuildSmallJsp();
  SatParameters params;
  params.set_num_workers(4);
  params.set_max_time_in_seconds(5.0);
  const CpSolverResponse resp = SolveWithParameters(model, params);
  EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(resp.objective_value(), 11);
  std::vector<int64_t> sol(resp.solution().begin(), resp.solution().end());
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingSubSolverTest,
     InterleavedDeterministicModeIsFeasibleAndOptimal) {
  const CpModelProto model = BuildSmallJsp();
  SatParameters params;
  params.set_num_workers(2);
  params.set_interleave_search(true);
  params.set_interleave_batch_size(1);
  params.set_max_deterministic_time(0.5);
  const CpSolverResponse resp1 = SolveWithParameters(model, params);
  const CpSolverResponse resp2 = SolveWithParameters(model, params);
  EXPECT_EQ(resp1.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(resp1.objective_value(), 11);
  EXPECT_EQ(resp2.objective_value(), 11);
  std::vector<int64_t> sol(resp1.solution().begin(), resp1.solution().end());
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingSubSolverTest, PureLsConstraintUp1And4Workers) {
  const CpModelProto model = BuildSmallJsp();
  for (const int num_w : {1, 4}) {
    SatParameters params;
    params.set_num_workers(num_w);
    params.add_filter_subsolvers("ls_constraint_up");
    params.set_max_time_in_seconds(0.5);
    const CpSolverResponse resp = SolveWithParameters(model, params);
    EXPECT_TRUE(resp.status() == CpSolverStatus::FEASIBLE ||
                resp.status() == CpSolverStatus::OPTIMAL)
        << "num_workers=" << num_w << " status=" << resp.status();
    EXPECT_EQ(resp.objective_value(), 11) << "num_workers=" << num_w;
    std::vector<int64_t> sol(resp.solution().begin(), resp.solution().end());
    EXPECT_TRUE(SolutionIsFeasible(model, sol));
  }
}

CpModelProto BuildSmallCvrp() {
  CpModelBuilder cp;
  const int n = 8;  // 0 = depot, 1..7 = customers.
  const int64_t cap = 12;
  const std::vector<int64_t> dem = {0, 4, 5, 3, 6, 4, 3, 5};
  auto routes = cp.AddMultipleCircuitConstraint();
  std::vector<IntVar> load(n);
  for (int u = 1; u < n; ++u) load[u] = cp.NewIntVar(Domain(dem[u], cap));
  LinearExpr obj;
  LinearExpr depot_out;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = cp.NewBoolVar();
      routes.AddArc(i, j, a);
      obj += (10 + abs(i - j) * 4) * a;
      if (i == 0) depot_out += a;
      if (i > 0 && j > 0) {
        cp.AddGreaterOrEqual(load[j] - load[i], dem[j]).OnlyEnforceIf(a);
      }
    }
  }
  cp.AddLinearConstraint(depot_out, Domain(1, 4));
  cp.Minimize(obj);
  return cp.Build();
}

TEST(SchedulingSubSolverTest,
     RoutingPureLsConstraintUp1And4WorkersAndPortfolio) {
  const CpModelProto model = BuildSmallCvrp();
  for (const int num_w : {1, 4}) {
    SatParameters params;
    params.set_num_workers(num_w);
    params.add_filter_subsolvers("ls_constraint_up");
    params.set_max_time_in_seconds(0.5);
    const CpSolverResponse resp = SolveWithParameters(model, params);
    EXPECT_TRUE(resp.status() == CpSolverStatus::FEASIBLE ||
                resp.status() == CpSolverStatus::OPTIMAL)
        << "num_workers=" << num_w << " status=" << resp.status();
    std::vector<int64_t> sol(resp.solution().begin(), resp.solution().end());
    EXPECT_TRUE(SolutionIsFeasible(model, sol));
  }
  // Full parallel CP-SAT portfolio with dedicated ls_constraint_up worker.
  SatParameters p_full;
  p_full.set_num_workers(4);
  p_full.set_max_time_in_seconds(5.0);
  const CpSolverResponse resp = SolveWithParameters(model, p_full);
  EXPECT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
  std::vector<int64_t> sol(resp.solution().begin(), resp.solution().end());
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingSubSolverTest, RoutingInterleavedDeterministicMode) {
  const CpModelProto model = BuildSmallCvrp();
  SatParameters params;
  params.set_num_workers(2);
  params.set_interleave_search(true);
  params.set_interleave_batch_size(1);
  params.set_max_deterministic_time(0.5);
  const CpSolverResponse resp1 = SolveWithParameters(model, params);
  const CpSolverResponse resp2 = SolveWithParameters(model, params);
  EXPECT_TRUE(resp1.status() == CpSolverStatus::FEASIBLE ||
              resp1.status() == CpSolverStatus::OPTIMAL);
  EXPECT_EQ(resp1.objective_value(), resp2.objective_value());
  std::vector<int64_t> sol(resp1.solution().begin(), resp1.solution().end());
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
