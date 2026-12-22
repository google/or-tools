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

#include "ortools/sat/ls/scheduling_heuristics.h"

#include <cstdint>
#include <random>
#include <utility>
#include <vector>

#include "absl/random/random.h"
#include "gtest/gtest.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

// Classic 3x3 JSP instance with makespan objective.
CpModelProto BuildJspModel() {
  CpModelBuilder cp;
  const int64_t H = 100;
  // 3 jobs x 3 ops, (machine, duration):
  // J0: (0, 3), (1, 2), (2, 2)
  // J1: (0, 2), (2, 1), (1, 4)
  // J2: (1, 4), (2, 3), (0, 1)
  const int m[3][3] = {{0, 1, 2}, {0, 2, 1}, {1, 2, 0}};
  const int d[3][3] = {{3, 2, 2}, {2, 1, 4}, {4, 3, 1}};
  std::vector<std::vector<IntervalVar>> mach_ivs(3);
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int j = 0; j < 3; ++j) {
    IntVar prev_end;
    for (int o = 0; o < 3; ++o) {
      IntVar s = cp.NewIntVar(Domain(0, H - d[j][o]));
      IntVar e = cp.NewIntVar(Domain(d[j][o], H));
      IntervalVar iv = cp.NewIntervalVar(s, d[j][o], e);
      mach_ivs[m[j][o]].push_back(iv);
      if (o > 0) cp.AddGreaterOrEqual(s, prev_end);
      prev_end = e;
    }
    cp.AddGreaterOrEqual(makespan, prev_end);
  }
  for (int k = 0; k < 3; ++k) cp.AddNoOverlap(mach_ivs[k]);
  cp.Minimize(makespan);
  return cp.Build();
}

TEST(SchedulingHeuristicsTest, JspPortfolioProducesVerifiedSolutions) {
  const CpModelProto model = BuildJspModel();
  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.is_pure());

  std::mt19937_64 rng(42);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution))
        << "Heuristic " << res.heuristic_name << " produced invalid solution";
  }
  // Optimal makespan of this 3x3 JSP is 11.
  EXPECT_LE(results[0].inner_objective, 13);
}

TEST(SchedulingHeuristicsTest, WeightedTardinessJsp) {
  CpModelBuilder cp;
  const int64_t H = 100;
  // 3 jobs on 2 machines with due dates and tardiness weights.
  const int m[3][2] = {{0, 1}, {1, 0}, {0, 1}};
  const int d[3][2] = {{4, 3}, {5, 2}, {2, 4}};
  const int due[3] = {5, 6, 4};
  const int weight[3] = {10, 3, 8};

  std::vector<std::vector<IntervalVar>> mach(2);
  LinearExpr obj;
  for (int j = 0; j < 3; ++j) {
    IntVar s0 = cp.NewIntVar(Domain(0, H));
    IntVar e0 = cp.NewIntVar(Domain(0, H));
    IntervalVar iv0 = cp.NewIntervalVar(s0, d[j][0], e0);
    IntVar s1 = cp.NewIntVar(Domain(0, H));
    IntVar e1 = cp.NewIntVar(Domain(0, H));
    IntervalVar iv1 = cp.NewIntervalVar(s1, d[j][1], e1);
    cp.AddGreaterOrEqual(s1, e0);
    mach[m[j][0]].push_back(iv0);
    mach[m[j][1]].push_back(iv1);

    IntVar tard = cp.NewIntVar(Domain(0, H));
    cp.AddMaxEquality(tard, {LinearExpr(0), LinearExpr(e1) - due[j]});
    obj += weight[j] * tard;
  }
  cp.AddNoOverlap(mach[0]);
  cp.AddNoOverlap(mach[1]);
  cp.Minimize(obj);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  std::mt19937_64 rng(7);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution))
        << "Heuristic " << res.heuristic_name;
  }
}

