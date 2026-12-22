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

#include "ortools/sat/shaving_solver.h"

#include <cstdint>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_lns.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// Builds a pigeonhole optimization model:
//   obj in [0, 2 * feasible_obj], relax in [0, 1], minimize obj.
//   obj - feasible_obj * relax >= 0  (so obj < feasible_obj forces relax == 0)
//   not(relax) => obj <= feasible_obj - 1  (so obj >= feasible_obj forces
//                                           relax == 1 at level 0)
//   not(relax) => PHP(num_pigeons, num_holes)
// Thus obj < feasible_obj is UNSAT (requiring CDCL conflicts), whereas
// obj == feasible_obj is trivially feasible with 0 conflicts once relax == 1
// propagates.
CpModelProto BuildPigeonholeOptimizationModel(int num_pigeons, int num_holes,
                                              int feasible_obj) {
  const int max_obj = 2 * feasible_obj;
  CpModelProto proto;
  auto add_var = [&](int lb, int ub) {
    const int idx = proto.variables_size();
    auto* v = proto.add_variables();
    v->add_domain(lb);
    v->add_domain(ub);
    return idx;
  };

  const int obj_var = add_var(0, max_obj);
  const int relax_var = add_var(0, 1);

  proto.mutable_objective()->add_vars(obj_var);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_domain(0);
  proto.mutable_objective()->add_domain(max_obj);

  // obj - feasible_obj * relax >= 0.
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(obj_var);
    lin->add_coeffs(1);
    lin->add_vars(relax_var);
    lin->add_coeffs(-feasible_obj);
    lin->add_domain(0);
    lin->add_domain(max_obj);
  }

  // not(relax) => obj <= feasible_obj - 1.
  {
    auto* ct = proto.add_constraints();
    ct->add_enforcement_literal(NegatedRef(relax_var));
    auto* lin = ct->mutable_linear();
    lin->add_vars(obj_var);
    lin->add_coeffs(1);
    lin->add_domain(0);
    lin->add_domain(feasible_obj - 1);
  }

  // PHP(num_pigeons, num_holes) variables p[i][h].
  auto pigeon_var = [&](int i, int h) { return 2 + i * num_holes + h; };
  for (int i = 0; i < num_pigeons * num_holes; ++i) {
    add_var(0, 1);
  }

  // Each pigeon in some hole when relax == 0.
  for (int i = 0; i < num_pigeons; ++i) {
    auto* ct = proto.add_constraints();
    ct->add_enforcement_literal(NegatedRef(relax_var));
    auto* clause = ct->mutable_bool_or();
    for (int h = 0; h < num_holes; ++h) {
      clause->add_literals(pigeon_var(i, h));
    }
  }

  // At most one pigeon per hole.
  for (int h = 0; h < num_holes; ++h) {
    for (int i = 0; i < num_pigeons; ++i) {
      for (int j = i + 1; j < num_pigeons; ++j) {
        auto* clause = proto.add_constraints()->mutable_bool_or();
        clause->add_literals(NegatedRef(pigeon_var(i, h)));
        clause->add_literals(NegatedRef(pigeon_var(j, h)));
      }
    }
  }
  return proto;
}

TEST(ObjectiveShavingSolverTest,
     InterleaveUnknownChunkAndSynchronizeInvalidation) {
  // PHP(5, 4) needs dozens of conflicts to prove UNSAT when obj == 0, so a
  // 2-conflict cap guarantees Chunk 2 returns UNKNOWN while keeping the model
  // loaded. Raising the shared LB to 2 then tests that Synchronize() drops the
  // stale model so Chunks 3-4 reload obj in [2, 2] and find a feasible
  // solution.
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/5, /*num_holes=*/4, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_max_number_of_conflicts(2);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  auto run_chunk = [&](int64_t task_id) {
    ASSERT_TRUE(solver.TaskIsAvailable());
    solver.GenerateTask(task_id)();
    shared.response->Synchronize();
    solver.Synchronize();
  };

  // Chunk 1: loads obj in [0, 0] without solving yet, and accounts copy dtime.
  run_chunk(0);
  EXPECT_GT(solver.deterministic_time(), 0.0);
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(0));
  EXPECT_FALSE(shared.response->HasFeasibleSolution());

  // Chunk 2: hits max_number_of_conflicts(2) -> UNKNOWN. Must NOT report a
  // false objective lower bound (target_ub + 1 = 1).
  run_chunk(1);
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(0));
  EXPECT_FALSE(shared.response->HasFeasibleSolution());

  // Another worker raises the shared LB to 2. Synchronize() must drop the
  // persisted obj in [0, 0] model even though task_in_flight_ is false.
  shared.response->UpdateInnerObjectiveBounds("external", IntegerValue(2),
                                              IntegerValue(4));
  shared.response->Synchronize();
  solver.Synchronize();

  // Chunk 3 reloads obj in [2, 2]; Chunk 4 solves it with 0 conflicts and
  // reports a feasible solution with objective 2.
  run_chunk(2);
  run_chunk(3);
  ASSERT_TRUE(shared.response->HasFeasibleSolution());
  const CpSolverResponse response = shared.response->GetResponse();
  EXPECT_EQ(response.objective_value(), 2);
  EXPECT_TRUE(SolutionIsFeasible(proto, response.solution()));
}

