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

#include "ortools/sat/clause.h"

#include <algorithm>
#include <numeric>
#include <optional>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/util/strong_integers.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::ElementsAre;

template <typename... Args>
auto LiteralsAre(Args... literals) {
  return ::testing::ElementsAre(Literal(literals)...);
}

template <typename... Args>
auto UnorderedLiteralsAre(Args... literals) {
  return ::testing::UnorderedElementsAre(Literal(literals)...);
}

BinaryClause MakeBinaryClause(int a, int b) {
  return BinaryClause(Literal(a), Literal(b));
}

TEST(BinaryClauseManagerTest, BasicTest) {
  BinaryClauseManager manager;
  manager.Add(MakeBinaryClause(+2, +3));
  manager.Add(MakeBinaryClause(+3, +2));  // dup
  manager.Add(MakeBinaryClause(+1, +4));
  manager.Add(MakeBinaryClause(+5, +4));
  manager.Add(MakeBinaryClause(+4, +1));  // dup
  manager.Add(MakeBinaryClause(+2, +3));  // dup
  EXPECT_EQ(3, manager.NumClauses());
  EXPECT_THAT(manager.newly_added(),
              ElementsAre(MakeBinaryClause(+2, +3), MakeBinaryClause(+1, +4),
                          MakeBinaryClause(+5, +4)));
  manager.ClearNewlyAdded();
  EXPECT_TRUE(manager.newly_added().empty());
  manager.Add(MakeBinaryClause(-1, +2));
  EXPECT_EQ(4, manager.NumClauses());
  EXPECT_THAT(manager.newly_added(), ElementsAre(MakeBinaryClause(-1, +2)));
}

TEST(BinaryImplicationGraphTest, BasicUnsatSccTest) {
  Model model;
  model.GetOrCreate<Trail>()->Resize(10);
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(10);
  // These are implications.
  graph->AddBinaryClause(Literal(+1).Negated(), Literal(+2));
  graph->AddBinaryClause(Literal(+2).Negated(), Literal(+3));
  graph->AddBinaryClause(Literal(+3).Negated(), Literal(-1));
  graph->AddBinaryClause(Literal(-1).Negated(), Literal(+4));
  graph->AddBinaryClause(Literal(+4).Negated(), Literal(+1));
  EXPECT_FALSE(graph->DetectEquivalences());
}

TEST(BinaryImplicationGraphTest, IssueFoundOnMipLibTest) {
  Model model;
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  model.GetOrCreate<SatSolver>()->SetNumVariables(10);
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, -3, -4})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +4, +5})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, -2, -3, +4, +5})));
  EXPECT_TRUE(graph->DetectEquivalences());
}

TEST(BinaryImplicationGraphTest, DetectEquivalences) {
  // We take a bunch of random permutations, equivalence classes will be cycles.
  // We make sure the representative of x and not(x) are always negations of
  // each other.
  absl::BitGen random;
  for (int num_passes = 0; num_passes < 10; ++num_passes) {
    Model model;
    auto* graph = model.GetOrCreate<BinaryImplicationGraph>();

    const int size = 1000;
    model.GetOrCreate<SatSolver>()->SetNumVariables(size);
    std::vector<int> permutation(size);
    std::iota(permutation.begin(), permutation.end(), 0);
    std::shuffle(permutation.begin(), permutation.end(), random);
    for (int i = 0; i < size; ++i) {
      // i => permutation[i].
      const int signed_value = i + 1;
      const int signed_image = permutation[i] + 1;
      graph->AddBinaryClause(Literal(signed_value).Negated(),
                             Literal(signed_image));
    }

    EXPECT_TRUE(graph->DetectEquivalences());
    int num_classes = 0;
    for (int i = 0; i < size; ++i) {
      const int signed_value = i + 1;
      if (graph->RepresentativeOf(Literal(signed_value)) ==
          Literal(signed_value)) {
        ++num_classes;
      } else {
        EXPECT_EQ(graph->RepresentativeOf(Literal(signed_value)).Negated(),
                  graph->RepresentativeOf(Literal(signed_value).Negated()));
      }
    }

    // It is unlikely that std::shuffle() produces the identity permutation, so
    // this is not flaky and shows that there is some detection going on.
    EXPECT_GT(num_classes, 0);
    EXPECT_LT(num_classes, size);
  }
}