// Deterministic 10x5 weighted-tardiness JSSP with tight due dates (due =
// 1.0 * total processing time of the job).
CpModelProto BuildTightWtJspModel() {
  CpModelBuilder cp;
  const int num_jobs = 10;
  const int num_machines = 5;
  const int64_t horizon = 1000;
  uint64_t state = 12345;
  auto next = [&state](int bound) {
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<int>((state >> 33) % bound);
  };
  std::vector<std::vector<IntervalVar>> machine_intervals(num_machines);
  LinearExpr obj;
  for (int j = 0; j < num_jobs; ++j) {
    std::vector<int> order(num_machines);
    for (int m = 0; m < num_machines; ++m) order[m] = m;
    for (int m = num_machines - 1; m > 0; --m) {
      std::swap(order[m], order[next(m + 1)]);
    }
    IntVar prev_end;
    int64_t total = 0;
    for (int o = 0; o < num_machines; ++o) {
      const int64_t d = 1 + next(20);
      total += d;
      const IntVar s = cp.NewIntVar(Domain(0, horizon));
      const IntVar e = cp.NewIntVar(Domain(0, horizon));
      machine_intervals[order[o]].push_back(cp.NewIntervalVar(s, d, e));
      if (o > 0) cp.AddGreaterOrEqual(s, prev_end);
      prev_end = e;
    }
    const IntVar tard = cp.NewIntVar(Domain(0, horizon));
    cp.AddMaxEquality(tard, {LinearExpr(0), LinearExpr(prev_end) - total});
    obj += (1 + next(4)) * tard;
  }
  for (int m = 0; m < num_machines; ++m) cp.AddNoOverlap(machine_intervals[m]);
  cp.Minimize(obj);
  return cp.Build();
}

TEST(SchedulingHeuristicsTest, WeightedTardinessHybridGifflerThompson) {
  const CpModelProto model = BuildTightWtJspModel();
  SchedulingIndex index;
  index.Build(model);
  std::mt19937_64 rng(7);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution))
        << "Heuristic " << res.heuristic_name;
  }
  // Active-only Giffler-Thompson dispatching reaches 939 here; the non-delay
  // and hybrid (delta = 0.5) variants reach 722.
  EXPECT_LE(results[0].inner_objective, 800);
}

TEST(SchedulingHeuristicsTest, FbiKeepsPrecedencesBetweenTiedTasks) {
  CpModelBuilder cp;
  // Chain C (duration 5) -> A (duration 0) -> B (duration 0). B and A tie on
  // every time key, and B has the smallest task index.
  const IntVar sb = cp.NewIntVar({0, 20});
  const IntVar sa = cp.NewIntVar({0, 20});
  const IntVar sc = cp.NewIntVar({0, 20});
  const IntervalVar b = cp.NewFixedSizeIntervalVar(sb, 0);
  const IntervalVar a = cp.NewFixedSizeIntervalVar(sa, 0);
  const IntervalVar c = cp.NewFixedSizeIntervalVar(sc, 5);
  cp.AddCumulative(3).AddDemand(b, 1).AddDemand(a, 1).AddDemand(c, 1);
  cp.AddGreaterOrEqual(sa, sc + 5);
  cp.AddGreaterOrEqual(sb, sa);
  const IntVar mk = cp.NewIntVar({0, 30});
  cp.AddLessOrEqual(sb, mk);
  cp.AddLessOrEqual(sc + 5, mk);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_scheduling());
  ASSERT_EQ(index.num_tasks(), 3);
  std::vector<int64_t> starts(3, 0);
  for (int t = 0; t < 3; ++t) {
    const int v = index.tasks()[t].start.var;
    starts[t] = v == sc.index() ? 0 : 5;
  }
  const std::vector<int> modes(3, 0);
  const std::vector<uint8_t> active(3, 1);
  ApplyDoubleJustificationFbi(index, modes, active, &starts);
  std::vector<int64_t> sol;
  ASSERT_TRUE(index.WriteSolution(starts, modes, active, {}, &sol));
  EXPECT_TRUE(SolutionIsFeasible(model, sol));
}

