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

#include "ortools/sat/synchronization.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/util.h"
#include "ortools/util/random_engine.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::ElementsAre;
using ::testing::EqualsProto;
using ::testing::IsEmpty;
using ::testing::Pair;

TEST(SharedSolutionRepository, Api) {
  SharedSolutionRepository<int64_t> repository(3);
  EXPECT_EQ(repository.NumSolutions(), 0);
  repository.Add({8, {1, 2}});
  repository.Add({1, {2, 3}});
  EXPECT_EQ(repository.NumSolutions(), 0);
  repository.Synchronize();
  EXPECT_EQ(repository.NumSolutions(), 2);
  EXPECT_EQ(repository.GetSolution(0)->rank, 1);
  EXPECT_EQ(repository.GetSolution(1)->rank, 8);
  EXPECT_EQ(repository.GetVariableValueInSolution(/*var_index=*/1,
                                                  /*solution_index=*/0),
            3);
  EXPECT_EQ(repository.GetVariableValueInSolution(/*var_index=*/0,
                                                  /*solution_index=*/1),
            1);

  repository.Add({3, {1, 2}});
  repository.Add({5, {1, 2}});
  repository.Add({1, {2, 3}});
  repository.Add({9, {1, 2}});
  EXPECT_EQ(repository.NumSolutions(), 2);
  repository.Synchronize();
  EXPECT_EQ(repository.NumSolutions(), 3);
  EXPECT_EQ(repository.GetSolution(0)->rank, 1);
  EXPECT_EQ(repository.GetSolution(1)->rank, 3);
  EXPECT_EQ(repository.GetSolution(2)->rank, 5);
  EXPECT_EQ(repository.GetVariableValueInSolution(/*var_index=*/1,
                                                  /*solution_index=*/0),
            3);
  EXPECT_EQ(repository.GetVariableValueInSolution(/*var_index=*/1,
                                                  /*solution_index=*/1),
            2);
}

TEST(SharedSolutionRepository, DuplicateSolutionAreMerged) {
  SharedSolutionRepository<int64_t> repository(3);
  EXPECT_EQ(repository.NumSolutions(), 0);
  repository.Add({1, {1, 50}});

  // In practice we shouldn't have the same variable values and different
  // objectives, but the code does not care about this and just tests the
  // perfect equality.
  repository.Add({5, {1, 50}});
  repository.Add({1, {1, 50}});
  EXPECT_EQ(repository.NumSolutions(), 0);
  repository.Synchronize();
  EXPECT_EQ(repository.NumSolutions(), 2);
  EXPECT_EQ(repository.GetSolution(0)->rank, 1);
  EXPECT_EQ(repository.GetSolution(1)->rank, 5);
}

TEST(SharedSolutionRepository, DuplicateSolutionAreMerged2) {
  SharedSolutionRepository<int64_t> repository(3);
  EXPECT_EQ(repository.NumSolutions(), 0);

  // All these should count as 1 solution.
  repository.Add({3, {1, 50}});
  repository.Add({3, {1, 50}});
  repository.Add({3, {1, 50}});
  repository.Add({3, {1, 50}});
  repository.Add({3, {1, 50}});

  // So we should be able to Enqueue worse ones.
  repository.Add({5, {1, 50}});
  repository.Add({6, {1, 50}});

  repository.Synchronize();
  EXPECT_EQ(repository.NumSolutions(), 3);
  EXPECT_EQ(repository.GetSolution(0)->rank, 3);
  EXPECT_EQ(repository.GetSolution(1)->rank, 5);
  EXPECT_EQ(repository.GetSolution(2)->rank, 6);
}

TEST(SharedSolutionRepository, GetRandomBiasedSolution) {
  SharedSolutionRepository<int64_t> repository(5);
  EXPECT_EQ(repository.NumSolutions(), 0);

  repository.Add({3, {1, 50}});
  repository.Add({3, {1, 51}});
  repository.Add({3, {1, 52}});

  // Enqueue worse ones.
  repository.Add({5, {1, 50}});
  repository.Add({6, {1, 50}});

  repository.Synchronize();
  EXPECT_EQ(repository.NumSolutions(), 5);

  // We select one of the solutions with the best objective.
  random_engine_t random(0);
  for (int i = 0; i < 10; ++i) {
    EXPECT_EQ(repository.GetRandomBiasedSolution(random)->rank, 3);
  }
}

TEST(SharedSolutionRepository, NumSelectedIsFixedBetweenSynchronize) {
  // One best solution and one worse one. Until the published selection count
  // passes the exploration threshold, every draw must return the best. A
  // single best solution makes that check exact: the threshold is crossed
  // only when Synchronize() publishes the live count.
  SharedSolutionRepository<int64_t> repository(2);
  repository.SetSynchronizationMode(false);

  repository.Add({1, {1}});
  repository.Add({5, {2}});
  repository.Synchronize();
  ASSERT_EQ(repository.NumSolutions(), 2);

  random_engine_t random(0);
  int num_best = 0;
  for (int i = 0; i < 200; ++i) {
    if (repository.GetRandomBiasedSolution(random)->rank == 1) {
      ++num_best;
    }
  }
  EXPECT_EQ(num_best, 200);

  const auto best = repository.GetSolution(0);
  const auto worse = repository.GetSolution(1);
  ASSERT_NE(best, nullptr);
  ASSERT_NE(worse, nullptr);
  ASSERT_EQ(best->rank, 1);
  ASSERT_EQ(worse->rank, 5);
  EXPECT_EQ(best->num_selected, 200);
  EXPECT_EQ(worse->num_selected, 0);
  EXPECT_EQ(best->num_selected_at_last_sync, 0);
  EXPECT_EQ(worse->num_selected_at_last_sync, 0);

  // No new solutions: the early return must still publish the counts.
  repository.Synchronize();
  EXPECT_EQ(best->num_selected_at_last_sync, 200);
  EXPECT_EQ(worse->num_selected_at_last_sync, 0);
  EXPECT_GT(best->num_selected_at_last_sync, 100);

  bool saw_worse = false;
  for (int i = 0; i < 100 && !saw_worse; ++i) {
    if (repository.GetRandomBiasedSolution(random)->rank != 1) {
      saw_worse = true;
    }
  }
  EXPECT_TRUE(saw_worse);
}

