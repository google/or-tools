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

#include "ortools/sat/ls/temporal_dag.h"

#include <algorithm>
#include <cstdint>
#include <numeric>
#include <random>
#include <vector>

#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/types.h"

namespace operations_research {
namespace sat {
namespace ls {
namespace {

TEST(IncrementalTemporalDagTest, BasicJsspShiftsAndBvEstimate) {
  // 2 jobs x 2 machines:
  // Job 0: node 0 (M0, dur=3) -> node 1 (M1, dur=4)
  // Job 1: node 2 (M1, dur=2) -> node 3 (M0, dur=5)
  const std::vector<DagNodeSpec> nodes = {
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 3},
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 4},
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 2},
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 5},
  };
  const std::vector<DagPrecedenceEdge> precs = {
      {.from = 0, .to = 1, .min_delay = 0},
      {.from = 2, .to = 3, .min_delay = 0},
  };
  const std::vector<std::vector<int>> mach_nodes = {
      {0, 3},  // M0: slots 0 (node 0), 1 (node 3).
      {1, 2},  // M1: slots 2 (node 1), 3 (node 2).
  };

  IncrementalTemporalDag dag;
  dag.Build(nodes, precs, mach_nodes, {}, /*minimize_makespan=*/true,
            /*makespan_weight=*/1, {});
  // Initial suboptimal sequence: M0=[0,3], M1=[1,2] -> makespan = 3+4+2+5 = 14.
  ASSERT_TRUE(dag.ResetState(nodes, {{0, 1}, {2, 3}}));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.makespan(), 14);
  EXPECT_EQ(dag.objective(), 14);

  std::vector<int64_t> tails;
  std::vector<uint8_t> is_crit;
  dag.ComputeTailsAndCritical(&tails, &is_crit);
  EXPECT_EQ(tails[0], 11);
  EXPECT_EQ(is_crit[0], 1);

  // Move slot 3 (node 2) before slot 2 (node 1) on M1 -> M1=[2, 1].
  // Job 1: 2 at [0,2], 3 at [3,8]; Job 0: 0 at [0,3], 1 at [3,7] -> mk = 8.
  const int64_t est = dag.EstimateMachineShiftMakespan(3, -1, tails);
  EXPECT_LE(est, 8);

  DagPatch patch;
  ASSERT_TRUE(dag.MakeShiftPatch(3, -1, &patch));
  const DagTrialResult trial = dag.EvaluatePatch(patch);
  EXPECT_TRUE(trial.feasible);
  EXPECT_EQ(trial.makespan, 8);
  EXPECT_EQ(dag.makespan(), 14);  // Side-effect free.

  ASSERT_TRUE(dag.CommitPatch(patch));
  EXPECT_EQ(dag.makespan(), 8);
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");

  // Shifting slot 0 (node 0) after slot 1 (node 3) on M0 creates a cycle if
  // M1=[1,2], but with M1=[2,1] it gives 2:[0,2], 3:[2,7], 0:[7,10], 1:[10,14].
  ASSERT_TRUE(dag.MakeShiftPatch(0, 1, &patch));
  const DagTrialResult trial2 = dag.EvaluatePatch(patch);
  EXPECT_TRUE(trial2.feasible);
  EXPECT_EQ(trial2.makespan, 14);
}

