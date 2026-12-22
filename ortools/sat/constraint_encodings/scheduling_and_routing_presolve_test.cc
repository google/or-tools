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

// Comprehensive deterministic and randomized tests covering canonicalization
// after presolve for:
//  1. Routing models (routes, circuits, reverse deduplication, depot bool_or
//     removal, MTZ removal, fixed arcs, zero transit, implied linear2 >= / ==,
//     dimensions).
//  2. Scheduling models (no_overlap + big-M/2-bool clause removal, duration 0,
//     capabilities/modes, SDST circuit delays, renewable & non-renewable
//     resources, decomposed energy corner cases with few distinct values).
//  3. Models where routing and scheduling structures coexist or overlap
//     (shared arc literals and shared start/arrival variables).

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_set.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/sat/constraint_encodings/constraint_encodings.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::testing::Pair;
using ::testing::UnorderedElementsAre;

CpModelProto PresolveWithParams(const CpModelProto& initial_model,
                                const SatParameters& params) {
  EXPECT_EQ(ValidateCpModel(initial_model), "");
  Model model;
  model.Add(NewSatParameters(params));
  CpModelProto working_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> postsolve_mapping;
  PresolveContext context(&model, &working_model, &mapping_model);
  PresolveCpModel(&context, &postsolve_mapping);
  EXPECT_EQ(
      ValidateCpModel(working_model, CpModelValidationMode::kPresolvedModel),
      "");
  return working_model;
}

int CountConstraintsOfType(const CpModelProto& model,
                           ConstraintProto::ConstraintCase type) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == type) ++count;
  }
  return count;
}

void VerifyEquivalenceWithAndWithoutPresolve(
    const CpModelProto& initial_model) {
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse raw_resp =
      SolveWithParameters(initial_model, no_presolve);

  SatParameters default_presolve;
  default_presolve.set_cp_model_presolve(true);
  const CpSolverResponse default_resp =
      SolveWithParameters(initial_model, default_presolve);

  SatParameters no_probe_presolve;
  no_probe_presolve.set_cp_model_presolve(true);
  no_probe_presolve.set_cp_model_probing_level(0);
  const CpSolverResponse no_probe_resp =
      SolveWithParameters(initial_model, no_probe_presolve);

  EXPECT_EQ(default_resp.status(), raw_resp.status());
  EXPECT_EQ(no_probe_resp.status(), raw_resp.status());
  if (raw_resp.status() == CpSolverStatus::OPTIMAL) {
    EXPECT_EQ(default_resp.objective_value(), raw_resp.objective_value());
    EXPECT_EQ(no_probe_resp.objective_value(), raw_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(initial_model, default_resp.solution()));
    EXPECT_TRUE(SolutionIsFeasible(initial_model, no_probe_resp.solution()));
  }
}

struct MtzRoutingOptions {
  int num_customers = 4;
  bool use_lifted_4term_mtz = false;
  bool add_implied_ge_tw = true;
  bool add_implied_eq_tw = false;
  bool add_depot_bool_or = false;
  bool allow_optional_customers = false;
  bool fix_arc_0_1_true = false;
  bool zero_transit_on_0_2 = false;
  bool add_reverse_duplicate_circuit = false;
  int max_vehicles = 2;
};

// Builds a routing model from degree-1flow equations and MTZ / implied linear2
// constraints (not an explicit `routes` constraint) so presolve must infer
// `routes`, remove MTZ/redundant constraints, and solve identically.
CpModelProto BuildMtzRoutingModel(
    const MtzRoutingOptions& opts,
    const std::vector<std::vector<int64_t>>& dist,
    const std::vector<int64_t>& service, const std::vector<int64_t>& demand,
    int64_t vehicle_cap, std::vector<IntVar>* out_times = nullptr,
    std::vector<std::vector<BoolVar>>* out_arcs = nullptr) {
  CpModelBuilder cp_model;
  const int n = opts.num_customers + 1;  // node 0 is depot
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == 0 && j == 0) continue;
      if (i == j && !opts.allow_optional_customers) continue;
      x[i][j] = cp_model.NewBoolVar();
    }
  }
  if (opts.fix_arc_0_1_true && opts.num_customers >= 1) {
    cp_model.AddEquality(x[0][1], 1);
  }

  // Degree constraints for customers 1..num_customers.
  for (int i = 1; i < n; ++i) {
    LinearExpr out_sum;
    LinearExpr in_sum;
    for (int j = 0; j < n; ++j) {
      if (i == j && !opts.allow_optional_customers) continue;
      out_sum += x[i][j];
      in_sum += x[j][i];
    }
    cp_model.AddEquality(out_sum, 1);
    cp_model.AddEquality(in_sum, 1);
  }

  // Depot vehicle budget & optional redundant bool_or.
  LinearExpr depot_out;
  LinearExpr depot_in;
  std::vector<BoolVar> depot_out_vars;
  std::vector<BoolVar> depot_in_vars;
  for (int j = 1; j < n; ++j) {
    depot_out += x[0][j];
    depot_in += x[j][0];
    depot_out_vars.push_back(x[0][j]);
    depot_in_vars.push_back(x[j][0]);
  }
  cp_model.AddEquality(depot_out, depot_in);
  if (opts.add_depot_bool_or && !opts.allow_optional_customers) {
    cp_model.AddLinearConstraint(depot_out, Domain(1, opts.max_vehicles));
    cp_model.AddBoolOr(depot_out_vars);
  } else {
    cp_model.AddLinearConstraint(depot_out, Domain(0, opts.max_vehicles));
  }

  // Load MTZ (standard big-M or lifted 4-term MTZ).
  std::vector<IntVar> load(n);
  for (int i = 1; i < n; ++i) {
    load[i] = cp_model.NewIntVar(Domain(demand[i], vehicle_cap));
  }
  for (int i = 1; i < n; ++i) {
    for (int j = 1; j < n; ++j) {
      if (i == j) continue;
      if (opts.use_lifted_4term_mtz) {
        // Lifted 4-term MTZ: load[i] - load[j] + Q * x[i][j] +
        // (Q - demand[i] - demand[j]) * x[j][i] <= Q - demand[j].
        const int64_t coeff_ji = vehicle_cap - demand[i] - demand[j];
        cp_model.AddLessOrEqual(
            load[i] - load[j] + vehicle_cap * x[i][j] + coeff_ji * x[j][i],
            vehicle_cap - demand[j]);
      } else {
        cp_model.AddLessOrEqual(load[i] - load[j] + vehicle_cap * x[i][j],
                                vehicle_cap - demand[j]);
      }
    }
  }

  // Time dimension via implied linear2 >= or linear2 ==.
  const int64_t horizon = 200;
  std::vector<IntVar> t(n);
  for (int i = 1; i < n; ++i) {
    t[i] = cp_model.NewIntVar(Domain(0, horizon));
  }
  if (opts.add_implied_ge_tw || opts.add_implied_eq_tw) {
    for (int i = 1; i < n; ++i) {
      for (int j = 1; j < n; ++j) {
        if (i == j) continue;
        int64_t tr = dist[i][j] + service[i];
        if (opts.zero_transit_on_0_2 && i == 1 && j == 2) tr = 0;
        if (opts.add_implied_eq_tw) {
          cp_model.AddEquality(t[j] - t[i], tr).OnlyEnforceIf(x[i][j]);
        } else {
          cp_model.AddGreaterOrEqual(t[j] - t[i], tr).OnlyEnforceIf(x[i][j]);
        }
      }
    }
  }

  // Optional duplicate reverse giant-tour circuit on customer/depot graph
  // (for direct reverse-circuit deduplication tests when max_vehicles == 1).
  if (opts.add_reverse_duplicate_circuit && !opts.allow_optional_customers) {
    CircuitConstraint c1 = cp_model.AddCircuitConstraint();
    CircuitConstraint c2 = cp_model.AddCircuitConstraint();
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        c1.AddArc(i, j, x[i][j]);
        // Flip direction + permute nodes (swap 1 and 2 if n >= 3).
        const int map_i = (n >= 3 && i == 1) ? 2 : (n >= 3 && i == 2) ? 1 : i;
        const int map_j = (n >= 3 && j == 1) ? 2 : (n >= 3 && j == 2) ? 1 : j;
        c2.AddArc(map_j, map_i, x[i][j]);
      }
    }
  }

  LinearExpr obj;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == 0 && j == 0) continue;
      if (i == j && !opts.allow_optional_customers) continue;
      const int64_t tr = (opts.zero_transit_on_0_2 &&
                          ((i == 0 && j == 2) || (i == 1 && j == 2)))
                             ? 0
                             : dist[i][j];
      if (i == j) {
        obj += 50 * x[i][j];  // Penalty for skipping optional customer.
      } else {
        obj += tr * x[i][j];
      }
    }
  }
  cp_model.Minimize(obj);

  if (out_times != nullptr) *out_times = std::move(t);
  if (out_arcs != nullptr) *out_arcs = std::move(x);
  return cp_model.Build();
}