TEST(SharedSolutionRepository, NumSelectedUpdatesEagerlyByDefault) {
  SharedSolutionRepository<int64_t> repository(2);
  repository.Add({1, {1}});
  repository.Add({5, {2}});
  repository.Synchronize();
  ASSERT_EQ(repository.NumSolutions(), 2);

  random_engine_t random(0);
  int num_best = 0;
  for (int i = 0; i < 200; ++i) {
    if (repository.GetRandomBiasedSolution(random)->rank == 1) {
      ++num_best;
    }
  }
  // Past the exploration threshold the draw is uniform over the pool.
  EXPECT_LT(num_best, 200);
  EXPECT_GT(repository.GetSolution(0)->num_selected_at_last_sync, 100);
}

TEST(SharedNearFeasibleSolutionRepository, PrefersLowestViolationCount) {
  SharedNearFeasibleSolutionRepository repository;
  repository.AddSolution({1, 2, 3}, /*num_violations=*/7, "producer_a");
  repository.AddSolution({4, 5, 6}, /*num_violations=*/2, "producer_b");

  // Like the other repositories, nothing is visible before Synchronize().
  EXPECT_EQ(repository.NumSolutions(), 0);
  repository.Synchronize();
  ASSERT_EQ(repository.NumSolutions(), 2);

  random_engine_t random(0);
  const auto best = repository.GetRandomBiasedSolution(random);
  ASSERT_NE(best, nullptr);
  EXPECT_EQ(best->rank, 2);
  EXPECT_EQ(best->info, "producer_b");
  EXPECT_EQ(best->variable_values, std::vector<int64_t>({4, 5, 6}));
}

TEST(SharedNearFeasibleSolutionRepository, StopsHandingOutExhaustedSolutions) {
  SharedNearFeasibleSolutionRepository repository;
  random_engine_t random(0);
  EXPECT_EQ(repository.GetStartingPoint(random), nullptr);

  repository.AddSolution({1}, /*num_violations=*/3, "first");
  repository.Synchronize();
  int num_starts = 0;
  for (int i = 0; i < 1000; ++i) {
    if (repository.GetStartingPoint(random) != nullptr) ++num_starts;
  }
  EXPECT_EQ(num_starts, 100);

  // A new solution is handed out, even if it violates more constraints than
  // the exhausted one.
  repository.AddSolution({2}, /*num_violations=*/5, "second");
  repository.Synchronize();
  const auto solution = repository.GetStartingPoint(random);
  ASSERT_NE(solution, nullptr);
  EXPECT_EQ(solution->info, "second");
}

TEST(SharedNearFeasibleSolutionRepository, PrefersLeastSelectedStartingPoint) {
  SharedNearFeasibleSolutionRepository repository;
  random_engine_t random(0);

  repository.AddSolution({1}, /*num_violations=*/1, "older");
  repository.Synchronize();
  ASSERT_NE(repository.GetStartingPoint(random), nullptr);
  ASSERT_NE(repository.GetStartingPoint(random), nullptr);

  // Adding a fresh candidate should cause GetStartingPoint() to pick it until
  // its selection count catches up to "older".
  repository.AddSolution({2}, /*num_violations=*/4, "fresh");
  repository.Synchronize();
  for (int i = 0; i < 2; ++i) {
    const auto solution = repository.GetStartingPoint(random);
    ASSERT_NE(solution, nullptr);
    EXPECT_EQ(solution->info, "fresh");
  }
}

TEST(SharedLPSolutionRepository, NewLPSolution) {
  SharedLPSolutionRepository lp_solutions(1);

  lp_solutions.NewLPSolution({1.0, 2.0, 1.0});

  lp_solutions.Synchronize();
  EXPECT_EQ(lp_solutions.NumSolutions(), 1);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[0], 1.0);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[1], 2.0);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[2], 1.0);

  lp_solutions.NewLPSolution({2.0, 3.0, 0.0});

  lp_solutions.Synchronize();
  EXPECT_EQ(lp_solutions.NumSolutions(), 1);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[0], 2.0);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[1], 3.0);
  EXPECT_EQ(lp_solutions.GetSolution(0)->variable_values[2], 0.0);
}

TEST(SharedIncompleteSolutionManager, AddAndRemoveSolutions) {
  SharedIncompleteSolutionManager incomplete_solutions;

  EXPECT_FALSE(incomplete_solutions.HasSolution());
  incomplete_solutions.AddSolution({1.0, 2.0, 1.0});
  EXPECT_TRUE(incomplete_solutions.HasSolution());
  std::vector<double> solution = incomplete_solutions.PopLast();
  EXPECT_THAT(solution, ::testing::ElementsAre(1.0, 2.0, 1.0));

  EXPECT_FALSE(incomplete_solutions.HasSolution());
  incomplete_solutions.AddSolution({2.0, 3.0, 2.0});
  incomplete_solutions.AddSolution({3.0, 4.0, 3.0});
  EXPECT_TRUE(incomplete_solutions.HasSolution());
  solution = incomplete_solutions.PopLast();
  EXPECT_THAT(solution, ::testing::ElementsAre(3.0, 4.0, 3.0));

  EXPECT_TRUE(incomplete_solutions.HasSolution());
  solution = incomplete_solutions.PopLast();
  EXPECT_THAT(solution, ::testing::ElementsAre(2.0, 3.0, 2.0));

  EXPECT_FALSE(incomplete_solutions.HasSolution());
}

TEST(SharedBoundsManagerTest, Api) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
  )pb");
  SharedBoundsManager manager(model);
  manager.ReportPotentialNewBounds("auto", {2, 4, 6}, {1, 2, 3}, {11, 12, 13});
  manager.Synchronize();

  std::vector<int> vars;
  std::vector<int64_t> lbs;
  std::vector<int64_t> ubs;

  EXPECT_EQ(manager.RegisterNewId("name"), 0);
  manager.GetChangedBounds(0, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(2, 4));
  EXPECT_THAT(lbs, ElementsAre(1, 2));
  EXPECT_THAT(ubs, ElementsAre(11, 12));

  EXPECT_EQ(manager.RegisterNewId("other"), 1);
  manager.GetChangedBounds(1, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(2, 4));
  EXPECT_THAT(lbs, ElementsAre(1, 2));
  EXPECT_THAT(ubs, ElementsAre(11, 12));

  EXPECT_EQ(manager.RegisterNewId("third"), 2);
  manager.GetChangedBounds(2, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(2, 4));
  EXPECT_THAT(lbs, ElementsAre(1, 2));
  EXPECT_THAT(ubs, ElementsAre(11, 12));

  // Test nilpotence.
  manager.GetChangedBounds(2, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, IsEmpty());
  EXPECT_THAT(lbs, IsEmpty());
  EXPECT_THAT(ubs, IsEmpty());

  // Non-improving bounds, and partially improving bounds.
  manager.ReportPotentialNewBounds("fixed", {2, 4}, {0, 5}, {20, 20});
  manager.Synchronize();

  manager.GetChangedBounds(0, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(4));
  EXPECT_THAT(lbs, ElementsAre(5));
  EXPECT_THAT(ubs, ElementsAre(12));

  manager.GetChangedBounds(1, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(4));
  EXPECT_THAT(lbs, ElementsAre(5));
  EXPECT_THAT(ubs, ElementsAre(12));

  manager.GetChangedBounds(2, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(4));
  EXPECT_THAT(lbs, ElementsAre(5));
  EXPECT_THAT(ubs, ElementsAre(12));

  // Matching bounds.
  manager.ReportPotentialNewBounds("fixed", {2}, {1}, {11});
  manager.Synchronize();

  manager.GetChangedBounds(0, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, IsEmpty());
  EXPECT_THAT(lbs, IsEmpty());
  EXPECT_THAT(ubs, IsEmpty());

  manager.GetChangedBounds(1, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, IsEmpty());
  EXPECT_THAT(lbs, IsEmpty());
  EXPECT_THAT(ubs, IsEmpty());

  manager.GetChangedBounds(2, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, IsEmpty());
  EXPECT_THAT(lbs, IsEmpty());
  EXPECT_THAT(ubs, IsEmpty());
}

