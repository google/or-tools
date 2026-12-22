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

#include "ortools/sat/automaton.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <tuple>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

void AddRandomTransitions(absl::BitGen& rng, int num_states, int64_t min_label,
                          int64_t max_label, double edge_prob,
                          AutomatonConstraintProto* aut) {
  for (int s = 0; s < num_states; ++s) {
    for (int64_t l = min_label; l <= max_label; ++l) {
      if (!absl::Bernoulli(rng, edge_prob)) continue;
      aut->add_transition_tail(s);
      aut->add_transition_label(l);
      aut->add_transition_head(absl::Uniform(rng, 0, num_states));
    }
  }
}

std::set<std::vector<int64_t>> EnumerateSolutions(
    const CpModelProto& cp_model, int max_automaton_size_for_expansion,
    bool presolve) {
  std::set<std::vector<int64_t>> solutions;
  Model model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_enumerate_all_solutions(true);
  params.set_cp_model_presolve(presolve);
  params.set_cp_model_probing_level(0);
  params.set_max_time_in_seconds(2.0);
  params.set_max_automaton_size_for_expansion(max_automaton_size_for_expansion);
  model.Add(NewSatParameters(params));
  model.Add(NewFeasibleSolutionObserver([&](const CpSolverResponse& r) {
    solutions.emplace(r.solution().begin(), r.solution().end());
  }));
  const CpSolverResponse resp = SolveCpModel(cp_model, &model);
  EXPECT_TRUE(resp.status() == CpSolverStatus::OPTIMAL ||
              resp.status() == CpSolverStatus::INFEASIBLE)
      << "status=" << resp.status()
      << " max_size=" << max_automaton_size_for_expansion
      << " presolve=" << presolve << " sols=" << solutions.size();
  return solutions;
}

// Enumerates distinct assignments to the original variables of `cp_model` by
// adding blocking clauses, avoiding exponential enumeration of unconstrained
// auxiliary variables introduced by enforced constraint expansion.
std::set<std::vector<int64_t>> EnumerateProjectedSolutions(
    const CpModelProto& cp_model, int max_automaton_size_for_expansion,
    bool presolve) {
  std::set<std::vector<int64_t>> solutions;
  const int num_orig = cp_model.variables_size();
  CpModelProto work = cp_model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_cp_model_presolve(presolve);
  params.set_cp_model_probing_level(0);
  params.set_max_automaton_size_for_expansion(max_automaton_size_for_expansion);
  while (true) {
    Model model;
    model.Add(NewSatParameters(params));
    const CpSolverResponse resp = SolveCpModel(work, &model);
    if (resp.status() == CpSolverStatus::INFEASIBLE) break;
    EXPECT_TRUE(resp.status() == CpSolverStatus::OPTIMAL ||
                resp.status() == CpSolverStatus::FEASIBLE);
    std::vector<int64_t> sol(resp.solution().begin(),
                             resp.solution().begin() + num_orig);
    EXPECT_TRUE(solutions.insert(sol).second);
    // Block `sol`: OR_i (x_i != sol[i]).
    auto* clause = work.add_constraints()->mutable_bool_or();
    for (int i = 0; i < num_orig; ++i) {
      const int b = work.variables_size();
      auto* bv = work.add_variables();
      bv->add_domain(0);
      bv->add_domain(1);
      auto* neq = work.add_constraints();
      neq->add_enforcement_literal(b);
      neq->mutable_linear()->add_vars(i);
      neq->mutable_linear()->add_coeffs(1);
      const int64_t lb = cp_model.variables(i).domain(0);
      const int64_t ub =
          cp_model.variables(i).domain(cp_model.variables(i).domain_size() - 1);
      if (sol[i] > lb) {
        neq->mutable_linear()->add_domain(lb);
        neq->mutable_linear()->add_domain(sol[i] - 1);
      }
      if (sol[i] < ub) {
        neq->mutable_linear()->add_domain(sol[i] + 1);
        neq->mutable_linear()->add_domain(ub);
      }
      clause->add_literals(b);
    }
  }
  return solutions;
}