TEST(IncrementalTemporalDagTest, FindBestMachineInsertionMatchesBruteForce) {
  // FJSP-style test: 6 tasks on M0, 1 task `u=6` with job head & tail looking
  // for optimal insertion slot on M0.
  std::vector<DagNodeSpec> nodes(7);
  for (int i = 0; i < 6; ++i) {
    nodes[i] = {.est = i * 5, .lst = kDagMaxSafeTime, .dur = 3 + (i % 3)};
  }
  // Task 6 has a static predecessor (node 1) and static successor (node 4).
  nodes[6] = {.est = 0, .lst = kDagMaxSafeTime, .dur = 4, .active = false};
  const std::vector<DagPrecedenceEdge> precs = {
      {.from = 1, .to = 6, .min_delay = 0},
      {.from = 6, .to = 4, .min_delay = 0},
  };
  const std::vector<std::vector<int>> mach_nodes = {
      {0, 1, 2, 3, 4, 5, 6},
  };

  IncrementalTemporalDag dag;
  dag.Build(nodes, precs, mach_nodes, {}, /*minimize_makespan=*/true, 1, {});
  ASSERT_TRUE(dag.ResetState(nodes, {{0, 1, 2, 3, 4, 5}}));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");

  std::vector<int64_t> tails;
  std::vector<uint8_t> is_crit;
  dag.ComputeTailsAndCritical(&tails, &is_crit);

  const int64_t r_job = dag.start(1) + dag.dur(1);
  const int64_t q_job = dag.dur(4) + tails[4];
  const BestMachineInsertion ins = dag.FindBestMachineInsertion(
      /*slot=*/6, /*new_dur=*/4, /*new_est=*/0, r_job, q_job, tails);
  ASSERT_TRUE(ins.found);

  // Verify the chosen slot is feasible and matches brute-force minimum makespan
  // across all feasible positions.
  int64_t brute_best = kint64max;
  for (int after = -1; after < 6; ++after) {
    DagPatch p;
    p.AddNodeEdit({.node = 6,
                   .active = true,
                   .dur = 4,
                   .est = 0,
                   .lst = kDagMaxSafeTime});
    p.AddInsert(6, after);
    const DagTrialResult res = dag.EvaluatePatch(p);
    if (res.feasible) {
      brute_best = std::min(brute_best, res.makespan);
    }
  }
  DagPatch chosen;
  chosen.AddNodeEdit(
      {.node = 6, .active = true, .dur = 4, .est = 0, .lst = kDagMaxSafeTime});
  chosen.AddInsert(6, ins.after_slot);
  const DagTrialResult chosen_res = dag.EvaluatePatch(chosen);
  EXPECT_TRUE(chosen_res.feasible);
  EXPECT_EQ(chosen_res.makespan, brute_best);
}

TEST(IncrementalTemporalDagTest, OpenShopMultiMachineSlots) {
  // 2x2 Open Shop: each task belongs to 1 machine no_overlap AND 1 job
  // no_overlap (2 active slots per node).
  const std::vector<DagNodeSpec> nodes = {
      {.dur = 3},  // J0M0
      {.dur = 4},  // J0M1
      {.dur = 2},  // J1M0
      {.dur = 5},  // J1M1
  };
  const std::vector<std::vector<int>> machines = {
      {0, 2},  // M0: slots 0, 1
      {1, 3},  // M1: slots 2, 3
      {0, 1},  // J0: slots 4, 5
      {2, 3},  // J1: slots 6, 7
  };
  IncrementalTemporalDag dag;
  dag.Build(nodes, {}, machines, {}, /*minimize_makespan=*/true, 1, {});
  ASSERT_TRUE(dag.ResetState(nodes, {{0, 1}, {2, 3}, {4, 5}, {6, 7}}));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.makespan(), 12);

  // Swap J1 order so J1M1 runs before J1M0 (slots 7 before 6) and M1 runs J1M1
  // before J0M1 (slots 3 before 2).
  DagPatch patch;
  patch.AddRemove(3);
  patch.AddRemove(7);
  patch.AddInsert(3, -1);
  patch.AddInsert(7, -1);
  ASSERT_TRUE(dag.CommitPatch(patch));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.makespan(), 9);
}