TEST(SharedBoundsManagerTest, WithSymmetry) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    symmetry {
      permutations {
        support: [ 0, 1, 2 ]
        cycle_sizes: [ 3 ]
      }
    }
  )pb");
  SharedBoundsManager manager(model);
  manager.ReportPotentialNewBounds("auto", /*variables=*/{2, 1}, {4, 2},
                                   {7, 9});
  manager.Synchronize();

  std::vector<int> vars;
  std::vector<int64_t> lbs;
  std::vector<int64_t> ubs;

  EXPECT_EQ(manager.RegisterNewId("test"), 0);
  manager.GetChangedBounds(0, &vars, &lbs, &ubs);
  EXPECT_THAT(vars, ElementsAre(0, 1, 2));
  EXPECT_THAT(lbs, ElementsAre(4, 4, 4));
  EXPECT_THAT(ubs, ElementsAre(7, 7, 7));
}

TEST(SharedResponseManagerTest, InitialResponseSAT) {
  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  EXPECT_EQ(0.0, shared_response->GapIntegral());
  const CpSolverResponse response = ParseTestProto(R"pb(
    status: UNKNOWN,
  )pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
}

TEST(SharedResponseManagerTest, InitialResponseMinimization) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: 1 })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  EXPECT_EQ(0.0, shared_response->GapIntegral());
  const CpSolverResponse response = ParseTestProto(R"pb(
    status: UNKNOWN,
    objective_value: inf,
    best_objective_bound: -inf,
    inner_objective_lower_bound: -9223372036854775808,
  )pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
}

TEST(SharedResponseManagerTest, InitialResponseMaximization) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: -1 })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  EXPECT_EQ(0.0, shared_response->GapIntegral());
  const CpSolverResponse response = ParseTestProto(R"pb(
    status: UNKNOWN,
    objective_value: -inf,
    best_objective_bound: inf,
    inner_objective_lower_bound: -9223372036854775808,
  )pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
}

TEST(SharedResponseManagerTest, UnknownResponseMinimization) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: 0 })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(-4),
                                              IntegerValue(7));
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(1.0 * std::log(1 + 11), shared_response->GapIntegral());

  auto result = shared_response->GetResponse();
  EXPECT_EQ(result.objective_value(), 7);
  EXPECT_EQ(result.best_objective_bound(), -4);
  EXPECT_EQ(result.inner_objective_lower_bound(), -4);
  EXPECT_EQ(result.inner_objective_value(), 0);
  EXPECT_EQ(result.status(), UNKNOWN);
}

TEST(SharedResponseManagerTest, UnknownResponseMaximization) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: -4 })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(-4),
                                              IntegerValue(7));
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(1.0 * log(1 + 4.0 * 11), shared_response->GapIntegral());

  auto result = shared_response->GetResponse();
  EXPECT_EQ(result.objective_value(), -28);
  EXPECT_EQ(result.best_objective_bound(), 16);
  EXPECT_EQ(result.inner_objective_lower_bound(), -4);
  EXPECT_EQ(result.inner_objective_value(), 0);
  EXPECT_EQ(result.status(), UNKNOWN);
}

TEST(SharedResponseManagerTest, GapIntegralTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: -4 offset: 100 })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  // At the beginning the primal integral is zero, and will start counting
  // on the first update, ignoring any earlier time. This leaves a chance to
  // use reasonable bounds on the objective.
  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(0.0, shared_response->GapIntegral());

  // Unknown counts as the max possible difference.
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateGapIntegral();
  const double value1 = 1.0 * log(1 + 4 * (static_cast<double>(kint64max) -
                                           static_cast<double>(kint64min)));
  EXPECT_EQ(value1, shared_response->GapIntegral());

  // No time, so still same. But the function height will change.
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(-4),
                                              IntegerValue(7));
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(value1, shared_response->GapIntegral());

  // Add time, and increase the integral.
  shared_time_limit->AdvanceDeterministicTime(3.0);
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(value1 + 3.0 * log(1 + 4.0 * 11), shared_response->GapIntegral());
}

TEST(SharedResponseManagerTest, GapIntegralOnEachChangeTest) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: -4 offset: 100 })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  // Starts with reasonable bounds this time.
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                              IntegerValue(10));
  shared_response->SetUpdateGapIntegralOnEachChange(true);
  shared_response->UpdateGapIntegral();
  EXPECT_EQ(0.0, shared_response->GapIntegral());

  // First Update.
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                              IntegerValue(7));
  shared_response->UpdateGapIntegral();
  double expected = 1.0 * log(1 + 4 * 10);
  EXPECT_EQ(expected, shared_response->GapIntegral());

  // Updating bound with no time elapsed does not do anything.
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                              IntegerValue(3));
  EXPECT_EQ(expected, shared_response->GapIntegral());

  // Adding time and changing bound increases the integral.
  shared_time_limit->AdvanceDeterministicTime(3.0);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                              IntegerValue(2));
  expected += 3.0 * log(1 + 4.0 * 3);
  EXPECT_EQ(expected, shared_response->GapIntegral());

  // Closing the search still increases it. And we deal correctly with bound
  // crossing.
  shared_time_limit->AdvanceDeterministicTime(1.0);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(10),
                                              IntegerValue(0));
  expected += 1.0 * log(1 + 4.0 * 2);
  EXPECT_EQ(expected, shared_response->GapIntegral());
}