TEST(ObjectiveShavingSolverTest, InterleaveProvesInfeasibleAndTightensLb) {
  // PHP(4, 3) is not proved UNSAT during LoadCpModel(), so Chunk 1 loads
  // obj == 0 and Chunk 2 proves it INFEASIBLE via SolveLoadedCpModel(),
  // tightening LB to 1.
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/4, /*num_holes=*/3, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads obj in [0, 0]; Chunk 2 proves it INFEASIBLE -> LB >= 1.
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(0));

  // Prove obj == 0 INFEASIBLE in Chunk 2, and sync solver before response to
  // verify finished_submodel resets model_loaded_ immediately (Chunk 3 reloads
  // with nonzero copy dtime instead of re-entering the already-UNSAT model).
  solver.GenerateTask(1)();
  solver.Synchronize();
  const double dtime_after_chunk2 = solver.deterministic_time();
  solver.GenerateTask(2)();
  solver.Synchronize();
  EXPECT_GT(solver.deterministic_time(), dtime_after_chunk2);

  shared.response->Synchronize();
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(1));
  EXPECT_EQ(shared.response->GetInnerObjectiveUpperBound(), IntegerValue(4));
  EXPECT_FALSE(shared.response->HasFeasibleSolution());
}

TEST(ObjectiveShavingSolverTest, InterleaveLoadUnsatPublishesBoundImmediately) {
  // Model where obj == 0 causes a direct contradiction during LoadCpModel():
  // obj in [0, 4], x in [0, 1], obj == 0 => (x == 0 && x == 1).
  CpModelProto proto;
  auto* obj_var = proto.add_variables();
  obj_var->add_domain(0);
  obj_var->add_domain(4);
  auto* x_var = proto.add_variables();
  x_var->add_domain(0);
  x_var->add_domain(1);
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_domain(0);
  proto.mutable_objective()->add_domain(4);

  // obj - x >= 0 (obj == 0 => x == 0) and obj + x >= 1 (obj == 0 => x == 1).
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(-1);
    lin->add_domain(0);
    lin->add_domain(4);
  }
  {
    auto* lin = proto.add_constraints()->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_vars(1);
    lin->add_coeffs(1);
    lin->add_domain(1);
    lin->add_domain(5);
  }

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 proves UNSAT inside LoadCpModel() and publishes LB == 1 right away.
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(1));
  EXPECT_EQ(shared.response->GetInnerObjectiveUpperBound(), IntegerValue(4));
}

TEST(ObjectiveShavingSolverTest, InterleaveResumesAcrossUnknownChunks) {
  // PHP(4, 3) needs >2 conflicts to prove obj == 0 UNSAT, so a 2-conflict cap
  // makes Chunk 2 return UNKNOWN. Because model_loaded_ stays true, subsequent
  // chunks resume the loaded model with its learned clauses and prove
  // INFEASIBLE rather than restarting from scratch.
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/4, /*num_holes=*/3, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_max_number_of_conflicts(2);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads; Chunk 2 hits 2 conflicts -> UNKNOWN.
  for (int i = 0; i < 2; ++i) {
    solver.GenerateTask(i)();
    shared.response->Synchronize();
    solver.Synchronize();
  }
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(0));

  // Resuming the same loaded model across subsequent chunks proves obj == 0
  // INFEASIBLE.
  for (int i = 2; i < 12; ++i) {
    if (shared.response->GetInnerObjectiveLowerBound() >= IntegerValue(1)) {
      break;
    }
    solver.GenerateTask(i)();
    shared.response->Synchronize();
    solver.Synchronize();
  }
  EXPECT_EQ(shared.response->GetInnerObjectiveLowerBound(), IntegerValue(1));
  EXPECT_EQ(shared.response->GetInnerObjectiveUpperBound(), IntegerValue(4));
}