TEST(IncrementalTemporalDagTest, SetupTimesAndWeightedTardinessGroups) {
  const std::vector<DagNodeSpec> nodes = {
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 4},
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 3},
      {.est = 0, .lst = kDagMaxSafeTime, .dur = 5},
  };
  const std::vector<std::vector<int>> mach_nodes = {{0, 1, 2}};
  const std::vector<DagMachineSetupSpec> setups = {{
      .init_setup_est = {2, 0, 1},
      .setup_time = {{0, 5, 1}, {1, 0, 4}, {3, 2, 0}},
  }};
  // Weighted tardiness: w_0 * max(0, E_0 - 10) + w_1 * max(0, E_1 - 5) +
  //                     w_2 * max(0, E_2 - 8).
  const std::vector<DagObjGroupSpec> groups = {
      {.weight = 3,
       .min_val = 0,
       .entries = {{.node = 0, .from_end = true, .offset = -10}}},
      {.weight = 5,
       .min_val = 0,
       .entries = {{.node = 1, .from_end = true, .offset = -5}}},
      {.weight = 2,
       .min_val = 0,
       .entries = {{.node = 2, .from_end = true, .offset = -8}}},
  };
  IncrementalTemporalDag dag;
  dag.Build(nodes, {}, mach_nodes, setups, /*minimize_makespan=*/false, 0,
            groups);
  // Sequence [0, 1, 2]:
  // 0: [2, 6], tard=0
  // 1: [6+5=11, 14], tard=9 (w=5 -> 45)
  // 2: [14+4=18, 23], tard=15 (w=2 -> 30) -> total = 75.
  ASSERT_TRUE(dag.ResetState(nodes, {{0, 1, 2}}));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.objective(), 75);

  // Move slot 1 to head -> [1, 0, 2]:
  // 1: [0, 3], tard=0
  // 0: [3+1=4, 8], tard=0
  // 2: [8+1=9, 14], tard=6 (w=2 -> 12) -> total = 12.
  DagPatch patch;
  ASSERT_TRUE(dag.MakeShiftPatch(1, -1, &patch));
  const DagTrialResult trial = dag.EvaluatePatch(patch);
  EXPECT_TRUE(trial.feasible);
  EXPECT_EQ(trial.objective, 12);
  ASSERT_TRUE(dag.CommitPatch(patch));
  EXPECT_EQ(dag.objective(), 12);
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
}

TEST(IncrementalTemporalDagTest, NegativeMaxLagAndTightenBounds) {
  // Node 0 -> Node 1 (min_delay=0), Node 1 -> Node 0 (from_start=true,
  // min_delay=-10, meaning start[0] >= start[1] - 10, i.e., max lag 10).
  const std::vector<DagNodeSpec> nodes = {
      {.est = 0, .lst = 20, .dur = 4},
      {.est = 0, .lst = 30, .dur = 3},
      {.est = 0, .lst = 30, .dur = 6},
  };
  const std::vector<DagPrecedenceEdge> precs = {
      {.from = 0, .to = 1, .min_delay = 0, .from_start = false},
      {.from = 1, .to = 0, .min_delay = -10, .from_start = true},
  };
  const std::vector<std::vector<int>> mach_nodes = {{0, 1, 2}};

  IncrementalTemporalDag dag;
  dag.Build(nodes, precs, mach_nodes, {}, /*minimize_makespan=*/true, 1, {});
  // Sequence [0, 2, 1]: 0:[0,4], 2:[4,10], 1:[10,13].
  // Max lag check: start[0] >= 10 - 10 = 0 (feasible!).
  ASSERT_TRUE(dag.ResetState(nodes, {{0, 2, 1}}));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.makespan(), 13);

  // Tightening node 2 est to 15 pushes node 1 to 21, which pushes node 0 to 11,
  // which pushes node 2 to 15 (still feasible: 0:[11,15], 2:[15,21],
  // 1:[21,24]).
  ASSERT_TRUE(dag.TightenNodeBounds(2, 15, 30));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
  EXPECT_EQ(dag.start(0), 11);
  EXPECT_EQ(dag.start(1), 21);

  // Increasing node 2 duration to 12 would create a positive cycle 0->2->1->0
  // of weight 4 + 12 - 10 = +6 > 0 -> must be rejected!
  DagPatch bad;
  bad.AddNodeEdit({.node = 2, .active = true, .dur = 12, .est = 15, .lst = 30});
  EXPECT_FALSE(dag.EvaluatePatch(bad).feasible);
  EXPECT_FALSE(dag.CommitPatch(bad));
  EXPECT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
}