TEST(BinaryImplicationGraphTest, DetectEquivalencesWithAtMostOnes) {
  Model model;
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  model.GetOrCreate<SatSolver>()->SetNumVariables(10);

  // 2 and 4 are equivalent. They actually must be true in this setting.
  EXPECT_TRUE(graph->AddAtMostOne(Literals({1, 2, 3})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({1, 4, 3})));
  graph->AddBinaryClause(Literal(1), Literal(4));
  graph->AddBinaryClause(Literal(3), Literal(2));

  const auto& assignment = model.GetOrCreate<Trail>()->Assignment();
  EXPECT_TRUE(graph->DetectEquivalences());
  EXPECT_TRUE(assignment.LiteralIsTrue(Literal(2)));
  EXPECT_TRUE(assignment.LiteralIsTrue(Literal(4)));
  EXPECT_TRUE(assignment.LiteralIsFalse(Literal(1)));
  EXPECT_TRUE(assignment.LiteralIsFalse(Literal(3)));
}

TEST(BinaryImplicationGraphTest, TransitiveReduction) {
  Model model;
  model.GetOrCreate<SatSolver>()->SetNumVariables(10);
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();

  for (BooleanVariable i(0); i < 10; ++i) {
    for (BooleanVariable j(i + 1); j < 10; ++j) {
      // i => j
      graph->AddBinaryClause(Literal(i, false), Literal(j, true));
    }

    // These trivial clauses are filtered.
    graph->AddBinaryClause(Literal(i, false), Literal(i, true));
  }

  EXPECT_EQ(graph->ComputeNumImplicationsForLog(), 10 * 9);
  EXPECT_TRUE(graph->ComputeTransitiveReduction());
  EXPECT_EQ(graph->ComputeNumImplicationsForLog(), 9 * 2);
}

// This basically just tests our DCHECKs.
TEST(BinaryImplicationGraphTest, BasicRandomTransitiveReduction) {
  Model model;
  const int num_vars = 200;
  model.GetOrCreate<SatSolver>()->SetNumVariables(num_vars);
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();

  // We add a lot of a => b (we might not have a DAG).
  absl::BitGen random;
  int num_added = 0;
  for (int i = 0; i < 10'000; ++i) {
    const BooleanVariable a(absl::Uniform<int>(random, 0, num_vars));
    const BooleanVariable b(absl::Uniform<int>(random, 0, num_vars));
    if (a == b) continue;
    ++num_added;
    graph->AddImplication(Literal(a, true), Literal(b, true));
  }

  EXPECT_EQ(graph->ComputeNumImplicationsForLog(), 2 * num_added);
  EXPECT_TRUE(graph->ComputeTransitiveReduction());
  EXPECT_LT(graph->ComputeNumImplicationsForLog(), num_added);
}

// We generate a random 2-SAT problem, and check that the propagation is
// unchanged whether or not the graph is reduced.
TEST(BinaryImplicationGraph, RandomTransitiveReduction) {
  // This leads to a non-trivial 2-SAT space with more than just all zero
  // and all 1 as solution.
  const int num_variables = 100;
  const int num_constraints = 200;

  Model model1;
  Model model2;
  auto* sat1 = model1.GetOrCreate<SatSolver>();
  auto* sat2 = model2.GetOrCreate<SatSolver>();
  sat1->SetNumVariables(num_variables);
  sat2->SetNumVariables(num_variables);

  absl::BitGen random;
  for (int i = 0; i < num_constraints; ++i) {
    // Because we only use positive literals, we are never UNSAT.
    const Literal a =
        Literal(BooleanVariable(absl::Uniform(random, 0, num_variables)), true);
    const Literal b =
        Literal(BooleanVariable(absl::Uniform(random, 0, num_variables)), true);

    // a => b.
    sat1->AddBinaryClause(a.Negated(), b);
    sat2->AddBinaryClause(a.Negated(), b);
    sat2->AddBinaryClause(a.Negated(), b);
  }

  auto* graph2 = model2.GetOrCreate<BinaryImplicationGraph>();
  EXPECT_TRUE(graph2->ComputeTransitiveReduction());
  EXPECT_TRUE(sat1->Propagate());
  EXPECT_TRUE(sat2->Propagate());

  absl::flat_hash_set<LiteralIndex> propagated;
  for (BooleanVariable var(0); var < num_variables; ++var) {
    sat1->Backtrack(0);
    sat2->Backtrack(0);
    sat1->EnqueueDecisionIfNotConflicting(Literal(var, true));
    sat2->EnqueueDecisionIfNotConflicting(Literal(var, true));
    EXPECT_EQ(sat1->LiteralTrail().Index(), sat2->LiteralTrail().Index());
    propagated.clear();
    for (int i = 0; i < sat1->LiteralTrail().Index(); ++i) {
      propagated.insert(sat1->LiteralTrail()[i].Index());
    }
    for (int i = 0; i < sat2->LiteralTrail().Index(); ++i) {
      EXPECT_TRUE(propagated.contains(sat2->LiteralTrail()[i].Index()));
    }
  }
}