TEST(SharedResponseManagerDeathTest, UpdateInnerObjectiveBoundsOnSAT) {
  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  EXPECT_DEATH(shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                                           IntegerValue(0)),
               "");
}

TEST(SharedResponseManagerTest, Infeasible) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: { scaling_factor: 0 })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(-4),
                                              IntegerValue(7));
  shared_response->NotifyThatImprovingProblemIsInfeasible("");

  const CpSolverResponse response = ParseTestProto(R"pb(
    status: INFEASIBLE,
  )pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  EXPECT_TRUE(shared_response->ProblemIsSolved());
}

TEST(SharedResponseManagerTest, Solution) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(2),
                                              IntegerValue(20));
  const CpSolverResponse solution = ParseTestProto(R"pb(
    solution_info: "test"
    solution: [ 1, 2, 1 ]
  )pb");
  shared_response->NewSolution(solution.solution(), solution.solution_info());

  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: FEASIBLE,
      solution_info: "test"
      solution: [ 1, 2, 1 ]
      objective_value: 12
      best_objective_bound: 2
      inner_objective_lower_bound: 2
      inner_objective_value: 12)pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
    EXPECT_FALSE(shared_response->ProblemIsSolved());
  }

  // Optimal.
  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: OPTIMAL,
      solution_info: "test"
      solution: [ 1, 2, 1 ]
      objective_value: 12
      best_objective_bound: 12
      inner_objective_lower_bound: 12
      inner_objective_value: 12)pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
    EXPECT_TRUE(shared_response->ProblemIsSolved());
  }
}

TEST(SharedResponseManagerTest, SolutionWithPresolvedObjectiveScaling) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1 ]
      coeffs: [ 1, 2 ]
      offset: 7.0
      scaling_factor: 2.0
      integer_before_offset: 3
      integer_scaling_factor: 2
      integer_after_offset: 1
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(2),
                                              IntegerValue(20));
  shared_response->NewSolution({1, 2}, "test");

  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: FEASIBLE
      solution_info: "test"
      solution: [ 1, 2 ]
      objective_value: 24
      best_objective_bound: 18
      inner_objective_lower_bound: 11
      inner_objective_value: 17)pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  }

  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: OPTIMAL
      solution_info: "test"
      solution: [ 1, 2 ]
      objective_value: 24
      best_objective_bound: 24
      inner_objective_lower_bound: 17
      inner_objective_value: 17)pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  }
}

TEST(SharedResponseManagerTest, BestBound) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
      offset: 0.5
      scaling_factor: 3.0
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  double result = 0.0;
  auto observer = [&result](double value) { result = value; };
  shared_response->AddBestBoundCallback(observer);
  shared_response->UpdateInnerObjectiveBounds("", 2, 20);
  EXPECT_EQ(result, 7.5);
}

TEST(SharedResponseManagerTest, SolutionToFeasibilityProblem) {
  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  const CpSolverResponse solution = ParseTestProto(R"pb(
    solution_info: "test"
    solution: [ 1, 2, 1 ]
  )pb");
  shared_response->NewSolution(solution.solution(), solution.solution_info());

  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: OPTIMAL,
      solution_info: "test"
      solution: [ 1, 2, 1 ])pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
    EXPECT_TRUE(shared_response->ProblemIsSolved());
  }
}

TEST(SharedResponseManagerTest, OptimalReachedBecauseOfBounds) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  EXPECT_EQ(0.0, shared_response->GapIntegral());
  shared_time_limit->AdvanceDeterministicTime(10.0);

  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(12),
                                              IntegerValue(12));
  const CpSolverResponse solution = ParseTestProto(R"pb(
    solution_info: "test"
    solution: [ 1, 2, 1 ]
  )pb");
  EXPECT_EQ(0.0, shared_response->GapIntegral());

  shared_time_limit->AdvanceDeterministicTime(10.0);
  shared_response->NewSolution(solution.solution(), solution.solution_info());
  EXPECT_EQ(0.0, shared_response->GapIntegral());

  const CpSolverResponse response = ParseTestProto(R"pb(
    status: OPTIMAL,
    solution_info: "test"
    solution: [ 1, 2, 1 ]
    objective_value: 12
    best_objective_bound: 12
    inner_objective_lower_bound: 12
    inner_objective_value: 12)pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  EXPECT_TRUE(shared_response->ProblemIsSolved());
}

TEST(SharedResponseManagerTest, ProblemCanBeClosedWithJustBoundUpdates) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_time_limit = model.GetOrCreate<ModelSharedTimeLimit>();
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  EXPECT_EQ(0.0, shared_response->GapIntegral());

  shared_time_limit->AdvanceDeterministicTime(10.0);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(13),
                                              IntegerValue(12));

  EXPECT_EQ(0.0, shared_response->GapIntegral());
  const CpSolverResponse response = ParseTestProto(R"pb(
    status: INFEASIBLE)pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  EXPECT_TRUE(shared_response->ProblemIsSolved());
}

TEST(SharedResponseManagerTest, ProblemCanBeClosedWithJustBoundUpdates2) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  const CpSolverResponse solution = ParseTestProto(R"pb(
    solution_info: "test"
    solution: [ 1, 2, 1 ]
  )pb");
  shared_response->NewSolution(solution.solution(), solution.solution_info());

  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(13),
                                              IntegerValue(15));

  const CpSolverResponse response = ParseTestProto(R"pb(
    status: OPTIMAL,
    solution_info: "test"
    solution: [ 1, 2, 1 ]
    objective_value: 12
    best_objective_bound: 12,
    inner_objective_lower_bound: 12
    inner_objective_value: 12)pb");
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  EXPECT_TRUE(shared_response->ProblemIsSolved());
}

// TODO(user): Having a check sometimes fail in multithreading. Understand how
// the code can push an invalid lower bound (and still be valid). The likely
// behavior is that at the end of the search, when the improving problem is
// infeasible, then we might have no guarantee that while incorporating new
// bounds, one thread pushes the lower bound too high?
TEST(SharedResponseManagerDeathTest, InnerBoundMustBeValid) {
  if constexpr (!DEBUG_MODE) GTEST_SKIP() << "Skip in opt mode";
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(20),
                                              IntegerValue(25));
  const CpSolverResponse solution = ParseTestProto(R"pb(
    solution_info: "test"
    solution: [ 1, 2, 1 ]
  )pb");

  // The lower bound is not globally valid!
  EXPECT_DEATH(shared_response->NewSolution(solution.solution(),
                                            solution.solution_info()),
               "");
}