TEST(SchedulingHeuristicsTest, FlexibleJspMultiMode) {
  CpModelBuilder cp;
  const int64_t H = 60;
  // 2 jobs, 2 ops each; each op can run on M0 or M1 with different durations.
  std::vector<std::vector<IntervalVar>> mach(2);
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int j = 0; j < 2; ++j) {
    IntVar prev_end;
    for (int o = 0; o < 2; ++o) {
      IntVar s = cp.NewIntVar(Domain(0, H));
      IntVar e = cp.NewIntVar(Domain(0, H));
      BoolVar p0 = cp.NewBoolVar();
      BoolVar p1 = cp.NewBoolVar();
      cp.AddExactlyOne({p0, p1});
      const int dur0 = (j == 0 ? 4 : 7);
      const int dur1 = (j == 0 ? 6 : 3);
      mach[0].push_back(cp.NewOptionalIntervalVar(s, dur0, e, p0));
      mach[1].push_back(cp.NewOptionalIntervalVar(s, dur1, e, p1));
      if (o > 0) cp.AddGreaterOrEqual(s, prev_end);
      prev_end = e;
    }
    cp.AddGreaterOrEqual(makespan, prev_end);
  }
  cp.AddNoOverlap(mach[0]);
  cp.AddNoOverlap(mach[1]);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.has_multi_mode());

  std::mt19937_64 rng(11);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
  // Best makespan: J0 on M0 (4+4=8), J1 on M1 (3+3=6) -> makespan 8.
  EXPECT_LE(results[0].inner_objective, 10);
}

TEST(SchedulingHeuristicsTest, RcpspSerialParallelSgsAndFbi) {
  CpModelBuilder cp;
  const int64_t H = 50;
  // 5 tasks on a cumulative resource of capacity 4.
  const int durs[5] = {4, 3, 5, 2, 4};
  const int dems[5] = {2, 3, 2, 2, 2};
  std::vector<IntVar> s(5), e(5);
  auto cum = cp.AddCumulative(4);
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int i = 0; i < 5; ++i) {
    s[i] = cp.NewIntVar(Domain(0, H - durs[i]));
    e[i] = cp.NewIntVar(Domain(durs[i], H));
    cum.AddDemand(cp.NewIntervalVar(s[i], durs[i], e[i]), dems[i]);
    cp.AddGreaterOrEqual(makespan, e[i]);
  }
  // Precedences: 0 -> 2, 1 -> 3, 2 -> 4, 3 -> 4.
  cp.AddGreaterOrEqual(s[2], e[0]);
  cp.AddGreaterOrEqual(s[3], e[1]);
  cp.AddGreaterOrEqual(s[4], e[2]);
  cp.AddGreaterOrEqual(s[4], e[3]);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.is_pure());

  std::mt19937_64 rng(123);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
  EXPECT_LE(results[0].inner_objective, 16);
}

TEST(SchedulingHeuristicsTest, MultiModeRcpspWithNonRenewableRepair) {
  CpModelBuilder cp;
  const int64_t H = 60;
  // 4 tasks, each has Mode 0 (fast dur=2, expensive NR=5) and
  // Mode 1 (slow dur=5, cheap NR=1). NR budget = 12 (so at most 2 fast modes).
  auto cum = cp.AddCumulative(4);
  LinearExpr nr_usage;
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int i = 0; i < 4; ++i) {
    IntVar s = cp.NewIntVar(Domain(0, H));
    IntVar e = cp.NewIntVar(Domain(0, H));
    BoolVar m0 = cp.NewBoolVar();
    BoolVar m1 = cp.NewBoolVar();
    cp.AddExactlyOne({m0, m1});
    cum.AddDemand(cp.NewOptionalIntervalVar(s, 2, e, m0), 2);
    cum.AddDemand(cp.NewOptionalIntervalVar(s, 5, e, m1), 1);
    nr_usage += 5 * m0 + 1 * m1;
    cp.AddGreaterOrEqual(makespan, e);
  }
  cp.AddLessOrEqual(nr_usage, 12);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.has_multi_mode());
  EXPECT_EQ(index.non_renewables().size(), 1);

  std::mt19937_64 rng(55);
  std::vector<int> modes;
  EXPECT_TRUE(SelectFeasibleModes(index,
                                  ModeSelectionStrategy::kShortestDuration, rng,
                                  /*time_limit=*/nullptr, &modes));
  // Shortest duration wants all 4 tasks in mode 0 (NR=20 > 12), so repair
  // must switch at least 2 tasks to mode 1 (NR <= 12).
  int64_t nr_total = index.non_renewables()[0].fixed_demand;
  for (const auto& [t, dems] : index.non_renewables()[0].task_mode_demands) {
    nr_total += dems[modes[t]];
  }
  EXPECT_LE(nr_total, 12);

  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
}