TEST(BinaryImplicationGraphTest, BasicCliqueDetection) {
  std::vector<std::vector<Literal>> at_most_ones;
  at_most_ones.push_back({Literal(+1), Literal(+2)});
  at_most_ones.push_back({Literal(+1), Literal(+3)});
  at_most_ones.push_back({Literal(+2), Literal(+3)});

  Model model;
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(10);
  model.GetOrCreate<Trail>()->Resize(10);
  for (const std::vector<Literal>& at_most_one : at_most_ones) {
    EXPECT_TRUE(graph->AddAtMostOne(at_most_one));
  }
  EXPECT_TRUE(graph->TransformIntoMaxCliques(&at_most_ones));
  EXPECT_THAT(at_most_ones[0], LiteralsAre(+1, +2, +3));
  EXPECT_TRUE(at_most_ones[1].empty());
  EXPECT_TRUE(at_most_ones[2].empty());
}

TEST(BinaryImplicationGraphTest, CliqueDetectionAndDuplicates) {
  std::vector<std::vector<Literal>> at_most_ones;
  at_most_ones.push_back({Literal(+1), Literal(+2)});
  at_most_ones.push_back({Literal(+2), Literal(+2)});

  Model model;
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  model.GetOrCreate<SatSolver>()->SetNumVariables(10);
  for (const std::vector<Literal>& at_most_one : at_most_ones) {
    EXPECT_TRUE(graph->AddAtMostOne(at_most_one));
  }

  // Here we do not change the clique.
  EXPECT_TRUE(graph->TransformIntoMaxCliques(&at_most_ones));
  EXPECT_THAT(at_most_ones,
              ElementsAre(LiteralsAre(+1, +2), LiteralsAre(+2, +2)));

  // Clique detection calls the SCC which will see that 2 must be false...
  const auto& assignment = model.GetOrCreate<Trail>()->Assignment();
  EXPECT_FALSE(assignment.LiteralIsAssigned(Literal(1)));
  EXPECT_TRUE(assignment.LiteralIsFalse(Literal(2)));
}

TEST(BinaryImplicationGraphTest, AddAtMostOneWithDuplicates) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(10);
  graph->Resize(10);
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +2})));
  EXPECT_TRUE(trail->Assignment().LiteralIsFalse(Literal(+2)));
}

TEST(BinaryImplicationGraphTest, AddAtMostOneWithTriples) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(10);
  graph->Resize(10);
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +2, +2})));
  EXPECT_TRUE(trail->Assignment().LiteralIsFalse(Literal(+2)));
}

TEST(BinaryImplicationGraphTest, AddAtMostOneCornerCase) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(10);
  graph->Resize(10);
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +2, -2})));
  EXPECT_TRUE(trail->Assignment().LiteralIsFalse(Literal(+1)));
  EXPECT_TRUE(trail->Assignment().LiteralIsFalse(Literal(+2)));
  EXPECT_TRUE(trail->Assignment().LiteralIsFalse(Literal(+3)));
}

TEST(BinaryImplicationGraphTest, LargeAtMostOnePropagation) {
  const int kNumVariables = 1e6;

  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(kNumVariables);
  graph->Resize(kNumVariables);

  std::vector<Literal> large_at_most_one;
  for (int i = 0; i < kNumVariables; ++i) {
    large_at_most_one.push_back(Literal(BooleanVariable(i), true));
  }
  EXPECT_TRUE(graph->AddAtMostOne(large_at_most_one));

  const Literal decision = Literal(BooleanVariable(42), true);
  trail->EnqueueSearchDecision(Literal(decision));
  EXPECT_TRUE(graph->Propagate(trail));

  const auto& assignment = trail->Assignment();
  for (int i = 0; i < kNumVariables; ++i) {
    const Literal l = Literal(BooleanVariable(i), true);
    if (i == 42) {
      EXPECT_TRUE(assignment.LiteralIsTrue(l));
    } else {
      EXPECT_TRUE(assignment.LiteralIsFalse(l));
      EXPECT_EQ(trail->Reason(l.Variable()),
                absl::Span<const Literal>({decision.Negated()}));
    }
  }
}

