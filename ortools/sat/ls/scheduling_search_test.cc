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

#include "ortools/sat/ls/scheduling_search.h"

#include <cstdint>
#include <random>
#include <vector>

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

TEST(SchedulingSearchTest, DisjunctiveTabuImprovesJspToOptimal) {
  // Classic 3x3 JSP (optimal makespan = 11).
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
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);

  SchedulingSearchOptions opts;
  opts.max_iterations = 300;
  SchedulingLocalSearchEngine engine(index, opts);

  int callback_count = 0;
  SchedulingSearchCallbacks cbs;
  cbs.on_solution = [&](const SchedulingIncumbent& inc) {
    ++callback_count;
    EXPECT_TRUE(SolutionIsFeasible(model, inc.verified_solution));
  };

  std::mt19937_64 rng(42);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl, cbs);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_GE(callback_count, 1);
  EXPECT_EQ(engine.best_incumbent().inner_objective, 11);
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

TEST(SchedulingSearchTest, DisjunctiveTabuFjspReassignsMachines) {
  CpModelBuilder cp;
  const int64_t H = 80;
  // 3 jobs x 2 ops on 2 machines with asymmetric durations.
  const int dur0[3][2] = {{3, 7}, {8, 2}, {4, 6}};
  const int dur1[3][2] = {{7, 3}, {2, 8}, {6, 4}};
  std::vector<std::vector<IntervalVar>> mach(2);
  IntVar mk = cp.NewIntVar(Domain(0, H));
  for (int j = 0; j < 3; ++j) {
    IntVar prev_e;
    for (int o = 0; o < 2; ++o) {
      IntVar s = cp.NewIntVar(Domain(0, H));
      IntVar e = cp.NewIntVar(Domain(0, H));
      BoolVar p0 = cp.NewBoolVar();
      BoolVar p1 = cp.NewBoolVar();
      cp.AddExactlyOne({p0, p1});
      mach[0].push_back(cp.NewOptionalIntervalVar(s, dur0[j][o], e, p0));
      mach[1].push_back(cp.NewOptionalIntervalVar(s, dur1[j][o], e, p1));
      if (o > 0) cp.AddGreaterOrEqual(s, prev_e);
      prev_e = e;
    }
    cp.AddGreaterOrEqual(mk, prev_e);
  }
  cp.AddNoOverlap(mach[0]);
  cp.AddNoOverlap(mach[1]);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);

  SchedulingSearchOptions opts;
  opts.max_iterations = 300;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(7);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
  // Minimum possible total work across machines is 3+3 + 2+2 + 4+4 = 18 ->
  // LB 9.
  EXPECT_LE(engine.best_incumbent().inner_objective, 11);
}

TEST(SchedulingSearchTest, MaeFjspSearchRelinksAndImprovesMakespan) {
  // 6 jobs x 4 ops across 4 machines with 2-3 alternative modes per op
  // (including consecutive ops of the same job eligible for the same machine).
  CpModelBuilder cp;
  const int64_t H = 300;
  std::vector<std::vector<IntervalVar>> mach(4);
  IntVar mk = cp.NewIntVar(Domain(0, H));
  for (int j = 0; j < 6; ++j) {
    IntVar prev_e;
    for (int o = 0; o < 4; ++o) {
      IntVar s = cp.NewIntVar(Domain(0, H));
      IntVar e = cp.NewIntVar(Domain(0, H));
      std::vector<BoolVar> mode_lits;
      const int m0 = (j + o) % 4;
      const int m1 = (j + o + 1) % 4;
      const int m2 = (j + o + 2) % 4;
      const int d0 = 4 + ((3 * j + 5 * o) % 7);
      const int d1 = 4 + ((5 * j + 2 * o + 3) % 7);
      const int d2 = 5 + ((2 * j + 7 * o + 1) % 7);
      for (const auto& [m_idx, dur] :
           std::vector<std::pair<int, int>>{{m0, d0}, {m1, d1}, {m2, d2}}) {
        BoolVar lit = cp.NewBoolVar();
        mode_lits.push_back(lit);
        mach[m_idx].push_back(cp.NewOptionalIntervalVar(s, dur, e, lit));
      }
      cp.AddExactlyOne(mode_lits);
      if (o > 0) cp.AddGreaterOrEqual(s, prev_e);
      prev_e = e;
    }
    cp.AddGreaterOrEqual(mk, prev_e);
  }
  for (int k = 0; k < 4; ++k) cp.AddNoOverlap(mach[k]);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_TRUE(index.has_multi_mode());

  SchedulingSearchOptions opts;
  opts.max_iterations = 10000;
  opts.deterministic_mode = true;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(123);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl);

  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "DisjunctiveTabuFJSP");
  EXPECT_GE(engine.stats().path_relinks, 1);
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
  // Lower bound from total minimum work / 4 machines is ~33.
  EXPECT_LE(engine.best_incumbent().inner_objective, 40);

  // Verify chunked `interleave_search` mode persists `MaeFjspState` across
  // small 512-iter chunks and still reaches MAE Path Relinking.
  SchedulingSearchOptions chunk_opts;
  chunk_opts.max_iterations = 512;
  chunk_opts.deterministic_mode = true;
  SchedulingLocalSearchEngine chunk_engine(index, chunk_opts);
  std::mt19937_64 chunk_rng(123);
  TimeLimit chunk_tl(5.0);
  for (int chunk = 0; chunk < 16; ++chunk) {
    chunk_engine.RunSearch(chunk_rng, &chunk_tl);
  }
  ASSERT_TRUE(chunk_engine.has_incumbent());
  EXPECT_GE(chunk_engine.stats().path_relinks, 1);
  EXPECT_TRUE(SolutionIsFeasible(
      model, chunk_engine.best_incumbent().verified_solution));
}