TEST(AutomatonTest, SharedCacheDeduplicatesIdenticalAutomata) {
  AutomatonConstraintProto a;
  a.set_starting_state(0);
  a.add_final_states(1);
  a.add_transition_tail(0);
  a.add_transition_label(5);
  a.add_transition_head(1);
  a.add_exprs()->add_vars(0);

  AutomatonConstraintProto b = a;
  b.mutable_exprs(0)->set_vars(0, 1);

  SharedAutomatonCache cache;
  const CpModelProto empty_model;
  const std::shared_ptr<const CompiledAutomaton> c1 =
      cache.GetOrCompile(empty_model, a);
  const std::shared_ptr<const CompiledAutomaton> c2 =
      cache.GetOrCompile(empty_model, b);
  EXPECT_EQ(c1.get(), c2.get());
  EXPECT_FALSE(c1->is_empty);
  EXPECT_EQ(c1->total_edges, 1);
}

TEST(AutomatonTest, RandomCyclicAutomataMatchExpansion) {
  absl::BitGen rng;
  for (int trial = 0; trial < 40; ++trial) {
    const int num_vars = absl::Uniform(rng, 2, 5);
    const int dom_size = absl::Uniform(rng, 2, 4);
    const int num_states = absl::Uniform(rng, 2, 6);
    const int length = absl::Uniform(rng, 2, 6);

    CpModelProto model;
    for (int i = 0; i < num_vars; ++i) {
      auto* v = model.add_variables();
      v->add_domain(0);
      v->add_domain(dom_size - 1);
    }

    const int num_enforcements = absl::Uniform(rng, 0, 3);
    std::vector<int> enf_vars;
    for (int i = 0; i < num_enforcements; ++i) {
      enf_vars.push_back(model.variables_size());
      auto* v = model.add_variables();
      v->add_domain(0);
      v->add_domain(1);
    }

    auto* ct = model.add_constraints();
    for (const int ev : enf_vars) ct->add_enforcement_literal(ev);
    auto* aut = ct->mutable_automaton();
    aut->set_starting_state(0);
    for (int s = 0; s < num_states; ++s) {
      if (absl::Bernoulli(rng, 0.4)) aut->add_final_states(s);
    }
    AddRandomTransitions(rng, num_states, 0, dom_size - 1, 0.6, aut);
    for (int k = 0; k < length; ++k) {
      auto* e = aut->add_exprs();
      e->add_vars(absl::Uniform(rng, 0, num_vars));  // Allows repeated vars.
      e->add_coeffs(1);
    }

    std::set<std::vector<int64_t>> brute;
    std::vector<int64_t> assign(model.variables_size(), 0);
    std::function<void(int)> rec = [&](int idx) {
      if (idx == model.variables_size()) {
        if (SolutionIsFeasible(model, assign)) brute.insert(assign);
        return;
      }
      for (int64_t v = model.variables(idx).domain(0);
           v <= model.variables(idx).domain(1); ++v) {
        assign[idx] = v;
        rec(idx + 1);
      }
    };
    rec(0);
    EXPECT_EQ(EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                                 /*presolve=*/false),
              brute)
        << "actual vs brute trial=" << trial;
    EXPECT_EQ(EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                                 /*presolve=*/true),
              brute)
        << "presolve actual vs brute trial=" << trial;
    const auto expected =
        num_enforcements == 0
            ? EnumerateSolutions(model,
                                 /*max_automaton_size_for_expansion=*/100000,
                                 /*presolve=*/false)
            : EnumerateProjectedSolutions(
                  model, /*max_automaton_size_for_expansion=*/100000,
                  /*presolve=*/false);
    EXPECT_EQ(expected, brute) << "expand vs brute trial=" << trial << "\n"
                               << model.DebugString();
  }
}