TEST(SchedulingHeuristicsTest, MaxLagRcpspUnschedulingSgs) {
  CpModelBuilder cp;
  const int64_t H = 40;
  // 3 tasks on cumulative capacity 2:
  // T0 (dur=4, dem=2), T1 (dur=3, dem=1), T2 (dur=3, dem=2).
  // Min-lag: s1 >= s0 + 2, s2 >= s1 + 3.
  // Max-lag: s1 <= s0 + 5 (so s0 >= s1 - 5).
  const int durs[3] = {4, 3, 3};
  const int dems[3] = {2, 1, 2};
  std::vector<IntVar> s(3), e(3);
  auto cum = cp.AddCumulative(2);
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int i = 0; i < 3; ++i) {
    s[i] = cp.NewIntVar(Domain(0, H - durs[i]));
    e[i] = cp.NewIntVar(Domain(durs[i], H));
    cum.AddDemand(cp.NewIntervalVar(s[i], durs[i], e[i]), dems[i]);
    cp.AddGreaterOrEqual(makespan, e[i]);
  }
  cp.AddGreaterOrEqual(s[1], s[0] + 2);
  cp.AddLessOrEqual(s[1], s[0] + 5);
  cp.AddGreaterOrEqual(s[2], s[1] + 3);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.has_max_lag());

  std::mt19937_64 rng(99);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
}

// Presolve may merge the starts of two tasks into one variable (s_b = s_a + 4
// here): that rigid link is not a precedence, and the max-lag SGS must keep
// it, otherwise the written solution violates the lags through the shared
// variable.
TEST(SchedulingHeuristicsTest, MaxLagSgsKeepsSharedStartVariables) {
  CpModelBuilder cp;
  const int64_t H = 60;
  auto cum = cp.AddCumulative(2);
  const IntVar x = cp.NewIntVar(Domain(0, H));
  const IntVar y = cp.NewIntVar(Domain(0, H));
  const IntVar z = cp.NewIntVar(Domain(0, H));
  // A starts at x, B at x + 4 (shared variable), C at y, D at z.
  cum.AddDemand(cp.NewFixedSizeIntervalVar(x, 3), 2);
  cum.AddDemand(cp.NewFixedSizeIntervalVar(x + 4, 2), 1);
  cum.AddDemand(cp.NewFixedSizeIntervalVar(y, 5), 2);
  cum.AddDemand(cp.NewFixedSizeIntervalVar(z, 2), 1);
  // Max lag between C and A, and a min lag from C to D.
  cp.AddGreaterOrEqual(y, x + 1);
  cp.AddLessOrEqual(y, x + 9);
  cp.AddGreaterOrEqual(z, y + 2);
  IntVar makespan = cp.NewIntVar(Domain(0, H + 10));
  cp.AddGreaterOrEqual(makespan, x + 6);
  cp.AddGreaterOrEqual(makespan, y + 5);
  cp.AddGreaterOrEqual(makespan, z + 2);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_max_lag());
  std::mt19937_64 rng(7);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
}