TEST(SchedulingSearchTest, DisjunctiveTabuWeightedTardiness) {
  CpModelBuilder cp;
  const int64_t H = 100;
  const int m[4][2] = {{0, 1}, {0, 1}, {1, 0}, {1, 0}};
  const int d[4][2] = {{5, 4}, {3, 6}, {4, 3}, {2, 5}};
  const int due[4] = {9, 10, 8, 9};
  const int w[4] = {10, 8, 12, 5};

  std::vector<std::vector<IntervalVar>> mach(2);
  LinearExpr obj;
  for (int j = 0; j < 4; ++j) {
    IntVar s0 = cp.NewIntVar(Domain(0, H));
    IntVar e0 = cp.NewIntVar(Domain(0, H));
    IntVar s1 = cp.NewIntVar(Domain(0, H));
    IntVar e1 = cp.NewIntVar(Domain(0, H));
    cp.AddGreaterOrEqual(s1, e0);
    mach[m[j][0]].push_back(cp.NewIntervalVar(s0, d[j][0], e0));
    mach[m[j][1]].push_back(cp.NewIntervalVar(s1, d[j][1], e1));
    IntVar tard = cp.NewIntVar(Domain(0, H));
    cp.AddMaxEquality(tard, {LinearExpr(0), LinearExpr(e1) - due[j]});
    obj += w[j] * tard;
  }
  cp.AddNoOverlap(mach[0]);
  cp.AddNoOverlap(mach[1]);
  cp.Minimize(obj);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);

  SchedulingSearchOptions opts;
  opts.max_iterations = 400;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(13);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "DisjunctiveTabuWT");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}