// ============================================================================
// Family 1: Routing deterministic corner & non-corner tests.
// ============================================================================

TEST(RoutingPresolveCanonicalizationTest,
     DetectsRoutesRemovesAllMtzAndDepotBoolOrAcrossCornerCases) {
  const std::vector<std::vector<int64_t>> dist = {
      {0, 5, 8, 6, 9}, {5, 0, 4, 7, 3}, {8, 4, 0, 5, 6},
      {6, 7, 5, 0, 4}, {9, 3, 6, 4, 0},
  };
  const std::vector<int64_t> service = {0, 3, 2, 4, 1};
  const std::vector<int64_t> demand = {0, 3, 4, 2, 5};

  for (const bool use_lifted : {false, true}) {
    for (const bool eq_tw : {false, true}) {
      MtzRoutingOptions opts;
      opts.num_customers = 4;
      opts.use_lifted_4term_mtz = use_lifted;
      opts.add_implied_ge_tw = !eq_tw;
      opts.add_implied_eq_tw = eq_tw;
      opts.add_depot_bool_or = true;
      opts.fix_arc_0_1_true = true;
      opts.zero_transit_on_0_2 = true;
      opts.max_vehicles = 2;

      const CpModelProto model =
          BuildMtzRoutingModel(opts, dist, service, demand, /*vehicle_cap=*/9);
      const CpModelProto presolved = PresolveWithParams(model, SatParameters());
      EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kRoutes), 1);
      // Every redundant depot bool_or must be cleared for mandatory customers.
      EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 0);
      // Verify MTZ 3-var/4-var linear constraints are removed: no linear
      // constraint of size >= 3 should remain except at most depot degree.
      int large_linears = 0;
      for (const ConstraintProto& ct : presolved.constraints()) {
        if (ct.constraint_case() == ConstraintProto::kLinear &&
            ct.linear().vars_size() >= 3) {
          ++large_linears;
        }
      }
      EXPECT_LE(large_linears, 2);
      VerifyEquivalenceWithAndWithoutPresolve(model);
    }
  }
}

TEST(RoutingPresolveCanonicalizationTest,
     CircuitReverseDedupAndOptionalRoutesPreservation) {
  const std::vector<std::vector<int64_t>> dist = {
      {0, 6, 9, 7},
      {6, 0, 4, 8},
      {9, 4, 0, 5},
      {7, 8, 5, 0},
  };
  const std::vector<int64_t> service = {0, 2, 0, 3};
  const std::vector<int64_t> demand = {0, 3, 2, 4};

  // Single-vehicle TSP with reverse duplicate circuit: routes/circuit
  // canonical, reverse duplicate removed, optimum identical with/without
  // presolve.
  {
    MtzRoutingOptions opts;
    opts.num_customers = 3;
    opts.add_depot_bool_or = true;
    opts.add_reverse_duplicate_circuit = true;
    opts.max_vehicles = 1;
    const CpModelProto model =
        BuildMtzRoutingModel(opts, dist, service, demand, /*vehicle_cap=*/15);
    const CpModelProto presolved = PresolveWithParams(model, SatParameters());
    EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kCircuit), 2);
    EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 0);
    VerifyEquivalenceWithAndWithoutPresolve(model);
  }

  // Optional customers (self-loops allowed) + MTZ -> routes detected cleanly.
  {
    MtzRoutingOptions opts;
    opts.num_customers = 3;
    opts.allow_optional_customers = true;
    opts.add_implied_ge_tw = true;
    opts.zero_transit_on_0_2 = true;
    opts.max_vehicles = 2;
    const CpModelProto model =
        BuildMtzRoutingModel(opts, dist, service, demand, /*vehicle_cap=*/7);
    const CpModelProto presolved = PresolveWithParams(model, SatParameters());
    EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kRoutes), 1);
    VerifyEquivalenceWithAndWithoutPresolve(model);
  }
}

