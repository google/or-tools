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

#include "ortools/bop/bop_lns.h"

#include <random>

#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "gtest/gtest.h"
#include "ortools/bop/boolean_problem.pb.h"
#include "ortools/bop/bop_base.h"
#include "ortools/bop/bop_solution.h"
#include "ortools/bop/bop_types.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_base.h"
#include "ortools/sat/sat_solver.h"

namespace operations_research {
namespace bop {
namespace {

LinearBooleanProblem MakeProblemWithChain(int num_vars, int chain_start) {
  LinearBooleanProblem problem;
  problem.set_name("relation_graph_lns_test");
  problem.set_num_variables(num_vars);
  // Connect variables [chain_start, num_vars) via 2-literal constraints so that
  // RelationGraphBasedNeighborhood (kSizeThreshold = 0.1) relaxes variables in
  // the chain while keeping [0, chain_start) unrelaxed when the BFS starts in
  // the chain.
  for (int v = chain_start; v + 1 < num_vars; ++v) {
    LinearBooleanConstraint* ct = problem.add_constraints();
    // v + (v+1) >= 1 (satisfied by all-true solution).
    // Note: LinearBooleanConstraint uses 1-based positive variable indices.
    ct->add_literals(v + 1);
    ct->add_coefficients(1);
    ct->add_literals(v + 2);
    ct->add_coefficients(1);
    ct->set_lower_bound(1);
  }
  return problem;
}

void SetAllTrueSolution(const LinearBooleanProblem& problem,
                        ProblemState* state) {
  LearnedInfo learned_info(problem);
  for (int i = 0; i < problem.num_variables(); ++i) {
    learned_info.solution.SetValue(VariableIndex(i), true);
  }
  EXPECT_TRUE(learned_info.solution.IsFeasible());
  state->MergeLearnedInfo(learned_info, BopOptimizerBase::SOLUTION_FOUND);
  EXPECT_TRUE(state->solution().IsFeasible());
}

// Reproduces a crash where EnqueueDecisionAndBacktrackOnConflict backjumps to
// level 0 and propagates multiple relaxed variables at level 0 while
// CurrentDecisionLevel() > 0. Previously, RelationGraphBasedNeighborhood called
// Backtrack(CurrentDecisionLevel() - 1) repeatedly in the loop without checking
// the variable's assignment level or breaking, calling Backtrack(-1).
TEST(RelationGraphBasedNeighborhoodTest,
     DoesNotCrashWhenConflictPropagatesRelaxedVarsAtLevelZero) {
  constexpr int kNumVars = 30;
  constexpr int kChainStart = 3;
  const LinearBooleanProblem problem =
      MakeProblemWithChain(kNumVars, kChainStart);
  ProblemState state(problem);
  SetAllTrueSolution(problem, &state);

  int chain_seeds_tested = 0;
  for (int seed = 0; seed < 10; ++seed) {
    sat::SatSolver sat_solver;
    sat_solver.SetNumVariables(kNumVars);
    // v1 => v2 and v1 => ~v2: unassigned at level 0, but deciding v1 = true
    // conflicts and backjumps to level 0, asserting ~v1 at level 0.
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), true));
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), false));
    // ~v1 => v_i for all chain variables so all relaxed chain variables are
    // propagated at level 0 upon the conflict on v1, while v0 is reapplied at
    // level 1.
    for (int v = kChainStart; v < kNumVars; ++v) {
      sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), true),
                                 sat::Literal(sat::BooleanVariable(v), true));
    }

    std::mt19937 random(seed);
    std::mt19937 random_probe(seed);
    absl::BitGenRef probe_ref(random_probe);
    const bool starts_in_chain =
        absl::Uniform(probe_ref, 0, kNumVars) >= kChainStart;

    RelationGraphBasedNeighborhood generator_impl(problem, random);
    NeighborhoodGenerator& generator = generator_impl;
    generator.GenerateNeighborhood(state, /*difficulty=*/0.5, &sat_solver);

    EXPECT_FALSE(sat_solver.ModelIsUnsat());
    EXPECT_GE(sat_solver.CurrentDecisionLevel(), 0);
    if (starts_in_chain) {
      ++chain_seeds_tested;
      // v0 should remain fixed at level 1 rather than being undone by level-0
      // propagations of relaxed variables.
      EXPECT_TRUE(
          sat_solver.Assignment().VariableIsAssigned(sat::BooleanVariable(0)));
    }
  }
  EXPECT_GT(chain_seeds_tested, 0);
}