TEST(BinaryImplicationGraphTest, HeuristicAmoPartition) {
  const int kNumVariables = 1e6;

  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  model.GetOrCreate<SatParameters>()->set_at_most_one_max_expansion_size(2);
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(kNumVariables);
  graph->Resize(kNumVariables);

  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +4})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+4, +5, +6, +7})));

  std::vector<Literal> literals = Literals({+1, +2, +5, +6, +7});
  EXPECT_THAT(graph->HeuristicAmoPartition(&literals),
              ElementsAre(UnorderedLiteralsAre(+5, +6, +7),
                          UnorderedLiteralsAre(+1, +2)));

  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +6, +7})));
  EXPECT_THAT(graph->HeuristicAmoPartition(&literals),
              ElementsAre(LiteralsAre(+6, +7, +2, +1)));
}

TEST(BinaryImplicationGraphTest, HeuristicAmoPartitionWithExpandedAmos) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(20);
  graph->Resize(20);

  // With default at_most_one_max_expansion_size (100), these AMOs are expanded
  // into direct binary implications.
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +4})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+5, +6, +7})));

  std::vector<Literal> literals = Literals({+1, +8, +2, +5, +3, +6});
  EXPECT_THAT(graph->HeuristicAmoPartition(&literals),
              testing::UnorderedElementsAre(UnorderedLiteralsAre(+1, +2, +3),
                                            UnorderedLiteralsAre(+5, +6)));
}

TEST(BinaryImplicationGraphTest, RandomImpliedLiteral) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(100);
  graph->Resize(100);

  graph->AddImplication(Literal(+1), Literal(+6));
  graph->AddImplication(Literal(+1), Literal(+7));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +4, +5})));

  absl::flat_hash_set<LiteralIndex> seen;
  for (int i = 0; i < 100; ++i) {
    seen.insert(graph->RandomImpliedLiteral(Literal(+1)));
  }
  EXPECT_THAT(seen, UnorderedLiteralsAre(-2, -4, -5, +6, +7));
}

TEST(BinaryImplicationGraphTest, DetectEquivalencePropagateThings) {
  Model model;
  auto* trail = model.GetOrCreate<Trail>();
  auto* graph = model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(10);
  graph->Resize(10);

  EXPECT_TRUE(graph->AddAtMostOne(Literals({+1, +2, +3, +4})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({-2, -1, +3, +4})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({-4, -1, +2, +3})));
  EXPECT_TRUE(graph->AddAtMostOne(Literals({-3, -1, +2, +4})));
  EXPECT_TRUE(graph->DetectEquivalences());
}

TEST(BinaryImplicationGraphTest, LargeAtMostOneDetectEquivalencesIsLinear) {
  // Construct a large AMO {l_0, ..., l_{k-1}} paired with implications
  // l_i => l_{i+1} (for 0 <= i < k - 1). A single DFS traversal visits every
  // literal l_0 -> l_1 -> ... -> l_{k-1} while all earlier literals remain on
  // the DFS path. With the linear prefix/suffix encoding, SccGraph handles this
  // in O(k) time and memory instead of O(k^2) re-expansions, and detects that
  // l_0 .. l_{k-2} must all be false while l_{k-1} remains unassigned.
  constexpr int kNumVars = 10'000;
  Model model;
  model.GetOrCreate<SatParameters>()->set_at_most_one_max_expansion_size(2);
  Trail* const trail = model.GetOrCreate<Trail>();
  BinaryImplicationGraph* const graph =
      model.GetOrCreate<BinaryImplicationGraph>();
  trail->Resize(kNumVars);
  graph->Resize(kNumVars);

  std::vector<Literal> amo;
  amo.reserve(kNumVars);
  for (int i = 0; i < kNumVars; ++i) {
    amo.push_back(Literal(BooleanVariable(i), true));
  }
  ASSERT_TRUE(graph->AddAtMostOne(amo));
  for (int i = 0; i + 1 < kNumVars; ++i) {
    graph->AddImplication(amo[i], amo[i + 1]);
  }

  ASSERT_TRUE(graph->DetectEquivalences());
  const auto& assignment = trail->Assignment();
  for (int i = 0; i + 1 < kNumVars; ++i) {
    EXPECT_TRUE(assignment.LiteralIsFalse(amo[i])) << "i=" << i;
  }
  EXPECT_FALSE(assignment.LiteralIsAssigned(amo[kNumVars - 1]));
}