TEST(SharedResponseManagerDeathTest, OptimalCannotBeImproved) {
  if constexpr (!DEBUG_MODE) GTEST_SKIP() << "Skip in opt mode";
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  shared_response->NewSolution({1, 2, 1}, "test");
  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  {
    const CpSolverResponse response = ParseTestProto(R"pb(
      status: OPTIMAL,
      solution_info: "test"
      solution: [ 1, 2, 1 ]
      objective_value: 12
      best_objective_bound: 12
      inner_objective_lower_bound: 12
      inner_objective_value: 12)pb");
    EXPECT_THAT(shared_response->GetResponse(), EqualsProto(response));
  }

  {
    const CpSolverResponse solution = ParseTestProto(R"pb(
      solution_info: "test"
      solution: [ 1, 1, 1 ]
    )pb");
    EXPECT_DEATH(shared_response->NewSolution(solution.solution(),
                                              solution.solution_info()),
                 "");
  }
}

TEST(SharedResponseManagerDeathTest,
     BetterSolutionMustNotArriveAfterInfeasible) {
  if constexpr (!DEBUG_MODE) GTEST_SKIP() << "Skip in opt mode";
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  // First solution.
  shared_response->NewSolution({1, 1, 1}, "test");
  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  shared_response->NotifyThatImprovingProblemIsInfeasible("");
  EXPECT_EQ(shared_response->GetResponse().status(), CpSolverStatus::OPTIMAL);

  {
    // Better solutions are not possible! Otherwise there is a bug.
    EXPECT_DEATH(shared_response->NewSolution({1, 0, 1}, "test2"), "");
  }
}

TEST(SharedResponseManagerTest, Callback) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1, 2 ]
      coeffs: [ 2, 3, 4 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);

  int num_solutions = 0;
  std::vector<int64_t> callback_inner_objectives;
  const int callback_id = shared_response->AddSolutionCallback(
      [&](const CpSolverResponse& response) {
        ++num_solutions;
        callback_inner_objectives.push_back(response.inner_objective_value());
      });

  {
    const CpSolverResponse solution = ParseTestProto(R"pb(
      solution_info: "test"
      solution: [ 1, 1, 1 ]
    )pb");
    shared_response->NewSolution(solution.solution(), solution.solution_info());
    EXPECT_EQ(num_solutions, 1);
  }

  // Not improving, so not called.
  {
    const CpSolverResponse solution = ParseTestProto(R"pb(
      solution_info: "test"
      solution: [ 1, 1, 1 ]
    )pb");
    shared_response->NewSolution(solution.solution(), solution.solution_info());
    EXPECT_EQ(num_solutions, 1);
  }

  // Improving, so called.
  {
    const CpSolverResponse solution = ParseTestProto(R"pb(
      solution_info: "test"
      solution: [ 0, 1, 1 ]
    )pb");
    shared_response->NewSolution(solution.solution(), solution.solution_info());
    EXPECT_EQ(num_solutions, 2);
  }

  // Improving, but unregistered, so not called.
  {
    const CpSolverResponse solution = ParseTestProto(R"pb(
      solution_info: "test"
      solution: [ 0, 1, 0 ]
    )pb");

    shared_response->UnregisterCallback(callback_id);
    shared_response->NewSolution(solution.solution(), solution.solution_info());
    EXPECT_EQ(num_solutions, 2);
  }
  EXPECT_THAT(callback_inner_objectives, ElementsAre(9, 7));
  EXPECT_EQ(shared_response->GetResponse().inner_objective_value(), 3);
}

TEST(SharedResponseManagerTest, PresolvedSolutionPostprocessor) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0, 1 ]
      coeffs: [ 1, 3 ]
    })pb");

  Model model;
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(1),
                                              IntegerValue(100));

  // Registered in forward order; executed in reverse order.
  // Second registered runs first: polishes var 1 down to 0 when var 0 == 1.
  // First registered runs second: verifies reverse ordering by clamping var 1
  // to at least 0.
  std::vector<int> call_order;
  shared_response->AddPresolvedSolutionPostprocessor(
      [&](std::vector<int64_t>* sol) {
        call_order.push_back(1);
        (*sol)[1] = std::max<int64_t>(0, (*sol)[1]);
      });
  shared_response->AddPresolvedSolutionPostprocessor(
      [&](std::vector<int64_t>* sol) {
        call_order.push_back(2);
        if ((*sol)[0] == 1) (*sol)[1] = -5;
      });

  std::vector<int64_t> callback_objectives;
  shared_response->AddSolutionCallback([&](const CpSolverResponse& response) {
    callback_objectives.push_back(response.inner_objective_value());
  });

  // Raw solution (1, 8) has raw cost 25, but polishes to (1, 0) with cost 1,
  // which matches the lower bound and immediately proves OPTIMAL.
  const auto pushed = shared_response->NewSolution({1, 8}, "s1");
  shared_response->Synchronize();
  EXPECT_THAT(call_order, ElementsAre(2, 1));
  EXPECT_THAT(pushed->variable_values, ElementsAre(1, 0));
  EXPECT_THAT(callback_objectives, ElementsAre(1));
  EXPECT_EQ(shared_response->BestSolutionInnerObjectiveValue(),
            IntegerValue(1));
  EXPECT_EQ(shared_response->GetInnerObjectiveUpperBound(), IntegerValue(0));
  EXPECT_TRUE(shared_response->ProblemIsSolved());

  // A second solution (0, 1) has raw cost 3 (< 25) and polished cost 3 (> 1);
  // it must be ignored as non-improving.
  const auto pushed2 = shared_response->NewSolution({0, 1}, "s2");
  EXPECT_THAT(pushed2->variable_values, ElementsAre(0, 1));
  EXPECT_THAT(callback_objectives, ElementsAre(1));

  const CpSolverResponse response = shared_response->GetResponse();
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.inner_objective_value(), 1);
  EXPECT_THAT(response.solution(), ElementsAre(1, 0));
}

TEST(SharedClausesManagerTest, GetRepresentatives) {
  SharedClausesManager manager(/*always_synchronize=*/true);
  EXPECT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));

  // 1 is equivalent to NegatedRef(2).
  manager.AddBinaryClause(/*id=*/0, 2, 1);
  manager.AddBinaryClause(/*id=*/0, 3, 1);
  manager.AddBinaryClause(/*id=*/0, NegatedRef(1), NegatedRef(2));

  EXPECT_THAT(manager.GetRepresentatives(),
              ::testing::ElementsAre(0, 1, NegatedRef(1)));
}