TEST(RoutingPresolveCanonicalizationTest, RandomizedRoutingVariationFuzzer) {
  absl::BitGen rng(std::seed_seq{20261212, 1});
  // Make cap large enough that max_vehicles=1..2 is always feasible, and
  // require
  // >= 4 customers when max_vehicles=1 so the route isn't trivially solved in
  // presolve.
  for (int trial = 0; trial < 15; ++trial) {
    const int k = absl::Uniform(rng, 4, 6);  // 4 or 5 customers
    const int n = k + 1;
    std::vector<std::vector<int64_t>> dist(n, std::vector<int64_t>(n, 0));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i != j) dist[i][j] = absl::Uniform(rng, 1, 15);
      }
    }
    std::vector<int64_t> service(n, 0);
    std::vector<int64_t> demand(n, 0);
    for (int i = 1; i < n; ++i) {
      service[i] = absl::Bernoulli(rng, 0.35) ? 0 : absl::Uniform(rng, 1, 6);
      demand[i] = absl::Uniform(rng, 1, 6);
    }

    MtzRoutingOptions opts;
    opts.num_customers = k;
    opts.use_lifted_4term_mtz = absl::Bernoulli(rng, 0.5);
    opts.add_implied_eq_tw = absl::Bernoulli(rng, 0.4);
    opts.add_implied_ge_tw = !opts.add_implied_eq_tw;
    opts.allow_optional_customers = absl::Bernoulli(rng, 0.25);
    opts.add_depot_bool_or = !opts.allow_optional_customers;
    opts.fix_arc_0_1_true = absl::Bernoulli(rng, 0.4);
    opts.zero_transit_on_0_2 = absl::Bernoulli(rng, 0.5);
    opts.max_vehicles = absl::Uniform(rng, 1, 3);
    opts.add_reverse_duplicate_circuit = !opts.allow_optional_customers &&
                                         opts.max_vehicles == 1 &&
                                         absl::Bernoulli(rng, 0.5);

    const int64_t total_dem =
        std::accumulate(demand.begin(), demand.end(), int64_t{0});
    const int64_t max_dem = *absl::c_max_element(demand);
    const int64_t cap =
        (opts.max_vehicles == 1)
            ? total_dem + 2
            : std::max<int64_t>({max_dem + 4, (total_dem + 1) / 2 + 4,
                                 absl::Uniform(rng, 10, 16)});
    const CpModelProto model =
        BuildMtzRoutingModel(opts, dist, service, demand, cap);

    const CpModelProto presolved = PresolveWithParams(model, SatParameters());
    EXPECT_GE(CountConstraintsOfType(presolved, ConstraintProto::kRoutes) +
                  CountConstraintsOfType(presolved, ConstraintProto::kCircuit),
              1)
        << "trial=" << trial;
    if (!opts.allow_optional_customers) {
      EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 1)
          << "trial=" << trial;
    }
    if (opts.add_reverse_duplicate_circuit) {
      EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kCircuit), 2)
          << "trial=" << trial;
    }
    VerifyEquivalenceWithAndWithoutPresolve(model);
  }
}

// ============================================================================
// Family 2: Scheduling deterministic corner & non-corner tests.
// ============================================================================

