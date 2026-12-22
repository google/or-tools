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

#include "ortools/sat/ls/routing_index.h"

#include <cstdint>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(RoutingIndexTest, PureTspWithRedundantClausesAndRoundTrip) {
  CpModelBuilder builder;
  const int n = 4;
  auto circuit = builder.AddCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    std::vector<BoolVar> out_lits;
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = builder.NewBoolVar();
      circuit.AddArc(i, j, x[i][j]);
      out_lits.push_back(x[i][j]);
      obj += ((i + 1) * 10 + j) * x[i][j];
    }
    builder.AddExactlyOne(out_lits);
  }
  // Redundant 2-cycle elimination clauses.
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      builder.AddImplication(x[i][j], x[j][i].Not());
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure());
  ASSERT_EQ(idx.graphs().size(), 1);
  EXPECT_FALSE(idx.primary_graph().is_routes);
  EXPECT_EQ(idx.primary_graph().num_nodes, 4);
  EXPECT_EQ(idx.primary_graph().num_vehicles, 1);
  EXPECT_EQ(idx.num_residual_constraints(), 0);
  EXPECT_TRUE(idx.objective().is_pure_arc_cost);

  // Round-trip: build tour 0 -> 2 -> 1 -> 3 -> 0, write solution, check CP-SAT.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 2, 1, 3, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));

  FlatPathState recovered;
  ASSERT_TRUE(idx.ExtractStateFromSolution(0, sol, &recovered));
  EXPECT_THAT(recovered.PathNodes(0), testing::ElementsAre(0, 2, 1, 3, 0));
}

TEST(RoutingIndexTest, PureCvrpWithCapacityAndDepotDegree) {
  CpModelBuilder builder;
  const int n = 5;  // 0 = depot, 1..4 = customers.
  const int64_t cap = 10;
  const std::vector<int64_t> dem = {0, 4, 5, 6, 3};

  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  std::vector<IntVar> load(n);
  for (int u = 1; u < n; ++u) {
    load[u] = builder.NewIntVar(Domain(dem[u], cap));
  }
  LinearExpr obj;
  LinearExpr depot_out;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = builder.NewBoolVar();
      routes.AddArc(i, j, x[i][j]);
      obj += (10 + abs(i - j)) * x[i][j];
      if (i == 0) depot_out += x[i][j];
      if (i > 0 && j > 0) {
        // Test canonical presolve sign: load[i] - load[j] <= -dem[j].
        builder.AddLessOrEqual(load[i] - load[j], -dem[j])
            .OnlyEnforceIf(x[i][j]);
      }
    }
  }
  // 2-cycle elimination between customers.
  for (int i = 1; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      builder.AddImplication(x[i][j], x[j][i].Not());
    }
  }
  builder.AddLinearConstraint(depot_out, Domain(1, 3));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  ASSERT_EQ(idx.graphs().size(), 1);
  EXPECT_TRUE(idx.primary_graph().is_routes);
  EXPECT_EQ(idx.primary_graph().num_vehicles, 3);
  ASSERT_EQ(idx.depot_degrees().size(), 1);
  EXPECT_EQ(idx.depot_degrees()[0].min_vehicles, 1);
  EXPECT_EQ(idx.depot_degrees()[0].max_vehicles, 3);
  ASSERT_EQ(idx.dimensions().size(), 1);
  EXPECT_EQ(idx.dimensions()[0].kind,
            ArcDimensionPrimitive::Kind::kPureCapacity);
  EXPECT_EQ(idx.dimensions()[0].vehicle_capacity, 10);
  EXPECT_THAT(idx.dimensions()[0].node_demand,
              testing::ElementsAre(0, 4, 5, 6, 3));

  // Verify feasible 2-route solution: [0, 1, 2, 0] (load=9), [0, 3, 4, 0] (9).
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 0}, {0, 3, 4, 0}, {0, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(RoutingIndexTest, DepotDegreeCountsFixedTrueDepotArcs) {
  // Presolve removes fixed-true depot arcs from the vehicle-count linear and
  // shifts its domain: with 0 -> 1 fixed, `x01 + x02 + x03 + x04 in [1, 3]`
  // becomes `x02 + x03 + x04 in [0, 2]`, still at most 3 vehicles.
  CpModelBuilder builder;
  const int n = 5;
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  LinearExpr obj;
  LinearExpr free_depot_out;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = (i == 0 && j == 1) ? builder.TrueVar() : builder.NewBoolVar();
      routes.AddArc(i, j, x[i][j]);
      obj += (10 + abs(i - j)) * x[i][j];
      if (i == 0 && j != 1) free_depot_out += x[i][j];
    }
  }
  builder.AddLinearConstraint(free_depot_out, Domain(0, 2));
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_EQ(idx.depot_degrees().size(), 1) << idx.SummaryString();
  EXPECT_EQ(idx.depot_degrees()[0].min_vehicles, 1);
  EXPECT_EQ(idx.depot_degrees()[0].max_vehicles, 3);
  EXPECT_EQ(idx.primary_graph().num_vehicles, 3);
  EXPECT_TRUE(idx.arc_budgets().empty());
}