TEST(SchedulingSearchTest, DisjunctiveTabuFjspRespectsModeConflicts) {
  CpModelBuilder cp;
  const int64_t H = 40;
  // Two tasks, each with 2 modes on machines 0 and 1, with a mode conflict
  // forbidding both tasks from using mode 0 simultaneously.
  std::vector<IntervalVar> m0_iv, m1_iv;
  std::vector<BoolVar> t_m0(2);
  IntVar mk = cp.NewIntVar(Domain(0, H));
  for (int t = 0; t < 2; ++t) {
    IntVar s = cp.NewIntVar(Domain(0, H));
    IntVar e = cp.NewIntVar(Domain(0, H));
    BoolVar b0 = cp.NewBoolVar();
    BoolVar b1 = cp.NewBoolVar();
    t_m0[t] = b0;
    cp.AddExactlyOne({b0, b1});
    // Mode 0 is much faster (dur=2) than Mode 1 (dur=8) so NA moves will
    // aggressively try to put both tasks on Mode 0 unless mode_conflicts is
    // respected.
    IntVar d = cp.NewIntVar(Domain::FromValues({2, 8}));
    cp.AddEquality(d, 2).OnlyEnforceIf(b0);
    cp.AddEquality(d, 8).OnlyEnforceIf(b1);
    cp.AddEquality(e, s + d);
    m0_iv.push_back(cp.NewOptionalIntervalVar(s, 2, e, b0));
    m1_iv.push_back(cp.NewOptionalIntervalVar(s, 8, e, b1));
    cp.AddGreaterOrEqual(mk, e);
  }
  cp.AddAtMostOne({t_m0[0], t_m0[1]});
  cp.AddNoOverlap(m0_iv);
  cp.AddNoOverlap(m1_iv);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);
  ASSERT_FALSE(index.mode_conflicts().empty());

  SchedulingSearchOptions opts;
  opts.max_iterations = 200;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(7);
  TimeLimit tl(5.0);
  engine.InitializeFromHeuristics(rng, &tl);
  const int64_t init_rejected = engine.stats().rejected_unverified;
  engine.RunSearch(rng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().rejected_unverified, init_rejected);
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
}
TEST(SchedulingSearchTest, MemeticCumulativeRcpspAndMrcpsp) {
  CpModelBuilder cp;
  const int64_t H = 60;
  // 6-task MRCPSP with 1 renewable (cap=4) and 1 non-renewable (budget=14).
  auto cum = cp.AddCumulative(4);
  LinearExpr nr;
  IntVar mk = cp.NewIntVar(Domain(0, H));
  std::vector<IntVar> s(6), e(6);
  for (int i = 0; i < 6; ++i) {
    s[i] = cp.NewIntVar(Domain(0, H));
    e[i] = cp.NewIntVar(Domain(0, H));
    BoolVar m0 = cp.NewBoolVar();
    BoolVar m1 = cp.NewBoolVar();
    cp.AddExactlyOne({m0, m1});
    cum.AddDemand(cp.NewOptionalIntervalVar(s[i], 3, e[i], m0), 2);
    cum.AddDemand(cp.NewOptionalIntervalVar(s[i], 6, e[i], m1), 1);
    nr += 4 * m0 + 1 * m1;
    cp.AddGreaterOrEqual(mk, e[i]);
  }
  cp.AddGreaterOrEqual(s[2], e[0]);
  cp.AddGreaterOrEqual(s[3], e[1]);
  cp.AddGreaterOrEqual(s[4], e[2]);
  cp.AddGreaterOrEqual(s[5], e[3]);
  cp.AddLessOrEqual(nr, 14);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);

  SchedulingSearchOptions opts;
  opts.max_iterations = 80;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(99);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "MemeticMRCPSP_FBI");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
  EXPECT_LE(engine.best_incumbent().inner_objective, 15);
}

TEST(SchedulingSearchTest, MaxLagSearchTightensMakespan) {
  CpModelBuilder cp;
  const int64_t H = 50;
  const int durs[4] = {4, 3, 5, 3};
  const int dems[4] = {2, 2, 1, 2};
  auto cum = cp.AddCumulative(3);
  std::vector<IntVar> s(4), e(4);
  IntVar mk = cp.NewIntVar(Domain(0, H));
  for (int i = 0; i < 4; ++i) {
    s[i] = cp.NewIntVar(Domain(0, H - durs[i]));
    e[i] = cp.NewIntVar(Domain(durs[i], H));
    cum.AddDemand(cp.NewIntervalVar(s[i], durs[i], e[i]), dems[i]);
    cp.AddGreaterOrEqual(mk, e[i]);
  }
  cp.AddGreaterOrEqual(s[1], s[0] + 2);
  cp.AddLessOrEqual(s[1], s[0] + 6);
  cp.AddGreaterOrEqual(s[3], s[2] + 2);
  cp.Minimize(mk);
  const CpModelProto model = cp.Build();

  SchedulingIndex index;
  index.Build(model);

  SchedulingSearchOptions opts;
  opts.max_iterations = 60;
  SchedulingLocalSearchEngine engine(index, opts);
  std::mt19937_64 rng(21);
  TimeLimit tl(5.0);
  engine.RunSearch(rng, &tl);
  ASSERT_TRUE(engine.has_incumbent());
  EXPECT_EQ(engine.stats().engine_name, "MaxLagUnschedulingLNS");
  EXPECT_TRUE(
      SolutionIsFeasible(model, engine.best_incumbent().verified_solution));
  EXPECT_LE(engine.best_incumbent().inner_objective, 11);
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