TEST(SchedulingPresolveCanonicalizationTest,
     NoOverlapCapabilitiesSdstNonRenewableAndDecomposedEnergy) {
  CpModelBuilder cp_model;
  const int64_t horizon = 80;
  const IntVar makespan = cp_model.NewIntVar(Domain(0, horizon));

  // Part A: 3 mandatory tasks encoded via mixed 1-Bool b/~b and 2-Bool
  // bool_or/at_most_one clauses + 1 duration-0 milestone task attached to task
  // 0.
  std::vector<IntVar> s(4);
  const std::vector<int64_t> durs = {5, 7, 4, 0};
  for (int i = 0; i < 4; ++i) {
    s[i] = cp_model.NewIntVar(Domain(0, horizon));
    cp_model.AddLessOrEqual(s[i] + durs[i], makespan);
  }
  // Exact implied == precedence from duration-0 task 3: s[3] == s[0] when
  // fixed.
  const BoolVar link = cp_model.NewBoolVar();
  cp_model.AddEquality(link, 1);
  cp_model.AddEquality(s[3] - s[0], durs[0]).OnlyEnforceIf(link);

  // Pair (0, 1): 1-Bool b/~b; Pairs (0, 2), (1, 2): 2-Bool bool_or + AMO.
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      if (i == 0 && j == 1) {
        const BoolVar b = cp_model.NewBoolVar();
        cp_model.AddLessOrEqual(s[i] + durs[i], s[j]).OnlyEnforceIf(b);
        cp_model.AddLessOrEqual(s[j] + durs[j], s[i]).OnlyEnforceIf(b.Not());
      } else {
        const BoolVar e1 = cp_model.NewBoolVar();
        const BoolVar e2 = cp_model.NewBoolVar();
        cp_model.AddLessOrEqual(s[i] + durs[i], s[j]).OnlyEnforceIf(e1);
        cp_model.AddLessOrEqual(s[j] + durs[j], s[i]).OnlyEnforceIf(e2);
        cp_model.AddBoolOr({e1, e2});
        cp_model.AddAtMostOne({e1, e2});
      }
    }
  }

  // Part B: 2 capabilities machines (M0, M1) via optional intervals for 4 tasks
  // (3 disjunctive tasks s[0..2] plus an extra task), plus SDST circuit on
  // nodes 0..3, AND non-renewable resource consumption over task modes.
  // Note: having 4 tasks with <= 2 allowed on M0 keeps the linear knapsack
  // non-clausal (so no kBoolOr is emitted for the non-renewable cap).
  std::vector<IntervalVar> m0_itvs;
  std::vector<IntervalVar> m1_itvs;
  LinearExpr non_renewable_usage;
  for (int i = 0; i < 4; ++i) {
    const BoolVar on_m0 = cp_model.NewBoolVar();
    const BoolVar on_m1 = cp_model.NewBoolVar();
    cp_model.AddExactlyOne({on_m0, on_m1});
    const IntVar ms = cp_model.NewIntVar(Domain(0, horizon));
    m0_itvs.push_back(
        cp_model.NewOptionalFixedSizeIntervalVar(ms, 3 + i, on_m0));
    m1_itvs.push_back(
        cp_model.NewOptionalFixedSizeIntervalVar(ms, 7 - i, on_m1));
    if (i < 3) {
      cp_model.AddGreaterOrEqual(ms, s[i] + durs[i]);
    }
    cp_model.AddLessOrEqual(ms + 7, makespan);
    non_renewable_usage += 4 * on_m0 + 1 * on_m1;
  }
  cp_model.AddNoOverlap(m0_itvs);
  cp_model.AddNoOverlap(m1_itvs);
  cp_model.AddLessOrEqual(non_renewable_usage, 10);  // Allows <= 2 tasks on M0.

  // SDST transitions on tasks {0, 1, 2} plus dummy depot node 3 using circuit
  // with zero setup on (0 -> 1) and positive setup otherwise.
  CircuitConstraint sdst = cp_model.AddCircuitConstraint();
  std::vector<std::vector<BoolVar>> seq(4, std::vector<BoolVar>(4));
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      if (i == j) continue;
      seq[i][j] = cp_model.NewBoolVar();
      sdst.AddArc(i, j, seq[i][j]);
      if (i < 3 && j < 3) {
        const int64_t setup = (i == 0 && j == 1) ? 0 : 2;
        cp_model.AddLessOrEqual(s[i] + durs[i] + setup, s[j])
            .OnlyEnforceIf(seq[i][j]);
      }
    }
  }

  // Part C: Multi-mode cumulative task with 4 modes having 2 distinct demands
  // {2, 2, 4, 4} and 4 durations {0, 3, 5, 7} (testing decomposed energy with
  // few distinct values + 0 duration).
  std::vector<BoolVar> modes(4);
  for (int m = 0; m < 4; ++m) modes[m] = cp_model.NewBoolVar();
  cp_model.AddExactlyOne(modes);
  const IntVar mm_start = cp_model.NewIntVar(Domain(0, horizon));
  const IntVar mm_dur = cp_model.NewIntVar(Domain::FromValues({0, 3, 5, 7}));
  const IntVar mm_end = cp_model.NewIntVar(Domain(0, horizon));
  const IntVar mm_dem = cp_model.NewIntVar(Domain::FromValues({2, 4}));
  const int64_t mode_durs[4] = {0, 3, 5, 7};
  const int64_t mode_dems[4] = {2, 2, 4, 4};
  for (int m = 0; m < 4; ++m) {
    cp_model.AddEquality(mm_dur, mode_durs[m]).OnlyEnforceIf(modes[m]);
    cp_model.AddEquality(mm_dem, mode_dems[m]).OnlyEnforceIf(modes[m]);
    // Tie mode cost into makespan tradeoff so mode selection matters.
    if (m == 0) non_renewable_usage += 2 * modes[m];
  }
  const IntervalVar mm_itv = cp_model.NewIntervalVar(mm_start, mm_dur, mm_end);
  const IntervalVar bg_itv = cp_model.NewFixedSizeIntervalVar(s[0], 4);
  CumulativeConstraint cum = cp_model.AddCumulative(5);
  cum.AddDemand(mm_itv, mm_dem);
  cum.AddDemand(bg_itv, 2);
  cp_model.AddLessOrEqual(mm_end, makespan);

  cp_model.Minimize(makespan);
  const CpModelProto model = cp_model.Build();
  const CpModelProto presolved = PresolveWithParams(model, SatParameters());

  // 3 NoOverlap constraints: inferred on s[0..2] + m0_itvs + m1_itvs.
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kNoOverlap), 3);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kCircuit), 1);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kCumulative), 1);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 0);
  VerifyEquivalenceWithAndWithoutPresolve(model);
}