// Verifies that if a conflict backjumps to an intermediate level l <
// CurrentDecisionLevel() and propagates a relaxed variable at level l,
// GenerateNeighborhood backtracks to level l - 1 so the relaxed variable is
// actually unassigned.
TEST(RelationGraphBasedNeighborhoodTest,
     BacktracksToAssignmentLevelOfRelaxedVariable) {
  constexpr int kNumVars = 30;
  constexpr int kChainStart = 4;
  const LinearBooleanProblem problem =
      MakeProblemWithChain(kNumVars, kChainStart);
  ProblemState state(problem);
  SetAllTrueSolution(problem, &state);

  int chain_seeds_tested = 0;
  for (int seed = 0; seed < 10; ++seed) {
    sat::SatSolver sat_solver;
    sat_solver.SetNumVariables(kNumVars);
    // Deciding v0 (level 1), v1 (level 2), v2 (level 3):
    // (v0 AND v2) => v3 and (v0 AND v2) => ~v3 forces a conflict backjumping to
    // level 1 with ~v2 asserted at level 1, which then propagates all chain
    // variables at level 1 while v1 is reapplied at level 2.
    sat_solver.AddProblemClause({sat::Literal(sat::BooleanVariable(0), false),
                                 sat::Literal(sat::BooleanVariable(2), false),
                                 sat::Literal(sat::BooleanVariable(3), true)});
    sat_solver.AddProblemClause({sat::Literal(sat::BooleanVariable(0), false),
                                 sat::Literal(sat::BooleanVariable(2), false),
                                 sat::Literal(sat::BooleanVariable(3), false)});
    for (int v = kChainStart; v < kNumVars; ++v) {
      sat_solver.AddProblemClause(
          {sat::Literal(sat::BooleanVariable(0), false),
           sat::Literal(sat::BooleanVariable(2), true),
           sat::Literal(sat::BooleanVariable(v), true)});
    }

    std::mt19937 random(seed);
    std::mt19937 random_probe(seed);
    absl::BitGenRef probe_ref(random_probe);
    const bool starts_in_chain =
        absl::Uniform(probe_ref, 0, kNumVars) >= kChainStart;

    RelationGraphBasedNeighborhood generator_impl(problem, random);
    NeighborhoodGenerator& generator = generator_impl;
    // With difficulty=1.0, starting in the chain relaxes all [kChainStart, 30).
    generator.GenerateNeighborhood(state, /*difficulty=*/1.0, &sat_solver);

    EXPECT_FALSE(sat_solver.ModelIsUnsat());
    if (starts_in_chain) {
      ++chain_seeds_tested;
      for (int v = kChainStart; v < kNumVars; ++v) {
        EXPECT_FALSE(sat_solver.Assignment().VariableIsAssigned(
            sat::BooleanVariable(v)));
      }
    }
  }
  EXPECT_GT(chain_seeds_tested, 0);
}