TEST(AutomatonTest, ComputeAutomatonSupportMatchesBruteForce) {
  absl::BitGen rng;
  for (int trial = 0; trial < 100; ++trial) {
    const int dom_size = absl::Uniform(rng, 2, 4);
    const int num_states = absl::Uniform(rng, 2, 6);
    const int length = absl::Uniform(rng, 1, 6);
    CpModelProto model;
    AutomatonConstraintProto aut;
    aut.set_starting_state(0);
    for (int s = 0; s < num_states; ++s) {
      if (absl::Bernoulli(rng, 0.4)) aut.add_final_states(s);
    }
    AddRandomTransitions(rng, num_states, 0, dom_size - 1, 0.6, &aut);
    for (int k = 0; k < length; ++k) aut.add_exprs()->set_offset(0);
    const std::shared_ptr<const CompiledAutomaton> automaton =
        CompileAutomaton(model, aut);

    // allowed[k][l] for all the labels l in [0, dom_size).
    std::vector<std::vector<bool>> allowed(length, std::vector<bool>(dom_size));
    for (int k = 0; k < length; ++k) {
      for (int l = 0; l < dom_size; ++l) {
        allowed[k][l] = absl::Bernoulli(rng, 0.7);
      }
    }

    // Brute force: enumerate all the label sequences.
    std::vector<std::vector<bool>> expected(length,
                                            std::vector<bool>(dom_size));
    bool expected_feasible = false;
    std::vector<int> labels(length, 0);
    std::function<void(int, int64_t)> rec = [&](int k, int64_t state) {
      if (k == length) {
        if (!absl::c_linear_search(aut.final_states(), state)) return;
        expected_feasible = true;
        for (int i = 0; i < length; ++i) expected[i][labels[i]] = true;
        return;
      }
      for (int l = 0; l < dom_size; ++l) {
        if (!allowed[k][l]) continue;
        for (int t = 0; t < aut.transition_tail_size(); ++t) {
          if (aut.transition_tail(t) != state || aut.transition_label(t) != l) {
            continue;
          }
          labels[k] = l;
          rec(k + 1, aut.transition_head(t));
        }
      }
    };
    rec(0, aut.starting_state());

    if (automaton->is_empty) {
      EXPECT_FALSE(expected_feasible);
      continue;
    }
    std::vector<bool> flat_allowed(automaton->total_values);
    for (int k = 0; k < length; ++k) {
      const std::vector<int64_t>& values = automaton->layers[k].values;
      for (int v = 0; v < values.size(); ++v) {
        flat_allowed[automaton->layer_val_offset[k] + v] =
            allowed[k][values[v]];
      }
    }
    std::vector<bool> supported;
    ASSERT_EQ(ComputeAutomatonSupport(*automaton, flat_allowed, &supported),
              expected_feasible);
    if (!expected_feasible) continue;
    for (int k = 0; k < length; ++k) {
      const std::vector<int64_t>& values = automaton->layers[k].values;
      for (int l = 0; l < dom_size; ++l) {
        const auto it = absl::c_lower_bound(values, l);
        const bool actual =
            it != values.end() && *it == l &&
            supported[automaton->layer_val_offset[k] + (it - values.begin())];
        EXPECT_EQ(actual, expected[k][l]) << trial << " " << k << " " << l;
      }
    }
  }
}

TEST(AutomatonTest, LargeAutomatonPresolveWithHolesMatchesBruteForce) {
  // Domains with holes and affine expressions on repeated variables, so that
  // the presolve of large automata (max_automaton_size_for_expansion: 0) has
  // values to filter.
  absl::BitGen rng;
  for (int trial = 0; trial < 40; ++trial) {
    const int num_vars = absl::Uniform(rng, 2, 4);
    const int num_states = absl::Uniform(rng, 2, 5);
    const int length = absl::Uniform(rng, 2, 5);
    CpModelProto model;
    std::vector<std::vector<int64_t>> var_values(num_vars);
    for (int i = 0; i < num_vars; ++i) {
      for (int64_t v = 0; v < 5; ++v) {
        if (absl::Bernoulli(rng, 0.6)) var_values[i].push_back(v);
      }
      if (var_values[i].empty()) var_values[i].push_back(0);
      FillDomainInProto(Domain::FromValues(var_values[i]),
                        model.add_variables());
    }
    auto* aut = model.add_constraints()->mutable_automaton();
    aut->set_starting_state(0);
    for (int s = 0; s < num_states; ++s) {
      if (absl::Bernoulli(rng, 0.5)) aut->add_final_states(s);
    }
    AddRandomTransitions(rng, num_states, -1, 5, 0.5, aut);
    for (int k = 0; k < length; ++k) {
      const int64_t coeff = absl::Bernoulli(rng, 0.5) ? 1 : -1;
      auto* e = aut->add_exprs();
      e->add_vars(absl::Uniform(rng, 0, num_vars));
      e->add_coeffs(coeff);
      e->set_offset(coeff == 1 ? 0 : 4);
    }

    std::set<std::vector<int64_t>> brute;
    std::vector<int64_t> assign(num_vars);
    std::function<void(int)> rec = [&](int i) {
      if (i == num_vars) {
        if (SolutionIsFeasible(model, assign)) brute.insert(assign);
        return;
      }
      for (const int64_t v : var_values[i]) {
        assign[i] = v;
        rec(i + 1);
      }
    };
    rec(0);
    for (const bool presolve : {false, true}) {
      EXPECT_EQ(
          EnumerateSolutions(model,
                             /*max_automaton_size_for_expansion=*/0, presolve),
          brute)
          << "trial=" << trial << " presolve=" << presolve;
    }
  }
}