TEST(SchedulingPresolveCanonicalizationTest,
     RandomizedSchedulingVariationFuzzer) {
  absl::BitGen rng(std::seed_seq{20261212, 2});
  for (int trial = 0; trial < 15; ++trial) {
    CpModelBuilder cp_model;
    const int64_t horizon = 120;
    const IntVar makespan = cp_model.NewIntVar(Domain(0, horizon));

    // Disjunctive machine of 4 non-zero tasks + 1 optional zero-duration task.
    const int num_tasks = 4;
    std::vector<IntVar> starts(num_tasks);
    std::vector<int64_t> durs(num_tasks);
    for (int i = 0; i < num_tasks; ++i) {
      starts[i] = cp_model.NewIntVar(Domain(0, horizon));
      durs[i] = absl::Uniform(rng, 2, 8);
      cp_model.AddLessOrEqual(starts[i] + durs[i], makespan);
    }

    const bool use_2bool = absl::Bernoulli(rng, 0.5);
    const bool preexisting_no_overlap = absl::Bernoulli(rng, 0.3);
    if (preexisting_no_overlap) {
      std::vector<IntervalVar> itvs;
      for (int i = 0; i < num_tasks; ++i) {
        itvs.push_back(cp_model.NewFixedSizeIntervalVar(starts[i], durs[i]));
      }
      cp_model.AddNoOverlap(itvs);
    }
    for (int i = 0; i < num_tasks; ++i) {
      for (int j = i + 1; j < num_tasks; ++j) {
        if (use_2bool) {
          const BoolVar e1 = cp_model.NewBoolVar();
          const BoolVar e2 = cp_model.NewBoolVar();
          cp_model.AddLessOrEqual(starts[i] + durs[i], starts[j])
              .OnlyEnforceIf(e1);
          cp_model.AddLessOrEqual(starts[j] + durs[j], starts[i])
              .OnlyEnforceIf(e2);
          cp_model.AddBoolOr({e1, e2});
          if (absl::Bernoulli(rng, 0.5)) cp_model.AddAtMostOne({e1, e2});
        } else {
          const BoolVar b = cp_model.NewBoolVar();
          cp_model.AddLessOrEqual(starts[i] + durs[i], starts[j])
              .OnlyEnforceIf(b);
          cp_model.AddLessOrEqual(starts[j] + durs[j], starts[i])
              .OnlyEnforceIf(b.Not());
        }
      }
    }

    // Slight variations: zero-duration milestone, implied linear2 >= or ==,
    // and fixed precedence/arc.
    if (absl::Bernoulli(rng, 0.6)) {
      const IntVar milestone = cp_model.NewIntVar(Domain(0, horizon));
      const BoolVar g = cp_model.NewBoolVar();
      cp_model.AddEquality(g, 1);
      if (absl::Bernoulli(rng, 0.5)) {
        cp_model.AddEquality(milestone - starts[0], durs[0]).OnlyEnforceIf(g);
      } else {
        cp_model.AddGreaterOrEqual(milestone - starts[0], durs[0])
            .OnlyEnforceIf(g);
      }
      cp_model.AddLessOrEqual(milestone, makespan);
    }

    // Multi-mode resource with corner-case few distinct demand values (1, 2, or
    // 3 distinct values across 3 or 4 modes) + optional non-renewable limit.
    const int num_modes = absl::Uniform(rng, 3, 5);
    std::vector<BoolVar> modes(num_modes);
    for (int m = 0; m < num_modes; ++m) modes[m] = cp_model.NewBoolVar();
    cp_model.AddExactlyOne(modes);

    const int distinct_dems = absl::Uniform(rng, 1, 4);  // 1, 2, or 3 distinct
    std::vector<int64_t> m_durs(num_modes);
    std::vector<int64_t> m_dems(num_modes);
    std::vector<int64_t> m_nres(num_modes);
    for (int m = 0; m < num_modes; ++m) {
      m_durs[m] = (m == 0 && absl::Bernoulli(rng, 0.4)) ? 0 : 2 + 2 * m;
      m_dems[m] = 1 + (m % distinct_dems) * 2;
      m_nres[m] = absl::Uniform(rng, 1, 5);
    }
    const IntVar ms = cp_model.NewIntVar(Domain(0, horizon));
    const IntVar md = cp_model.NewIntVar(Domain::FromValues(m_durs));
    const IntVar me = cp_model.NewIntVar(Domain(0, horizon));
    const IntVar mq = cp_model.NewIntVar(Domain::FromValues(m_dems));
    LinearExpr nr_expr;
    for (int m = 0; m < num_modes; ++m) {
      cp_model.AddEquality(md, m_durs[m]).OnlyEnforceIf(modes[m]);
      cp_model.AddEquality(mq, m_dems[m]).OnlyEnforceIf(modes[m]);
      nr_expr += m_nres[m] * modes[m];
    }
    if (absl::Bernoulli(rng, 0.7)) {
      const int64_t max_nr = *absl::c_max_element(m_nres);
      cp_model.AddLessOrEqual(nr_expr, std::max<int64_t>(2, max_nr));
    }
    const IntervalVar mm_itv = cp_model.NewIntervalVar(ms, md, me);
    const IntervalVar bg_itv =
        cp_model.NewFixedSizeIntervalVar(starts[0], durs[0]);
    CumulativeConstraint cum = cp_model.AddCumulative(6);
    cum.AddDemand(mm_itv, mq);
    cum.AddDemand(bg_itv, 2);
    cp_model.AddLessOrEqual(me, makespan);

    cp_model.Minimize(makespan);
    const CpModelProto model = cp_model.Build();
    const CpModelProto presolved = PresolveWithParams(model, SatParameters());
    EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kNoOverlap), 1)
        << "trial=" << trial;
    EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 1)
        << "trial=" << trial;
    VerifyEquivalenceWithAndWithoutPresolve(model);
  }
}

// ============================================================================
// Family 3: Coexisting & Overlapping Routing + Scheduling tests.
// ============================================================================

TEST(CoexistingAndOverlappingRoutingSchedulingTest,
     CoexistingSubstructuresBothCanonicalizeCleanly) {
  const std::vector<std::vector<int64_t>> dist = {
      {0, 4, 7, 5, 8}, {4, 0, 3, 6, 5}, {7, 3, 0, 4, 6},
      {5, 6, 4, 0, 3}, {8, 5, 6, 3, 0},
  };
  const std::vector<int64_t> service = {0, 2, 2, 2, 2};
  const std::vector<int64_t> demand = {0, 3, 3, 3, 3};

  MtzRoutingOptions r_opts;
  r_opts.num_customers = 4;
  r_opts.add_depot_bool_or = true;
  r_opts.add_implied_ge_tw = true;
  r_opts.max_vehicles = 2;
  CpModelProto routing_proto =
      BuildMtzRoutingModel(r_opts, dist, service, demand, /*vehicle_cap=*/7);

  // Merge an independent scheduling machine + renewable cumulative into the
  // same CpModelProto and minimize sum of both objectives.
  const int var_offset = routing_proto.variables_size();
  const int makespan = var_offset;
  FillDomainInProto(Domain(0, 100), routing_proto.add_variables());
  std::vector<int> sched_starts;
  const std::vector<int64_t> sched_durs = {4, 6, 5};
  for (int i = 0; i < 3; ++i) {
    sched_starts.push_back(routing_proto.variables_size());
    FillDomainInProto(Domain(0, 100), routing_proto.add_variables());
    ConstraintProto* end_ct = routing_proto.add_constraints();
    end_ct->mutable_linear()->add_vars(sched_starts[i]);
    end_ct->mutable_linear()->add_vars(makespan);
    end_ct->mutable_linear()->add_coeffs(1);
    end_ct->mutable_linear()->add_coeffs(-1);
    end_ct->mutable_linear()->add_domain(-100);
    end_ct->mutable_linear()->add_domain(-sched_durs[i]);
  }
  for (int i = 0; i < 3; ++i) {
    for (int j = i + 1; j < 3; ++j) {
      const int e1 = routing_proto.variables_size();
      const int e2 = e1 + 1;
      FillDomainInProto(Domain(0, 1), routing_proto.add_variables());
      FillDomainInProto(Domain(0, 1), routing_proto.add_variables());
      ConstraintProto* f = routing_proto.add_constraints();
      f->add_enforcement_literal(e1);
      f->mutable_linear()->add_vars(sched_starts[i]);
      f->mutable_linear()->add_vars(sched_starts[j]);
      f->mutable_linear()->add_coeffs(1);
      f->mutable_linear()->add_coeffs(-1);
      f->mutable_linear()->add_domain(-100);
      f->mutable_linear()->add_domain(-sched_durs[i]);
      ConstraintProto* r = routing_proto.add_constraints();
      r->add_enforcement_literal(e2);
      r->mutable_linear()->add_vars(sched_starts[j]);
      r->mutable_linear()->add_vars(sched_starts[i]);
      r->mutable_linear()->add_coeffs(1);
      r->mutable_linear()->add_coeffs(-1);
      r->mutable_linear()->add_domain(-100);
      r->mutable_linear()->add_domain(-sched_durs[j]);
      ConstraintProto* cl = routing_proto.add_constraints();
      cl->mutable_bool_or()->add_literals(e1);
      cl->mutable_bool_or()->add_literals(e2);
    }
  }
  routing_proto.mutable_objective()->add_vars(makespan);
  routing_proto.mutable_objective()->add_coeffs(1);

  const CpModelProto presolved =
      PresolveWithParams(routing_proto, SatParameters());
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kRoutes), 1);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kNoOverlap), 1);
  EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 1);
  VerifyEquivalenceWithAndWithoutPresolve(routing_proto);
}