TEST(IncrementalTemporalDagTest, RandomizedDifferentialAgainstBellmanFord) {
  absl::BitGen rng;
  for (int trial_cfg = 0; trial_cfg < 10; ++trial_cfg) {
    const int num_jobs = 5;
    const int num_machines = 4;
    const int num_nodes = num_jobs * num_machines;
    const bool with_setup = (trial_cfg % 2 == 1);
    const bool with_tardiness = (trial_cfg % 3 == 0);
    const bool with_makespan = !with_tardiness || (trial_cfg % 2 == 0);

    std::vector<DagNodeSpec> nodes(num_nodes);
    std::vector<DagPrecedenceEdge> precs;
    std::vector<std::vector<int>> mach_nodes(num_machines);
    std::vector<std::vector<int>> init_seqs(num_machines);

    for (int j = 0; j < num_jobs; ++j) {
      for (int m = 0; m < num_machines; ++m) {
        const int u = j * num_machines + m;
        nodes[u] = {
            .est = absl::Uniform<int64_t>(rng, 0, 5),
            .lst = kDagMaxSafeTime,
            .dur = absl::Uniform<int64_t>(rng, 1, 10),
            .active = true,
            .start_cost =
                (trial_cfg == 4) ? absl::Uniform<int64_t>(rng, 0, 3) : 0,
            .fixed_cost = 0,
        };
        if (m + 1 < num_machines) {
          precs.push_back({.from = u,
                           .to = u + 1,
                           .min_delay = absl::Uniform<int64_t>(rng, 0, 3)});
        }
        const int target_m = (m + j) % num_machines;
        mach_nodes[target_m].push_back(u);
      }
    }
    int slot_counter = 0;
    for (int m = 0; m < num_machines; ++m) {
      for (size_t i = 0; i < mach_nodes[m].size(); ++i) {
        init_seqs[m].push_back(slot_counter++);
      }
    }

    std::vector<DagMachineSetupSpec> setups;
    if (with_setup) {
      setups.resize(num_machines);
      for (int m = 0; m < num_machines; ++m) {
        const int sz = static_cast<int>(mach_nodes[m].size());
        setups[m].init_setup_est.resize(sz);
        setups[m].setup_time.assign(sz, std::vector<int64_t>(sz, 0));
        for (int i = 0; i < sz; ++i) {
          setups[m].init_setup_est[i] = absl::Uniform<int64_t>(rng, 0, 4);
          for (int k = 0; k < sz; ++k) {
            if (i != k) {
              setups[m].setup_time[i][k] = absl::Uniform<int64_t>(rng, 0, 5);
            }
          }
        }
      }
    }

    std::vector<DagObjGroupSpec> groups;
    if (with_tardiness) {
      for (int j = 0; j < num_jobs; ++j) {
        groups.push_back({
            .weight = absl::Uniform<int64_t>(rng, 1, 5),
            .min_val = 0,
            .entries = {{.node = (j + 1) * num_machines - 1,
                         .from_end = true,
                         .offset = -absl::Uniform<int64_t>(rng, 10, 30)}},
        });
      }
    }

    IncrementalTemporalDag dag;
    dag.Build(nodes, precs, mach_nodes, setups, with_makespan,
              with_makespan ? 2 : 0, groups);
    ASSERT_TRUE(dag.ResetState(nodes, init_seqs));
    ASSERT_EQ(dag.VerifyAgainstFullBellmanFord(), "");

    for (int step = 0; step < 60; ++step) {
      const int m = absl::Uniform<int>(rng, 0, num_machines);
      const absl::Span<const int> slots = dag.MachineAllSlots(m);
      const int s1 = slots[absl::Uniform<int>(rng, 0, slots.size())];
      DagPatch patch;
      if (step % 3 == 0) {
        const int s2 = slots[absl::Uniform<int>(rng, 0, slots.size())];
        if (!dag.MakeSwapPatch(s1, s2, &patch)) continue;
      } else {
        const int idx = absl::Uniform<int>(rng, -1, slots.size());
        const int after = (idx < 0) ? -1 : slots[idx];
        if (!dag.MakeShiftPatch(s1, after, &patch)) continue;
      }

      const DagTrialResult eval_res = dag.EvaluatePatch(patch);
      if (eval_res.feasible && (step % 2 == 0)) {
        ASSERT_TRUE(dag.CommitPatch(patch));
        EXPECT_EQ(dag.objective(), eval_res.objective);
        if (with_makespan) {
          EXPECT_EQ(dag.makespan(), eval_res.makespan);
        }
        ASSERT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
      } else if (!eval_res.feasible) {
        EXPECT_FALSE(dag.CommitPatch(patch));
        ASSERT_EQ(dag.VerifyAgainstFullBellmanFord(), "");
      }
    }
  }
}