// Random RCPSP/max instances (loose horizon, deterministic): every schedule
// produced by a `MaxLagSgs` pass is feasible, and at least one of the window
// rules succeeds on nearly all instances.
TEST(SchedulingHeuristicsTest, MaxLagSgsRandomInstances) {
  std::mt19937_64 gen(2026);
  int num_instances = 0;
  int num_found = 0;
  for (int iter = 0; iter < 60; ++iter) {
    CpModelBuilder cp;
    const int n = absl::Uniform<int>(gen, 4, 12);
    const int64_t H = 400;
    const int64_t cap = absl::Uniform<int>(gen, 2, 5);
    auto cum = cp.AddCumulative(cap);
    std::vector<IntVar> s(n);
    IntVar makespan = cp.NewIntVar(Domain(0, H + 20));
    for (int i = 0; i < n; ++i) {
      const int64_t d = absl::Uniform<int64_t>(gen, 1, 8);
      s[i] = cp.NewIntVar(Domain(0, H));
      cum.AddDemand(cp.NewFixedSizeIntervalVar(s[i], d),
                    absl::Uniform<int64_t>(gen, 1, cap + 1));
      cp.AddGreaterOrEqual(makespan, s[i] + d);
    }
    // A random forward tree of min lags, some closed by max lags (cycles).
    for (int i = 1; i < n; ++i) {
      const int from = absl::Uniform<int>(gen, 0, i);
      const int64_t lag = absl::Uniform<int64_t>(gen, 0, 6);
      cp.AddGreaterOrEqual(s[i], s[from] + lag);
      if (absl::Bernoulli(gen, 0.4)) {
        cp.AddLessOrEqual(s[i],
                          s[from] + lag + absl::Uniform<int64_t>(gen, 2, 12));
      }
    }
    cp.Minimize(makespan);
    const CpModelProto model = cp.Build();
    SchedulingIndex index;
    index.Build(model);
    if (!index.has_scheduling() || !index.has_max_lag()) continue;
    ++num_instances;
    const std::vector<int> modes(index.num_tasks(), 0);
    const std::vector<uint8_t> active(index.num_tasks(), 1);
    MaxLagSgs sgs;
    ASSERT_TRUE(sgs.Init(index, modes, active));
    bool found = false;
    for (int rule = 0; rule < MaxLagSgs::kNumRules; ++rule) {
      std::vector<int64_t> starts;
      int64_t mk = 0;
      if (!sgs.Run(static_cast<MaxLagSgs::Rule>(rule), /*noise=*/{}, &starts,
                   &mk)) {
        continue;
      }
      std::vector<int64_t> sol;
      ASSERT_TRUE(index.WriteSolution(starts, modes, active, {}, &sol));
      EXPECT_TRUE(SolutionIsFeasible(model, sol)) << "iter " << iter;
      found = true;
    }
    if (found) ++num_found;
  }
  ASSERT_GT(num_instances, 0);
  EXPECT_GE(num_found, num_instances * 3 / 4);
}

TEST(SchedulingHeuristicsTest, SdstSetupCircuitSingleMachine) {
  CpModelBuilder cp;
  const int64_t H = 60;
  // 3 tasks on 1 machine with setup times:
  // 0->1: 5, 1->0: 1, 0->2: 1, 2->0: 5, 1->2: 5, 2->1: 1.
  // Optimal sequence: 0 -> 2 -> 1 (setup = 1 + 1 = 2, dur = 2+2+2 = 6 ->
  // Cmax=8).
  const int setup[3][3] = {{0, 5, 1}, {1, 0, 5}, {5, 1, 0}};
  std::vector<IntVar> s(3), e(3);
  std::vector<IntervalVar> ivs;
  IntVar makespan = cp.NewIntVar(Domain(0, H));
  for (int i = 0; i < 3; ++i) {
    s[i] = cp.NewIntVar(Domain(0, H));
    e[i] = cp.NewIntVar(Domain(0, H));
    ivs.push_back(cp.NewIntervalVar(s[i], 2, e[i]));
    cp.AddGreaterOrEqual(makespan, e[i]);
  }
  cp.AddNoOverlap(ivs);
  auto circuit = cp.AddCircuitConstraint();
  // Node 0 = dummy depot, nodes 1..3 = tasks 0..2.
  for (int i = 0; i < 3; ++i) {
    circuit.AddArc(0, i + 1, cp.NewBoolVar());
    circuit.AddArc(i + 1, 0, cp.NewBoolVar());
  }
  for (int i = 0; i < 3; ++i) {
    for (int j = 0; j < 3; ++j) {
      if (i == j) continue;
      BoolVar arc = cp.NewBoolVar();
      circuit.AddArc(i + 1, j + 1, arc);
      cp.AddGreaterOrEqual(s[j], e[i] + setup[i][j]).OnlyEnforceIf(arc);
    }
  }
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.has_setup_circuits());

  std::mt19937_64 rng(77);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution))
        << "Heuristic " << res.heuristic_name;
  }
  EXPECT_EQ(results[0].inner_objective, 8);
}