TEST(AutomatonTest, IntersectingAutomataDeepBacktracking) {
  absl::BitGen rng;
  for (int trial = 0; trial < 20; ++trial) {
    const int num_vars = 5;
    CpModelProto model;
    for (int i = 0; i < num_vars; ++i) {
      auto* v = model.add_variables();
      v->add_domain(-1);
      v->add_domain(2);
    }
    for (int c = 0; c < 3; ++c) {
      auto* ct = model.add_constraints();
      auto* aut = ct->mutable_automaton();
      aut->set_starting_state(0);
      aut->add_final_states(1);
      aut->add_final_states(3);
      AddRandomTransitions(rng, 5, -2, 3, 0.55, aut);
      for (int k = 0; k < 4; ++k) {
        auto* e = aut->add_exprs();
        e->add_vars(absl::Uniform(rng, 0, num_vars));
        e->add_coeffs(1);
      }
    }
    const auto expected =
        EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/100000,
                           /*presolve=*/false);
    const auto actual =
        EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                           /*presolve=*/false);
    EXPECT_EQ(actual, expected) << "trial=" << trial;
  }
}

// Returns a model with `num_automata` automata sharing the same random
// transitions, and two tables sharing the same random tuples, over `num_vars`
// variables with domain [0, dom_size).
CpModelProto RandomModelWithDuplicateArrays(absl::BitGen& rng, int num_vars,
                                            int dom_size, int num_states,
                                            int num_automata) {
  CpModelProto model;
  for (int i = 0; i < num_vars; ++i) {
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(dom_size - 1);
  }
  AutomatonConstraintProto automaton;
  automaton.set_starting_state(0);
  for (int s = 0; s < num_states; ++s) {
    if (absl::Bernoulli(rng, 0.5)) automaton.add_final_states(s);
    for (int l = 0; l < dom_size; ++l) {
      // Always keep at least one transition.
      if ((s == 0 && l == 0) || absl::Bernoulli(rng, 0.8)) {
        automaton.add_transition_tail(s);
        automaton.add_transition_label(l);
        automaton.add_transition_head(absl::Uniform(rng, 0, num_states));
      }
    }
  }
  for (int a = 0; a < num_automata; ++a) {
    auto* aut = model.add_constraints()->mutable_automaton();
    *aut = automaton;
    for (int k = 0; k < 3; ++k) {
      auto* e = aut->add_exprs();
      e->add_vars(absl::Uniform(rng, 0, num_vars));
      e->add_coeffs(1);
    }
  }
  std::vector<int64_t> tuples;
  for (int a = 0; a < dom_size; ++a) {
    for (int b = 0; b < dom_size; ++b) {
      if (absl::Bernoulli(rng, 0.6)) {
        tuples.push_back(a);
        tuples.push_back(b);
      }
    }
  }
  for (int t = 0; t < 2; ++t) {
    auto* table = model.add_constraints()->mutable_table();
    for (int k = 0; k < 2; ++k) {
      auto* e = table->add_exprs();
      e->add_vars(absl::Uniform(rng, 0, num_vars));
      e->add_coeffs(1);
    }
    table->mutable_values()->Assign(tuples.begin(), tuples.end());
  }
  return model;
}

TEST(AutomatonTest, SharedArraysMatchInline) {
  absl::BitGen rng;
  for (int trial = 0; trial < 10; ++trial) {
    // Use many states on some trials so that the expansion caches the
    // transition index of the shared automata.
    const int dom_size = absl::Uniform(rng, 2, 5);
    const int num_states = trial % 2 == 0 ? absl::Uniform(rng, 2, 6) : 100;
    const CpModelProto inline_model = RandomModelWithDuplicateArrays(
        rng, /*num_vars=*/4, dom_size, num_states, /*num_automata=*/3);
    CpModelProto shared_model = inline_model;
    ShareDuplicateArrays(&shared_model);
    ASSERT_FALSE(shared_model.int64_arrays().empty());
    ASSERT_TRUE(
        shared_model.constraints(0).automaton().has_transition_tail_array());
    for (const int max_size : {0, 100000}) {
      for (const bool presolve : {false, true}) {
        EXPECT_EQ(EnumerateSolutions(shared_model, max_size, presolve),
                  EnumerateSolutions(inline_model, max_size, presolve))
            << "trial=" << trial << " max_size=" << max_size
            << " presolve=" << presolve;
      }
    }
  }
}