TEST(SharedClausesManagerTest, GetRepresentativesSynchronized) {
  SharedClausesManager manager(/*always_synchronize=*/false);
  EXPECT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));

  // 1 is equivalent to NegatedRef(2).
  manager.AddBinaryClause(/*id=*/0, 2, 1);
  manager.AddBinaryClause(/*id=*/0, 3, 1);
  manager.AddBinaryClause(/*id=*/0, NegatedRef(1), NegatedRef(2));

  EXPECT_THAT(manager.GetRepresentatives(), ::testing::IsEmpty());

  manager.Synchronize();
  EXPECT_THAT(manager.GetRepresentatives(),
              ::testing::ElementsAre(0, 1, NegatedRef(1)));
}

TEST(SharedClausesManagerTest, SyncApi) {
  SharedClausesManager manager(/*always_synchronize=*/true);
  EXPECT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));
  EXPECT_EQ(1, manager.RegisterNewId("", /*may_terminate_early=*/false));

  manager.AddBinaryClause(/*id=*/0, 1, 2);
  std::vector<std::pair<int, int>> new_clauses;
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_EQ(1, new_clauses.size());
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(1, 2)));
  manager.AddBinaryClause(/*id=*/1, 2, 3);
  manager.AddBinaryClause(/*id=*/1, 3, 2);
  manager.AddBinaryClause(/*id=*/0, 0, 1);
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(2, 3),
                                                  std::make_pair(0, 1)));
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(0, 1)));

  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
}

TEST(UniqueClauseStreamTest, AddIgnoresDuplicates) {
  UniqueClauseStream stream;

  EXPECT_TRUE(stream.Add({1, 2, 3}));
  EXPECT_FALSE(stream.Add({3, 2, 1}));
  EXPECT_EQ(stream.NumBufferedLiterals(), 3);
}

TEST(UniqueClauseStreamTest, AddIgnoresInvalidSizeClauses) {
  UniqueClauseStream stream;
  std::vector<int> long_clause;
  long_clause.resize(UniqueClauseStream::kMaxClauseSize + 1);
  for (int i = 0; i < long_clause.size(); ++i) long_clause[i] = i;

  EXPECT_FALSE(stream.Add({2, 1}));
  EXPECT_FALSE(stream.Add(long_clause));
  EXPECT_EQ(stream.NumBufferedLiterals(), 0);
}

TEST(UniqueClauseStreamTest, ExportsShortestClauses) {
  UniqueClauseStream stream;
  for (int i = 0; i < 1024 / 4; ++i) {
    stream.Add({i + 1, i + 256, i + 512, -4});
  }
  for (int i = 0; i < 1024 / 3; ++i) {
    stream.Add({i + 1, i + 256, i + 512});
  }
  for (int i = 0; i < 1024 / 5; ++i) {
    stream.Add({i + 1, i + 256, i + 512, i + 1024, -2048});
  }

  // Batch 1 should be filled with size 3 clauses.
  EXPECT_EQ(stream.NextBatch().size(),
            UniqueClauseStream::kMaxLiteralsPerBatch / 3);
  // Batch 2 should be empty.
  EXPECT_TRUE(stream.NextBatch().empty());
}

TEST(UniqueClauseStreamTest, DropsClauses) {
  UniqueClauseStream stream;
  for (int i = 0; i < 256 / 4; ++i) {
    stream.Add({i + 1, i + 256, i + 512, -4});
  }
  for (int i = 0; i < UniqueClauseStream::kMaxLiteralsPerBatch / 3; ++i) {
    stream.Add({i + 1, i + 256, i + 512});
  }
  for (int i = 0; i < 1024 * 1024 / 5; ++i) {
    stream.Add({i + 1, i + 256, i + 512, i + 1024, -2048});
  }

  EXPECT_GT(stream.NumBufferedLiterals(),
            UniqueClauseStream::kMaxLiteralsPerBatch - 5);
  // Batch should be filled with size 3 clauses.
  EXPECT_EQ(stream.NextBatch().size(),
            UniqueClauseStream::kMaxLiteralsPerBatch / 3);
  EXPECT_TRUE(stream.NextBatch().empty());
}

TEST(SharedClausesManagerTest, NonSyncApi) {
  SharedClausesManager manager(/*always_synchronize=*/false);
  EXPECT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));
  EXPECT_EQ(1, manager.RegisterNewId("", /*may_terminate_early=*/false));

  manager.AddBinaryClause(/*id=*/0, 1, 2);
  std::vector<std::pair<int, int>> new_clauses;
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());

  manager.Synchronize();
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_EQ(1, new_clauses.size());
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(1, 2)));
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_EQ(1, new_clauses.size());
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(1, 2)));

  manager.AddBinaryClause(/*id=*/1, 2, 3);
  manager.AddBinaryClause(/*id=*/1, 3, 2);
  manager.AddBinaryClause(/*id=*/0, 0, 1);

  // Not synced.
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());

  // After sync.
  manager.Synchronize();
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(0, 1),
                                                  std::make_pair(2, 3)));
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_THAT(new_clauses, ::testing::ElementsAre(std::make_pair(0, 1),
                                                  std::make_pair(2, 3)));

  // Not synced.
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());

  // After sync.
  manager.Synchronize();
  manager.GetUnseenBinaryClauses(/*id=*/0, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
  manager.GetUnseenBinaryClauses(/*id=*/1, &new_clauses);
  EXPECT_TRUE(new_clauses.empty());
}

TEST(SharedClausesManagerTest, ShareGlueClauses) {
  SharedClausesManager manager(/*always_synchronize=*/true);
  ASSERT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));
  ASSERT_EQ(1, manager.RegisterNewId("", /*may_terminate_early=*/false));
  UniqueClauseStream stream0;
  UniqueClauseStream stream1;
  // Add a bunch of clauses that will skip a batch.
  for (int i = 0; i < UniqueClauseStream::kMaxLiteralsPerBatch / 8; ++i) {
    EXPECT_TRUE(stream0.Add({1, 2, 3, 4, 5, 6, 7, i + 8}));
  }
  EXPECT_EQ(stream0.NumBufferedLiterals(),
            UniqueClauseStream::kMaxLiteralsPerBatch);
  // Fill 1 batch of shorter clauses.
  for (int i = 0; i < UniqueClauseStream::kMaxLiteralsPerBatch / 4; ++i) {
    stream1.Add({1, 2, 3, i + 4});
  }
  manager.AddBatch(0, stream0.NextBatch());
  manager.AddBatch(1, stream1.NextBatch());
  manager.Synchronize();

  EXPECT_THAT(manager.GetUnseenClauses(0),
              ::testing::SizeIs(UniqueClauseStream::kMaxLiteralsPerBatch / 4));
  EXPECT_THAT(manager.GetUnseenClauses(1),
              ::testing::SizeIs(UniqueClauseStream::kMaxLiteralsPerBatch / 4));
  EXPECT_THAT(manager.GetUnseenClauses(0), ::testing::IsEmpty());
  EXPECT_THAT(manager.GetUnseenClauses(1), ::testing::IsEmpty());
}