TEST(ObjectiveShavingSolverTest,
     NonInterleaveFindsSolutionAndPreservesLoadDtime) {
  // In non-interleave mode, GenerateTask() must NOT reset the local TimeLimit
  // (which would discard the copy/load dtime accumulated in ResetAndLoadModel).
  CpModelProto proto;
  auto* obj_var = proto.add_variables();
  obj_var->add_domain(0);
  obj_var->add_domain(4);
  for (int i = 0; i < 1000; ++i) {
    auto* fixed_var = proto.add_variables();
    fixed_var->add_domain(0);
    fixed_var->add_domain(0);
  }
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_domain(0);
  proto.mutable_objective()->add_domain(4);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(false);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  ASSERT_TRUE(shared.response->HasFeasibleSolution());
  EXPECT_EQ(shared.response->GetResponse().objective_value(), 0);
  // Copy timer adds at least 1e-6 + 5e-8 * 1001 > 5e-5 dtime.
  EXPECT_GE(solver.deterministic_time(), 5e-5);
}

TEST(ObjectiveShavingSolverTest, InterleaveRespectsGlobalDtimeLimit) {
  // In interleave mode, Chunk 2 must merge the 3.0s chunk budget with
  // shared_->time_limit (0.05s here) instead of ignoring the global limit.
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/10, /*num_holes=*/9, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_max_deterministic_time(0.05);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads; Chunk 2 must stop at the 0.05s global limit, not 3.0s.
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  solver.GenerateTask(1)();
  shared.response->Synchronize();
  solver.Synchronize();
  EXPECT_GT(solver.deterministic_time(), 0.0);
  EXPECT_LT(solver.deterministic_time(), 0.5);
}

TEST(ObjectiveShavingSolverTest, InterleaveEnforcesPerChunkDtimeLimit) {
  // In interleave mode, Chunk 2 must cap deterministic time at the 3.0s
  // per-chunk budget even when the global limit is larger (4.5s here).
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/10, /*num_holes=*/9, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_max_deterministic_time(4.5);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads; Chunk 2 must stop around 3.0s rather than running to 4.5s.
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  solver.GenerateTask(1)();
  shared.response->Synchronize();
  solver.Synchronize();
  EXPECT_GT(solver.deterministic_time(), 2.5);
  EXPECT_LT(solver.deterministic_time(), 4.0);
}

TEST(ObjectiveShavingSolverTest, InterleaveEndToEndFindsOptimal) {
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/3, /*num_holes=*/2, /*feasible_obj=*/2);

  SatParameters params;
  params.set_interleave_search(true);
  params.set_interleave_batch_size(2);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_permute_variable_randomly(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_use_lns(false);
  params.add_ignore_subsolvers("ls*");
  params.add_ignore_subsolvers("fj*");
  params.add_subsolvers("objective_shaving_no_lp");

  const CpSolverResponse response = SolveWithParameters(proto, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 2);
  EXPECT_TRUE(SolutionIsFeasible(proto, response.solution()));
}

TEST(ObjectiveShavingSolverTest, NonInterleaveSynchronizeStopsInFlightTask) {
  // Simple model where obj == 0 is feasible.
  CpModelProto proto;
  auto* obj_var = proto.add_variables();
  obj_var->add_domain(0);
  obj_var->add_domain(4);
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_domain(0);
  proto.mutable_objective()->add_domain(4);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(false);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Start a task (sets task_in_flight_ = true, model_loaded_ = false), then
  // improve the shared LB and call Synchronize() before executing the task.
  // Synchronize() must set stop_current_chunk_ so the task aborts before
  // solving obj == 0.
  auto task = solver.GenerateTask(0);
  shared.response->UpdateInnerObjectiveBounds("external", IntegerValue(2),
                                              IntegerValue(4));
  solver.Synchronize();
  task();
  solver.Synchronize();

  EXPECT_FALSE(shared.response->HasFeasibleSolution());
  EXPECT_GT(solver.deterministic_time(), 0.0);
}