TEST(RoutingIndexTest, VrptwWithDepotEndpointBounds) {
  CpModelBuilder builder;
  const int n = 4;  // 0 = depot, 1..3 = customers.
  const std::vector<int64_t> early = {0, 10, 30, 50};
  const std::vector<int64_t> late = {100, 40, 60, 90};
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> t(n);
  for (int u = 1; u < n; ++u) {
    t[u] = builder.NewIntVar(Domain(early[u], late[u]));
  }
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      BoolVar a = builder.NewBoolVar();
      routes.AddArc(i, j, a);
      const int64_t dur = 10;
      obj += dur * a;
      if (i == 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j], dur).OnlyEnforceIf(a);
      } else if (i > 0 && j == 0) {
        builder.AddLessOrEqual(t[i], 100 - dur).OnlyEnforceIf(a);
      } else if (i > 0 && j > 0) {
        builder.AddGreaterOrEqual(t[j] - t[i], dur).OnlyEnforceIf(a);
      }
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  ASSERT_EQ(idx.dimensions().size(), 1);
  EXPECT_EQ(idx.dimensions()[0].kind, ArcDimensionPrimitive::Kind::kTimeWindow);

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 3, 0}, {0, 0}, {0, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(RoutingIndexTest, GiantTourMultiVehicleCircuitAndReverseDedup) {
  CpModelBuilder builder;
  // 2 vehicles: v0 = (s0=0, e0=1), v1 = (s1=2, e1=3); customers = 4, 5.
  // Wrap-around fixed arcs: e0(1) -> s1(2) and e1(3) -> s0(0).
  auto c_fwd = builder.AddCircuitConstraint();
  auto c_rev = builder.AddCircuitConstraint();
  const auto add_arc = [&](int u, int v, BoolVar lit) {
    c_fwd.AddArc(u, v, lit);
    c_rev.AddArc(v, u, lit);  // Reverse duplicate circuit!
  };
  const BoolVar wrap0 = builder.TrueVar();
  const BoolVar wrap1 = builder.TrueVar();
  add_arc(1, 2, wrap0);
  add_arc(3, 0, wrap1);

  std::vector<int> starts = {0, 2};
  std::vector<int> ends = {1, 3};
  std::vector<int> custs = {4, 5};
  LinearExpr obj;
  for (int v = 0; v < 2; ++v) {
    BoolVar empty_v = builder.NewBoolVar();
    add_arc(starts[v], ends[v], empty_v);
    for (const int c : custs) {
      BoolVar a1 = builder.NewBoolVar();
      add_arc(starts[v], c, a1);
      obj += 5 * a1;
      BoolVar a2 = builder.NewBoolVar();
      add_arc(c, ends[v], a2);
      obj += 5 * a2;
    }
  }
  for (const int c1 : custs) {
    for (const int c2 : custs) {
      if (c1 == c2) continue;
      BoolVar a = builder.NewBoolVar();
      add_arc(c1, c2, a);
      obj += 3 * a;
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  ASSERT_EQ(idx.graphs().size(), 1);  // Reverse duplicate deduplicated!
  EXPECT_TRUE(idx.primary_graph().is_giant_tour);
  EXPECT_EQ(idx.primary_graph().num_vehicles, 2);

  FlatPathState state = idx.CreateEmptyPathState(0);
  const auto& g = idx.primary_graph();
  state.ResetRoutes({{g.start_depots[0], 4, g.end_depots[0]},
                     {g.start_depots[1], 5, g.end_depots[1]}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

// MiniZinc-style giant tour with a vehicle label propagated along the arcs:
// `arc(s -> c) => x_c == L_s`, `arc(c -> e) => x_c == L_e` and
// `arc(c -> c') => x_c' == x_c`. The end depot ids are not in the order of the
// wrap chain (e_A=3 -> s_B, e_B=5 -> s_C, e_C=4 -> s_A), so pairing by id
// order would match s_B with e_C: the depots must be paired by label.
TEST(RoutingIndexTest, GiantTourDepotsPairedByLabelAndLabelsPropagated) {
  CpModelBuilder builder;
  const std::vector<int> starts = {0, 1, 2};  // s_A, s_B, s_C.
  const std::vector<int> ends = {3, 5, 4};    // e_A, e_B, e_C.
  const std::vector<int64_t> labels = {1, 2, 3};
  const std::vector<int> custs = {6, 7};
  auto circuit = builder.AddCircuitConstraint();
  circuit.AddArc(3, 1, builder.TrueVar());  // e_A -> s_B.
  circuit.AddArc(5, 2, builder.TrueVar());  // e_B -> s_C.
  circuit.AddArc(4, 0, builder.TrueVar());  // e_C -> s_A.
  std::vector<IntVar> label(8);
  for (const int c : custs) label[c] = builder.NewIntVar(Domain(1, 3));
  LinearExpr obj;
  for (int v = 0; v < 3; ++v) {
    circuit.AddArc(starts[v], ends[v], builder.NewBoolVar());
    for (const int c : custs) {
      const BoolVar out = builder.NewBoolVar();
      circuit.AddArc(starts[v], c, out);
      builder.AddEquality(label[c], labels[v]).OnlyEnforceIf(out);
      obj += (v + 1) * out;
      const BoolVar in = builder.NewBoolVar();
      circuit.AddArc(c, ends[v], in);
      builder.AddEquality(label[c], labels[v]).OnlyEnforceIf(in);
    }
  }
  const BoolVar c6_c7 = builder.NewBoolVar();
  circuit.AddArc(6, 7, c6_c7);
  builder.AddEquality(label[7], label[6]).OnlyEnforceIf(c6_c7);
  const BoolVar c7_c6 = builder.NewBoolVar();
  circuit.AddArc(7, 6, c7_c6);
  builder.AddEquality(label[6], label[7]).OnlyEnforceIf(c7_c6);
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  const RouteGraphPrimitive& g = idx.primary_graph();
  ASSERT_TRUE(g.is_giant_tour);
  ASSERT_EQ(g.num_vehicles, 3);
  // Vehicles are ordered by label: (s_A, e_A), (s_B, e_B), (s_C, e_C).
  EXPECT_EQ(g.start_depots, starts);
  EXPECT_EQ(g.end_depots, ends);

  // The label of every visited customer follows its route.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 6, 3}, {1, 5}, {2, 7, 4}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_EQ(sol[label[6].index()], 1);
  EXPECT_EQ(sol[label[7].index()], 3);
  EXPECT_TRUE(SolutionIsFeasible(model, sol));

  // Moving customer 7 behind customer 6 on vehicle A relabels it, even when
  // the previous assignment is given as base values.
  state.ResetRoutes({{0, 6, 7, 3}, {1, 5}, {2, 4}});
  std::vector<int64_t> moved;
  ASSERT_TRUE(idx.WriteSolution(state, &moved, sol));
  EXPECT_EQ(moved[label[7].index()], 1);
  EXPECT_TRUE(SolutionIsFeasible(model, moved));

  // A previously valid assignment can be imported back into routes.
  FlatPathState extracted;
  ASSERT_TRUE(idx.ExtractStateFromSolution(0, moved, &extracted));
  EXPECT_THAT(extracted.PathNodes(0), testing::ElementsAre(0, 6, 7, 3));
}

TEST(RoutingIndexTest, ArcEqualityTimeChainThroughDerivedEndTimes) {
  CpModelBuilder builder;
  // Giant tour with 2 vehicles: s_A = 0, s_B = 1, e_A = 2, e_B = 3, then
  // customers 4, 5, 6. Each customer has a start time `t_c` and a derived end
  // time `end_c = t_c + dur_c`; an active arc `u -> v` forces `t_v == end_u`.
  // Customers 4 and 6 share one vehicle label (they must be on the same
  // route); customer 5 has its own.
  const std::vector<int> starts = {0, 1};
  const std::vector<int> ends = {2, 3};
  const std::vector<int> custs = {4, 5, 6};
  const std::vector<int64_t> dur = {0, 0, 0, 0, 3, 4, 5};
  auto circuit = builder.AddCircuitConstraint();
  circuit.AddArc(2, 1, builder.TrueVar());  // e_A -> s_B.
  circuit.AddArc(3, 0, builder.TrueVar());  // e_B -> s_A.
  std::vector<IntVar> t(7);
  std::vector<IntVar> end(7);
  std::vector<IntVar> label(7);
  const IntVar shared_label = builder.NewIntVar(Domain(1, 2));
  for (const int c : custs) {
    t[c] = builder.NewIntVar(Domain(0, 100));
    end[c] = builder.NewIntVar(Domain(0, 100));
    builder.AddEquality(end[c], t[c] + dur[c]);
    label[c] = c == 5 ? builder.NewIntVar(Domain(1, 2)) : shared_label;
  }
  LinearExpr obj;
  for (int v = 0; v < 2; ++v) {
    circuit.AddArc(starts[v], ends[v], builder.NewBoolVar());
    for (const int c : custs) {
      const BoolVar out = builder.NewBoolVar();
      circuit.AddArc(starts[v], c, out);
      builder.AddEquality(label[c], v + 1).OnlyEnforceIf(out);
      const BoolVar in = builder.NewBoolVar();
      circuit.AddArc(c, ends[v], in);
      builder.AddEquality(label[c], v + 1).OnlyEnforceIf(in);
      obj += end[c];
    }
  }
  for (const int u : custs) {
    for (const int v : custs) {
      if (u == v) continue;
      const BoolVar arc = builder.NewBoolVar();
      circuit.AddArc(u, v, arc);
      builder.AddEquality(t[v], end[u]).OnlyEnforceIf(arc);
      if (label[u].index() != label[v].index()) {
        builder.AddEquality(label[v], label[u]).OnlyEnforceIf(arc);
      }
    }
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_TRUE(idx.primary_graph().is_giant_tour);

  // The start times follow the derived end times along each route.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 4, 5, 6, 2}, {1, 3}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_EQ(sol[t[4].index()], 0);
  EXPECT_EQ(sol[t[5].index()], 3);
  EXPECT_EQ(sol[t[6].index()], 7);
  EXPECT_EQ(sol[shared_label.index()], 1);
  EXPECT_TRUE(SolutionIsFeasible(model, sol));

  // Reordering the route, with the previous assignment as base values,
  // recomputes the whole chain.
  state.ResetRoutes({{0, 6, 4, 2}, {1, 5, 3}});
  std::vector<int64_t> moved;
  ASSERT_TRUE(idx.WriteSolution(state, &moved, sol));
  EXPECT_EQ(moved[t[4].index()], moved[t[6].index()] + 5);
  EXPECT_EQ(moved[label[5].index()], 2);
  EXPECT_TRUE(SolutionIsFeasible(model, moved));
}

TEST(RoutingIndexTest, OptionalPrizeCollectingWithArcVarEqAndBudget) {
  CpModelBuilder builder;
  // 0 = anchor depot, 1..3 = optional prize nodes (fzn_mario style).
  const int n = 4;
  auto circuit = builder.AddCircuitConstraint();
  std::vector<IntVar> step_cost(n);
  LinearExpr total_budget;
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    step_cost[i] = builder.NewIntVar(Domain(0, 100));
    total_budget += step_cost[i];
    for (int j = 0; j < n; ++j) {
      if (i == 0 && j == 0) continue;
      BoolVar a = builder.NewBoolVar();
      circuit.AddArc(i, j, a);
      const int64_t w = (i == j) ? 0 : (10 + i + j);
      builder.AddEquality(step_cost[i], w).OnlyEnforceIf(a);
      if (i == j) {
        // Unvisited penalty (equivalent to maximizing prize for visited).
        obj += 50 * a;
      }
    }
  }
  builder.AddLessOrEqual(total_budget, 40);
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  EXPECT_EQ(idx.arc_var_eqs().size(), 4);
  ASSERT_EQ(idx.arc_budgets().size(), 1);
  EXPECT_EQ(idx.arc_budgets()[0].max_budget, 40);

  // Visit 0 -> 1 -> 2 -> 0 (budget = 11 + 13 + 12 = 36 <= 40), skip node 3.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(RoutingIndexTest, TailDemandPureCapacityAndCapacityCliqueAmo) {
  CpModelBuilder builder;
  // 0 = depot, 1..4 = customers with demands {6, 6, 5, 5}, Q = 15.
  // Load is tracked BEFORE visiting node u: y[u] in [0, Q - d[u]],
  // arc(u -> v) => y[v] - y[u] >= d[u] (Uchoa / Solomon convention).
  const int n = 5;
  const int64_t cap = 15;
  const std::vector<int64_t> dem = {0, 6, 6, 5, 5};
  auto routes = builder.AddMultipleCircuitConstraint();
  std::vector<IntVar> load(n);
  for (int i = 1; i < n; ++i) {
    load[i] = builder.NewIntVar(Domain(0, cap - dem[i]));
  }
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = builder.NewBoolVar();
      routes.AddArc(i, j, x[i][j]);
      obj += (10 + abs(i - j)) * x[i][j];
      if (i != 0 && j != 0) {
        builder.AddGreaterOrEqual(load[j] - load[i], dem[i])
            .OnlyEnforceIf(x[i][j]);
      }
    }
  }
  // Redundant capacity-clique at_most_one around customer 2:
  // (1->2) and (2->3) exceed cap (6+6+5=17 > 15), (1->2) and (2->1) is a 2-cyc.
  builder.AddAtMostOne({x[1][2], x[2][1], x[2][3], x[3][2]});
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  ASSERT_EQ(idx.dimensions().size(), 1);
  EXPECT_EQ(idx.dimensions()[0].kind,
            ArcDimensionPrimitive::Kind::kPureCapacity);
  EXPECT_TRUE(idx.dimensions()[0].is_tail_demand);
  EXPECT_EQ(idx.dimensions()[0].vehicle_capacity, cap);
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();

  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 1, 2, 0}, {0, 3, 4, 0}, {0, 0}, {0, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(RoutingIndexTest, ReversedPredecessorSplitLinkTsptwPureAndFeasible) {
  // Predecessor-encoded TSPTW (fzn_2025_tsptw pattern):
  //   - Nodes 0 (depot), 1, 2, 3.
  //   - Reversed circuit arcs (v -> u) meaning u = pred[v].
  //   - ave[v] == dist[u, v] for each non-depot v (outgoing on v).
  //   - arr[v] == prev_dep[v] + ave[v], dep[v] == max(early[v], arr[v]).
  //   - arc(v -> u) => prev_dep[v] == dep[u] (or == 0 if u == 0).
  //   - arc(0 -> u) => prev_dep[0] == dep[u] (depot_start_var minimized in
  //   obj!).
  CpModelBuilder builder;
  constexpr int n = 4;
  const int64_t dist[n][n] = {
      {0, 10, 20, 30},
      {12, 0, 15, 25},
      {18, 15, 0, 10},
      {22, 25, 10, 0},
  };
  const int64_t early[n] = {0, 5, 30, 50};
  const int64_t late[n] = {200, 100, 100, 120};

  CircuitConstraint circuit = builder.AddCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  for (int v = 0; v < n; ++v) {
    for (int u = 0; u < n; ++u) {
      if (v == u) continue;
      x[v][u] = builder.NewBoolVar();
      circuit.AddArc(v, u, x[v][u]);
    }
  }

  std::vector<IntVar> ave(n);
  std::vector<IntVar> prev_dep(n);
  std::vector<IntVar> arr(n);
  std::vector<IntVar> dep(n);
  prev_dep[0] = builder.NewIntVar({0, 200});
  for (int v = 1; v < n; ++v) {
    ave[v] = builder.NewIntVar({0, 50});
    prev_dep[v] = builder.NewIntVar({0, 200});
    arr[v] = builder.NewIntVar({0, 200});
    dep[v] = builder.NewIntVar({early[v], late[v]});
  }
  for (int v = 1; v < n; ++v) {
    builder.AddEquality(arr[v], prev_dep[v] + ave[v]);
    builder.AddMaxEquality(dep[v], {LinearExpr(early[v]), LinearExpr(arr[v])});
    for (int u = 0; u < n; ++u) {
      if (u == v) continue;
      builder.AddEquality(ave[v], dist[u][v]).OnlyEnforceIf(x[v][u]);
      if (u == 0) {
        builder.AddEquality(prev_dep[v], 0).OnlyEnforceIf(x[v][0]);
      } else {
        builder.AddEquality(prev_dep[v], dep[u]).OnlyEnforceIf(x[v][u]);
      }
    }
  }
  LinearExpr obj(prev_dep[0]);
  for (int u = 1; u < n; ++u) {
    builder.AddEquality(prev_dep[0], dep[u]).OnlyEnforceIf(x[0][u]);
    obj += dist[u][0] * x[0][u];
  }
  builder.Minimize(obj);

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
  ASSERT_EQ(idx.dimensions().size(), 1);
  const ArcDimensionPrimitive& dim = idx.dimensions()[0];
  EXPECT_EQ(dim.kind, ArcDimensionPrimitive::Kind::kTimeWindow);
  EXPECT_TRUE(dim.negated_vars);
  EXPECT_GE(dim.depot_start_var, 0);
  EXPECT_EQ(idx.objective().num_residual_obj_vars, 0);
  EXPECT_EQ(idx.objective().dim_terms.size(), 1);

  // Reversed tour 0 -> 3 -> 2 -> 1 -> 0 corresponds to forward tour 0 -> 1 -> 2
  // -> 3 -> 0:
  //   dep[1] = max(5, 10) = 10
  //   dep[2] = max(30, 10+15) = 30
  //   dep[3] = max(50, 30+10) = 50
  //   prev_dep[0] = 50, return dist[3][0] = 22 => obj = 72.
  FlatPathState state = idx.CreateEmptyPathState(0);
  state.ResetRoutes({{0, 3, 2, 1, 0}});
  std::vector<int64_t> sol;
  ASSERT_TRUE(idx.WriteSolution(state, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
  EXPECT_EQ(ComputeInnerObjective(model.objective(), sol), 72);
}

TEST(RoutingIndexTest, NonDepotAntiTwoCycleRedundantWithMandatoryDepot) {
  // Single circuit with mandatory depot (node 0) and optional customers 1, 2.
  // A 2-cycle 1 <-> 2 excludes mandatory depot 0, so x[1][2] => !x[2][1] is
  // provably redundant (`tsp_tardiness_sat` pattern).
  CpModelBuilder builder;
  constexpr int n = 3;
  CircuitConstraint circuit = builder.AddCircuitConstraint();
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  for (int u = 0; u < n; ++u) {
    for (int v = 0; v < n; ++v) {
      if (u == 0 && v == 0) continue;  // Depot is mandatory.
      x[u][v] = builder.NewBoolVar();
      circuit.AddArc(u, v, x[u][v]);
    }
  }
  builder.AddImplication(x[1][2], x[2][1].Not());

  const CpModelProto model = builder.Build();
  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(model));
  EXPECT_TRUE(idx.is_pure()) << idx.SummaryString();
}

TEST(RoutingIndexTest,
     DepotDegreeLowerBoundOnlyWithFixedTrueArcDoesNotOverflow) {
  CpModelBuilder builder;
  MultipleCircuitConstraint routes = builder.AddMultipleCircuitConstraint();
  std::vector<BoolVar> depot_out;
  for (int i = 1; i <= 3; ++i) {
    const BoolVar out_i = builder.NewBoolVar();
    const BoolVar in_i = builder.NewBoolVar();
    routes.AddArc(0, i, out_i);
    routes.AddArc(i, 0, in_i);
    depot_out.push_back(out_i);
  }
  for (int i = 1; i <= 3; ++i) {
    for (int j = 1; j <= 3; ++j) {
      if (i != j) routes.AddArc(i, j, builder.NewBoolVar());
    }
  }
  // Fix 0 -> 1 to true, and add a lower-bound-only constraint on the remaining
  // free depot-out arcs (upper bound = kint64max). Shifting by +num_fixed_true
  // must saturate instead of overflowing int64_t and crushing num_vehicles.
  builder.FixVariable(depot_out[0], true);
  builder.AddGreaterOrEqual(depot_out[1] + depot_out[2], 1);

  RoutingIndex idx;
  ASSERT_TRUE(idx.Build(builder.Build()));
  ASSERT_EQ(idx.depot_degrees().size(), 1);
  EXPECT_EQ(idx.depot_degrees()[0].min_vehicles, 2);
  EXPECT_EQ(idx.depot_degrees()[0].max_vehicles, 3);
  EXPECT_EQ(idx.graphs()[0].num_vehicles, 3);
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