TEST(IncrementalTemporalDagTest, EstimateMachineShiftMakespanFastParity) {
  std::mt19937 rng(20261211);
  const int num_jobs = 5;
  const int num_machines = 4;
  const int n = num_jobs * num_machines;

  std::vector<DagNodeSpec> nodes(n);
  std::vector<DagPrecedenceEdge> precs;
  std::vector<std::vector<int>> mach_nodes(num_machines);
  std::vector<std::vector<int>> init_seqs(num_machines);
  for (int j = 0; j < num_jobs; ++j) {
    std::vector<int> perm(num_machines);
    std::iota(perm.begin(), perm.end(), 0);
    std::shuffle(perm.begin(), perm.end(), rng);
    for (int k = 0; k < num_machines; ++k) {
      const int u = j * num_machines + k;
      nodes[u].est = (k == 0) ? absl::Uniform<int64_t>(rng, 0, 5) : 0;
      nodes[u].dur = absl::Uniform<int64_t>(rng, 2, 12);
      const int m = perm[k];
      mach_nodes[m].push_back(u);
      init_seqs[m].push_back(static_cast<int>(mach_nodes[m].size()) - 1);
      if (k > 0) precs.push_back({.from = u - 1, .to = u});
    }
  }
  int slot_offset = 0;
  for (int m = 0; m < num_machines; ++m) {
    for (int& s : init_seqs[m]) s += slot_offset;
    slot_offset += static_cast<int>(mach_nodes[m].size());
  }

  IncrementalTemporalDag dag;
  dag.Build(nodes, precs, mach_nodes, {}, /*minimize_makespan=*/true,
            /*makespan_weight=*/1, {});
  ASSERT_TRUE(dag.ResetState(nodes, init_seqs));

  std::vector<int64_t> tails;
  std::vector<int64_t> job_tails;
  std::vector<int64_t> job_heads;
  dag.ComputeTailsAndCritical(&tails, nullptr, &job_tails, nullptr);
  dag.ComputeJobHeads(&job_heads);
  for (int u = 0; u < n; ++u) {
    EXPECT_EQ(job_heads[u], dag.ComputeJobHead(u));
  }

  for (int m = 0; m < num_machines; ++m) {
    std::vector<int> seq;
    for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
      seq.push_back(s);
    }
    for (size_t i = 0; i < seq.size(); ++i) {
      for (size_t j = 0; j < seq.size(); ++j) {
        if (i == j) continue;
        const bool is_forward = (j > i);
        const int after_slot = is_forward ? seq[j] : (j == 0 ? -1 : seq[j - 1]);
        const int64_t ref =
            dag.EstimateMachineShiftMakespan(seq[i], after_slot, tails);
        const int64_t fast = dag.EstimateMachineShiftMakespanFast(
            seq[i], after_slot, is_forward, job_heads, job_tails, tails,
            kint64max - 1);
        EXPECT_EQ(fast, ref);
        if (ref < kint64max / 2 && ref > 0) {
          // Exact threshold passes, strictly lower threshold prunes.
          EXPECT_EQ(dag.EstimateMachineShiftMakespanFast(seq[i], after_slot,
                                                         is_forward, job_heads,
                                                         job_tails, tails, ref),
                    ref);
          EXPECT_EQ(dag.EstimateMachineShiftMakespanFast(
                        seq[i], after_slot, is_forward, job_heads, job_tails,
                        tails, ref - 1),
                    kint64max);
        }
      }
    }
  }
}

}  // namespace
}  // namespace ls
}  // namespace sat
}  // namespace operations_research