TEST(AutomatonTest, SharedArraysWithMultipleWorkers) {
  absl::BitGen rng;
  for (int trial = 0; trial < 5; ++trial) {
    CpModelProto inline_model = RandomModelWithDuplicateArrays(
        rng, /*num_vars=*/8, /*dom_size=*/4, /*num_states=*/6,
        /*num_automata=*/5);
    for (int i = 0; i < inline_model.variables_size(); ++i) {
      inline_model.mutable_objective()->add_vars(i);
      inline_model.mutable_objective()->add_coeffs(i + 1);
    }
    CpModelProto shared_model = inline_model;
    ShareDuplicateArrays(&shared_model);
    for (const int max_size : {0, 100000}) {
      SatParameters params;
      params.set_num_workers(8);
      params.set_max_automaton_size_for_expansion(max_size);
      const CpSolverResponse inline_response =
          SolveWithParameters(inline_model, params);
      const CpSolverResponse shared_response =
          SolveWithParameters(shared_model, params);
      ASSERT_EQ(shared_response.status(), inline_response.status());
      if (inline_response.status() == CpSolverStatus::OPTIMAL) {
        EXPECT_EQ(shared_response.objective_value(),
                  inline_response.objective_value());
        EXPECT_TRUE(
            SolutionIsFeasible(inline_model, shared_response.solution()));
      }
    }
  }
}

TEST(AutomatonTest, AffineAndFixedExpressions) {
  CpModelProto model;
  auto* x = model.add_variables();
  x->add_domain(0);
  x->add_domain(2);
  auto* y = model.add_variables();
  y->add_domain(1);
  y->add_domain(3);

  auto* ct = model.add_constraints();
  auto* aut = ct->mutable_automaton();
  aut->set_starting_state(0);
  aut->add_final_states(2);
  // Step 0: 2*x + 1 in {1, 5}.
  aut->add_transition_tail(0);
  aut->add_transition_label(1);
  aut->add_transition_head(1);
  aut->add_transition_tail(0);
  aut->add_transition_label(5);
  aut->add_transition_head(1);
  // Step 1: constant 7.
  aut->add_transition_tail(1);
  aut->add_transition_label(7);
  aut->add_transition_head(1);
  // Step 2: y + 10 in {11, 13}.
  aut->add_transition_tail(1);
  aut->add_transition_label(11);
  aut->add_transition_head(2);
  aut->add_transition_tail(1);
  aut->add_transition_label(13);
  aut->add_transition_head(2);

  auto* e0 = aut->add_exprs();
  e0->add_vars(0);
  e0->add_coeffs(2);
  e0->set_offset(1);
  auto* e1 = aut->add_exprs();
  e1->set_offset(7);
  auto* e2 = aut->add_exprs();
  e2->add_vars(1);
  e2->add_coeffs(1);
  e2->set_offset(10);

  const auto expected =
      EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/100000,
                         /*presolve=*/false);
  const auto actual =
      EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                         /*presolve=*/false);
  EXPECT_EQ(actual.size(), 4);
  EXPECT_EQ(actual, expected);
}

TEST(AutomatonTest, EnforcedEmptyAutomatonForcesEnforcementFalse) {
  CpModelProto model;
  auto* e = model.add_variables();
  e->add_domain(0);
  e->add_domain(1);
  auto* x = model.add_variables();
  x->add_domain(0);
  x->add_domain(1);

  auto* ct = model.add_constraints();
  ct->add_enforcement_literal(0);
  auto* aut = ct->mutable_automaton();
  aut->set_starting_state(0);
  aut->add_final_states(1);  // Unreachable.
  aut->add_exprs()->add_vars(1);
  aut->mutable_exprs(0)->add_coeffs(1);

  const auto actual =
      EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                         /*presolve=*/false);
  EXPECT_EQ(actual, (std::set<std::vector<int64_t>>{{0, 0}, {0, 1}}));
}