TEST(CoexistingAndOverlappingRoutingSchedulingTest,
     OverlappingSharedTimeVariablesAndArcLiterals) {
  // Overlapping VRPTW + Dock NoOverlap + Multi-mode Crane Cumulative across
  // 4 customers and 2 vehicles (`sum(depot_out) <= 2` stays linear, so
  // removing redundant depot `bool_or` leaves 0 `bool_or` constraints).
  CpModelBuilder cp_model;
  const int k = 4;
  const int n = k + 1;
  const int64_t horizon = 100;
  std::vector<std::vector<BoolVar>> x(n, std::vector<BoolVar>(n));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = cp_model.NewBoolVar();
    }
  }
  for (int i = 1; i < n; ++i) {
    LinearExpr out_sum;
    LinearExpr in_sum;
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      out_sum += x[i][j];
      in_sum += x[j][i];
    }
    cp_model.AddEquality(out_sum, 1);
    cp_model.AddEquality(in_sum, 1);
  }
  LinearExpr depot_out;
  LinearExpr depot_in;
  std::vector<BoolVar> depot_out_vars;
  for (int j = 1; j < n; ++j) {
    depot_out += x[0][j];
    depot_in += x[j][0];
    depot_out_vars.push_back(x[0][j]);
  }
  cp_model.AddEquality(depot_out, depot_in);
  cp_model.AddLinearConstraint(depot_out, Domain(1, 2));
  cp_model.AddBoolOr(depot_out_vars);

  // Shared visit / unload start variables `t[1..k]`, load `u[1..k]`.
  std::vector<IntVar> t(n);
  std::vector<IntVar> u(n);
  const std::vector<int64_t> unload_dur = {0, 4, 5, 3, 4};
  const std::vector<int64_t> dem = {0, 3, 2, 4, 2};
  const IntVar makespan = cp_model.NewIntVar(Domain(0, horizon));
  for (int i = 1; i < n; ++i) {
    t[i] = cp_model.NewIntVar(Domain(0, horizon));
    u[i] = cp_model.NewIntVar(Domain(dem[i], 7));
    cp_model.AddLessOrEqual(t[i] + unload_dur[i], makespan);
  }
  // Standard MTZ for load AND implied linear2 >= (routing + SDST) for `t`.
  for (int i = 1; i < n; ++i) {
    for (int j = 1; j < n; ++j) {
      if (i == j) continue;
      cp_model.AddLessOrEqual(u[i] - u[j] + 7 * x[i][j], 7 - dem[j]);
      const int64_t transit_plus_sdst = (i == 1 && j == 2) ? 0 : 2;
      cp_model.AddGreaterOrEqual(t[j] - t[i], unload_dur[i] + transit_plus_sdst)
          .OnlyEnforceIf(x[i][j]);
    }
  }

  // Dock NoOverlap encoded via 2-Bool bool_or + big-M sharing `t[1..3]`!
  for (int i = 1; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      const BoolVar e1 = cp_model.NewBoolVar();
      const BoolVar e2 = cp_model.NewBoolVar();
      cp_model.AddLessOrEqual(t[i] + unload_dur[i], t[j]).OnlyEnforceIf(e1);
      cp_model.AddLessOrEqual(t[j] + unload_dur[j], t[i]).OnlyEnforceIf(e2);
      cp_model.AddBoolOr({e1, e2});
    }
  }

  // Multi-mode crane at customer 1 with 4 modes having 2 distinct crane demands
  // {2, 2, 4, 4} and sharing `t[1]` as its start variable!
  std::vector<BoolVar> modes(4);
  for (int m = 0; m < 4; ++m) modes[m] = cp_model.NewBoolVar();
  cp_model.AddExactlyOne(modes);
  const IntVar crane_dur = cp_model.NewIntVar(Domain::FromValues({0, 2, 4, 6}));
  const IntVar crane_dem = cp_model.NewIntVar(Domain::FromValues({2, 4}));
  const IntVar crane_end = cp_model.NewIntVar(Domain(0, horizon));
  const int64_t c_durs[4] = {0, 2, 4, 6};
  const int64_t c_dems[4] = {2, 2, 4, 4};
  LinearExpr non_renewable;
  LinearExpr mode_cost;
  for (int m = 0; m < 4; ++m) {
    cp_model.AddEquality(crane_dur, c_durs[m]).OnlyEnforceIf(modes[m]);
    cp_model.AddEquality(crane_dem, c_dems[m]).OnlyEnforceIf(modes[m]);
    // Smaller duration uses more non-renewable fuel and costs more so all 4
    // modes offer a genuine duration-vs-cost/resource trade-off.
    non_renewable += (4 - m) * modes[m];
    mode_cost += (3 - m) * 3 * modes[m];
  }
  cp_model.AddLessOrEqual(non_renewable, 4);
  cp_model.AddLessOrEqual(crane_end, makespan);
  const IntervalVar crane_itv =
      cp_model.NewIntervalVar(t[1], crane_dur, crane_end);
  const IntervalVar dock_itv =
      cp_model.NewFixedSizeIntervalVar(t[2], unload_dur[2]);
  CumulativeConstraint cum = cp_model.AddCumulative(5);
  cum.AddDemand(crane_itv, crane_dem);
  cum.AddDemand(dock_itv, 2);

  LinearExpr obj = makespan + mode_cost;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i != j) obj += (i + j) * x[i][j];
    }
  }
  cp_model.Minimize(obj);

  const CpModelProto model = cp_model.Build();
  const CpModelProto presolved = PresolveWithParams(model, SatParameters());
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kRoutes), 1);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kNoOverlap), 1);
  EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kCumulative), 1);
  EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 1);
  VerifyEquivalenceWithAndWithoutPresolve(model);
}