TEST(SharedClausesManagerTest, LbdThresholdIncrease) {
  SharedClausesManager manager(/*always_synchronize=*/true);
  ASSERT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));
  ASSERT_EQ(1, manager.RegisterNewId("", /*may_terminate_early=*/false));
  UniqueClauseStream stream0;
  UniqueClauseStream stream1;
  const int kExpectedClauses = UniqueClauseStream::kMaxLiteralsPerBatch / 5;
  for (int i = 0; i < kExpectedClauses; ++i) {
    stream0.Add({i + 1, i + 513, 2048, 2049, -10});
    stream1.Add({i + 1, i + 513, 2048, 2049, -10});
  }
  manager.AddBatch(0, stream0.NextBatch());
  manager.AddBatch(1, stream1.NextBatch());
  manager.Synchronize();

  EXPECT_THAT(manager.GetUnseenClauses(0), ::testing::SizeIs(kExpectedClauses));
  EXPECT_THAT(manager.GetUnseenClauses(1), ::testing::SizeIs(kExpectedClauses));
  EXPECT_EQ(stream0.lbd_threshold(), 2);
  EXPECT_EQ(stream1.lbd_threshold(), 2);
  manager.Synchronize();
  manager.AddBatch(0, stream0.NextBatch());
  manager.AddBatch(1, stream1.NextBatch());
  EXPECT_THAT(manager.GetUnseenClauses(0), ::testing::IsEmpty());
  EXPECT_THAT(manager.GetUnseenClauses(1), ::testing::IsEmpty());
  EXPECT_EQ(stream0.lbd_threshold(), 3);
  EXPECT_EQ(stream1.lbd_threshold(), 3);
}

TEST(SharedClausesManagerTest, LbdThresholdDecrease) {
  SharedClausesManager manager(/*always_synchronize=*/true);
  ASSERT_EQ(0, manager.RegisterNewId("", /*may_terminate_early=*/false));
  ASSERT_EQ(1, manager.RegisterNewId("", /*may_terminate_early=*/false));
  UniqueClauseStream stream0;
  UniqueClauseStream stream1;

  manager.AddBatch(0, stream0.NextBatch());
  manager.AddBatch(1, stream1.NextBatch());
  const int kSize4Clauses = UniqueClauseStream::kMaxLiteralsPerBatch / 4 / 2;
  const int kSize5ClausesAdded = UniqueClauseStream::kMaxLiteralsPerBatch / 5;
  // Then add 1/2 batch of size 4 clauses to each worker.
  for (int i = 0; i < kSize4Clauses; ++i) {
    stream0.Add({i + 1, i + 512, 2048, 2049});
    stream1.Add({i + 1, i + 513, 2048, -123});
  }
  // Then add loads of longer clauses to just stream0.
  for (int i = 0; i < kSize5ClausesAdded; ++i) {
    stream0.Add({i + 1, 2, 3, -10, 12});
  }

  EXPECT_EQ(stream0.lbd_threshold(), 3);
  EXPECT_EQ(stream1.lbd_threshold(), 3);
  manager.AddBatch(0, stream0.NextBatch());
  manager.AddBatch(1, stream1.NextBatch());
  manager.Synchronize();
  EXPECT_THAT(manager.GetUnseenClauses(0),
              ::testing::SizeIs(2 * kSize4Clauses));
  EXPECT_THAT(manager.GetUnseenClauses(1),
              ::testing::SizeIs(2 * kSize4Clauses));
  EXPECT_EQ(stream0.lbd_threshold(), 2);
}

TEST(SharedLinear2BoundsTest, ImportersSeeAllUpdatesAcrossCompressions) {
  SharedLinear2Bounds shared;
  const int id = shared.RegisterNewId("exporter");
  const int fast = shared.RegisterNewImportId("fast");
  const int slow = shared.RegisterNewImportId("slow");
  const auto key = [](int var0, int var1) {
    SharedLinear2Bounds::Key key;
    key.vars[0] = var0;
    key.vars[1] = var1;
    key.coeffs[0] = 1;
    key.coeffs[1] = -1;
    return key;
  };

  shared.Add(id, key(0, 1), 0, 10);
  shared.Add(id, key(0, 2), 0, 10);
  EXPECT_EQ(shared.NewlyUpdatedBounds(fast).size(), 2);
  EXPECT_EQ(shared.NewlyUpdatedBounds(slow).size(), 2);

  // Both importers read everything, so the next call compresses. The indices
  // of the importers must stay consistent.
  shared.Add(id, key(0, 1), 0, 5);
  const auto fast_bounds = shared.NewlyUpdatedBounds(fast);
  ASSERT_EQ(fast_bounds.size(), 1);
  EXPECT_EQ(fast_bounds[0].first, key(0, 1));
  EXPECT_THAT(fast_bounds[0].second, Pair(IntegerValue(0), IntegerValue(5)));
  EXPECT_TRUE(shared.NewlyUpdatedBounds(fast).empty());

  shared.Add(id, key(1, 2), 3, 3);
  EXPECT_EQ(shared.NewlyUpdatedBounds(fast).size(), 1);
  const auto slow_bounds = shared.NewlyUpdatedBounds(slow);
  ASSERT_EQ(slow_bounds.size(), 2);
  EXPECT_EQ(slow_bounds[0].first, key(0, 1));
  EXPECT_EQ(slow_bounds[1].first, key(1, 2));
  EXPECT_TRUE(shared.NewlyUpdatedBounds(slow).empty());
  EXPECT_TRUE(shared.NewlyUpdatedBounds(fast).empty());
}