TEST(AutomatonTest, RepeatedNegatedAffineVariablesReachFixedPoint) {
  // Regression test from TravelingTournament-galaxy14_c24: a DFA forbidding
  // four consecutive identical bits with repeated Boolean variables `v` and
  // `1 - v`. Previously, pruning a literal inside Propagate() failed to
  // re-queue the propagator because GenericLiteralWatcher assumed idempotence,
  // allowing (1, 0, 0) (five consecutive 0s) to slip through.
  CpModelProto model;
  for (int i = 0; i < 3; ++i) {
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(1);
  }
  auto* aut = model.add_constraints()->mutable_automaton();
  aut->set_starting_state(0);
  for (int s = 1; s <= 6; ++s) aut->add_final_states(s);
  const std::vector<std::tuple<int, int, int>> transitions = {
      {0, 0, 1}, {0, 1, 4}, {1, 0, 2}, {1, 1, 4}, {4, 0, 1}, {4, 1, 5},
      {2, 1, 4}, {5, 0, 1}, {2, 0, 3}, {5, 1, 6}, {3, 1, 4}, {6, 0, 1},
  };
  for (const auto& [t, l, h] : transitions) {
    aut->add_transition_tail(t);
    aut->add_transition_label(l);
    aut->add_transition_head(h);
  }
  auto add_const = [&](int64_t c) { aut->add_exprs()->set_offset(c); };
  auto add_var = [&](int var) {
    auto* e = aut->add_exprs();
    e->add_vars(var);
    e->add_coeffs(1);
  };
  auto add_neg = [&](int var) {
    auto* e = aut->add_exprs();
    e->add_vars(var);
    e->add_coeffs(-1);
    e->set_offset(1);
  };
  for (const int c : {1, 1, 0, 1, 1, 1, 0, 1, 0, 1, 0, 0, 1, 1, 1, 0}) {
    add_const(c);
  }
  add_neg(1);
  add_neg(0);
  add_const(0);
  add_neg(2);
  add_const(0);
  add_var(2);
  add_const(0);
  add_var(1);
  add_const(0);
  add_var(0);

  const auto expected =
      EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/100000,
                         /*presolve=*/false);
  const auto actual =
      EnumerateSolutions(model, /*max_automaton_size_for_expansion=*/0,
                         /*presolve=*/false);
  EXPECT_EQ(actual, expected);
  EXPECT_EQ(actual.count({1, 0, 0}), 0);
}

TEST(AutomatonTest, LocalSearchOnlyFindsSolutionsOfAutomata) {
  // At most one 1 in any two consecutive variables, on rows and columns of a
  // grid, maximizing the number of 1s.
  const int size = 6;
  CpModelProto model;
  for (int i = 0; i < size * size; ++i) {
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(1);
    model.mutable_objective()->add_vars(i);
    model.mutable_objective()->add_coeffs(-1);
  }
  AutomatonConstraintProto automaton;
  automaton.set_starting_state(0);
  automaton.add_final_states(0);
  automaton.add_final_states(1);
  for (const auto [tail, label, head] :
       {std::array<int, 3>{0, 0, 0}, {0, 1, 1}, {1, 0, 0}}) {
    automaton.add_transition_tail(tail);
    automaton.add_transition_label(label);
    automaton.add_transition_head(head);
  }
  for (int line = 0; line < 2 * size; ++line) {
    auto* aut = model.add_constraints()->mutable_automaton();
    *aut = automaton;
    for (int k = 0; k < size; ++k) {
      auto* e = aut->add_exprs();
      e->add_vars(line < size ? line * size + k : k * size + line - size);
      e->add_coeffs(1);
    }
  }
  SatParameters params;
  params.set_use_ls_only(true);
  params.set_num_workers(2);
  params.set_max_time_in_seconds(5.0);
  params.set_max_automaton_size_for_expansion(0);
  const CpSolverResponse response = SolveWithParameters(model, params);
  ASSERT_TRUE(response.status() == CpSolverStatus::FEASIBLE ||
              response.status() == CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model, response.solution()));
}