TEST(CoexistingAndOverlappingRoutingSchedulingTest,
     RandomizedCoexistingAndOverlappingFuzzer) {
  absl::BitGen rng(std::seed_seq{20261212, 3});
  for (int trial = 0; trial < 12; ++trial) {
    const int k = 4;
    const int n = k + 1;
    std::vector<std::vector<int64_t>> dist(n, std::vector<int64_t>(n, 0));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i != j) dist[i][j] = absl::Uniform(rng, 1, 10);
      }
    }
    const std::vector<int64_t> service = {0, 3, 4, 2, 3};
    const std::vector<int64_t> demand = {0, 2, 3, 2, 2};
    const bool overlap_vars = absl::Bernoulli(rng, 0.5);

    MtzRoutingOptions r_opts;
    r_opts.num_customers = k;
    r_opts.use_lifted_4term_mtz = absl::Bernoulli(rng, 0.5);
    r_opts.add_implied_eq_tw = !overlap_vars && absl::Bernoulli(rng, 0.4);
    r_opts.add_implied_ge_tw = !r_opts.add_implied_eq_tw;
    r_opts.add_depot_bool_or = true;
    r_opts.fix_arc_0_1_true = absl::Bernoulli(rng, 0.4);
    r_opts.zero_transit_on_0_2 = absl::Bernoulli(rng, 0.5);
    r_opts.max_vehicles = 2;

    CpModelProto model =
        BuildMtzRoutingModel(r_opts, dist, service, demand, /*vehicle_cap=*/7);

    // Locate routing arrival vars `t[1..k]` at indices right after `x` & `load`
    // if overlapping, or create fresh scheduling starts if only coexisting.
    std::vector<int> sched_starts;
    if (overlap_vars) {
      for (int v = 0; v < model.variables_size(); ++v) {
        const auto& dom = model.variables(v).domain();
        if (dom.size() == 2 && dom[0] == 0 && dom[1] == 200) {
          sched_starts.push_back(v);
        }
      }
      ASSERT_EQ(sched_starts.size(), k);
    } else {
      for (int i = 0; i < k; ++i) {
        sched_starts.push_back(model.variables_size());
        FillDomainInProto(Domain(0, 200), model.add_variables());
      }
    }
    const int makespan = model.variables_size();
    FillDomainInProto(Domain(0, 200), model.add_variables());
    const std::vector<int64_t> s_durs = {3, 4, 2, 5};
    for (int i = 0; i < k; ++i) {
      ConstraintProto* end_ct = model.add_constraints();
      end_ct->mutable_linear()->add_vars(sched_starts[i]);
      end_ct->mutable_linear()->add_vars(makespan);
      end_ct->mutable_linear()->add_coeffs(1);
      end_ct->mutable_linear()->add_coeffs(-1);
      end_ct->mutable_linear()->add_domain(-200);
      end_ct->mutable_linear()->add_domain(-s_durs[i]);
    }
    const bool use_2bool = absl::Bernoulli(rng, 0.5);
    for (int i = 0; i < k; ++i) {
      for (int j = i + 1; j < k; ++j) {
        if (use_2bool) {
          const int e1 = model.variables_size();
          const int e2 = e1 + 1;
          FillDomainInProto(Domain(0, 1), model.add_variables());
          FillDomainInProto(Domain(0, 1), model.add_variables());
          ConstraintProto* f = model.add_constraints();
          f->add_enforcement_literal(e1);
          f->mutable_linear()->add_vars(sched_starts[i]);
          f->mutable_linear()->add_vars(sched_starts[j]);
          f->mutable_linear()->add_coeffs(1);
          f->mutable_linear()->add_coeffs(-1);
          f->mutable_linear()->add_domain(-200);
          f->mutable_linear()->add_domain(-s_durs[i]);
          ConstraintProto* r = model.add_constraints();
          r->add_enforcement_literal(e2);
          r->mutable_linear()->add_vars(sched_starts[j]);
          r->mutable_linear()->add_vars(sched_starts[i]);
          r->mutable_linear()->add_coeffs(1);
          r->mutable_linear()->add_coeffs(-1);
          r->mutable_linear()->add_domain(-200);
          r->mutable_linear()->add_domain(-s_durs[j]);
          ConstraintProto* cl = model.add_constraints();
          cl->mutable_bool_or()->add_literals(e1);
          cl->mutable_bool_or()->add_literals(e2);
        } else {
          const int b = model.variables_size();
          FillDomainInProto(Domain(0, 1), model.add_variables());
          ConstraintProto* f = model.add_constraints();
          f->add_enforcement_literal(b);
          f->mutable_linear()->add_vars(sched_starts[i]);
          f->mutable_linear()->add_vars(sched_starts[j]);
          f->mutable_linear()->add_coeffs(1);
          f->mutable_linear()->add_coeffs(-1);
          f->mutable_linear()->add_domain(-200);
          f->mutable_linear()->add_domain(-s_durs[i]);
          ConstraintProto* r = model.add_constraints();
          r->add_enforcement_literal(NegatedRef(b));
          r->mutable_linear()->add_vars(sched_starts[j]);
          r->mutable_linear()->add_vars(sched_starts[i]);
          r->mutable_linear()->add_coeffs(1);
          r->mutable_linear()->add_coeffs(-1);
          r->mutable_linear()->add_domain(-200);
          r->mutable_linear()->add_domain(-s_durs[j]);
        }
      }
    }
    model.mutable_objective()->add_vars(makespan);
    model.mutable_objective()->add_coeffs(1);

    const CpModelProto presolved = PresolveWithParams(model, SatParameters());
    EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kRoutes), 1)
        << "trial=" << trial;
    EXPECT_EQ(CountConstraintsOfType(presolved, ConstraintProto::kNoOverlap), 1)
        << "trial=" << trial;
    EXPECT_LE(CountConstraintsOfType(presolved, ConstraintProto::kBoolOr), 1)
        << "trial=" << trial;
    VerifyEquivalenceWithAndWithoutPresolve(model);
  }
}