TEST(SchedulingHeuristicsTest, EarlinessTardinessShift) {
  CpModelBuilder cp;
  const int64_t H = 40;
  // 2 independent tasks on capacity-2 resource, dur=2, due=10, early_w=5,
  // tard_w=5. Both should be shifted to start at 8 (end at 10) for objective 0.
  auto cum = cp.AddCumulative(2);
  LinearExpr obj;
  for (int i = 0; i < 2; ++i) {
    IntVar s = cp.NewIntVar(Domain(0, H - 2));
    IntVar e = cp.NewIntVar(Domain(2, H));
    cum.AddDemand(cp.NewIntervalVar(s, 2, e), 1);
    IntVar early = cp.NewIntVar(Domain(0, H));
    IntVar tard = cp.NewIntVar(Domain(0, H));
    cp.AddMaxEquality(early, {LinearExpr(0), LinearExpr(10) - e});
    cp.AddMaxEquality(tard, {LinearExpr(0), LinearExpr(e) - 10});
    obj += 5 * early + 5 * tard;
  }
  cp.Minimize(obj);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  EXPECT_TRUE(index.objective().has_earliness);

  std::mt19937_64 rng(19);
  TimeLimit tl(5.0);
  const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
  ASSERT_FALSE(results.empty());
  for (const auto& res : results) {
    EXPECT_TRUE(SolutionIsFeasible(model, res.verified_solution));
  }
  EXPECT_EQ(results[0].inner_objective, 0);
}

// 6 tasks with 2 modes and a residual constraint "exactly 3 tasks in their
// short mode": the deterministic mode selections (all short modes) never
// satisfy it, so the portfolio must keep drawing random mode vectors.
TEST(SchedulingHeuristicsTest, MultiModeKeepsDrawingModeVectorsUntilFeasible) {
  CpModelBuilder cp;
  const int64_t kHorizon = 60;
  const int kNumTasks = 6;
  LinearExpr num_short;
  CumulativeConstraint cumul = cp.AddCumulative(2);
  const IntVar makespan = cp.NewIntVar(Domain(0, kHorizon));
  for (int t = 0; t < kNumTasks; ++t) {
    const IntVar start = cp.NewIntVar(Domain(0, kHorizon));
    const IntVar size = cp.NewIntVar(Domain(2, 3));
    const IntVar end = cp.NewIntVar(Domain(0, kHorizon));
    const BoolVar short_mode = cp.NewBoolVar();
    const BoolVar long_mode = cp.NewBoolVar();
    cp.AddExactlyOne({short_mode, long_mode});
    cp.AddEquality(size, 2).OnlyEnforceIf(short_mode);
    cp.AddEquality(size, 3).OnlyEnforceIf(long_mode);
    cumul.AddDemand(cp.NewIntervalVar(start, size, end), 1);
    cp.AddLessOrEqual(end, makespan);
    num_short += short_mode;
  }
  cp.AddEquality(num_short, kNumTasks / 2);
  cp.Minimize(makespan);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_multi_mode());
  for (int seed = 0; seed < 20; ++seed) {
    std::mt19937_64 rng(seed);
    TimeLimit tl(5.0);
    const auto results = RunSchedulingFirstSolutionPortfolio(index, rng, &tl);
    ASSERT_FALSE(results.empty()) << "seed " << seed;
    EXPECT_TRUE(SolutionIsFeasible(model, results[0].verified_solution));
  }
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