// Verifies that if [index, trail.Index()) contains a relaxed variable forced at
// level 0 followed by another relaxed variable propagated at a positive level,
// GenerateNeighborhood skips the level-0 propagation and still backtracks to
// unassign the positive-level relaxed variable.
TEST(RelationGraphBasedNeighborhoodTest,
     SkipsLevelZeroRelaxedVarAndBacktracksPositiveLevelRelaxedVar) {
  constexpr int kNumVars = 30;
  constexpr int kChainStart = 3;
  const LinearBooleanProblem problem =
      MakeProblemWithChain(kNumVars, kChainStart);
  ProblemState state(problem);
  SetAllTrueSolution(problem, &state);

  int chain_seeds_tested = 0;
  for (int seed = 0; seed < 10; ++seed) {
    sat::SatSolver sat_solver;
    sat_solver.SetNumVariables(kNumVars);
    // Deciding v1 conflicts and backjumps to level 0, asserting ~v1 and
    // propagating v3 (relaxed) at level 0. Reapplying v0 at level 1 then
    // propagates v4..v29 (relaxed) at level 1 via (~v0 OR v_i) clauses gated on
    // ~v1: (v1 OR ~v0 OR v_i).
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), true));
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), false));
    sat_solver.AddBinaryClause(
        sat::Literal(sat::BooleanVariable(1), true),
        sat::Literal(sat::BooleanVariable(kChainStart), true));
    for (int v = kChainStart + 1; v < kNumVars; ++v) {
      sat_solver.AddProblemClause(
          {sat::Literal(sat::BooleanVariable(1), true),
           sat::Literal(sat::BooleanVariable(0), false),
           sat::Literal(sat::BooleanVariable(v), true)});
    }

    std::mt19937 random(seed);
    std::mt19937 random_probe(seed);
    absl::BitGenRef probe_ref(random_probe);
    const bool starts_in_chain =
        absl::Uniform(probe_ref, 0, kNumVars) >= kChainStart;

    RelationGraphBasedNeighborhood generator_impl(problem, random);
    NeighborhoodGenerator& generator = generator_impl;
    generator.GenerateNeighborhood(state, /*difficulty=*/1.0, &sat_solver);

    EXPECT_FALSE(sat_solver.ModelIsUnsat());
    if (starts_in_chain) {
      ++chain_seeds_tested;
      // v3 is forced at level 0, whereas v0 (and v4..v29 propagated by v0 at
      // level 1) must be unassigned by backtracking to level 0.
      EXPECT_TRUE(sat_solver.Assignment().VariableIsAssigned(
          sat::BooleanVariable(kChainStart)));
      EXPECT_FALSE(
          sat_solver.Assignment().VariableIsAssigned(sat::BooleanVariable(0)));
      for (int v = kChainStart + 1; v < kNumVars; ++v) {
        EXPECT_FALSE(sat_solver.Assignment().VariableIsAssigned(
            sat::BooleanVariable(v)));
      }
    }
  }
  EXPECT_GT(chain_seeds_tested, 0);
}

// Verifies that GenerateNeighborhood exits cleanly when the SAT solver proves
// the model UNSAT mid-loop.
TEST(RelationGraphBasedNeighborhoodTest, HandlesModelBecomingUnsat) {
  constexpr int kNumVars = 30;
  constexpr int kChainStart = 3;
  const LinearBooleanProblem problem =
      MakeProblemWithChain(kNumVars, kChainStart);
  ProblemState state(problem);
  SetAllTrueSolution(problem, &state);

  for (int seed = 0; seed < 10; ++seed) {
    sat::SatSolver sat_solver;
    sat_solver.SetNumVariables(kNumVars);
    // Unsat under 2-step derivation: deciding v1 = true conflicts to ~v1,
    // which forces v2 and ~v2 -> UNSAT.
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), true));
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), false),
                               sat::Literal(sat::BooleanVariable(2), false));
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), true),
                               sat::Literal(sat::BooleanVariable(2), true));
    sat_solver.AddBinaryClause(sat::Literal(sat::BooleanVariable(1), true),
                               sat::Literal(sat::BooleanVariable(2), false));

    std::mt19937 random(seed);
    RelationGraphBasedNeighborhood generator_impl(problem, random);
    NeighborhoodGenerator& generator = generator_impl;
    generator.GenerateNeighborhood(state, /*difficulty=*/0.2, &sat_solver);

    EXPECT_TRUE(sat_solver.ModelIsUnsat());
  }
}

}  // namespace
}  // namespace bop
}  // namespace operations_research
