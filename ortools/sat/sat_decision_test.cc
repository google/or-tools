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

#include "ortools/sat/sat_decision.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"

namespace operations_research {
namespace sat {
namespace {

TEST(SatDecisionPolicyTest, ExternalPreferences) {
  Model model;
  Trail* trail = model.GetOrCreate<Trail>();
  SatDecisionPolicy* decision = model.GetOrCreate<SatDecisionPolicy>();

  const int num_variables = 1000;
  trail->Resize(num_variables);
  decision->IncreaseNumVariables(num_variables);

  // Generate some arbitrary priorities (all different).
  std::vector<std::pair<BooleanVariable, double>> var_with_preference(
      num_variables);
  for (int i = 0; i < num_variables; ++i) {
    var_with_preference[i] = {BooleanVariable(i),
                              static_cast<double>(i) / num_variables};
  }

  absl::BitGen random;
  // Add them in random order.
  std::shuffle(var_with_preference.begin(), var_with_preference.end(), random);
  for (const auto p : var_with_preference) {
    const Literal literal(p.first, true);
    decision->SetAssignmentPreference(literal, p.second);
  }

  // Expect them in decreasing order.
  std::sort(var_with_preference.begin(), var_with_preference.end());
  std::reverse(var_with_preference.begin(), var_with_preference.end());
  for (int i = 0; i < num_variables; ++i) {
    const Literal literal(var_with_preference[i].first, true);
    EXPECT_EQ(literal, decision->NextBranch());
    trail->EnqueueSearchDecision(literal);
  }
}

TEST(SatDecisionPolicyTest, ErwaHeuristic) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* trail = model.GetOrCreate<Trail>();
  auto* decision = model.GetOrCreate<SatDecisionPolicy>();
  sat_solver->SetNumVariables(10);
  params->set_use_erwa_heuristic(true);
  decision->ResetDecisionHeuristic();

  // Default.
  EXPECT_EQ(Literal(BooleanVariable(0), false), decision->NextBranch());

  // Do not return assigned decision.
  // Note that the priority queue tie-breaking is not in order.
  sat_solver->EnqueueDecisionIfNotConflicting(
      Literal(BooleanVariable(0), true));
  EXPECT_EQ(Literal(BooleanVariable(9), false), decision->NextBranch());

  // Let's enqueue some more.
  trail->EnqueueWithUnitReason(Literal(BooleanVariable(1), false));
  trail->EnqueueWithUnitReason(Literal(BooleanVariable(2), true));

  // We can Bump the reason and simulate a conflict.
  decision->BumpVariableActivities({Literal(BooleanVariable(2), true)});
  decision->BeforeConflict(trail->Index());
  sat_solver->Backtrack(0);