TEST(BinaryImplicationGraphTest,
     DetectEquivalencesWithAtMostOnesMatchesExplicitExpansion) {
  absl::BitGen random;
  constexpr int kNumTrials = 50;
  constexpr int kNumVars = 20;
  for (int trial = 0; trial < kNumTrials; ++trial) {
    Model model_amo;
    model_amo.GetOrCreate<SatParameters>()->set_at_most_one_max_expansion_size(
        2);
    Trail* const trail_amo = model_amo.GetOrCreate<Trail>();
    BinaryImplicationGraph* const graph_amo =
        model_amo.GetOrCreate<BinaryImplicationGraph>();
    trail_amo->Resize(kNumVars);
    graph_amo->Resize(kNumVars);

    Model model_exp;
    Trail* const trail_exp = model_exp.GetOrCreate<Trail>();
    BinaryImplicationGraph* const graph_exp =
        model_exp.GetOrCreate<BinaryImplicationGraph>();
    trail_exp->Resize(kNumVars);
    graph_exp->Resize(kNumVars);

    const int num_implications = absl::Uniform<int>(random, 10, 40);
    for (int i = 0; i < num_implications; ++i) {
      const Literal a(BooleanVariable(absl::Uniform<int>(random, 0, kNumVars)),
                      absl::Bernoulli(random, 0.5));
      const Literal b(BooleanVariable(absl::Uniform<int>(random, 0, kNumVars)),
                      absl::Bernoulli(random, 0.5));
      if (a.Variable() == b.Variable()) continue;
      graph_amo->AddImplication(a, b);
      graph_exp->AddImplication(a, b);
    }

    const int num_amos = absl::Uniform<int>(random, 2, 8);
    bool add_ok_amo = true;
    bool add_ok_exp = true;
    for (int c = 0; c < num_amos && add_ok_amo && add_ok_exp; ++c) {
      const int amo_size = absl::Uniform<int>(random, 3, 9);
      std::vector<Literal> amo;
      absl::flat_hash_set<int> used_vars;
      while (amo.size() < amo_size) {
        const int v = absl::Uniform<int>(random, 0, kNumVars);
        if (!used_vars.insert(v).second) continue;
        amo.push_back(
            Literal(BooleanVariable(v), absl::Bernoulli(random, 0.5)));
      }
      add_ok_amo = graph_amo->AddAtMostOne(amo);
      for (int i = 0; i < amo.size(); ++i) {
        for (int j = i + 1; j < amo.size(); ++j) {
          graph_exp->AddImplication(amo[i], amo[j].Negated());
        }
      }
      add_ok_exp = graph_exp->Propagate(trail_exp);
    }
    if (!add_ok_amo || !add_ok_exp) {
      EXPECT_EQ(add_ok_amo, add_ok_exp);
      continue;
    }

    const bool sat_amo = graph_amo->DetectEquivalences();
    const bool sat_exp = graph_exp->DetectEquivalences();
    ASSERT_EQ(sat_amo, sat_exp);
    if (!sat_amo) continue;

    // For every pair of literals unfixed in both graphs, equivalence classes
    // must match exactly.
    const auto& assign_amo = trail_amo->Assignment();
    const auto& assign_exp = trail_exp->Assignment();
    for (int i = 0; i < 2 * kNumVars; ++i) {
      const Literal a{LiteralIndex(i)};
      if (assign_amo.LiteralIsAssigned(a) || assign_exp.LiteralIsAssigned(a)) {
        if (assign_amo.LiteralIsAssigned(a) &&
            assign_exp.LiteralIsAssigned(a)) {
          EXPECT_EQ(assign_amo.LiteralIsTrue(a), assign_exp.LiteralIsTrue(a));
        }
        continue;
      }
      for (int j = i + 1; j < 2 * kNumVars; ++j) {
        const Literal b{LiteralIndex(j)};
        if (assign_amo.LiteralIsAssigned(b) ||
            assign_exp.LiteralIsAssigned(b)) {
          continue;
        }
        EXPECT_EQ(
            graph_amo->RepresentativeOf(a) == graph_amo->RepresentativeOf(b),
            graph_exp->RepresentativeOf(a) == graph_exp->RepresentativeOf(b));
      }
    }
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