// Returns a model with one random cyclic automaton constraint on variables in
// [0, 2], with repeated variables, affine expressions and enforcement literals,
// which are appended to `enf_vars`.
CpModelProto RandomAutomatonModel(absl::BitGen& rng,
                                  std::vector<int>* enf_vars) {
  const int num_vars = absl::Uniform(rng, 2, 4);
  CpModelProto model;
  for (int i = 0; i < num_vars; ++i) {
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(2);
  }
  const int num_enforcements = absl::Uniform(rng, 0, 3);
  for (int i = 0; i < num_enforcements; ++i) {
    enf_vars->push_back(model.variables_size());
    auto* v = model.add_variables();
    v->add_domain(0);
    v->add_domain(1);
  }
  auto* ct = model.add_constraints();
  for (const int ev : *enf_vars) ct->add_enforcement_literal(ev);
  auto* aut = ct->mutable_automaton();
  const int num_states = absl::Uniform(rng, 1, 5);
  aut->set_starting_state(0);
  for (int s = 0; s < num_states; ++s) {
    if (absl::Bernoulli(rng, 0.5)) aut->add_final_states(s);
  }
  AddRandomTransitions(rng, num_states, -2, 4, 0.5, aut);
  const int num_steps = absl::Uniform(rng, 1, 5);
  for (int k = 0; k < num_steps; ++k) {
    auto* e = aut->add_exprs();
    e->add_vars(absl::Uniform(rng, 0, num_vars));
    e->add_coeffs(absl::Bernoulli(rng, 0.5) ? 1 : -1);
    e->set_offset(absl::Uniform(rng, 0, 3));
  }
  return model;
}

// Adds `num_copies` new variables, each equal to an existing variable (in a
// round robin fashion), so that the linear relaxation has enough columns for
// the flow relaxation of the automaton constraints to fit in its budget.
void AddVariableCopiesToEnlargeTheLp(int num_copies, CpModelProto* model) {
  const int num_vars = model->variables_size();
  for (int i = 0; i < num_copies; ++i) {
    const int original = i % num_vars;
    const int copy = model->variables_size();
    *model->add_variables() = model->variables(original);
    LinearConstraintProto* lin = model->add_constraints()->mutable_linear();
    lin->add_vars(copy);
    lin->add_coeffs(1);
    lin->add_vars(original);
    lin->add_coeffs(-1);
    lin->add_domain(0);
    lin->add_domain(0);
  }
}

TEST(AutomatonTest, FlowRelaxationKeepsTheSameOptimum) {
  absl::BitGen rng;
  for (int trial = 0; trial < 40; ++trial) {
    std::vector<int> enf_vars;
    CpModelProto model = RandomAutomatonModel(rng, &enf_vars);
    const int num_vars = model.variables_size();
    for (int i = 0; i < num_vars; ++i) {
      model.mutable_objective()->add_vars(i);
      model.mutable_objective()->add_coeffs(absl::Uniform(rng, -5, 6));
    }
    const AutomatonConstraintProto& aut = model.constraints(0).automaton();
    AddVariableCopiesToEnlargeTheLp(
        aut.exprs_size() * aut.transition_tail_size(), &model);
    const auto solve = [&](int linearization_level, bool presolve) {
      SatParameters params;
      params.set_num_workers(1);
      params.set_cp_model_presolve(presolve);
      params.set_max_automaton_size_for_expansion(0);
      params.set_linearization_level(linearization_level);
      return SolveWithParameters(model, params);
    };
    for (const bool presolve : {false, true}) {
      const CpSolverResponse level0 = solve(0, presolve);
      const CpSolverResponse level2 = solve(2, presolve);
      ASSERT_EQ(level2.status(), level0.status()) << model.DebugString();
      if (level0.status() == CpSolverStatus::OPTIMAL) {
        EXPECT_EQ(level2.objective_value(), level0.objective_value())
            << model.DebugString();
        EXPECT_TRUE(SolutionIsFeasible(model, level2.solution()));
      }
    }
    // Same solution sets of the original variables. Note that without an
    // objective, the flow relaxation is not added, so this only checks that
    // linearization level 2 does not lose solutions otherwise.
    model.clear_objective();
    for (const bool presolve : {false, true}) {
      std::set<std::vector<int64_t>> solutions[3];
      for (const int level : {0, 2}) {
        Model sat_model;
        SatParameters params;
        params.set_num_workers(1);
        params.set_enumerate_all_solutions(true);
        params.set_cp_model_presolve(presolve);
        params.set_max_automaton_size_for_expansion(0);
        params.set_linearization_level(level);
        sat_model.Add(NewSatParameters(params));
        sat_model.Add(
            NewFeasibleSolutionObserver([&](const CpSolverResponse& r) {
              solutions[level].emplace(r.solution().begin(),
                                       r.solution().begin() + num_vars);
            }));
        SolveCpModel(model, &sat_model);
      }
      EXPECT_EQ(solutions[2], solutions[0]) << model.DebugString();
    }
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