  // Now this bumped variable is first, with polarity as assigned.
  EXPECT_EQ(Literal(BooleanVariable(2), true), decision->NextBranch());
}

TEST(SatDecisionPolicyTest, SetTargetPolarityInStablePhase) {
  Model model;
  Trail* trail = model.GetOrCreate<Trail>();
  SatDecisionPolicy* decision = model.GetOrCreate<SatDecisionPolicy>();
  const int num_variables = 100;
  trail->Resize(num_variables);
  decision->IncreaseNumVariables(num_variables);

  for (int i = 0; i < num_variables; ++i) {
    decision->SetTargetPolarityIfUnassigned(Literal(BooleanVariable(i), i % 2));
  }

  decision->SetStablePhase(true);
  for (int i = 0; i < num_variables; ++i) {
    const Literal literal = decision->NextBranch();
    EXPECT_EQ(literal, Literal(BooleanVariable(literal.Variable()),
                               literal.Variable().value() % 2));
    trail->EnqueueSearchDecision(literal);
  }
}

TEST(SatDecisionPolicyTest, SetTargetPolarity) {
  Model model;
  Trail* trail = model.GetOrCreate<Trail>();
  SatDecisionPolicy* decision = model.GetOrCreate<SatDecisionPolicy>();
  const int num_variables = 100;
  trail->Resize(num_variables);
  decision->IncreaseNumVariables(num_variables);

  for (int i = 0; i < num_variables; ++i) {
    decision->SetTargetPolarityIfUnassigned(Literal(BooleanVariable(i), i % 2));
  }

  decision->SetStablePhase(false);
  for (int i = 0; i < num_variables; ++i) {
    const Literal literal = decision->NextBranch();
    EXPECT_EQ(literal, Literal(BooleanVariable(literal.Variable()),
                               literal.Variable().value() % 2));
    trail->EnqueueSearchDecision(literal);
  }
}

TEST(SatDecisionPolicyTest, TestFollowBestPartialAssignment) {
  Model model;
  model.GetOrCreate<SatParameters>()->set_initial_variables_activity(1e9);
  Trail* trail = model.GetOrCreate<Trail>();
  SatDecisionPolicy* decision = model.GetOrCreate<SatDecisionPolicy>();
  const int num_variables = 10;
  trail->Resize(num_variables);
  decision->IncreaseNumVariables(num_variables);

  for (int i = 0; i < num_variables; ++i) {
    decision->SetTargetPolarityIfUnassigned(Literal(BooleanVariable(i), i % 2));
  }
  for (int i = 0; i < num_variables - 1; ++i) {
    // Bump all suffixes of the best partial assignment, so the last element has
    // the highest activity.
    decision->BumpVariableActivities(
        decision->GetBestPartialAssignment().subspan(i));
  }
  decision->ResetActivitiesToFollowBestPartialAssignment();

  decision->SetStablePhase(false);
  for (int i = 0; i < num_variables; ++i) {
    const Literal literal = decision->NextBranch();
    EXPECT_EQ(literal, Literal(BooleanVariable(i), i % 2));
    trail->EnqueueSearchDecision(literal);
  }
}

TEST(SatDecisionPolicyTest, BumpVariableActivitiesWithFactorGuardsAndScaling) {
  // Invalid or non-positive factors are ignored without corrupting activities.
  {
    Model model;
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* decision = model.GetOrCreate<SatDecisionPolicy>();
    sat_solver->SetNumVariables(4);

    const Literal l0(BooleanVariable(0), true);
    const Literal l1(BooleanVariable(1), true);
    sat_solver->EnqueueDecisionIfNotConflicting(l0);
    sat_solver->EnqueueDecisionIfNotConflicting(l1);

    decision->BumpVariableActivities({l0}, 2.0);
    decision->BumpVariableActivities({l1}, 5.0);
    const double a0 = decision->Activity(l0);
    const double a1 = decision->Activity(l1);
    EXPECT_GT(a1, a0);

    for (const double bad_factor :
         {0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
          std::numeric_limits<double>::infinity(),
          -std::numeric_limits<double>::infinity()}) {
      decision->BumpVariableActivities({l0, l1}, bad_factor);
      EXPECT_EQ(decision->Activity(l0), a0);
      EXPECT_EQ(decision->Activity(l1), a1);
    }

    sat_solver->Backtrack(0);
    EXPECT_EQ(decision->NextBranch().Variable(), l1.Variable());
  }

  // Huge max_variable_activity_value + huge factor does not overflow to +inf.
  {
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_max_variable_activity_value(1e300);
    params->set_initial_variables_activity(1e295);
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* decision = model.GetOrCreate<SatDecisionPolicy>();
    sat_solver->SetNumVariables(4);

    const Literal l0(BooleanVariable(0), true);
    const Literal l1(BooleanVariable(1), true);
    sat_solver->EnqueueDecisionIfNotConflicting(l0);
    sat_solver->EnqueueDecisionIfNotConflicting(l1);

    decision->BumpVariableActivities({l0, l1}, 1e18);
    EXPECT_TRUE(std::isfinite(decision->Activity(l0)));
    EXPECT_TRUE(std::isfinite(decision->Activity(l1)));
    EXPECT_LE(decision->Activity(l0), 1e300);
    EXPECT_LE(decision->Activity(l1), 1e300);

    sat_solver->Backtrack(0);
    EXPECT_NO_FATAL_FAILURE(decision->NextBranch());
  }

  // Small max_variable_activity_value + large factor rescales cleanly.
  for (const double max_val : {10.0, 0.5}) {
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_max_variable_activity_value(max_val);
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* decision = model.GetOrCreate<SatDecisionPolicy>();
    sat_solver->SetNumVariables(6);

    std::vector<Literal> lits;
    for (int i = 0; i < 6; ++i) {
      lits.push_back(Literal(BooleanVariable(i), true));
      sat_solver->EnqueueDecisionIfNotConflicting(lits.back());
    }

    decision->BumpVariableActivities(lits, 1e18);
    for (const Literal lit : lits) {
      EXPECT_TRUE(std::isfinite(decision->Activity(lit)));
      EXPECT_LE(decision->Activity(lit), max_val);
      EXPECT_GT(decision->Activity(lit), 0.0);
    }

    sat_solver->Backtrack(0);
    EXPECT_NO_FATAL_FAILURE(decision->NextBranch());
  }

  // ERWA heuristic delegates to the unweighted overload.
  {
    Model model;
    auto* params = model.GetOrCreate<SatParameters>();
    params->set_use_erwa_heuristic(true);
    auto* sat_solver = model.GetOrCreate<SatSolver>();
    auto* decision = model.GetOrCreate<SatDecisionPolicy>();
    sat_solver->SetNumVariables(4);
    decision->ResetDecisionHeuristic();

    const Literal l2(BooleanVariable(2), true);
    sat_solver->EnqueueDecisionIfNotConflicting(l2);
    decision->BumpVariableActivities({l2}, 10.0);
    decision->BeforeConflict(model.GetOrCreate<Trail>()->Index());
    sat_solver->Backtrack(0);
    EXPECT_EQ(decision->NextBranch(), l2);
  }
}

TEST(SatDecisionPolicyTest, ExploitLsHintsWithProtoMapping) {
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_polarity_exploit_ls_hints(true);
  params->set_polarity_rephase_increment(1);
  params->set_initial_polarity(SatParameters::POLARITY_FALSE);

  Trail* trail = model.GetOrCreate<Trail>();
  SatDecisionPolicy* decision = model.GetOrCreate<SatDecisionPolicy>();
  // Use more SAT variables than proto variables to exercise explicit mapping.
  const int num_sat_vars = 5;
  trail->Resize(num_sat_vars);
  decision->IncreaseNumVariables(num_sat_vars);
  decision->ResetDecisionHeuristic();
  // Proto var 0 -> +b1, proto var 1 -> -b3 (negated), proto var 2 -> +b4.
  decision->SetProtoVarToLiteralMapping({
      {0, Literal(BooleanVariable(1), true)},
      {1, Literal(BooleanVariable(3), false)},
      {2, Literal(BooleanVariable(4), true)},
  });

  auto* ls_hints = model.GetOrCreate<SharedLsSolutionRepository>();
  // Proto values: v0=1 (+b1 -> true), v1=1 (-b3 -> b3=false), v2=0 (+b4 ->
  // false).
  ls_hints->AddSolution({1, 1, 0}, /*num_violations=*/1);
  ls_hints->Synchronize();

  // Drive RephaseIfNeeded() to polarity_phase_ == 7 (LS hint phase).
  // Phase k triggers after k conflicts (increment=1), so total conflicts to
  // reach phase 7 is 1 + 2 + 3 + 4 + 5 + 6 + 7 = 28.
  for (int i = 0; i < 28; ++i) {
    decision->BeforeConflict(0);
  }

  decision->SetStablePhase(false);
  std::vector<int> chosen(num_sat_vars, -1);
  for (int i = 0; i < num_sat_vars; ++i) {
    const Literal lit = decision->NextBranch();
    chosen[lit.Variable().value()] = lit.IsPositive() ? 1 : 0;
    trail->EnqueueSearchDecision(lit);
  }
  EXPECT_EQ(chosen[1], 1);
  EXPECT_EQ(chosen[3], 0);
  EXPECT_EQ(chosen[4], 0);
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