TEST(SharedLinear2BoundsTest, LateImporterReadsAllBounds) {
  SharedLinear2Bounds shared;
  const int id = shared.RegisterNewId("exporter");
  const int early = shared.RegisterNewImportId("early");
  SharedLinear2Bounds::Key key0;
  key0.vars[0] = 0;
  key0.vars[1] = 1;
  key0.coeffs[0] = 1;
  key0.coeffs[1] = 1;
  SharedLinear2Bounds::Key key1 = key0;
  key1.vars[1] = 2;
  shared.Add(id, key0, 0, 10);
  shared.Add(id, key1, 0, 10);
  shared.Add(id, key0, 0, 8);
  EXPECT_EQ(shared.NewlyUpdatedBounds(early).size(), 2);
  // This compresses newly_updated_keys_ since the only importer read it all.
  EXPECT_TRUE(shared.NewlyUpdatedBounds(early).empty());

  // The first import reads all the bounds, sorted by key.
  const int late = shared.RegisterNewImportId("late");
  EXPECT_THAT(shared.NewlyUpdatedBounds(late),
              ElementsAre(Pair(key0, Pair(IntegerValue(0), IntegerValue(8))),
                          Pair(key1, Pair(IntegerValue(0), IntegerValue(10)))));
  EXPECT_TRUE(shared.NewlyUpdatedBounds(late).empty());
}

TEST(SharedLinear2BoundsTest, UnregisteredImporterDoesNotBlockCompression) {
  SharedLinear2Bounds shared;
  const int id = shared.RegisterNewId("exporter");
  const int active = shared.RegisterNewImportId("active");
  const int done = shared.RegisterNewImportId("done");
  SharedLinear2Bounds::Key key;
  key.vars[0] = 0;
  key.coeffs[0] = 1;
  key.coeffs[1] = -1;
  const auto add_new_key = [&](int var1) {
    key.vars[1] = var1;
    shared.Add(id, key, IntegerValue(0), IntegerValue(10));
  };
  add_new_key(1);
  EXPECT_EQ(shared.NewlyUpdatedBounds(active).size(), 1);
  EXPECT_EQ(shared.NewlyUpdatedBounds(done).size(), 1);

  // The second importer stops reading, so the updates are kept for it.
  for (int var1 = 2; var1 < 6; ++var1) add_new_key(var1);
  EXPECT_EQ(shared.NewlyUpdatedBounds(active).size(), 4);
  EXPECT_EQ(shared.NumUnreadUpdates(), 4);

  // Once it is unregistered, they can be forgotten.
  shared.UnregisterImportId(done);
  EXPECT_TRUE(shared.NewlyUpdatedBounds(active).empty());
  EXPECT_EQ(shared.NumUnreadUpdates(), 0);
}

TEST(SharedLinear2BoundsTest, CompressesOnlyWhenHalfTheUpdatesWereRead) {
  SharedLinear2Bounds shared;
  const int id = shared.RegisterNewId("exporter");
  const int fast = shared.RegisterNewImportId("fast");
  const int slow = shared.RegisterNewImportId("slow");
  SharedLinear2Bounds::Key key;
  key.vars[0] = 0;
  key.coeffs[0] = 1;
  key.coeffs[1] = -1;
  const auto add_new_keys = [&](int begin, int end) {
    for (int var1 = begin; var1 < end; ++var1) {
      key.vars[1] = var1;
      shared.Add(id, key, IntegerValue(0), IntegerValue(10));
    }
  };
  add_new_keys(1, 5);
  EXPECT_EQ(shared.NewlyUpdatedBounds(fast).size(), 4);
  EXPECT_EQ(shared.NewlyUpdatedBounds(slow).size(), 4);
  add_new_keys(5, 9);
  EXPECT_EQ(shared.NewlyUpdatedBounds(fast).size(), 4);
  EXPECT_EQ(shared.NewlyUpdatedBounds(slow).size(), 4);
  EXPECT_EQ(shared.NumUnreadUpdates(), 4);

  // The first 4 of the 10 updates were read by both importers, but this is
  // less than half of them, so we do not compress yet.
  add_new_keys(9, 15);
  EXPECT_EQ(shared.NewlyUpdatedBounds(fast).size(), 6);
  EXPECT_EQ(shared.NumUnreadUpdates(), 10);

  // Once both importers read everything, all the updates are removed.
  EXPECT_EQ(shared.NewlyUpdatedBounds(slow).size(), 6);
  EXPECT_TRUE(shared.NewlyUpdatedBounds(fast).empty());
  EXPECT_EQ(shared.NumUnreadUpdates(), 0);
}

TEST(SharedResponseManagerTest, GapLimitDoesNotRoundToZeroAboveTwoTo53) {
  // With objective values above 2^53, 2^54 and 2^54 + 1 round to the same
  // double, but the true integer gap is 1 (> absolute_gap_limit = 1e-4).
  constexpr int64_t kBase = int64_t{1} << 54;
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0 ]
      coeffs: [ 1 ]
    })pb");

  Model model;
  SatParameters params;
  params.set_absolute_gap_limit(1e-4);
  params.set_relative_gap_limit(0.0);
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->SetGapLimitsFromParameters(params);
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(kBase),
                                              IntegerValue(kBase + 1));
  shared_response->NewSolution({kBase + 1}, "hint");
  shared_response->Synchronize();

  EXPECT_EQ(shared_response->GetResponse().status(), CpSolverStatus::FEASIBLE);
  EXPECT_FALSE(shared_response->ProblemIsSolved());

  // Reaching the exact lower bound still proves OPTIMAL.
  shared_response->NewSolution({kBase}, "opt");
  shared_response->Synchronize();
  EXPECT_EQ(shared_response->GetResponse().status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(shared_response->GetResponse().inner_objective_value(), kBase);
}

TEST(SharedResponseManagerTest, GapLimitWithLargeOffsetAndScaling) {
  const CpModelProto model_proto = ParseTestProto(R"pb(
    objective: {
      vars: [ 0 ]
      coeffs: [ 1 ]
      offset: 1e18
      scaling_factor: 1e-5
    })pb");

  Model model;
  SatParameters params;
  params.set_absolute_gap_limit(1e-4);
  params.set_relative_gap_limit(0.0);
  auto* shared_response = model.GetOrCreate<SharedResponseManager>();
  shared_response->InitializeObjective(model_proto);
  shared_response->SetGapLimitsFromParameters(params);

  // Integer gap 20 * 1e-5 = 2e-4 > 1e-4: must remain FEASIBLE despite 1e18
  // offset.
  shared_response->UpdateInnerObjectiveBounds("", IntegerValue(0),
                                              IntegerValue(100));
  shared_response->NewSolution({20}, "s1");
  shared_response->Synchronize();
  EXPECT_EQ(shared_response->GetResponse().status(), CpSolverStatus::FEASIBLE);

  // Integer gap 5 * 1e-5 = 5e-5 <= 1e-4: must reach OPTIMAL.
  shared_response->NewSolution({5}, "s2");
  shared_response->Synchronize();
  EXPECT_EQ(shared_response->GetResponse().status(), CpSolverStatus::OPTIMAL);
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