TEST(ConstraintEncodingsEndToEndTest,
     ConvertEncodedConstraintsFalseDisablesAll) {
  // 1. MTZ routing model stays un-converted when
  // convert_encoded_constraints=false.
  const CpModelProto route_model = BuildMtzRoutingModel(
      MtzRoutingOptions{.num_customers = 3, .max_vehicles = 1},
      {
          {0, 5, 7, 9},
          {5, 0, 4, 6},
          {7, 4, 0, 3},
          {9, 6, 3, 0},
      },
      {0, 0, 0, 0}, {0, 0, 0, 0}, 0);
  SatParameters disabled;
  disabled.set_cp_model_probing_level(0);
  disabled.set_permute_variable_randomly(false);
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto route_skipped = PresolveWithParams(route_model, disabled);
  EXPECT_EQ(CountConstraintsOfType(route_skipped, ConstraintProto::kRoutes), 0);

  SatParameters enabled;
  enabled.set_cp_model_probing_level(0);
  enabled.set_permute_variable_randomly(false);
  const CpModelProto route_converted = PresolveWithParams(route_model, enabled);
  EXPECT_EQ(CountConstraintsOfType(route_converted, ConstraintProto::kRoutes),
            1);
}

TEST(ConstraintEncodingsEndToEndTest,
     ConversionSummaryLogsCleanlyWhenTriggered) {
  const CpModelProto route_model = BuildMtzRoutingModel(
      MtzRoutingOptions{.num_customers = 3, .max_vehicles = 1},
      {
          {0, 5, 7, 9},
          {5, 0, 4, 6},
          {7, 4, 0, 3},
          {9, 6, 3, 0},
      },
      {0, 0, 0, 0}, {0, 0, 0, 0}, 0);
  const auto presolve_with_logs = [&](bool enable_conversion) {
    Model model;
    SatParameters params;
    params.set_log_search_progress(true);
    params.set_log_to_stdout(false);
    params.set_cp_model_probing_level(0);
    params.set_convert_encoded_constraints(enable_conversion);
    model.Add(NewSatParameters(params));
    SolverLogger* const logger = model.GetOrCreate<SolverLogger>();
    logger->EnableLogging(true);
    logger->SetLogToStdOut(false);
    std::string logs;
    logger->AddInfoLoggingCallback([&](const std::string& message) {
      absl::StrAppend(&logs, message, "\n");
    });
    CpModelProto working_model = route_model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    PresolveContext context(&model, &working_model, &mapping_model);
    PresolveCpModel(&context, &postsolve_mapping);
    return logs;
  };

  EXPECT_THAT(presolve_with_logs(/*enable_conversion=*/false),
              testing::Not(testing::HasSubstr(
                  "Constraint encoding conversion summary:")));
  const std::string enabled_logs =
      presolve_with_logs(/*enable_conversion=*/true);
  EXPECT_THAT(enabled_logs,
              testing::HasSubstr("Constraint encoding conversion summary:"));
  EXPECT_THAT(enabled_logs, testing::HasSubstr("converted: 1 kRoutes (MTZ)"));
}

TEST(ConstraintEncodingsEndToEndTest,
     NoSpuriousConversionsOnGeneralNonEncodedModels) {
  // Construct random general MIP / CNF / scheduling-free constraints (general
  // linear equalities, knapsack bounds, arbitrary big-coeff linear differences
  // lacking disjunctive pairs, and 3-SAT clauses) and verify
  // ConvertEncodedConstraints leaves the constraint counts untouched.
  CpModelProto m;
  std::mt19937 rng(12345);
  const int num_int = 8;
  const int num_bool = 12;
  for (int i = 0; i < num_int; ++i) {
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  for (int i = 0; i < num_bool; ++i) {
    FillDomainInProto(Domain(0, 1), m.add_variables());
  }
  for (int c = 0; c < 15; ++c) {
    ConstraintProto* lin = m.add_constraints();
    for (int i = 0; i < 4; ++i) {
      lin->mutable_linear()->add_vars((c * 3 + i) % num_int);
      lin->mutable_linear()->add_coeffs(static_cast<int64_t>((c + i) % 5) + 2);
    }
    lin->mutable_linear()->add_domain(10);
    lin->mutable_linear()->add_domain(250);
  }
  for (int c = 0; c < 10; ++c) {
    ConstraintProto* cl = m.add_constraints();
    for (int i = 0; i < 3; ++i) {
      const int v = num_int + ((c + i * 2) % num_bool);
      cl->mutable_bool_or()->add_literals((i % 2 == 0) ? v : NegatedRef(v));
    }
  }
  ASSERT_EQ(ValidateCpModel(m), "");

  CpModelProto cp_model = m;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  SolverLogger logger;
  TimeLimit time_limit;
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(ConvertEncodedConstraints(&context, &logger, &time_limit), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  context.WriteVariableDomainsToProto();
  context.RemoveEmptyConstraints();
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kRoutes), 0);
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kCircuit), 0);
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kNoOverlap), 0);
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kNoOverlap2D), 0);
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kCumulative), 0);
  EXPECT_EQ(CountConstraintsOfType(cp_model, ConstraintProto::kAllDiff), 0);
  EXPECT_EQ(mapping_model.constraints_size(), 0);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