TEST(ObjectiveShavingSolverTest, NonInterleaveIgnoresEnumerateAllSolutions) {
  // Even when enumerate_all_solutions is set on the global parameters,
  // ObjectiveShavingSolver must disable it on its internal feasibility submodel
  // so it stops at the first feasible witness with OPTIMAL status instead of
  // enumerating until the time limit (which would leave status FEASIBLE).
  CpModelProto proto;
  auto* obj_var = proto.add_variables();
  obj_var->add_domain(0);
  obj_var->add_domain(4);
  for (int i = 0; i < 30; ++i) {
    auto* free_bool = proto.add_variables();
    free_bool->add_domain(0);
    free_bool->add_domain(1);
  }
  proto.mutable_objective()->add_vars(0);
  proto.mutable_objective()->add_coeffs(1);
  proto.mutable_objective()->add_domain(0);
  proto.mutable_objective()->add_domain(4);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(false);
  params.set_enumerate_all_solutions(true);
  params.set_max_deterministic_time(0.05);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  ASSERT_TRUE(shared.response->HasFeasibleSolution());
  EXPECT_EQ(shared.response->GetResponse().objective_value(), 0);
}

TEST(ObjectiveShavingSolverTest,
     InterleaveSynchronizeDropsModelWhenSearchIsDone) {
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/10, /*num_holes=*/9, /*feasible_obj=*/2);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_max_deterministic_time(0.05);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(10);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads the submodel.
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  const double dtime_after_chunk1 = solver.deterministic_time();

  // Mark the global search done without changing objective bounds;
  // Synchronize() must drop the persisted model.
  shared.response->NotifyThatImprovingProblemIsInfeasible("external");
  shared.response->Synchronize();
  solver.Synchronize();

  // Because model_loaded_ was reset, the next task only reloads (small copy
  // dtime) rather than entering SolveLoadedCpModel() and burning 0.05s dtime.
  solver.GenerateTask(1)();
  solver.Synchronize();
  EXPECT_LT(solver.deterministic_time() - dtime_after_chunk1, 0.01);
}

TEST(ObjectiveShavingSolverTest,
     InterleaveSynchronizeDropsModelWhenUbBeatsTarget) {
  // With feasible_obj = 100000 and obj in [0, 200000], Chunk 1 chooses a
  // target_ub > 0 via LogUniform(0, 100000) that still forces PHP(10, 9).
  const CpModelProto proto = BuildPigeonholeOptimizationModel(
      /*num_pigeons=*/10, /*num_holes=*/9, /*feasible_obj=*/100000);

  SatParameters params;
  params.set_name("objective_shaving_test");
  params.set_interleave_search(true);
  params.set_max_deterministic_time(0.05);
  params.set_num_workers(2);
  params.set_use_absl_random(false);
  params.set_random_seed(1);
  params.set_cp_model_presolve(false);
  params.set_linearization_level(0);
  params.set_objective_shaving_search_threshold(1);
  params.set_shaving_search_threshold(1);

  Model global_model;
  *global_model.GetOrCreate<SatParameters>() = params;
  global_model.GetOrCreate<TimeLimit>()->ResetLimitFromParameters(params);
  SharedClasses shared(&proto, &global_model);
  shared.response->InitializeObjective(proto);
  shared.response->Synchronize();
  NeighborhoodGeneratorHelper helper(&proto, &params, shared.response,
                                     shared.time_limit);
  ObjectiveShavingSolver solver(params, &helper, &shared);

  // Chunk 1 loads with a LogUniform target_ub in (2, 100000].
  solver.GenerateTask(0)();
  shared.response->Synchronize();
  solver.Synchronize();
  const double dtime_after_chunk1 = solver.deterministic_time();

  // Lower UB to 2 (> shaving_search_threshold of 1, but <= target_ub) while
  // keeping LB == 0. Synchronize() must drop the stale model.
  shared.response->UpdateInnerObjectiveBounds("external", IntegerValue(0),
                                              IntegerValue(2));
  shared.response->Synchronize();
  solver.Synchronize();

  // Because model_loaded_ was reset, the next task only reloads rather than
  // running SolveLoadedCpModel() to the 0.05s global limit.
  solver.GenerateTask(1)();
  solver.Synchronize();
  EXPECT_LT(solver.deterministic_time() - dtime_after_chunk1, 0.01);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
