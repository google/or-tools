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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/numeric/bits.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/scheduling_heuristics.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/sat/ls/step_profile.h"
#include "ortools/sat/ls/temporal_dag.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

// Computes makespan over active tasks (including mode-dependent sink lags).
int64_t ComputeScheduleMakespan(const SchedulingIndex& index,
                                absl::Span<const int64_t> starts,
                                absl::Span<const int> modes,
                                absl::Span<const uint8_t> active) {
  int64_t mk = 0;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (!active[t]) continue;
    const TaskMode& tm = index.tasks()[t].modes[modes[t]];
    mk = std::max(mk, starts[t] + std::max(tm.duration, tm.min_makespan_lag));
  }
  return mk;
}

// Fast structural objective estimate matching `SchedulingIndex::objective()`
// (used for fast comparison inside SGS/Memetic before full `WriteSolution`).
int64_t FastStructuralObjective(const SchedulingIndex& index,
                                absl::Span<const int64_t> starts,
                                absl::Span<const int> modes,
                                absl::Span<const uint8_t> active) {
  const SchedulingObjective& obj = index.objective();
  int64_t total = 0;
  if (obj.has_makespan) {
    int64_t mk = 0;
    if (obj.makespan_sink_task >= 0) {
      mk = starts[obj.makespan_sink_task];
    } else {
      mk = ComputeScheduleMakespan(index, starts, modes, active);
    }
    total += obj.makespan_weight * mk;
  }
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (!active[t]) continue;
    if (t < static_cast<int>(obj.task_start_cost.size()) &&
        obj.task_start_cost[t] != 0) {
      total += obj.task_start_cost[t] * starts[t];
    }
    total += index.tasks()[t].modes[modes[t]].fixed_cost;
  }
  for (const TaskPiecewiseObjective& pw : obj.piecewise_terms) {
    if (!active[pw.task]) continue;
    const int64_t tv =
        pw.from_end ? (starts[pw.task] +
                       index.tasks()[pw.task].modes[modes[pw.task]].duration)
                    : starts[pw.task];
    const int64_t v =
        std::max(pw.min_val, (pw.is_earliness ? -tv : tv) + pw.offset);
    total += pw.weight * v;
  }
  if (!obj.var_capacity_costs.empty()) {
    std::vector<std::pair<int64_t, int64_t>> evs;
    for (const auto& vc : obj.var_capacity_costs) {
      evs.clear();
      for (int t = 0; t < index.num_tasks(); ++t) {
        if (!active[t]) continue;
        const TaskMode& tm = index.tasks()[t].modes[modes[t]];
        if (tm.duration <= 0) continue;
        for (const auto& [c_idx, dem] : tm.cum_demands) {
          if (c_idx == vc.cum_idx && dem > 0) {
            evs.push_back({starts[t], dem});
            evs.push_back({starts[t] + tm.duration, -dem});
          }
        }
      }
      absl::c_sort(evs);
      int64_t cur = 0;
      int64_t peak = index.var_domains()[vc.cap_var].Min();
      for (size_t i = 0; i < evs.size();) {
        const int64_t ts = evs[i].first;
        while (i < evs.size() && evs[i].first == ts) {
          cur += evs[i].second;
          ++i;
        }
        peak = std::max(peak, cur);
      }
      total += vc.weight * peak;
    }
  }
  return total;
}

// Checks whether a task precedence is active under `(modes, active)`.
bool IsPrecActive(const SchedulingIndex& index, const TaskPrecedence& p,
                  absl::Span<const int> modes,
                  absl::Span<const uint8_t> active) {
  return index.IsPrecedenceActive(p, modes, active);
}

// Builds `IncrementalTemporalDag` topology and machine-slot mapping from
// `SchedulingIndex`.
struct DisjunctiveDagContext {
  IncrementalTemporalDag dag;
  std::vector<std::vector<int>> machine_nodes;
  std::vector<DagMachineSetupSpec> machine_setups;
  // For each task `t` and mode `m`, lists the DAG slots occupied by `(t, m)`.
  std::vector<std::vector<std::vector<int>>> task_mode_slots;
  bool is_wt_mode = false;
  bool has_static_cycle_matrix = false;
  // Static unconditional job predecessors & successors (for Xie et al. Prop 1-2
  // O(1) acyclicity & dominance pruning on N7/N8 moves).
  std::vector<std::vector<int>> job_preds;
  std::vector<std::vector<int>> job_succs;
  // Bitset transitive reachability over static precedences (when N <= 2048).
  int reach_words = 0;
  std::vector<uint64_t> static_reach;

  bool StaticReaches(int u, int v) const {
    if (!has_static_cycle_matrix) return false;
    return (static_reach[static_cast<size_t>(u) * reach_words + (v >> 6)] >>
            (v & 63)) &
           uint64_t{1};
  }
};

void BuildDisjunctiveDagContext(const SchedulingIndex& index,
                                DisjunctiveDagContext* ctx) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();

  std::vector<DagNodeSpec> nodes(n);
  for (int t = 0; t < n; ++t) {
    const TaskMode& m0 = index.tasks()[t].modes[0];
    nodes[t].est = m0.est;
    nodes[t].lst = std::min(m0.lst, kDagMaxSafeTime);
    nodes[t].dur = m0.duration;
    nodes[t].active = true;
    nodes[t].start_cost =
        (t < static_cast<int>(index.objective().task_start_cost.size()))
            ? index.objective().task_start_cost[t]
            : 0;
    nodes[t].fixed_cost = m0.fixed_cost;
  }

  std::vector<DagPrecedenceEdge> precs;
  precs.reserve(index.precedences().size());
  ctx->job_preds.assign(n, {});
  ctx->job_succs.assign(n, {});
  for (const TaskPrecedence& p : index.precedences()) {
    if (p.enforcement_lit != kNoLiteral || p.enforcement_lit2 != kNoLiteral) {
      continue;
    }
    precs.push_back({.from = p.from_task,
                     .to = p.to_task,
                     .min_delay = p.min_delay,
                     .from_start = p.from_start});
    if (p.min_delay >= 0 && !p.from_start) {
      ctx->job_preds[p.to_task].push_back(p.from_task);
      ctx->job_succs[p.from_task].push_back(p.to_task);
    }
  }

  // Collect all `(task, machine)` memberships across all modes of each task.
  ctx->machine_nodes.assign(num_m, {});
  ctx->machine_setups.assign(num_m, {});
  for (int m = 0; m < num_m; ++m) {
    const NoOverlapPrimitive& mach = index.machines()[m];
    const int msz = static_cast<int>(mach.intervals.size());
    // Deduplicate tasks on machine `m`, preserving local interval order for
    // exact SDST setup lookup.
    std::vector<int> local_to_dag_local(msz, -1);
    absl::flat_hash_map<int, int> task_to_local;
    for (int i = 0; i < msz; ++i) {
      const int t = index.IntervalToTask(mach.intervals[i]);
      if (t < 0) continue;
      auto [it, inserted] = task_to_local.emplace(
          t, static_cast<int>(ctx->machine_nodes[m].size()));
      if (inserted) ctx->machine_nodes[m].push_back(t);
      local_to_dag_local[i] = it->second;
    }
    if (mach.setup.valid()) {
      const int k = static_cast<int>(ctx->machine_nodes[m].size());
      DagMachineSetupSpec& sspec = ctx->machine_setups[m];
      sspec.init_setup_est.assign(k, 0);
      sspec.setup_time.assign(k, std::vector<int64_t>(k, 0));
      for (int i = 0; i < msz; ++i) {
        const int di = local_to_dag_local[i];
        if (di < 0) continue;
        sspec.init_setup_est[di] =
            std::max(sspec.init_setup_est[di], mach.setup.init_setup_est[i]);
        for (int j = 0; j < msz; ++j) {
          const int dj = local_to_dag_local[j];
          if (dj < 0 || di == dj) continue;
          sspec.setup_time[di][dj] =
              std::max(sspec.setup_time[di][dj], mach.setup.setup_time[i][j]);
        }
      }
    }
  }

  // Build piecewise objective groups for `IncrementalTemporalDag`.
  std::vector<DagObjGroupSpec> groups;
  const SchedulingObjective& obj = index.objective();
  for (const TaskPiecewiseObjective& pw : obj.piecewise_terms) {
    if (pw.is_earliness) continue;
    DagObjGroupSpec g;
    g.weight = pw.weight;
    g.min_val = pw.min_val;
    g.entries.push_back(
        {.node = pw.task, .from_end = pw.from_end, .offset = pw.offset});
    groups.push_back(std::move(g));
  }

  ctx->dag.Build(nodes, precs, ctx->machine_nodes, ctx->machine_setups,
                 obj.has_makespan, obj.has_makespan ? obj.makespan_weight : 0,
                 groups);

  ctx->is_wt_mode = !obj.has_makespan && !groups.empty();

  // Map `(task, mode) -> list of DAG slot indices`.
  ctx->task_mode_slots.resize(n);
  for (int t = 0; t < n; ++t) {
    const auto& tmodes = index.tasks()[t].modes;
    ctx->task_mode_slots[t].resize(tmodes.size());
    for (size_t m = 0; m < tmodes.size(); ++m) {
      for (const int mach : tmodes[m].machines) {
        const int slot = ctx->dag.FindSlot(t, mach);
        if (slot >= 0) ctx->task_mode_slots[t][m].push_back(slot);
      }
    }
  }

  // Precompute dense bitset static transitive closure when N <= 2048 for O(1)
  // cycle rejection in N6/N7/N8.
  if (n <= 2048) {
    ctx->has_static_cycle_matrix = true;
    ctx->reach_words = (n + 63) >> 6;
    ctx->static_reach.assign(static_cast<size_t>(n) * ctx->reach_words, 0);
    std::vector<std::vector<int>> adj(n);
    std::vector<int> indeg(n, 0);
    for (const DagPrecedenceEdge& e : precs) {
      adj[e.from].push_back(e.to);
      ++indeg[e.to];
    }
    std::vector<int> topo;
    topo.reserve(n);
    for (int i = 0; i < n; ++i) {
      if (indeg[i] == 0) topo.push_back(i);
    }
    for (size_t q = 0; q < topo.size(); ++q) {
      for (const int v : adj[topo[q]]) {
        if (--indeg[v] == 0) topo.push_back(v);
      }
    }
    if (static_cast<int>(topo.size()) == n) {
      for (int idx = n - 1; idx >= 0; --idx) {
        const int u = topo[idx];
        uint64_t* row_u = ctx->static_reach.data() +
                          static_cast<size_t>(u) * ctx->reach_words;
        for (const int v : adj[u]) {
          row_u[v >> 6] |= uint64_t{1} << (v & 63);
          const uint64_t* row_v = ctx->static_reach.data() +
                                  static_cast<size_t>(v) * ctx->reach_words;
          for (int w = 0; w < ctx->reach_words; ++w) row_u[w] |= row_v[w];
        }
      }
    } else {
      ctx->has_static_cycle_matrix = false;
    }
  }
}

// Installs `(starts, modes, active)` into `ctx->dag` by sorting active slots
// on each machine by `starts[t]`.
bool InstallStateIntoDag(const SchedulingIndex& index,
                         absl::Span<const int64_t> starts,
                         absl::Span<const int> modes,
                         absl::Span<const uint8_t> active,
                         DisjunctiveDagContext* ctx) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  std::vector<DagNodeSpec> nodes(n);
  std::vector<std::vector<int>> mach_seqs(num_m);

  for (int t = 0; t < n; ++t) {
    const TaskMode& tm = index.tasks()[t].modes[modes[t]];
    nodes[t].est = tm.est;
    nodes[t].lst = std::min(tm.lst, kDagMaxSafeTime);
    nodes[t].dur = tm.duration;
    nodes[t].active = (active[t] != 0);
    nodes[t].start_cost =
        (t < static_cast<int>(index.objective().task_start_cost.size()))
            ? index.objective().task_start_cost[t]
            : 0;
    nodes[t].fixed_cost = tm.fixed_cost;
    if (active[t]) {
      for (const int slot : ctx->task_mode_slots[t][modes[t]]) {
        mach_seqs[ctx->dag.slot_machine(slot)].push_back(slot);
      }
    }
  }
  for (int m = 0; m < num_m; ++m) {
    absl::c_sort(mach_seqs[m], [&](int sa, int sb) {
      const int ta = ctx->dag.slot_node(sa);
      const int tb = ctx->dag.slot_node(sb);
      if (starts[ta] != starts[tb]) return starts[ta] < starts[tb];
      return ta < tb;
    });
  }
  return ctx->dag.ResetState(nodes, mach_seqs);
}

// Signed lateness of tardiness term `pw` in the current DAG schedule
// (> 0 tardy, < 0 early): time value + offset - min_val.
int64_t TermLateness(const TaskPiecewiseObjective& pw,
                     const IncrementalTemporalDag& dag) {
  return dag.start(pw.task) + (pw.from_end ? dag.dur(pw.task) : 0) + pw.offset -
         pw.min_val;
}

// The job of a tardiness term: its task and all its static ancestors
// (`ctx.job_preds`), collected from `roots` (each task once).
std::vector<int> CollectJobTasks(const DisjunctiveDagContext& ctx,
                                 absl::Span<const int> roots, int num_tasks) {
  std::vector<bool> in_job(num_tasks, false);
  std::vector<int> tasks;
  std::vector<int> stack(roots.begin(), roots.end());
  while (!stack.empty()) {
    const int u = stack.back();
    stack.pop_back();
    if (in_job[u]) continue;
    in_job[u] = true;
    tasks.push_back(u);
    for (const int p : ctx.job_preds[u]) stack.push_back(p);
  }
  return tasks;
}

// WT-JSSP macro kick (idea distilled from the local_search client's
// strength-adaptive WT perturbation, v0.30): changes the priority of one whole
// job and rebuilds the schedule with a serial SGS.
// - Promotion (half the time, or always if no job can be sacrificed): a job
//   drawn proportionally to its weighted tardiness gets all its operations
//   moved earlier in the priority list by its tardiness.
// - Sacrifice: a job that is currently early is moved later by its slack.
// Priorities start from the current start times; the activity list is a
// min-priority topological order of the static precedences.
bool PromoteOrSacrificeJob(const SchedulingIndex& index,
                           absl::Span<const int> modes,
                           absl::Span<const uint8_t> active,
                           absl::BitGenRef rng, DisjunctiveDagContext* ctx,
                           std::vector<int64_t>* new_starts) {
  const IncrementalTemporalDag& dag = ctx->dag;
  const auto& terms = index.objective().piecewise_terms;
  const int n = index.num_tasks();
  // Signed lateness of each term: > 0 tardy, < 0 early (slack).
  std::vector<int> tardy;
  std::vector<int> early;
  std::vector<int64_t> lateness(terms.size(), 0);
  int64_t total = 0;
  for (int i = 0; i < static_cast<int>(terms.size()); ++i) {
    const TaskPiecewiseObjective& pw = terms[i];
    if (pw.is_earliness || pw.weight <= 0 || !active[pw.task]) continue;
    lateness[i] = TermLateness(pw, dag);
    if (lateness[i] > 0) {
      tardy.push_back(i);
      total += pw.weight * lateness[i];
    } else if (lateness[i] < 0) {
      early.push_back(i);
    }
  }
  if (tardy.empty()) return false;
  int term = -1;
  if (early.empty() || absl::Bernoulli(rng, 0.5)) {
    int64_t r = absl::Uniform<int64_t>(rng, 0, total);
    for (const int i : tardy) {
      term = i;
      r -= terms[i].weight * lateness[i];
      if (r < 0) break;
    }
  } else {
    term = early[absl::Uniform<int>(rng, 0, static_cast<int>(early.size()))];
  }
  // Promotion shifts by -lateness (> 0 tardiness), sacrifice by +slack.
  const int64_t shift = -lateness[term];

  std::vector<int64_t> key(n, 0);
  for (int t = 0; t < n; ++t) key[t] = active[t] ? dag.start(t) : 0;
  const int root = terms[term].task;
  for (const int u : CollectJobTasks(*ctx, {&root, 1}, n)) key[u] += shift;

  // Min-key topological order over active static precedences.
  std::vector<int> indegree(n, 0);
  std::vector<std::vector<int>> succs(n);
  for (const TaskPrecedence& p : index.precedences()) {
    if (!index.IsPrecedenceActive(p, modes, active)) continue;
    succs[p.from_task].push_back(p.to_task);
    ++indegree[p.to_task];
  }
  using Entry = std::pair<int64_t, int>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> ready;
  for (int t = 0; t < n; ++t) {
    if (active[t] && indegree[t] == 0) ready.push({key[t], t});
  }
  std::vector<int> activity_list;
  activity_list.reserve(n);
  while (!ready.empty()) {
    const int u = ready.top().second;
    ready.pop();
    activity_list.push_back(u);
    for (const int v : succs[u]) {
      if (--indegree[v] == 0 && active[v]) ready.push({key[v], v});
    }
  }
  return DecodeSerialSgs(index, activity_list, modes, active, new_starts);
}

// WT-JSSP job ruin-and-recreate perturbation (idea distilled from the
// local_search client, its drop v0.71). Removes from their machines the
// operations of one job, drawn with probability proportional to its weighted
// tardiness, plus half the time those of a second random job. Then reinserts
// them in start-time order (so job predecessors come first), each at the
// machine position with the smallest exact DAG objective (random tie-break).
// Returns false, possibly leaving the DAG partially sequenced, if an operation
// cannot be reinserted; the caller must then reinstall a full state.
bool RuinAndRecreateTardyJobs(const SchedulingIndex& index,
                              absl::Span<const int> modes, absl::BitGenRef rng,
                              DisjunctiveDagContext* ctx) {
  IncrementalTemporalDag& dag = ctx->dag;
  const auto& terms = index.objective().piecewise_terms;
  if (terms.empty()) return false;
  std::vector<int64_t> weight(terms.size(), 0);
  int64_t total = 0;
  for (size_t i = 0; i < terms.size(); ++i) {
    const TaskPiecewiseObjective& pw = terms[i];
    if (pw.is_earliness || pw.weight <= 0) continue;
    weight[i] = pw.weight * std::max<int64_t>(0, TermLateness(pw, dag));
    total += weight[i];
  }
  auto pick_term = [&]() -> int {
    if (total <= 0) {
      return absl::Uniform<int>(rng, 0, static_cast<int>(terms.size()));
    }
    int64_t r = absl::Uniform<int64_t>(rng, 0, total);
    for (size_t i = 0; i < terms.size(); ++i) {
      if (r < weight[i]) return static_cast<int>(i);
      r -= weight[i];
    }
    return static_cast<int>(terms.size()) - 1;
  };
  std::vector<int> roots = {terms[pick_term()].task};
  if (terms.size() > 1 && absl::Bernoulli(rng, 0.5)) {
    roots.push_back(
        terms[absl::Uniform<int>(rng, 0, static_cast<int>(terms.size()))].task);
  }

  std::vector<int> ops = CollectJobTasks(*ctx, roots, index.num_tasks());
  absl::c_sort(ops, [&](int a, int b) { return dag.start(a) < dag.start(b); });

  std::vector<int> removed;  // Slots, in reinsertion order.
  for (const int u : ops) {
    for (const int s : ctx->task_mode_slots[u][modes[u]]) {
      if (!dag.slot_in_seq(s)) continue;
      DagPatch patch;
      patch.AddRemove(s);
      if (!dag.CommitPatch(patch)) return false;
      removed.push_back(s);
    }
  }
  for (const int s : removed) {
    const int m = dag.slot_machine(s);
    int best_after = -2;
    int64_t best_obj = kint64max;
    int num_ties = 0;
    auto try_after = [&](int after) {
      DagPatch patch;
      patch.AddInsert(s, after);
      const DagTrialResult r = dag.EvaluatePatch(patch);
      if (!r.feasible || r.objective > best_obj) return;
      if (r.objective < best_obj) {
        best_obj = r.objective;
        best_after = after;
        num_ties = 1;
      } else if (absl::Uniform<int>(rng, 0, ++num_ties) == 0) {
        best_after = after;
      }
    };
    try_after(-1);
    for (int k = dag.machine_head(m); k >= 0; k = dag.slot_next(k)) {
      try_after(k);
    }
    if (best_after == -2) return false;
    DagPatch patch;
    patch.AddInsert(s, best_after);
    if (!dag.CommitPatch(patch)) return false;
  }
  return true;
}

// Tabu hash key for a disjunctive move `(machine, node, neighbor_node)`.
inline uint64_t MakeTabuKey(int machine, int node, int neighbor) {
  return (static_cast<uint64_t>(machine + 1) << 42) ^
         (static_cast<uint64_t>(node + 1) << 21) ^
         static_cast<uint64_t>(neighbor + 2);
}

// Detects pure flowshop structure directly from `SchedulingIndex` primitives
// (no intermediate model): every task belongs to 1 `NoOverlap` machine, tasks
// partition into `num_jobs` chains of length `M` via `TaskPrecedence`s, and
// every chain visits the `M` machines in the exact same order.
// Returns true and populates `job_tasks[j][m]` (`task_idx` of job `j` on stage
// `m`) and `job_durs[j][m]`.
bool ExtractFlowshopChains(const SchedulingIndex& index,
                           std::vector<std::vector<int>>* job_tasks,
                           std::vector<std::vector<int64_t>>* job_durs) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  if (n == 0 || num_m < 2 || n % num_m != 0 || index.has_multi_mode() ||
      index.has_optional_tasks() || index.has_setup_circuits() ||
      index.has_max_lag() || !index.objective().has_makespan ||
      index.num_active_cumulatives() > 0) {
    return false;
  }
  std::vector<int> task_mach(n, -1);
  for (int t = 0; t < n; ++t) {
    const TaskMode& tm = index.tasks()[t].modes[0];
    if (tm.machines.size() != 1) return false;
    task_mach[t] = tm.machines[0];
  }
  std::vector<int> next_op(n, -1);
  std::vector<int> indeg(n, 0);
  for (const TaskPrecedence& p : index.precedences()) {
    if (p.enforcement_lit != kNoLiteral || p.enforcement_lit2 != kNoLiteral) {
      return false;
    }
    const int64_t fdur = index.tasks()[p.from_task].modes[0].duration;
    const bool is_zero_lag = (!p.from_start && p.min_delay == 0) ||
                             (p.from_start && p.min_delay == fdur);
    if (!is_zero_lag) return false;
    if (next_op[p.from_task] != -1) return false;
    next_op[p.from_task] = p.to_task;
    ++indeg[p.to_task];
  }
  std::vector<int> ref_mach_order;
  job_tasks->clear();
  job_durs->clear();
  int visited = 0;
  for (int t = 0; t < n; ++t) {
    if (indeg[t] != 0) continue;
    std::vector<int> chain;
    std::vector<int64_t> durs;
    std::vector<int> morder;
    int64_t cpm_est = 0;
    for (int cur = t; cur >= 0; cur = next_op[cur]) {
      if (static_cast<int>(chain.size()) >= num_m) return false;
      const TaskMode& tm = index.tasks()[cur].modes[0];
      // Presolve tightens `est` to at most the job prefix duration `cpm_est`.
      if (tm.est > cpm_est) return false;
      chain.push_back(cur);
      durs.push_back(tm.duration);
      morder.push_back(task_mach[cur]);
      cpm_est += tm.duration;
      ++visited;
    }
    if (static_cast<int>(chain.size()) != num_m) return false;
    if (ref_mach_order.empty()) {
      ref_mach_order = morder;
    } else if (morder != ref_mach_order) {
      return false;
    }
    job_tasks->push_back(std::move(chain));
    job_durs->push_back(std::move(durs));
  }
  return visited == n && static_cast<int>(job_tasks->size()) == n / num_m;
}

// Evaluates a flowshop job permutation `perm` in O(num_jobs * M), optionally
// filling exact `task_starts` for all tasks.
int64_t EvaluateFlowshopPerm(absl::Span<const int> perm,
                             const std::vector<std::vector<int>>& job_tasks,
                             const std::vector<std::vector<int64_t>>& job_durs,
                             int num_m,
                             std::vector<int64_t>* out_starts = nullptr) {
  std::vector<int64_t> mach_end(num_m, 0);
  for (const int j : perm) {
    int64_t prev_e = 0;
    for (int m = 0; m < num_m; ++m) {
      const int64_t s = std::max(prev_e, mach_end[m]);
      if (out_starts != nullptr) (*out_starts)[job_tasks[j][m]] = s;
      const int64_t e = s + job_durs[j][m];
      mach_end[m] = e;
      prev_e = e;
    }
  }
  return mach_end[num_m - 1];
}

// Taillard (1990) O(k * M) exact best-position insertion of job `j` into
// partial permutation `seq` (length `k`), returning `(best_pos,
// best_makespan)`.
std::pair<int, int64_t> TaillardBestInsert(
    absl::Span<const int> seq, int job,
    const std::vector<std::vector<int64_t>>& job_durs, int num_m,
    std::vector<int64_t>* e_buf, std::vector<int64_t>* q_buf) {
  const int k = static_cast<int>(seq.size());
  if (k == 0) {
    int64_t sum = 0;
    for (int m = 0; m < num_m; ++m) sum += job_durs[job][m];
    return {0, sum};
  }
  // Forward earliest completions `E[i][m]` (`i = 0..k-1`).
  e_buf->assign(static_cast<size_t>(k) * num_m, 0);
  for (int i = 0; i < k; ++i) {
    const int ji = seq[i];
    int64_t prev_m = 0;
    for (int m = 0; m < num_m; ++m) {
      const int64_t from_prev_job =
          (i > 0) ? (*e_buf)[static_cast<size_t>(i - 1) * num_m + m] : 0;
      const int64_t c = std::max(prev_m, from_prev_job) + job_durs[ji][m];
      (*e_buf)[static_cast<size_t>(i) * num_m + m] = c;
      prev_m = c;
    }
  }
  // Backward tails `Q[i][m]` (`i = 0..k-1`).
  q_buf->assign(static_cast<size_t>(k) * num_m, 0);
  for (int i = k - 1; i >= 0; --i) {
    const int ji = seq[i];
    int64_t next_m = 0;
    for (int m = num_m - 1; m >= 0; --m) {
      const int64_t from_next_job =
          (i + 1 < k) ? (*q_buf)[static_cast<size_t>(i + 1) * num_m + m] : 0;
      const int64_t q = std::max(next_m, from_next_job) + job_durs[ji][m];
      (*q_buf)[static_cast<size_t>(i) * num_m + m] = q;
      next_m = q;
    }
  }

  int best_pos = 0;
  int64_t best_mk = kint64max;
  for (int pos = 0; pos <= k; ++pos) {
    int64_t f_prev = 0;
    int64_t mk = 0;
    for (int m = 0; m < num_m; ++m) {
      const int64_t left =
          (pos > 0) ? (*e_buf)[static_cast<size_t>(pos - 1) * num_m + m] : 0;
      const int64_t f = std::max(f_prev, left) + job_durs[job][m];
      f_prev = f;
      const int64_t right =
          (pos < k) ? (*q_buf)[static_cast<size_t>(pos) * num_m + m] : 0;
      if (f + right > mk) mk = f + right;
    }
    if (mk < best_mk) {
      best_mk = mk;
      best_pos = pos;
    }
  }
  return {best_pos, best_mk};
}

// Builds a topological activity list from `starts` (tie-broken by task index).
std::vector<int> ActivityListFromStarts(const SchedulingIndex& index,
                                        absl::Span<const int64_t> starts,
                                        absl::Span<const int> modes,
                                        absl::Span<const uint8_t> active) {
  const int n = index.num_tasks();
  std::vector<std::vector<int>> out(n);
  std::vector<int> indeg(n, 0);
  for (const TaskPrecedence& p : index.precedences()) {
    if (p.min_delay < 0 || !IsPrecActive(index, p, modes, active)) continue;
    out[p.from_task].push_back(p.to_task);
    ++indeg[p.to_task];
  }
  std::vector<int> order;
  order.reserve(n);
  std::vector<int> ready;
  ready.reserve(n);
  for (int t = 0; t < n; ++t) {
    if (active[t] && indeg[t] == 0) ready.push_back(t);
  }
  while (!ready.empty()) {
    auto best_it = absl::c_min_element(ready, [&](int a, int b) {
      if (starts[a] != starts[b]) return starts[a] < starts[b];
      return a < b;
    });
    const int u = *best_it;
    *best_it = ready.back();
    ready.pop_back();
    order.push_back(u);
    for (const int v : out[u]) {
      if (--indeg[v] == 0 && active[v]) ready.push_back(v);
    }
  }
  // Append any inactive tasks at the end so length == n.
  for (int t = 0; t < n; ++t) {
    if (!active[t]) order.push_back(t);
  }
  return order;
}

// Repairs any violated non-renewable resource budgets and pairwise mode
// incompatibilities in `modes` using greedy 1-swap excess minimization.
bool RepairModesNr(const SchedulingIndex& index, std::vector<int>* modes) {
  const int num_nr = index.num_non_renewables();
  const auto conflicts = index.mode_conflicts();
  if (num_nr == 0 && conflicts.empty()) return true;
  const int n = index.num_tasks();
  auto compute_excess = [&]() -> int64_t {
    int64_t ex = 0;
    for (int r = 0; r < num_nr; ++r) {
      const NonRenewablePrimitive& nr = index.non_renewables()[r];
      int64_t u = nr.fixed_demand;
      for (const auto& [t, dems] : nr.task_mode_demands) u += dems[(*modes)[t]];
      if (u > nr.capacity) ex += (u - nr.capacity);
    }
    int64_t conf = 0;
    for (const ModeConflict& mc : conflicts) {
      if ((*modes)[mc.task1] == mc.mode1 && (*modes)[mc.task2] == mc.mode2) {
        ++conf;
      }
    }
    return ex * 100 + conf;
  };
  int64_t excess = compute_excess();
  for (int step = 0; step < 3 * n && excess > 0; ++step) {
    int best_t = -1;
    int best_m = -1;
    int64_t best_ex = excess;
    for (int t = 0; t < n; ++t) {
      const int nm = static_cast<int>(index.tasks()[t].modes.size());
      if (nm <= 1) continue;
      const int old_m = (*modes)[t];
      for (int m = 0; m < nm; ++m) {
        if (m == old_m) continue;
        (*modes)[t] = m;
        const int64_t cand = compute_excess();
        if (cand < best_ex) {
          best_ex = cand;
          best_t = t;
          best_m = m;
        }
      }
      (*modes)[t] = old_m;
    }
    if (best_t < 0) break;
    (*modes)[best_t] = best_m;
    excess = best_ex;
  }
  return excess == 0;
}

// Compact representation of one feasible FJSP schedule for MAE evolution and
// unified position-based distance computation (Ding et al., AAAI 2019).
struct FjspIndividual {
  std::vector<int> modes;
  std::vector<std::vector<int>> mach_seqs;
  std::vector<int> task_mach;
  std::vector<int> task_pos;
  std::vector<int64_t> starts;
  int64_t makespan = kint64max;
};

}  // namespace

struct SchedulingLocalSearchEngine::MaeFjspState {
  DisjunctiveDagContext ctx;
  bool initialized = false;
  int phase = 0;  // 0: init S1, 1: init S2, 2: main MAE cycle.
  int gen = 0;
  FjspIndividual s1;
  FjspIndividual s2;
  FjspIndividual s_cycle_best;
  FjspIndividual s_prev_best;
  std::vector<size_t> mach_tabu_base;
  std::vector<int> mach_tabu_stride;
  bool use_flat_tabu = false;
  std::vector<int64_t> mach_tabu;
  absl::flat_hash_map<uint64_t, int64_t> tabu_fallback;
  int max_modes = 1;
  std::vector<int64_t> mode_tabu;
  int64_t tabu_clock = 1;
};

SchedulingLocalSearchEngine::SchedulingLocalSearchEngine(
    const SchedulingIndex& index, SchedulingSearchOptions options)
    : index_(index), options_(options) {
  if (!index_.is_pure() || index_.objective().has_residual_obj) {
    residual_eval_.Build(index_.model(), index_.is_residual_constraint(),
                         index_.objective().residual_obj_coeffs);
  }
}

SchedulingLocalSearchEngine::~SchedulingLocalSearchEngine() = default;

int SchedulingLocalSearchEngine::ApplySharedBounds(
    absl::Span<const int> vars, absl::Span<const int64_t> lbs,
    absl::Span<const int64_t> ubs) {
  DCHECK_EQ(vars.size(), lbs.size());
  DCHECK_EQ(vars.size(), ubs.size());
  const int n = index_.num_tasks();
  if (!index_.has_multi_mode()) return 0;
  if (mode_banned_.empty()) {
    mode_banned_.resize(n);
    for (int t = 0; t < n; ++t) {
      const auto& modes = index_.tasks()[t].modes;
      mode_banned_[t].assign(modes.size(), 0);
      if (modes.size() <= 1) continue;
      for (int m = 0; m < static_cast<int>(modes.size()); ++m) {
        const int lit = modes[m].mode_lit;
        if (lit == kNoLiteral || lit == kImplicitAllFalseLit) continue;
        lit_var_to_modes_[PositiveRef(lit)].push_back({t, m});
      }
    }
  }
  int newly_banned = 0;
  auto ban = [&](int t, int m) {
    if (mode_banned_[t][m]) return;
    // Never ban the last allowed mode of a task.
    int allowed = 0;
    for (const uint8_t b : mode_banned_[t]) allowed += (b == 0);
    if (allowed <= 1) return;
    mode_banned_[t][m] = 1;
    ++newly_banned;
  };
  for (size_t i = 0; i < vars.size(); ++i) {
    const auto it = lit_var_to_modes_.find(vars[i]);
    if (it == lit_var_to_modes_.end()) continue;
    for (const auto& [t, m] : it->second) {
      const int lit = index_.tasks()[t].modes[m].mode_lit;
      const bool positive = RefIsPositive(lit);
      const bool fixed_false = positive ? (ubs[i] <= 0) : (lbs[i] >= 1);
      const bool fixed_true = positive ? (lbs[i] >= 1) : (ubs[i] <= 0);
      if (fixed_false) ban(t, m);
      if (fixed_true) {
        const int num_modes = static_cast<int>(mode_banned_[t].size());
        // Sibling modes may share `lit` (see SchedulingIndex Step 5b).
        for (int other = 0; other < num_modes; ++other) {
          if (index_.tasks()[t].modes[other].mode_lit != lit) ban(t, other);
        }
      }
    }
  }
  num_banned_modes_ += newly_banned;
  return newly_banned;
}

void SchedulingLocalSearchEngine::PullSharedBounds(
    const SchedulingSearchCallbacks& callbacks) {
  if (!callbacks.pull_shared_bounds) return;
  std::vector<int> vars;
  std::vector<int64_t> lbs;
  std::vector<int64_t> ubs;
  if (callbacks.pull_shared_bounds(&vars, &lbs, &ubs)) {
    ApplySharedBounds(vars, lbs, ubs);
  }
}

bool SchedulingLocalSearchEngine::VerifyAndRecord(
    absl::Span<const int64_t> starts, absl::Span<const int> modes,
    absl::Span<const uint8_t> active, const std::string& source,
    const SchedulingSearchCallbacks& callbacks, int64_t* verified_inner_obj) {
  std::vector<int64_t> sol;
  if (!index_.WriteSolution(starts, modes, active, base_solution_, &sol)) {
    ++stats_.rejected_unverified;
    return false;
  }
  if (!SolutionIsFeasible(index_.model(), sol)) {
    ++stats_.rejected_unverified;
    return false;
  }
  ++stats_.verified_solutions;
  const int64_t inner_obj =
      index_.model().has_objective()
          ? ComputeInnerObjective(index_.model().objective(), sol)
          : 0;
  const int64_t mk = ComputeScheduleMakespan(index_, starts, modes, active);
  if (verified_inner_obj != nullptr) *verified_inner_obj = inner_obj;

  AddToElitePool(starts, modes, active, inner_obj, mk);

  if (!has_incumbent_ || inner_obj < best_incumbent_.inner_objective) {
    has_incumbent_ = true;
    best_incumbent_.task_starts.assign(starts.begin(), starts.end());
    best_incumbent_.task_modes.assign(modes.begin(), modes.end());
    best_incumbent_.task_active.assign(active.begin(), active.end());
    best_incumbent_.verified_solution = std::move(sol);
    best_incumbent_.inner_objective = inner_obj;
    best_incumbent_.makespan = mk;
    best_incumbent_.iterations = stats_.iterations;
    best_incumbent_.source = source;
    stats_.best_inner_objective = inner_obj;
    ++stats_.improvements;
    base_solution_ = best_incumbent_.verified_solution;
    if (callbacks.on_solution) {
      callbacks.on_solution(best_incumbent_);
    }
    return true;
  }
  return false;
}

void SchedulingLocalSearchEngine::AddToElitePool(
    absl::Span<const int64_t> starts, absl::Span<const int> modes,
    absl::Span<const uint8_t> active, int64_t inner_obj, int64_t makespan) {
  for (const EliteEntry& e : elite_pool_) {
    if (e.inner_objective == inner_obj && e.starts == starts &&
        e.modes == modes) {
      return;
    }
  }
  EliteEntry entry;
  entry.starts.assign(starts.begin(), starts.end());
  entry.modes.assign(modes.begin(), modes.end());
  entry.active.assign(active.begin(), active.end());
  entry.inner_objective = inner_obj;
  entry.makespan = makespan;
  elite_pool_.push_back(std::move(entry));
  absl::c_sort(elite_pool_, [](const EliteEntry& a, const EliteEntry& b) {
    if (a.inner_objective != b.inner_objective) {
      return a.inner_objective < b.inner_objective;
    }
    return a.makespan < b.makespan;
  });
  if (static_cast<int>(elite_pool_.size()) > options_.max_elite_pool) {
    elite_pool_.resize(options_.max_elite_pool);
  }
}

bool SchedulingLocalSearchEngine::InitializeFromHeuristics(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  if (!index_.has_scheduling()) return false;
  const double rem = (time_limit != nullptr) ? time_limit->GetTimeLeft()
                                             : options_.max_init_seconds;
  if (rem <= 0.0) return has_incumbent_;

  if (options_.deterministic_mode) {
    // Strictly deterministic: reuse caller's deterministic `time_limit` without
    // spawning a wall-clock sub-limit.
    const std::vector<SchedulingHeuristicResult> results =
        RunSchedulingFirstSolutionPortfolio(index_, rng, time_limit,
                                            options_.max_init_solutions);
    for (const SchedulingHeuristicResult& res : results) {
      if (!SolutionIsFeasible(index_.model(), res.verified_solution)) continue;
      ++stats_.verified_solutions;
      AddToElitePool(res.task_starts, res.task_modes, res.task_active,
                     res.inner_objective, res.makespan);
      if (!has_incumbent_ ||
          res.inner_objective < best_incumbent_.inner_objective) {
        has_incumbent_ = true;
        best_incumbent_.task_starts = res.task_starts;
        best_incumbent_.task_modes = res.task_modes;
        best_incumbent_.task_active = res.task_active;
        best_incumbent_.verified_solution = res.verified_solution;
        best_incumbent_.inner_objective = res.inner_objective;
        best_incumbent_.makespan = res.makespan;
        best_incumbent_.iterations = 0;
        best_incumbent_.source = res.heuristic_name;
        stats_.best_inner_objective = res.inner_objective;
        ++stats_.improvements;
        base_solution_ = best_incumbent_.verified_solution;
        if (callbacks.on_solution) callbacks.on_solution(best_incumbent_);
      }
    }
    return has_incumbent_;
  }

  // Cap heuristic budget so LS starts promptly while still running the full
  // portfolio on small/medium models.
  TimeLimit init_tl(std::min(rem * 0.25 + 0.15, options_.max_init_seconds));
  const std::vector<SchedulingHeuristicResult> results =
      RunSchedulingFirstSolutionPortfolio(index_, rng, &init_tl,
                                          options_.max_init_solutions);
  for (const SchedulingHeuristicResult& res : results) {
    // Results are already verified by `RunSchedulingFirstSolutionPortfolio`,
    // and we double-check via `SolutionIsFeasible` before emitting.
    if (!SolutionIsFeasible(index_.model(), res.verified_solution)) continue;
    ++stats_.verified_solutions;
    AddToElitePool(res.task_starts, res.task_modes, res.task_active,
                   res.inner_objective, res.makespan);
    if (!has_incumbent_ ||
        res.inner_objective < best_incumbent_.inner_objective) {
      has_incumbent_ = true;
      best_incumbent_.task_starts = res.task_starts;
      best_incumbent_.task_modes = res.task_modes;
      best_incumbent_.task_active = res.task_active;
      best_incumbent_.verified_solution = res.verified_solution;
      best_incumbent_.inner_objective = res.inner_objective;
      best_incumbent_.makespan = res.makespan;
      best_incumbent_.iterations = 0;
      best_incumbent_.source = res.heuristic_name;
      stats_.best_inner_objective = res.inner_objective;
      ++stats_.improvements;
      base_solution_ = best_incumbent_.verified_solution;
      if (callbacks.on_solution) {
        callbacks.on_solution(best_incumbent_);
      }
    }
  }
  return has_incumbent_;
}

bool SchedulingLocalSearchEngine::ImportSolution(
    absl::Span<const int64_t> full_solution, const std::string& source) {
  if (!index_.has_scheduling()) return false;
  if (static_cast<int>(full_solution.size()) !=
      index_.model().variables_size()) {
    return false;
  }
  if (!SolutionIsFeasible(index_.model(), full_solution)) return false;

  std::vector<int64_t> starts;
  std::vector<int> modes;
  std::vector<uint8_t> active;
  index_.ExtractStateFromSolution(full_solution, &starts, &modes, &active);
  const int64_t inner_obj =
      index_.model().has_objective()
          ? ComputeInnerObjective(index_.model().objective(), full_solution)
          : 0;
  const int64_t mk = ComputeScheduleMakespan(index_, starts, modes, active);
  base_solution_.assign(full_solution.begin(), full_solution.end());
  AddToElitePool(starts, modes, active, inner_obj, mk);

  if (!has_incumbent_ || inner_obj < best_incumbent_.inner_objective) {
    has_incumbent_ = true;
    best_incumbent_.task_starts = std::move(starts);
    best_incumbent_.task_modes = std::move(modes);
    best_incumbent_.task_active = std::move(active);
    best_incumbent_.verified_solution.assign(full_solution.begin(),
                                             full_solution.end());
    best_incumbent_.inner_objective = inner_obj;
    best_incumbent_.makespan = mk;
    best_incumbent_.iterations = stats_.iterations;
    best_incumbent_.source = source;
    stats_.best_inner_objective = inner_obj;
    return true;
  }
  return false;
}

void SchedulingLocalSearchEngine::RunSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  if (!index_.has_scheduling()) return;
  if (!has_incumbent_) {
    InitializeFromHeuristics(rng, time_limit, callbacks);
  }
  if (time_limit != nullptr && time_limit->LimitReached()) return;

  // Dispatch constraint-up to the sharpest SOTA engine for this model's
  // primitives.
  if (index_.has_max_lag()) {
    stats_.engine_name = "MaxLagUnschedulingLNS";
    RunMaxLagSearch(rng, time_limit, callbacks);
  } else if (index_.num_machines() > 0 &&
             index_.num_active_cumulatives() == 0 &&
             !index_.objective().has_earliness) {
    stats_.engine_name =
        (!index_.objective().has_makespan &&
         !index_.objective().piecewise_terms.empty())
            ? "DisjunctiveTabuWT"
            : (index_.has_setup_circuits()
                   ? "DisjunctiveTabuSDST"
                   : (index_.has_multi_mode() ? "DisjunctiveTabuFJSP"
                                              : "DisjunctiveTabuN8"));
    RunDisjunctiveTabuSearch(rng, time_limit, callbacks);
  } else if (index_.num_active_cumulatives() > 0 || index_.num_machines() > 0) {
    stats_.engine_name = index_.objective().has_earliness
                             ? "MemeticSGS_WET"
                             : (index_.has_multi_mode() ? "MemeticMRCPSP_FBI"
                                                        : "MemeticRCPSP_FBI");
    RunMemeticCumulativeSearch(rng, time_limit, callbacks);
  }
}

// ============================================================================
// Engine A: Disjunctive Tabu + GLS + Path Relinking + N5/N6/N7/N8 + NA + SDST
//           + Phase-Adaptive WT-JSSP (Kuhpfahl-Bierwirth)
// ============================================================================
const char* SchedulingLocalSearchEngine::MaeIneligibilityReason() const {
  const SchedulingObjective& obj = index_.objective();
  if (!obj.has_makespan) return "no_makespan";
  if (!obj.piecewise_terms.empty()) return "piecewise_obj";
  if (obj.has_residual_obj) return "residual_obj";
  if (index_.num_non_renewables() > 0) return "non_renewables";
  if (index_.has_optional_tasks()) return "optional_tasks";
  if (index_.has_holey_start_domains()) return "holey_starts";
  if (!index_.mode_conflicts().empty()) return "mode_conflicts";
  if (index_.has_max_lag()) return "max_lag";
  if (index_.has_setup_circuits()) return "setups";
  for (int t = 0; t < index_.num_tasks(); ++t) {
    if (t < static_cast<int>(obj.task_start_cost.size()) &&
        obj.task_start_cost[t] != 0) {
      return "start_costs";
    }
    for (const TaskMode& tm : index_.tasks()[t].modes) {
      if (tm.machines.size() != 1) return "not_one_machine";
      if (tm.fixed_cost != 0) return "mode_costs";
      if (tm.min_makespan_lag > tm.duration) return "makespan_lags";
    }
  }
  for (const TaskPrecedence& p : index_.precedences()) {
    if (p.enforcement_lit != kNoLiteral || p.enforcement_lit2 != kNoLiteral) {
      return "enforced_precs";
    }
    if (p.from_start) return "start_start_precs";
    if (p.min_delay < 0) return "negative_delays";
  }
  return nullptr;
}

void SchedulingLocalSearchEngine::RunDisjunctiveTabuSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  if (!has_incumbent_) return;
  const int n = index_.num_tasks();
  const int num_m = index_.num_machines();
  if (n <= 1 || num_m == 0) return;

  // Dispatch pure makespan multi-mode FJSP directly to MAE BEFORE building a
  // throwaway `DisjunctiveDagContext` (MAE persists its own context across
  // chunked `interleave_search` calls). Otherwise the engine name records the
  // first reason MAE is not eligible, so that silent fallbacks to the generic
  // tabu show up in logs and audits.
  if (index_.has_multi_mode()) {
    const char* const reason = MaeIneligibilityReason();
    if (reason == nullptr) {
      RunMaeFjspSearch(rng, time_limit, callbacks);
      return;
    }
    if (stats_.engine_name == "DisjunctiveTabuFJSP") {
      absl::StrAppend(&stats_.engine_name, "_noMAE_", reason);
    }
  }

  DisjunctiveDagContext ctx;
  BuildDisjunctiveDagContext(index_, &ctx);
  IncrementalTemporalDag& dag = ctx.dag;

  std::vector<int> cur_modes = best_incumbent_.task_modes;
  std::vector<uint8_t> cur_active = best_incumbent_.task_active;
  if (!InstallStateIntoDag(index_, best_incumbent_.task_starts, cur_modes,
                           cur_active, &ctx)) {
    return;
  }

  const int64_t iter_end = (options_.max_iterations > 0)
                               ? (stats_.iterations + options_.max_iterations)
                               : kint64max;

  // --- Flowshop Fast-Path: Taillard-Accelerated NEH + Ruiz-Stutzle IG ---
  // When the presolved `NoOverlap + TaskPrecedence` structure is a flowshop
  // (all jobs visit machines in identical order, e.g., `ta005`, `ta061`,
  // `ta071`, `ta081`), run NEH + Ruiz-Stutzle (2007) Iterated Greedy with
  // Taillard O(N*M) insertion acceleration, then refine with full
  // non-permutation Disjunctive Tabu N5/N6/N7/N8!
  if (stats_.iterations == 0) {
    std::vector<std::vector<int>> job_tasks;
    std::vector<std::vector<int64_t>> job_durs;
    if (ExtractFlowshopChains(index_, &job_tasks, &job_durs)) {
      const int num_jobs = static_cast<int>(job_tasks.size());
      std::vector<int64_t> e_buf, q_buf;

      // NEH initialization: sort jobs by descending total duration and insert
      // each into its exact Taillard-optimal position.
      std::vector<int> sorted_jobs(num_jobs);
      std::vector<int64_t> total_dur(num_jobs, 0);
      for (int j = 0; j < num_jobs; ++j) {
        sorted_jobs[j] = j;
        for (const int64_t d : job_durs[j]) total_dur[j] += d;
      }
      absl::c_sort(sorted_jobs,
                   [&](int a, int b) { return total_dur[a] > total_dur[b]; });
      std::vector<int> cur_perm;
      cur_perm.reserve(num_jobs);
      for (const int j : sorted_jobs) {
        const auto [pos, mk] =
            TaillardBestInsert(cur_perm, j, job_durs, num_m, &e_buf, &q_buf);
        cur_perm.insert(cur_perm.begin() + pos, j);
      }
      int64_t cur_mk =
          EvaluateFlowshopPerm(cur_perm, job_tasks, job_durs, num_m);

      // Compute Ruiz-Stutzle temperature T = 0.4 * avg_dur / 10.
      double sum_all = 0.0;
      for (const int64_t td : total_dur) sum_all += static_cast<double>(td);
      const double temp =
          std::max(1.0, 0.4 * (sum_all / std::max(1, num_jobs * num_m)) / 10.0);

      std::vector<int64_t> fs_starts(n, 0);
      auto record_perm = [&](absl::Span<const int> perm, const char* src) {
        EvaluateFlowshopPerm(perm, job_tasks, job_durs, num_m, &fs_starts);
        VerifyAndRecord(fs_starts, cur_modes, cur_active, src, callbacks);
      };
      record_perm(cur_perm, "Flowshop_NEH");

      std::vector<int> best_perm = cur_perm;
      int64_t best_fs_mk = cur_mk;
      const double rem_time =
          (time_limit != nullptr) ? time_limit->GetTimeLeft() : 2.0;
      TimeLimit ig_wall_tl(options_.deterministic_mode ? 1e9 : rem_time * 0.65);
      auto ig_stopped = [&]() -> bool {
        if (time_limit != nullptr && time_limit->LimitReached()) return true;
        if (!options_.deterministic_mode && ig_wall_tl.LimitReached()) {
          return true;
        }
        return false;
      };

      // Fast first-improvement Taillard insertion local search over `perm`.
      auto ls_insert_pass = [&](std::vector<int>* perm, int64_t* mk) {
        bool improved = true;
        int passes = 0;
        while (improved && passes < 4 && !ig_stopped()) {
          improved = false;
          ++passes;
          for (int idx = 0; idx < num_jobs; ++idx) {
            if (ig_stopped()) break;
            const int j = (*perm)[idx];
            perm->erase(perm->begin() + idx);
            const auto [bpos, bmk] =
                TaillardBestInsert(*perm, j, job_durs, num_m, &e_buf, &q_buf);
            ++stats_.moves_evaluated;
            if (bmk < *mk) {
              perm->insert(perm->begin() + bpos, j);
              *mk = bmk;
              improved = true;
              ++stats_.moves_accepted;
            } else {
              perm->insert(perm->begin() + idx, j);
            }
          }
        }
      };

      ls_insert_pass(&cur_perm, &cur_mk);
      if (cur_mk < best_fs_mk) {
        best_fs_mk = cur_mk;
        best_perm = cur_perm;
        record_perm(best_perm, "Flowshop_NEH_LS");
      }

      // Ruiz & Stutzle (2007) Iterated Greedy: destruct d=4 jobs, reconstruct
      // via Taillard best insertion, polish with insertion LS, accept via SA.
      const int d_remove = std::min(4, std::max(2, num_jobs / 5));
      std::vector<int> removed;
      removed.reserve(d_remove);
      const int64_t ig_iter_end =
          (options_.max_iterations > 0)
              ? (stats_.iterations +
                 std::max<int64_t>(8, options_.max_iterations / 2))
              : kint64max;
      while (!ig_stopped() && stats_.iterations < ig_iter_end) {
        DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
        ++stats_.iterations;
        if (callbacks.on_progress && stats_.iterations % 16 == 0) {
          callbacks.on_progress(stats_);
        }
        std::vector<int> trial = cur_perm;
        removed.clear();
        for (int r = 0; r < d_remove; ++r) {
          const int pick =
              absl::Uniform<int>(rng, 0, static_cast<int>(trial.size()));
          removed.push_back(trial[pick]);
          trial.erase(trial.begin() + pick);
        }
        int64_t trial_mk = 0;
        for (const int j : removed) {
          const auto [bpos, bmk] =
              TaillardBestInsert(trial, j, job_durs, num_m, &e_buf, &q_buf);
          trial.insert(trial.begin() + bpos, j);
          trial_mk = bmk;
          ++stats_.moves_evaluated;
        }
        ls_insert_pass(&trial, &trial_mk);
        if (trial_mk < best_fs_mk) {
          best_fs_mk = trial_mk;
          best_perm = trial;
          cur_perm = std::move(trial);
          cur_mk = trial_mk;
          record_perm(best_perm, "Flowshop_IG");
        } else if (trial_mk <= cur_mk ||
                   absl::Uniform<double>(rng, 0.0, 1.0) <
                       std::exp(-static_cast<double>(trial_mk - cur_mk) /
                                temp)) {
          cur_perm = std::move(trial);
          cur_mk = trial_mk;
        }
      }
      // Reload best permutation schedule into `dag` for non-permutation
      // refinement in the remaining budget!
      if (!InstallStateIntoDag(index_, best_incumbent_.task_starts, cur_modes,
                               cur_active, &ctx)) {
        return;
      }
    }
  }

  // Re-verify DAG objective against `best_incumbent_` and compute constant
  // offset between DAG objective and CP-SAT inner objective.
  const int64_t dag_obj_offset =
      best_incumbent_.inner_objective - dag.objective();
  int64_t best_dag_obj = dag.objective();

  // Tabu table: `tabu_until[key] = iter_expiry`.
  absl::flat_hash_map<uint64_t, int64_t> tabu_until;
  // GLS edge penalties keyed by `(slot_a, slot_b)`.
  absl::flat_hash_map<uint64_t, int> gls_penalty;

  // Reusable scratch buffers (zero heap allocation inside hot loop).
  std::vector<int64_t> tails(n, 0);
  std::vector<int64_t> job_heads(n, 0);
  std::vector<int64_t> job_tails(n, 0);
  std::vector<uint8_t> is_crit(n, 0);
  std::vector<int> topo;
  topo.reserve(n);
  std::vector<int> seq_buf;
  seq_buf.reserve(n);

  bool has_multi_slot_tasks = false;
  bool has_linear_node_costs = false;
  for (int t = 0; t < n; ++t) {
    if (dag.start_cost(t) != 0) has_linear_node_costs = true;
    for (const TaskMode& tm : index_.tasks()[t].modes) {
      if (tm.machines.size() > 1) {
        has_multi_slot_tasks = true;
        break;
      }
    }
  }
  const bool pure_makespan_bv_direct =
      dag.minimize_makespan() && dag.num_obj_groups() == 0 &&
      !has_linear_node_costs && !index_.has_max_lag() && !ctx.is_wt_mode &&
      !index_.has_setup_circuits() && !index_.has_multi_mode() &&
      !has_multi_slot_tasks;

  // --- Ultra-Fast Single-Path N6/N7/N8 Disjunctive Tabu Fast-Path ---
  // For pure single-mode, single-slot, zero-setup makespan (classical JSSP,
  // non-permutation flowshop, arbitrary DAG + NoOverlap), avoid all per-move
  // `DagPatch` allocation, candidate sorting, and hash-map Tabu lookups:
  // precompute `job_heads` and `job_tails` once per iteration, evaluate
  // N6/N7/N8 shifts directly with `EstimateMachineShiftMakespanFast(...,
  // prune_threshold)` and reservoir-sampled tie-breaking, and build ONE
  // `DagPatch` for the winner.
  if (pure_makespan_bv_direct) {
    std::vector<int> task_slot(n, -1);
    std::vector<int> task_mach(n, -1);
    std::vector<int> task_local(n, -1);
    for (int t = 0; t < n; ++t) {
      const auto& slots = ctx.task_mode_slots[t][cur_modes[t]];
      if (slots.size() == 1) {
        task_slot[t] = slots[0];
        task_mach[t] = dag.slot_machine(slots[0]);
        task_local[t] = dag.slot_local_idx(slots[0]);
      }
    }
    // Compact per-machine local-indexed flat Tabu table: sum_m n_m^2 entries
    // (~15-30x smaller than global N^2, stays L1/L2 cache resident!).
    std::vector<size_t> mach_tabu_base(num_m, 0);
    std::vector<int> mach_tabu_stride(num_m, 0);
    size_t total_tabu_cells = 0;
    for (int m = 0; m < num_m; ++m) {
      const int sz = static_cast<int>(dag.MachineAllSlots(m).size());
      mach_tabu_base[m] = total_tabu_cells;
      mach_tabu_stride[m] = sz;
      total_tabu_cells += static_cast<size_t>(sz) * sz;
    }
    const bool use_flat_tabu = (total_tabu_cells <= 2000000);
    std::vector<int64_t> tabu_mat;
    if (use_flat_tabu) {
      tabu_mat.assign(total_tabu_cells, 0);
    }
    auto is_arc_tabu = [&](int a, int b, int64_t iter) -> bool {
      if (a < 0 || b < 0) return false;
      const int m = task_mach[a];
      if (use_flat_tabu && m >= 0 && m == task_mach[b]) {
        const size_t idx =
            mach_tabu_base[m] +
            static_cast<size_t>(task_local[a]) * mach_tabu_stride[m] +
            task_local[b];
        return tabu_mat[idx] > iter;
      }
      const uint64_t key = MakeTabuKey(m, a, b);
      const auto it = tabu_until.find(key);
      return it != tabu_until.end() && it->second > iter;
    };
    auto set_arc_tabu = [&](int a, int b, int64_t expiry) {
      if (a < 0 || b < 0) return;
      const int m = task_mach[a];
      if (use_flat_tabu && m >= 0 && m == task_mach[b]) {
        const size_t idx =
            mach_tabu_base[m] +
            static_cast<size_t>(task_local[a]) * mach_tabu_stride[m] +
            task_local[b];
        tabu_mat[idx] = expiry;
      } else {
        tabu_until[MakeTabuKey(m, a, b)] = expiry;
      }
    };
    auto clear_tabu = [&]() {
      if (use_flat_tabu) {
        absl::c_fill(tabu_mat, 0);
      } else {
        tabu_until.clear();
      }
    };

    std::vector<int> crit_path;
    crit_path.reserve(n);
    std::vector<int64_t> crit_stamp(n, 0);
    struct CritBlock {
      int start_idx;
      int end_idx;
      int machine;
    };
    std::vector<CritBlock> blocks;
    blocks.reserve(n);
    struct FastMove {
      int slot = -1;
      int after_slot = -1;
      bool is_forward = false;
      int set_a = -1;
      int set_b = -1;
    };
    std::vector<FastMove> stag_moves;
    stag_moves.reserve(256);

    int64_t no_improve = 0;
    int64_t no_improve_global = 0;
    int stagnation_limit = absl::Uniform<int>(rng, 150, 350);
    DagPatch win_patch;

    while (stats_.iterations < iter_end) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;

      if (stats_.iterations > 0 &&
          stats_.iterations % options_.sync_interval == 0) {
        if (callbacks.on_progress) callbacks.on_progress(stats_);
        PullSharedBounds(callbacks);
        if (callbacks.pull_external_incumbent) {
          std::vector<int64_t> ext_sol;
          int64_t ext_obj = kint64max;
          if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
              ext_obj < best_incumbent_.inner_objective) {
            if (ImportSolution(ext_sol, "external_sync")) {
              cur_modes = best_incumbent_.task_modes;
              cur_active = best_incumbent_.task_active;
              if (InstallStateIntoDag(index_, best_incumbent_.task_starts,
                                      cur_modes, cur_active, &ctx)) {
                best_dag_obj = dag.objective();
                clear_tabu();
                no_improve = 0;
                no_improve_global = 0;
              }
            }
          }
        }
      }

      DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
      ++stats_.iterations;
      if (callbacks.on_progress &&
          stats_.iterations % options_.sync_interval == 0) {
        callbacks.on_progress(stats_);
      }
      const int64_t iter = stats_.iterations;

      dag.ComputeTailsAndCritical(&tails, /*is_crit_out=*/nullptr, &job_tails,
                                  /*topo_out=*/nullptr);
      dag.ComputeJobHeads(&job_heads);

      // Extract ONE random critical path via support-tree parents.
      const int64_t cur_mk = dag.makespan();
      int sink = -1;
      int sink_ties = 0;
      for (int t = 0; t < n; ++t) {
        if (dag.is_active(t) && dag.end(t) >= cur_mk) {
          ++sink_ties;
          if (absl::Uniform<int>(rng, 0, sink_ties) == 0) sink = t;
        }
      }
      crit_path.clear();
      if (sink >= 0) {
        int cur = sink;
        int guard = 0;
        while (cur >= 0 && crit_stamp[cur] != iter && guard < n) {
          crit_stamp[cur] = iter;
          crit_path.push_back(cur);
          ++guard;
          cur = dag.parent(cur);
        }
        std::reverse(crit_path.begin(), crit_path.end());
      }
      const int crit_count = static_cast<int>(crit_path.size());
      if (crit_count <= 1) {
        ++no_improve;
        ++no_improve_global;
        continue;
      }

      // Partition `crit_path` into maximal consecutive same-machine blocks.
      blocks.clear();
      int b_start = 0;
      while (b_start < crit_count) {
        const int bm = task_mach[crit_path[b_start]];
        if (bm < 0) {
          ++b_start;
          continue;
        }
        int b_end = b_start;
        while (b_end + 1 < crit_count &&
               task_mach[crit_path[b_end + 1]] == bm) {
          ++b_end;
        }
        blocks.push_back({b_start, b_end, bm});
        b_start = b_end + 1;
      }
      const int num_blocks = static_cast<int>(blocks.size());

      // Hard cycle pruners: ONLY provable static/same-machine cycles (never
      // reject valid improving moves!). Dell'Amico-Trubian conditions are used
      // strictly as *acyclicity certificates* to skip `EvaluatePatch` on >95%
      // of surviving moves while verifying the rare uncertified improving move.
      const bool has_topo = dag.has_topo_ord();
      auto is_invalid_forward = [&](int u, int target_node) -> bool {
        if (ctx.StaticReaches(u, target_node)) return true;
        const int mu = task_mach[u];
        for (const int js : ctx.job_succs[u]) {
          if (task_mach[js] == mu &&
              (has_topo ? (dag.ord(js) <= dag.ord(target_node))
                        : (dag.start(js) <= dag.start(target_node)))) {
            return true;
          }
        }
        return false;
      };
      auto is_certified_acyclic_forward = [&](int u, int target_node) -> bool {
        const int64_t t_rem = dag.dur(target_node) + tails[target_node];
        for (const int js : ctx.job_succs[u]) {
          if (t_rem <= tails[js]) return false;
        }
        return true;
      };
      auto is_invalid_backward = [&](int u, int target_node) -> bool {
        if (ctx.StaticReaches(target_node, u)) return true;
        const int mu = task_mach[u];
        for (const int jp : ctx.job_preds[u]) {
          if (task_mach[jp] == mu &&
              (has_topo ? (dag.ord(jp) >= dag.ord(target_node))
                        : (dag.start(jp) >= dag.start(target_node)))) {
            return true;
          }
        }
        return false;
      };
      auto is_certified_acyclic_backward = [&](int u, int target_node) -> bool {
        const int64_t t_end = dag.end(target_node);
        for (const int jp : ctx.job_preds[u]) {
          if (t_end <= dag.end(jp)) return false;
        }
        return true;
      };

      const bool do_stag_jump = (no_improve > stagnation_limit);
      if (do_stag_jump) stag_moves.clear();

      FastMove best_move;
      int64_t best_est = kint64max;
      int best_ties = 0;

      FastMove best_tabu_move;
      int64_t best_tabu_est = kint64max;
      int best_tabu_ties = 0;

      auto consider_shift = [&](int u, int target_node, bool is_forward) {
        const int slot_u = task_slot[u];
        const int target_slot = task_slot[target_node];
        if (slot_u < 0 || target_slot < 0 || slot_u == target_slot) return;
        const int after_slot =
            is_forward ? target_slot : dag.slot_prev(target_slot);
        if (after_slot == slot_u || after_slot == dag.slot_prev(slot_u)) return;

        const int old_prev_s = dag.slot_prev(slot_u);
        const int old_next_s = dag.slot_next(slot_u);
        const int old_prev_n =
            (old_prev_s >= 0) ? dag.slot_node(old_prev_s) : -1;
        const int old_next_n =
            (old_next_s >= 0) ? dag.slot_node(old_next_s) : -1;
        int set_a = -1;
        int set_b = -1;
        if (!is_forward) {
          set_a = (old_prev_n >= 0) ? old_prev_n : u;
          set_b = (old_prev_n >= 0) ? u : old_next_n;
        } else {
          set_a = (old_next_n >= 0) ? u : old_prev_n;
          set_b = (old_next_n >= 0) ? old_next_n : u;
        }

        if (do_stag_jump) {
          stag_moves.push_back({slot_u, after_slot, is_forward, set_a, set_b});
          return;
        }

        const int new_prev_n =
            (after_slot >= 0) ? dag.slot_node(after_slot) : -1;
        const int new_next_s = (after_slot >= 0)
                                   ? dag.slot_next(after_slot)
                                   : dag.machine_head(task_mach[u]);
        const int new_next_n =
            (new_next_s >= 0) ? dag.slot_node(new_next_s) : -1;
        const bool is_tabu = is_arc_tabu(new_prev_n, u, iter) ||
                             is_arc_tabu(u, new_next_n, iter);
        const int64_t prune_threshold =
            is_tabu ? std::max(best_dag_obj - 1, best_tabu_est) : best_est;

        const int64_t est = dag.EstimateMachineShiftMakespanFast(
            slot_u, after_slot, is_forward, job_heads, job_tails, tails,
            prune_threshold);
        if (est > prune_threshold) return;

        // If Dell'Amico-Trubian does not certify acyclicity, verify feasibility
        // before letting this move win `best_move` (prevents cyclic argmin
        // stalls while allowing ALL valid improving N6/N7/N8 moves!).
        const bool certified =
            is_forward ? is_certified_acyclic_forward(u, target_node)
                       : is_certified_acyclic_backward(u, target_node);
        if (!certified) {
          if (!dag.MakeShiftPatch(slot_u, after_slot, &win_patch) ||
              !dag.EvaluatePatch(win_patch).feasible) {
            return;
          }
        }

        if (!is_tabu || est < best_dag_obj) {
          if (est < best_est) {
            best_est = est;
            best_move = {slot_u, after_slot, is_forward, set_a, set_b};
            best_ties = 1;
          } else if (est == best_est) {
            ++best_ties;
            if (absl::Uniform<int>(rng, 0, best_ties) == 0) {
              best_move = {slot_u, after_slot, is_forward, set_a, set_b};
            }
          }
        } else {
          if (est < best_tabu_est) {
            best_tabu_est = est;
            best_tabu_move = {slot_u, after_slot, is_forward, set_a, set_b};
            best_tabu_ties = 1;
          } else if (est == best_tabu_est) {
            ++best_tabu_ties;
            if (absl::Uniform<int>(rng, 0, best_tabu_ties) == 0) {
              best_tabu_move = {slot_u, after_slot, is_forward, set_a, set_b};
            }
          }
        }
      };

      constexpr int kMaxFastN8Steps = 16;
      // Leftward N6 / N7-head / N8-left on all blocks except the first block.
      for (int b = 1; b < num_blocks; ++b) {
        const int bs = blocks[b].start_idx;
        const int be = blocks[b].end_idx;
        const int first_op = crit_path[bs];
        // N6 left: inner block ops moved before `first_op`.
        for (int k = bs + 1; k <= be; ++k) {
          const int u = crit_path[k];
          if (!is_invalid_backward(u, first_op)) {
            consider_shift(u, first_op, /*is_forward=*/false);
          }
        }
        // N7: `first_op` moved right after interior block ops.
        const int n7_hi = (b == num_blocks - 1) ? be : (be - 1);
        for (int k = bs + 2; k <= n7_hi; ++k) {
          const int tgt = crit_path[k];
          if (!is_invalid_forward(first_op, tgt)) {
            consider_shift(first_op, tgt, /*is_forward=*/true);
          }
        }
        // N8 leftward external leaps across non-critical machine slots.
        int tgt_slot = dag.slot_prev(task_slot[first_op]);
        for (int step = 0; step < kMaxFastN8Steps && tgt_slot >= 0; ++step) {
          const int tgt = dag.slot_node(tgt_slot);
          if (crit_stamp[tgt] == iter) break;
          bool any_valid = false;
          for (int k = bs; k <= be; ++k) {
            const int u = crit_path[k];
            if (!is_invalid_backward(u, tgt)) {
              consider_shift(u, tgt, /*is_forward=*/false);
              any_valid = true;
            }
          }
          if (!any_valid) break;
          tgt_slot = dag.slot_prev(tgt_slot);
        }
      }

      // Rightward N6 / N7-tail / N8-right on all blocks except the last block.
      for (int b = 0; b < num_blocks - 1; ++b) {
        const int bs = blocks[b].start_idx;
        const int be = blocks[b].end_idx;
        const int last_op = crit_path[be];
        // N6 right: inner block ops moved after `last_op`.
        for (int k = bs; k < be; ++k) {
          const int u = crit_path[k];
          if (!is_invalid_forward(u, last_op)) {
            consider_shift(u, last_op, /*is_forward=*/true);
          }
        }
        // N7: `last_op` moved left before interior block ops.
        const int n7_lo = (b == 0) ? bs : (bs + 1);
        for (int k = be - 2; k >= n7_lo; --k) {
          const int tgt = crit_path[k];
          if (!is_invalid_backward(last_op, tgt)) {
            consider_shift(last_op, tgt, /*is_forward=*/false);
          }
        }
        // N8 rightward external leaps across non-critical machine slots.
        int tgt_slot = dag.slot_next(task_slot[last_op]);
        for (int step = 0; step < kMaxFastN8Steps && tgt_slot >= 0; ++step) {
          const int tgt = dag.slot_node(tgt_slot);
          if (crit_stamp[tgt] == iter) break;
          bool any_valid = false;
          for (int k = bs; k <= be; ++k) {
            const int u = crit_path[k];
            if (!is_invalid_forward(u, tgt)) {
              consider_shift(u, tgt, /*is_forward=*/true);
              any_valid = true;
            }
          }
          if (!any_valid) break;
          tgt_slot = dag.slot_next(tgt_slot);
        }
      }

      bool committed = false;
      FastMove chosen;
      if (do_stag_jump) {
        no_improve = 0;
        stagnation_limit = absl::Uniform<int>(rng, 150, 350);
        ++stats_.restarts_or_kicks;
        for (int tries = 0; tries < 8 && !stag_moves.empty(); ++tries) {
          const int r_idx =
              absl::Uniform<int>(rng, 0, static_cast<int>(stag_moves.size()));
          const FastMove& fm = stag_moves[r_idx];
          ++stats_.moves_evaluated;
          if (dag.MakeShiftPatch(fm.slot, fm.after_slot, &win_patch) &&
              dag.CommitPatch(win_patch)) {
            committed = true;
            chosen = fm;
            break;
          }
        }
      } else {
        const FastMove& primary = (best_ties > 0) ? best_move : best_tabu_move;
        if (primary.slot >= 0) {
          ++stats_.moves_evaluated;
          if (dag.MakeShiftPatch(primary.slot, primary.after_slot,
                                 &win_patch) &&
              dag.CommitPatch(win_patch)) {
            committed = true;
            chosen = primary;
          } else if (best_ties > 0 && best_tabu_ties > 0) {
            ++stats_.moves_evaluated;
            if (dag.MakeShiftPatch(best_tabu_move.slot,
                                   best_tabu_move.after_slot, &win_patch) &&
                dag.CommitPatch(win_patch)) {
              committed = true;
              chosen = best_tabu_move;
            }
          }
        }
      }

      if (committed) {
        ++stats_.moves_accepted;
        const int base_tenure = std::clamp(10 + crit_count / 4, 10, 24);
        const int tenure =
            base_tenure + absl::Uniform<int>(rng, 0, base_tenure / 2 + 1);
        set_arc_tabu(chosen.set_a, chosen.set_b, iter + tenure);

        const int64_t committed_obj = dag.objective();
        if (committed_obj < best_dag_obj ||
            committed_obj + dag_obj_offset < best_incumbent_.inner_objective) {
          int64_t verified_obj = kint64max;
          if (VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                              stats_.engine_name, callbacks, &verified_obj)) {
            best_dag_obj = dag.objective();
            no_improve = 0;
            no_improve_global = 0;
          } else {
            ++no_improve;
            ++no_improve_global;
          }
        } else {
          ++no_improve;
          ++no_improve_global;
        }
      } else {
        ++no_improve;
        ++no_improve_global;
      }

      // Deep-basin escape: after prolonged stagnation without a global best,
      // reload an elite and apply 3-6 critical-block swap kicks.
      if (no_improve_global >= 5000) {
        no_improve_global = 0;
        no_improve = 0;
        ++stats_.restarts_or_kicks;
        const int e_pick =
            (elite_pool_.size() == 1 || absl::Bernoulli(rng, 0.5))
                ? 0
                : absl::Uniform<int>(rng, 0,
                                     static_cast<int>(elite_pool_.size()));
        const EliteEntry& seed_e = elite_pool_[e_pick];
        if (InstallStateIntoDag(index_, seed_e.starts, cur_modes, cur_active,
                                &ctx)) {
          dag.ComputeTailsAndCritical(&tails, &is_crit, nullptr, nullptr);
          std::vector<std::pair<int, int>> crit_pairs;
          for (int m = 0; m < num_m; ++m) {
            for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
              const int ns = dag.slot_next(s);
              if (ns < 0) break;
              const int u = dag.slot_node(s);
              const int v = dag.slot_node(ns);
              if (is_crit[u] && is_crit[v] && !ctx.StaticReaches(u, v) &&
                  dag.start(u) + dag.dur(u) >= dag.start(v)) {
                crit_pairs.push_back({s, ns});
              }
            }
          }
          std::shuffle(crit_pairs.begin(), crit_pairs.end(), rng);
          const int target_kicks = absl::Uniform<int>(rng, 3, 7);
          int applied = 0;
          for (const auto& [s1, s2] : crit_pairs) {
            if (applied >= target_kicks) break;
            if (dag.slot_next(s1) != s2) continue;
            if (dag.MakeSwapPatch(s1, s2, &win_patch) &&
                dag.CommitPatch(win_patch)) {
              ++applied;
            }
          }
          clear_tabu();
        }
      }
    }
    return;
  }

  // WT-JSSP per-task Kuhpfahl-Bierwirth job-only sensitivities.
  std::vector<double> delay_sens(n, 0.0);
  std::vector<double> adv_sens(n, 0.0);
  std::vector<uint8_t> is_tardy_crit(n, 0);
  std::vector<int> wt_group_task;
  std::vector<double> wt_group_weight;
  std::vector<uint64_t> wt_reach;
  std::vector<double> wt_on_time_sens;

  struct CandMove {
    DagPatch patch;
    int task = -1;
    int new_mode = -1;
    int old_mode = -1;
    // Arc keys checked for Tabu (new arcs created by this move), and old arcs
    // forbidden from restoration upon committing this move (Nowicki-Smutnicki
    // arc-reversal Tabu preventing 2-cycle oscillation).
    uint64_t check_tabu_1 = 0;
    uint64_t check_tabu_2 = 0;
    uint64_t set_tabu_1 = 0;
    uint64_t set_tabu_2 = 0;
    double pre_score = 0.0;
    int64_t est_obj = kint64max;
  };
  std::vector<CandMove> cands;
  cands.reserve(512);

  // Adjacency for pairwise mode conflicts: `mode_conflict_adj[t][m]` lists
  // `(other_task, other_mode)` pairs incompatible with `(t, m)`.
  std::vector<std::vector<std::vector<std::pair<int, int>>>> mode_conflict_adj;
  if (index_.has_multi_mode() && !index_.mode_conflicts().empty()) {
    mode_conflict_adj.resize(n);
    for (int t = 0; t < n; ++t) {
      mode_conflict_adj[t].resize(index_.tasks()[t].modes.size());
    }
    for (const ModeConflict& mc : index_.mode_conflicts()) {
      if (mc.task1 >= 0 && mc.task1 < n && mc.mode1 >= 0 &&
          mc.mode1 < static_cast<int>(mode_conflict_adj[mc.task1].size())) {
        mode_conflict_adj[mc.task1][mc.mode1].push_back({mc.task2, mc.mode2});
      }
      if (mc.task2 >= 0 && mc.task2 < n && mc.mode2 >= 0 &&
          mc.mode2 < static_cast<int>(mode_conflict_adj[mc.task2].size())) {
        mode_conflict_adj[mc.task2][mc.mode2].push_back({mc.task1, mc.mode1});
      }
    }
  }

  auto has_mode_conflict = [&](int t, int alt_m) -> bool {
    if (mode_conflict_adj.empty()) return false;
    for (const auto& [ot, om] : mode_conflict_adj[t][alt_m]) {
      if (cur_active[ot] && cur_modes[ot] == om) return true;
    }
    return false;
  };

  int64_t no_improve = 0;
  int regime = 0;  // 0: intensify, 1: GLS explore, 2: diversify/PR.
  int64_t num_wt_kicks = 0;

  while (stats_.iterations < iter_end) {
    if (time_limit != nullptr && time_limit->LimitReached()) break;

    // Periodic external sync & progress callback.
    if (stats_.iterations > 0 &&
        stats_.iterations % options_.sync_interval == 0) {
      if (callbacks.on_progress) callbacks.on_progress(stats_);
      PullSharedBounds(callbacks);
      if (callbacks.pull_external_incumbent) {
        std::vector<int64_t> ext_sol;
        int64_t ext_obj = kint64max;
        if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
            ext_obj < best_incumbent_.inner_objective) {
          if (ImportSolution(ext_sol, "external_sync")) {
            cur_modes = best_incumbent_.task_modes;
            cur_active = best_incumbent_.task_active;
            if (InstallStateIntoDag(index_, best_incumbent_.task_starts,
                                    cur_modes, cur_active, &ctx)) {
              best_dag_obj = dag.objective();
              tabu_until.clear();
              gls_penalty.clear();
              no_improve = 0;
              regime = 0;
            }
          }
        }
      }
    }

    DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
    ++stats_.iterations;
    const int64_t iter = stats_.iterations;
    cands.clear();

    // --- Compute critical paths / tardy-critical trees ---
    // On pure makespan without SDST setups, extract ONE single critical path
    // via support-tree parent links (randomly breaking ties among sinks) so
    // N5/N6/N7/N8 stay surgical (~25-60 acyclic candidates/iter). On SDST,
    // keep all critical blocks so parallel setup reductions are visible.
    int crit_count = 0;
    if (!ctx.is_wt_mode) {
      dag.ComputeTailsAndCritical(
          &tails, &is_crit, index_.has_multi_mode() ? &job_tails : nullptr,
          &topo);
      if (!index_.has_setup_circuits()) {
        const int64_t cur_mk = dag.makespan();
        int sink = -1;
        int sink_ties = 0;
        for (int t = 0; t < n; ++t) {
          if (dag.is_active(t) && dag.end(t) >= cur_mk) {
            ++sink_ties;
            if (absl::Uniform<int>(rng, 0, sink_ties) == 0) sink = t;
          }
        }
        if (sink >= 0) {
          absl::c_fill(is_crit, 0);
          int cur = sink;
          int guard = 0;
          while (cur >= 0 && !is_crit[cur] && guard < n) {
            is_crit[cur] = 1;
            ++crit_count;
            ++guard;
            cur = dag.parent(cur);
          }
        } else {
          for (int t = 0; t < n; ++t) {
            if (is_crit[t]) ++crit_count;
          }
        }
      } else {
        for (int t = 0; t < n; ++t) {
          if (is_crit[t]) ++crit_count;
        }
      }
    } else {
      // Weighted Tardiness: marginal tardiness weights of delaying / advancing
      // each operation (Kuhpfahl & Bierwirth 2016).
      dag.ComputeTopologicalOrder(&topo);
      delay_sens.assign(n, 0.0);
      adv_sens.assign(n, 0.0);
      is_tardy_crit.assign(n, 0);
      // Tardy groups: their tardiness grows with any delay of their task.
      wt_group_task.clear();
      wt_group_weight.clear();
      wt_on_time_sens.assign(n, 0.0);
      for (const TaskPiecewiseObjective& pw :
           index_.objective().piecewise_terms) {
        if (pw.is_earliness) continue;
        const int t = pw.task;
        if (!dag.is_active(t)) continue;
        const int64_t tv = pw.from_end ? dag.end(t) : dag.start(t);
        if (tv + pw.offset > pw.min_val) {
          adv_sens[t] += static_cast<double>(pw.weight);
          is_tardy_crit[t] = 1;
          wt_group_task.push_back(t);
          wt_group_weight.push_back(static_cast<double>(pw.weight));
        } else if (tv + pw.offset == pw.min_val) {
          // On time: only a local half-weight delay penalty (propagating it
          // over-penalizes delays on near-optimal schedules).
          wt_on_time_sens[t] += 0.5 * static_cast<double>(pw.weight);
        }
      }
      // Delaying u delays every group reachable from u through tight edges
      // (machine successor or job successor starting exactly at u's end).
      // Exact reachability bitmasks avoid double counting on diamonds, which
      // a sum along the support tree can neither do nor see beyond its single
      // parent link (idea distilled from the local_search client, v0.73).
      const int num_groups = static_cast<int>(wt_group_task.size());
      const int words = (num_groups + 63) / 64;
      wt_reach.assign(static_cast<size_t>(n) * words, 0);
      for (int g = 0; g < num_groups; ++g) {
        wt_reach[static_cast<size_t>(wt_group_task[g]) * words + g / 64] |=
            uint64_t{1} << (g % 64);
      }
      auto merge_from = [&](int u, int v) {
        for (int w = 0; w < words; ++w) {
          wt_reach[static_cast<size_t>(u) * words + w] |=
              wt_reach[static_cast<size_t>(v) * words + w];
        }
      };
      for (int idx = static_cast<int>(topo.size()) - 1; idx >= 0; --idx) {
        const int u = topo[idx];
        const int64_t end_u = dag.end(u);
        for (const int v : ctx.job_succs[u]) {
          if (dag.is_active(v) && dag.start(v) == end_u) merge_from(u, v);
        }
        for (const int s : ctx.task_mode_slots[u][cur_modes[u]]) {
          if (!dag.slot_in_seq(s)) continue;
          const int ns = dag.slot_next(s);
          if (ns < 0) continue;
          const int v = dag.slot_node(ns);
          if (dag.start(v) == end_u + dag.SetupTime(s, ns)) merge_from(u, v);
        }
        double sens = 0.0;
        for (int w = 0; w < words; ++w) {
          uint64_t bits = wt_reach[static_cast<size_t>(u) * words + w];
          while (bits != 0) {
            const int g = w * 64 + absl::countr_zero(bits);
            bits &= bits - 1;
            sens += wt_group_weight[g];
          }
        }
        delay_sens[u] = sens + wt_on_time_sens[u];
        // Advancing u only advances the nodes it supports (support tree).
        const int p = dag.parent(u);
        if (p >= 0 && adv_sens[u] > 0.0) {
          adv_sens[p] += adv_sens[u];
          if (is_tardy_crit[u]) is_tardy_crit[p] = 1;
        }
      }
      for (int t = 0; t < n; ++t) {
        is_crit[t] = is_tardy_crit[t];
        if (is_crit[t]) ++crit_count;
      }
    }

    const int base_tenure = std::clamp(10 + crit_count / 4, 10, 24);

    // --- Generate N5 / N6 / N7 / N8 / SDST / On-Time Deferral candidates ---
    for (int m = 0; m < num_m; ++m) {
      seq_buf.clear();
      for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
        seq_buf.push_back(s);
      }
      const int mlen = static_cast<int>(seq_buf.size());
      if (mlen <= 1) continue;

      // Identify maximal critical blocks `[b_start, b_end]` on machine `m`.
      int i = 0;
      while (i < mlen) {
        if (!is_crit[dag.slot_node(seq_buf[i])]) {
          ++i;
          continue;
        }
        int j = i;
        while (j + 1 < mlen && is_crit[dag.slot_node(seq_buf[j + 1])]) {
          const int u = dag.slot_node(seq_buf[j]);
          const int v = dag.slot_node(seq_buf[j + 1]);
          const int64_t lag =
              dag.dur(u) + dag.SetupTime(seq_buf[j], seq_buf[j + 1]);
          if (dag.start(u) + lag < dag.start(v)) break;
          ++j;
        }

        if (j > i) {
          // Critical block `seq_buf[i..j]` of size `k = j - i + 1 >= 2`.
          // Generate exact O(k) N5 + N6 + N7 + N8 candidates (Nowicki-Smutnicki
          // 1996, Balas-Vazacopoulos 1998, Zhang et al. 2007, Xie et al. 2023):
          //   - N5/N6: move any `pos in (i..j]` before block head `i` (and to
          //     `pos - 1`), and move any `pos in [i..j)` after block tail `j`
          //     (and to `pos + 1`).
          //   - N7: move block head `i` after any `p in (i..j]`, and move block
          //     tail `j` before any `p in [i..j)`.
          //   - N8: external leaps of `i` / `j` across non-critical slots up to
          //     the next critical node or static precedence conflict.

          auto try_add_shift = [&](int pos, int target) -> bool {
            if (target == pos || target < 0 || target >= mlen) return false;
            const int slot_u = seq_buf[pos];
            const int u = dag.slot_node(slot_u);
            const int w = dag.slot_node(seq_buf[target]);
            if (target < pos && ctx.StaticReaches(w, u)) return false;
            if (target > pos && ctx.StaticReaches(u, w)) return false;
            const int after_slot =
                (target < pos) ? ((target == 0) ? -1 : seq_buf[target - 1])
                               : seq_buf[target];
            CandMove cm;
            if (!dag.MakeShiftPatch(slot_u, after_slot, &cm.patch))
              return false;
            cm.task = u;
            cm.old_mode = cur_modes[u];
            cm.new_mode = cur_modes[u];
            const int old_prev_s = dag.slot_prev(slot_u);
            const int old_next_s = dag.slot_next(slot_u);
            const int new_prev_n =
                (after_slot >= 0) ? dag.slot_node(after_slot) : -1;
            const int new_next_s = (after_slot >= 0) ? dag.slot_next(after_slot)
                                                     : dag.machine_head(m);
            const int new_next_n =
                (new_next_s >= 0) ? dag.slot_node(new_next_s) : -1;
            cm.check_tabu_1 = MakeTabuKey(m, new_prev_n, u);
            cm.check_tabu_2 = MakeTabuKey(m, u, new_next_n);
            cm.set_tabu_1 = MakeTabuKey(
                m, (old_prev_s >= 0 ? dag.slot_node(old_prev_s) : -1), u);
            cm.set_tabu_2 = MakeTabuKey(
                m, u, (old_next_s >= 0 ? dag.slot_node(old_next_s) : -1));

            if (!ctx.is_wt_mode) {
              const int64_t lb =
                  dag.EstimateMachineShiftMakespan(slot_u, after_slot, tails);
              if (lb >= kint64max / 2) return false;
              cm.est_obj = lb;
              // Random tie-break jitter prevents machine-0 starvation when many
              // moves tie at `lb == current_makespan`!
              cm.pre_score = static_cast<double>(lb) +
                             absl::Uniform<double>(rng, 0.0, 0.25);
            } else if (target < pos) {
              cm.pre_score =
                  -(adv_sens[u] - delay_sens[w]) *
                      static_cast<double>(std::max<int64_t>(1, dag.dur(w))) +
                  absl::Uniform<double>(rng, 0.0, 0.01);
            } else {
              cm.pre_score =
                  -(adv_sens[w] - delay_sens[u]) *
                      static_cast<double>(std::max<int64_t>(1, dag.dur(u))) +
                  absl::Uniform<double>(rng, 0.0, 0.01);
            }
            if (!gls_penalty.empty() && pos + 1 < mlen) {
              const uint64_t ek =
                  MakeTabuKey(m, u, dag.slot_node(seq_buf[pos + 1]));
              if (auto it = gls_penalty.find(ek); it != gls_penalty.end()) {
                cm.pre_score -= 0.15 * it->second;
              }
            }
            cands.push_back(std::move(cm));
            return true;
          };

          // N5/N6: block boundary swaps & moves to block head `i` / tail `j`.
          for (int pos = i + 1; pos <= j; ++pos) {
            try_add_shift(pos, i);
            if (pos - 1 > i) try_add_shift(pos, pos - 1);
          }
          if (j > i + 1) {
            for (int pos = i; pos < j; ++pos) {
              try_add_shift(pos, j);
              if (pos + 1 < j) try_add_shift(pos, pos + 1);
            }
          }
          // N7 (Zhang et al. 2007): move block head `i` right to interior `p`
          // and block tail `j` left to interior `p` (monotonic break on prune).
          for (int p = i + 1; p < j; ++p) {
            if (!try_add_shift(i, p)) break;
          }
          for (int p = j - 1; p > i; --p) {
            if (!try_add_shift(j, p)) break;
          }
          // N8: external leaps of block tail `j` left and block head `i` right
          // (plus near-boundary tasks) outside `[i..j]`.
          const int n8_lo = std::max(0, i - options_.n8_leap_radius);
          const int n8_hi = std::min(mlen - 1, j + options_.n8_leap_radius);
          for (int target = i - 1; target >= n8_lo; --target) {
            try_add_shift(j, target);
            if (i + 1 < j) try_add_shift(i + 1, target);
          }
          for (int target = j + 1; target <= n8_hi; ++target) {
            try_add_shift(i, target);
            if (j - 1 > i) try_add_shift(j - 1, target);
          }
        }
        i = j + 1;
      }

      // SDST Setup-Guided Relocate: relocate the task after the largest-setup
      // arc on machine `m` to a low-setup position even if off-critical.
      if (dag.machine_has_setup(m) && mlen >= 3) {
        int worst_pos = -1;
        int64_t worst_setup = 0;
        for (int p = 0; p + 1 < mlen; ++p) {
          const int64_t st = dag.SetupTime(seq_buf[p], seq_buf[p + 1]);
          if (st > worst_setup) {
            worst_setup = st;
            worst_pos = p + 1;
          }
        }
        if (worst_pos >= 0 && worst_setup > 0) {
          const int slot_u = seq_buf[worst_pos];
          const int u = dag.slot_node(slot_u);
          int best_after = -2;
          int64_t best_delta = 0;
          for (int p = 0; p <= mlen; ++p) {
            if (p == worst_pos || p == worst_pos + 1) continue;
            const int prev_s = (p == 0) ? -1 : seq_buf[p - 1];
            const int next_s = (p == mlen) ? -1 : seq_buf[p];
            if (prev_s >= 0 && ctx.StaticReaches(u, dag.slot_node(prev_s))) {
              continue;
            }
            if (next_s >= 0 && ctx.StaticReaches(dag.slot_node(next_s), u)) {
              continue;
            }
            const int64_t add =
                (prev_s >= 0 ? dag.SetupTime(prev_s, slot_u) : 0) +
                (next_s >= 0 ? dag.SetupTime(slot_u, next_s) : 0) -
                ((prev_s >= 0 && next_s >= 0) ? dag.SetupTime(prev_s, next_s)
                                              : 0);
            if (add - worst_setup < best_delta) {
              best_delta = add - worst_setup;
              best_after = prev_s;
            }
          }
          if (best_after != -2) {
            CandMove cm;
            if (dag.MakeShiftPatch(slot_u, best_after, &cm.patch)) {
              cm.task = u;
              cm.old_mode = cur_modes[u];
              cm.new_mode = cur_modes[u];
              const int old_prev_s = dag.slot_prev(slot_u);
              const int old_next_s = dag.slot_next(slot_u);
              const int new_prev_n =
                  (best_after >= 0) ? dag.slot_node(best_after) : -1;
              const int new_next_s = (best_after >= 0)
                                         ? dag.slot_next(best_after)
                                         : dag.machine_head(m);
              const int new_next_n =
                  (new_next_s >= 0) ? dag.slot_node(new_next_s) : -1;
              cm.check_tabu_1 = MakeTabuKey(m, new_prev_n, u);
              cm.check_tabu_2 = MakeTabuKey(m, u, new_next_n);
              cm.set_tabu_1 = MakeTabuKey(
                  m, (old_prev_s >= 0 ? dag.slot_node(old_prev_s) : -1), u);
              cm.set_tabu_2 = MakeTabuKey(
                  m, u, (old_next_s >= 0 ? dag.slot_node(old_next_s) : -1));
              cm.pre_score = static_cast<double>(dag.makespan() + best_delta);
              cands.push_back(std::move(cm));
            }
          }
        }
      }
    }

    // --- Generate Mastrolilli-Gambardella NA moves (FJSP mode reassignment)
    // ---
    if (index_.has_multi_mode()) {
      for (int t = 0; t < n; ++t) {
        if (!is_crit[t] || !cur_active[t]) continue;
        const TaskPrimitive& task = index_.tasks()[t];
        if (task.modes.size() <= 1) continue;
        const int cur_m = cur_modes[t];
        const int64_t r_job = dag.ComputeJobHead(t);
        const int64_t q_job = job_tails.empty() ? 0 : job_tails[t];

        for (int alt_m = 0; alt_m < static_cast<int>(task.modes.size());
             ++alt_m) {
          if (alt_m == cur_m) continue;
          if (IsModeBanned(t, alt_m)) continue;
          if (has_mode_conflict(t, alt_m)) continue;
          const TaskMode& tm = task.modes[alt_m];
          const auto& new_slots = ctx.task_mode_slots[t][alt_m];
          if (new_slots.size() != 1) continue;
          const int target_slot = new_slots[0];
          if (dag.slot_in_seq(target_slot)) continue;

          // O(log n_m) / O(n_m) Mastrolilli-Gambardella best-insertion scan!
          const BestMachineInsertion ins = dag.FindBestMachineInsertion(
              target_slot, tm.duration, tm.est, r_job, q_job, tails);
          if (!ins.found) continue;

          CandMove cm;
          for (const int old_s : ctx.task_mode_slots[t][cur_m]) {
            if (dag.slot_in_seq(old_s)) cm.patch.AddRemove(old_s);
          }
          cm.patch.AddNodeEdit({.node = t,
                                .active = true,
                                .dur = tm.duration,
                                .est = tm.est,
                                .lst = std::min(tm.lst, kDagMaxSafeTime),
                                .fixed_cost = tm.fixed_cost});
          cm.patch.AddInsert(target_slot, ins.after_slot);
          cm.task = t;
          cm.old_mode = cur_m;
          cm.new_mode = alt_m;
          cm.check_tabu_1 = MakeTabuKey(num_m + 1, t, alt_m);
          cm.set_tabu_1 = MakeTabuKey(num_m + 1, t, cur_m);
          cm.est_obj = ins.estimated_makespan;
          cm.pre_score = static_cast<double>(ins.estimated_makespan);
          cands.push_back(std::move(cm));
        }
      }
    }

    // --- Pre-rank candidates & verify top-K via exact `EvaluatePatch` ---
    if (!cands.empty()) {
      bool committed = false;
      int64_t committed_obj = kint64max;
      CandMove chosen_move;
      absl::c_sort(cands, [](const CandMove& a, const CandMove& b) {
        return a.pre_score < b.pre_score;
      });
      const int max_feasible_eval =
          ctx.is_wt_mode ? options_.wt_verify_top_k : 12;
      const int max_total_eval =
          std::min<int>(static_cast<int>(cands.size()), 96);

      int best_idx = -1;
      int best_tabu_idx = -1;
      double best_score = 1e30;
      double best_tabu_score = 1e30;
      int feasible_checked = 0;

      for (int ci = 0;
           ci < max_total_eval && feasible_checked < max_feasible_eval; ++ci) {
        const CandMove& cm = cands[ci];
        const bool is_tabu =
            (cm.check_tabu_1 != 0 && tabu_until.contains(cm.check_tabu_1) &&
             tabu_until[cm.check_tabu_1] > iter) ||
            (cm.check_tabu_2 != 0 && tabu_until.contains(cm.check_tabu_2) &&
             tabu_until[cm.check_tabu_2] > iter);
        if (is_tabu && best_tabu_idx >= 0 && !ctx.is_wt_mode &&
            cm.est_obj < kint64max / 2 && cm.est_obj >= best_dag_obj) {
          continue;
        }
        ++stats_.moves_evaluated;
        const DagTrialResult tr = dag.EvaluatePatch(cm.patch);
        if (!tr.feasible) continue;
        ++feasible_checked;

        const bool aspiration = (tr.objective < best_dag_obj);
        double score = static_cast<double>(tr.objective) +
                       absl::Uniform<double>(rng, 0.0, 1e-4);
        if (!ctx.is_wt_mode && cm.est_obj < kint64max / 2) {
          score += 1e-3 * static_cast<double>(cm.est_obj - best_dag_obj);
        }
        if (regime == 1 && !gls_penalty.empty()) {
          if (auto it = gls_penalty.find(cm.set_tabu_1);
              it != gls_penalty.end()) {
            score -= 1.5 * it->second;
          }
        }
        if (is_tabu && !aspiration) {
          if (score < best_tabu_score) {
            best_tabu_score = score;
            best_tabu_idx = ci;
          }
          continue;
        }
        if (score < best_score) {
          best_score = score;
          best_idx = ci;
          if (aspiration) break;
        }
      }

      const int pick = (best_idx >= 0) ? best_idx : best_tabu_idx;
      if (pick >= 0 && dag.CommitPatch(cands[pick].patch)) {
        committed = true;
        committed_obj = dag.objective();
        chosen_move = cands[pick];
      }

      if (committed) {
        ++stats_.moves_accepted;
        if (chosen_move.task >= 0 && chosen_move.new_mode >= 0) {
          cur_modes[chosen_move.task] = chosen_move.new_mode;
        }
        const int tenure =
            base_tenure + absl::Uniform<int>(rng, 0, base_tenure / 2 + 1);
        if (chosen_move.set_tabu_1 != 0) {
          tabu_until[chosen_move.set_tabu_1] = iter + tenure;
        }
        if (chosen_move.set_tabu_2 != 0) {
          tabu_until[chosen_move.set_tabu_2] = iter + tenure;
        }

        if (committed_obj < best_dag_obj ||
            committed_obj + dag_obj_offset < best_incumbent_.inner_objective) {
          int64_t verified_obj = kint64max;
          if (VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                              stats_.engine_name, callbacks, &verified_obj)) {
            best_dag_obj = dag.objective();
            no_improve = 0;
            regime = 0;
          } else {
            ++no_improve;
          }
        } else {
          ++no_improve;
        }
      } else {
        ++no_improve;
      }
    } else {
      ++no_improve;
    }

    // --- Adaptive Diversification: GLS -> Path Relinking -> Multi-Move Kick
    // ---
    if (no_improve > 0 && no_improve % 45 == 0) {
      // GLS: penalize critical disjunctive arcs to escape plateaus.
      regime = 1;
      for (int m = 0; m < num_m; ++m) {
        for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
          const int ns = dag.slot_next(s);
          if (ns < 0) break;
          const int u = dag.slot_node(s);
          const int v = dag.slot_node(ns);
          if (is_crit[u] && is_crit[v] &&
              dag.start(u) + dag.dur(u) + dag.SetupTime(s, ns) >=
                  dag.start(v)) {
            ++gls_penalty[MakeTabuKey(m, u, v)];
          }
        }
      }
      if (gls_penalty.size() > 4096) gls_penalty.clear();
    }

    if (no_improve > 0 && no_improve % 150 == 0 && elite_pool_.size() >= 2) {
      // Disjunctive Path Relinking (Peng et al. 2015) toward an elite solution:
      // relinks BOTH differing modes (FJSP) AND differing machine adjacencies
      // (single-mode JSSP/SDST/OpenShop).
      ++stats_.path_relinks;
      const int pool_sz = static_cast<int>(elite_pool_.size());
      const int e_idx =
          ctx.is_wt_mode
              ? (absl::Bernoulli(rng, 0.5)
                     ? 0
                     : absl::Uniform<int>(rng, 0, std::max(1, pool_sz / 2)))
              : absl::Uniform<int>(rng, 0, pool_sz);
      // Copy: `VerifyAndRecord()` below may reallocate `elite_pool_`.
      const EliteEntry target = elite_pool_[e_idx];
      int relink_steps = 0;
      if (index_.has_multi_mode()) {
        for (int t = 0; t < n && relink_steps < 25; ++t) {
          if (cur_modes[t] != target.modes[t] &&
              index_.tasks()[t].modes.size() > 1) {
            const int alt_m = target.modes[t];
            if (has_mode_conflict(t, alt_m)) continue;
            const auto& new_slots = ctx.task_mode_slots[t][alt_m];
            if (new_slots.size() == 1 && !dag.slot_in_seq(new_slots[0])) {
              const TaskMode& tm = index_.tasks()[t].modes[alt_m];
              const int64_t q_job = job_tails.empty() ? 0 : job_tails[t];
              const BestMachineInsertion ins = dag.FindBestMachineInsertion(
                  new_slots[0], tm.duration, tm.est, dag.ComputeJobHead(t),
                  q_job, tails);
              if (ins.found) {
                DagPatch patch;
                for (const int old_s : ctx.task_mode_slots[t][cur_modes[t]]) {
                  if (dag.slot_in_seq(old_s)) patch.AddRemove(old_s);
                }
                patch.AddNodeEdit({.node = t,
                                   .active = true,
                                   .dur = tm.duration,
                                   .est = tm.est,
                                   .lst = std::min(tm.lst, kDagMaxSafeTime),
                                   .fixed_cost = tm.fixed_cost});
                patch.AddInsert(new_slots[0], ins.after_slot);
                if (dag.CommitPatch(patch)) {
                  cur_modes[t] = alt_m;
                  ++relink_steps;
                  if (dag.objective() < best_dag_obj) {
                    if (VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                                        "PathRelinking", callbacks)) {
                      best_dag_obj = dag.objective();
                      no_improve = 0;
                    }
                  }
                }
              }
            }
          }
        }
      } else if (ctx.is_wt_mode) {
        // Best-move WT Disjunctive Path Relinking: at each step, evaluate
        // inverted adjacent machine pairs `(u -> v)` across all machines and
        // commit the lowest-objective feasible swap so the trajectory stays in
        // low-tardiness valleys.
        for (int step = 0; step < 20; ++step) {
          if (time_limit != nullptr && time_limit->LimitReached()) break;
          int best_s = -1;
          int best_ns = -1;
          int64_t best_pr_obj = kint64max;
          int ties = 0;
          int evals = 0;
          const int m0 = absl::Uniform<int>(rng, 0, num_m);
          for (int mi = 0; mi < num_m && evals < 64; ++mi) {
            const int m = (m0 + mi) % num_m;
            for (int s = dag.machine_head(m); s >= 0 && evals < 64;
                 s = dag.slot_next(s)) {
              const int ns = dag.slot_next(s);
              if (ns < 0) break;
              const int u = dag.slot_node(s);
              const int v = dag.slot_node(ns);
              if (target.starts[v] >= target.starts[u] ||
                  ctx.StaticReaches(u, v)) {
                continue;
              }
              DagPatch swap_p;
              if (!dag.MakeSwapPatch(s, ns, &swap_p)) continue;
              ++evals;
              const DagTrialResult tr = dag.EvaluatePatch(swap_p);
              if (!tr.feasible || tr.objective > best_pr_obj) continue;
              if (tr.objective < best_pr_obj) {
                best_pr_obj = tr.objective;
                best_s = s;
                best_ns = ns;
                ties = 1;
              } else if (absl::Uniform<int>(rng, 0, ++ties) == 0) {
                best_s = s;
                best_ns = ns;
              }
            }
          }
          if (best_s < 0) break;
          DagPatch commit_p;
          if (!dag.MakeSwapPatch(best_s, best_ns, &commit_p) ||
              !dag.CommitPatch(commit_p)) {
            break;
          }
          if (dag.objective() < best_dag_obj) {
            if (VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                                "PathRelinking", callbacks)) {
              best_dag_obj = dag.objective();
              no_improve = 0;
            }
          }
        }
      } else {
        // Single-mode Disjunctive Path Relinking: step-wise reverse adjacent
        // machine pairs `(u -> v)` that appear inverted (`target.starts[v] <
        // target.starts[u]`) in the guiding elite solution.
        for (int m = 0; m < num_m && relink_steps < 20; ++m) {
          for (int s = dag.machine_head(m); s >= 0 && relink_steps < 20;) {
            const int ns = dag.slot_next(s);
            if (ns < 0) break;
            const int u = dag.slot_node(s);
            const int v = dag.slot_node(ns);
            if (target.starts[v] < target.starts[u] &&
                !ctx.StaticReaches(u, v)) {
              DagPatch swap_p;
              if (dag.MakeSwapPatch(s, ns, &swap_p) &&
                  dag.CommitPatch(swap_p)) {
                ++relink_steps;
                if (dag.objective() < best_dag_obj) {
                  if (VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                                      "PathRelinking", callbacks)) {
                    best_dag_obj = dag.objective();
                    no_improve = 0;
                  }
                }
                s = dag.slot_next(s);  // `s` moved past `ns`.
                continue;
              }
            }
            s = ns;
          }
        }
      }
    }

    if (no_improve > 0 && no_improve % 400 == 0) {
      // Critical-Path Perturbation Kick: reload an elite (preferring best 50%
      // of the time) and reverse 3-6 critical-block arcs directly so we jump
      // cleanly into a genuinely new critical basin (`swv12`, `cscmax`, OSSP).
      ++stats_.restarts_or_kicks;
      regime = 2;
      const int e_pick =
          (elite_pool_.size() == 1 || absl::Bernoulli(rng, 0.5))
              ? 0
              : absl::Uniform<int>(rng, 0,
                                   static_cast<int>(elite_pool_.size()));
      // Copy: `VerifyAndRecord()` below may reallocate `elite_pool_`.
      const EliteEntry seed_e = elite_pool_[e_pick];
      cur_modes = seed_e.modes;
      cur_active = seed_e.active;
      bool installed = InstallStateIntoDag(index_, seed_e.starts, cur_modes,
                                           cur_active, &ctx);
      // WT kicks cycle through job ruin-and-recreate, job promotion /
      // sacrifice, and critical arc swaps.
      const int64_t wt_kick_kind =
          installed && ctx.is_wt_mode ? ++num_wt_kicks % 3 : -1;
      if (wt_kick_kind == 1) {
        // `PromoteOrSacrificeJob()` does not touch the DAG; only a failed
        // install of its schedule requires reinstalling the seed.
        std::vector<int64_t> new_starts;
        if (PromoteOrSacrificeJob(index_, cur_modes, cur_active, rng, &ctx,
                                  &new_starts)) {
          if (InstallStateIntoDag(index_, new_starts, cur_modes, cur_active,
                                  &ctx)) {
            installed = false;  // Kicked: skip the swap kicks below.
            tabu_until.clear();
            if (dag.objective() < best_dag_obj &&
                VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                                "WtJobPromotion", callbacks)) {
              best_dag_obj = dag.objective();
              no_improve = 0;
            }
          } else {
            installed = InstallStateIntoDag(index_, seed_e.starts, cur_modes,
                                            cur_active, &ctx);
          }
        }
      }
      if (wt_kick_kind == 0) {
        if (RuinAndRecreateTardyJobs(index_, cur_modes, rng, &ctx)) {
          installed = false;  // Kicked: skip the swap kicks below.
          tabu_until.clear();
          if (dag.objective() < best_dag_obj &&
              VerifyAndRecord(dag.starts(), cur_modes, cur_active,
                              "WtJobRuinRecreate", callbacks)) {
            best_dag_obj = dag.objective();
            no_improve = 0;
          }
        } else {
          installed = InstallStateIntoDag(index_, seed_e.starts, cur_modes,
                                          cur_active, &ctx);
        }
      }
      if (installed) {
        // Recompute critical nodes on the reloaded elite so kicks target the
        // actual critical blocks (not irrelevant off-critical pairs).
        dag.ComputeTailsAndCritical(&tails, &is_crit, nullptr, &topo);
        std::vector<std::pair<int, int>> crit_pairs;
        for (int m = 0; m < num_m; ++m) {
          for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
            const int ns = dag.slot_next(s);
            if (ns < 0) break;
            const int u = dag.slot_node(s);
            const int v = dag.slot_node(ns);
            if (is_crit[u] && is_crit[v] && !ctx.StaticReaches(u, v) &&
                dag.start(u) + dag.dur(u) + dag.SetupTime(s, ns) >=
                    dag.start(v)) {
              crit_pairs.push_back({s, ns});
            }
          }
        }
        std::shuffle(crit_pairs.begin(), crit_pairs.end(), rng);
        const int target_kicks = absl::Uniform<int>(rng, 3, 7);
        int applied = 0;
        for (const auto& [s1, s2] : crit_pairs) {
          if (applied >= target_kicks) break;
          if (dag.slot_next(s1) != s2) continue;
          DagPatch kick;
          if (dag.MakeSwapPatch(s1, s2, &kick) && dag.CommitPatch(kick)) {
            ++applied;
          }
        }
        // Fallback random kicks if critical pairs were scarce (e.g. WT-JSSP).
        for (int k = applied; k < target_kicks; ++k) {
          const int m = absl::Uniform<int>(rng, 0, num_m);
          seq_buf.clear();
          for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
            seq_buf.push_back(s);
          }
          if (seq_buf.size() < 2) continue;
          const int p =
              absl::Uniform<int>(rng, 0, static_cast<int>(seq_buf.size()) - 1);
          DagPatch kick;
          if (dag.MakeSwapPatch(seq_buf[p], seq_buf[p + 1], &kick)) {
            dag.CommitPatch(kick);
          }
        }
        tabu_until.clear();
      }
      if (no_improve >= 2000) {
        gls_penalty.clear();
        no_improve = 0;
      }
    }
  }
}

// ============================================================================
// Engine A-FJSP: Master-Apprentice Evolutionary Algorithm (Ding et al.,
//                AAAI 2019) for Pure Makespan Flexible Job Shop Scheduling
// ============================================================================
void SchedulingLocalSearchEngine::RunMaeFjspSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  if (!has_incumbent_) return;
  const int n = index_.num_tasks();
  const int num_m = index_.num_machines();
  if (n <= 1 || num_m == 0) return;

  // Lazily build and persist `MaeFjspState` so chunked `interleave_search`
  // calls resume across S1/S2 bursts, Path Relinking, and MAE cycles.
  if (mae_state_ == nullptr) {
    mae_state_ = std::make_unique<MaeFjspState>();
    BuildDisjunctiveDagContext(index_, &mae_state_->ctx);
    mae_state_->mach_tabu_base.assign(num_m, 0);
    mae_state_->mach_tabu_stride.assign(num_m, 0);
    size_t total_tabu_cells = 0;
    for (int m = 0; m < num_m; ++m) {
      const int sz =
          static_cast<int>(mae_state_->ctx.dag.MachineAllSlots(m).size());
      mae_state_->mach_tabu_base[m] = total_tabu_cells;
      mae_state_->mach_tabu_stride[m] = sz;
      total_tabu_cells += static_cast<size_t>(sz) * sz;
    }
    mae_state_->use_flat_tabu = (total_tabu_cells <= 2000000);
    if (mae_state_->use_flat_tabu) {
      mae_state_->mach_tabu.assign(total_tabu_cells, 0);
    }
    mae_state_->max_modes = 1;
    for (int t = 0; t < n; ++t) {
      mae_state_->max_modes =
          std::max(mae_state_->max_modes,
                   static_cast<int>(index_.tasks()[t].modes.size()));
    }
    mae_state_->mode_tabu.assign(static_cast<size_t>(n) * mae_state_->max_modes,
                                 0);
  }
  MaeFjspState& st = *mae_state_;
  DisjunctiveDagContext& ctx = st.ctx;
  IncrementalTemporalDag& dag = ctx.dag;

  std::vector<int> cur_modes = best_incumbent_.task_modes;
  const std::vector<uint8_t> cur_active = best_incumbent_.task_active;
  if (!InstallStateIntoDag(index_, best_incumbent_.task_starts, cur_modes,
                           cur_active, &ctx)) {
    return;
  }

  const int64_t dag_obj_offset =
      best_incumbent_.inner_objective - dag.objective();
  int64_t best_dag_obj = dag.objective();
  int64_t best_dag_mk = dag.makespan();
  const int64_t iter_end = (options_.max_iterations > 0)
                               ? (stats_.iterations + options_.max_iterations)
                               : kint64max;
  const bool need_residual_check = !index_.is_pure();

  // Checks full CP-SAT feasibility for semi-pure models so infeasible schedules
  // never overwrite `burst_best`, `best_mid`, or `aspiration_target`.
  std::vector<int64_t> check_sol_buf;
  auto is_current_schedule_feasible = [&]() -> bool {
    if (!need_residual_check) return true;
    if (!index_.WriteSolution(dag.starts(), cur_modes, cur_active,
                              base_solution_, &check_sol_buf)) {
      return false;
    }
    return SolutionIsFeasible(index_.model(), check_sol_buf);
  };

  auto extract_individual = [&](absl::Span<const int> modes,
                                FjspIndividual* out) {
    out->modes.assign(modes.begin(), modes.end());
    out->mach_seqs.assign(num_m, {});
    out->task_mach.assign(n, -1);
    out->task_pos.assign(n, 0);
    for (int m = 0; m < num_m; ++m) {
      int pos = 0;
      for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
        out->mach_seqs[m].push_back(s);
        const int u = dag.slot_node(s);
        out->task_mach[u] = m;
        out->task_pos[u] = pos++;
      }
    }
    out->starts.assign(dag.starts().begin(), dag.starts().end());
    out->makespan = dag.makespan();
  };

  std::vector<DagNodeSpec> reset_nodes(n);
  auto install_individual = [&](const FjspIndividual& ind,
                                std::vector<int>* modes_out) -> bool {
    for (int t = 0; t < n; ++t) {
      const TaskMode& tm = index_.tasks()[t].modes[ind.modes[t]];
      reset_nodes[t].est = tm.est;
      reset_nodes[t].lst = std::min(tm.lst, kDagMaxSafeTime);
      reset_nodes[t].dur = tm.duration;
      reset_nodes[t].active = (cur_active[t] != 0);
      reset_nodes[t].start_cost = 0;
      reset_nodes[t].fixed_cost = 0;
    }
    if (!dag.ResetState(reset_nodes, ind.mach_seqs)) return false;
    *modes_out = ind.modes;
    return true;
  };

  // Unified FJSP position-based operation distance (Ding et al., AAAI 2019,
  // Figs. 2-3) using 1-based machine ranks so different-machine distance is
  // strictly positive (>= 2) and symmetric between machine front and back.
  auto op_distance = [](int m_a, int pos_a, int len_a, int m_b, int pos_b,
                        int len_b) -> int {
    if (m_a < 0 && m_b < 0) return 0;
    if (m_a < 0 || m_b < 0) return 1;
    if (m_a == m_b) return std::abs(pos_a - pos_b);
    const int path1 = (pos_a + 1) + (pos_b + 1);
    const int path2 = (len_a - pos_a) + (len_b - pos_b);
    return std::min(path1, path2);
  };

  // MAE similarity collapse guard: two solutions are considered close when
  // fewer than 10% of operations differ in machine assignment or machine rank.
  auto are_close = [&](const FjspIndividual& a,
                       const FjspIndividual& b) -> bool {
    int diff = 0;
    for (int t = 0; t < n; ++t) {
      if (a.task_mach[t] != b.task_mach[t] || a.task_pos[t] != b.task_pos[t]) {
        ++diff;
      }
    }
    return diff * 10 < n;
  };

  // Precompute static in-degrees for O(N + E) randomized topological `Init()`.
  std::vector<int> base_in_deg(n, 0);
  for (int u = 0; u < n; ++u) {
    base_in_deg[u] = static_cast<int>(ctx.job_preds[u].size());
  }
  std::vector<int> in_deg(n, 0);
  std::vector<int> ready_ops;
  ready_ops.reserve(n);

  auto generate_random_individual = [&](FjspIndividual* out) -> bool {
    const bool bias_fast = absl::Bernoulli(rng, 0.5);
    std::vector<int> rand_modes(n, 0);
    for (int t = 0; t < n; ++t) {
      const auto& tmodes = index_.tasks()[t].modes;
      const int k = static_cast<int>(tmodes.size());
      if (k <= 1) {
        rand_modes[t] = 0;
        continue;
      }
      if (!bias_fast) {
        rand_modes[t] = absl::Uniform<int>(rng, 0, k);
      } else {
        // Pick the best of 2 random modes by duration to keep random starts
        // diverse without pathological slow-machine assignments.
        const int m1 = absl::Uniform<int>(rng, 0, k);
        const int m2 = absl::Uniform<int>(rng, 0, k);
        rand_modes[t] = (tmodes[m1].duration <= tmodes[m2].duration) ? m1 : m2;
      }
      // Re-draw (bounded) if the shared bounds ban the chosen mode.
      for (int tries = 0; tries < 2 * k && IsModeBanned(t, rand_modes[t]);
           ++tries) {
        rand_modes[t] = absl::Uniform<int>(rng, 0, k);
      }
    }
    in_deg = base_in_deg;
    ready_ops.clear();
    for (int u = 0; u < n; ++u) {
      if (in_deg[u] == 0) ready_ops.push_back(u);
    }
    std::vector<std::vector<int>> mach_seqs(num_m);
    for (int t = 0; t < n; ++t) {
      const TaskMode& tm = index_.tasks()[t].modes[rand_modes[t]];
      reset_nodes[t].est = tm.est;
      reset_nodes[t].lst = std::min(tm.lst, kDagMaxSafeTime);
      reset_nodes[t].dur = tm.duration;
      reset_nodes[t].active = (cur_active[t] != 0);
      reset_nodes[t].start_cost = 0;
      reset_nodes[t].fixed_cost = 0;
    }
    int visited = 0;
    while (!ready_ops.empty()) {
      const int pick =
          absl::Uniform<int>(rng, 0, static_cast<int>(ready_ops.size()));
      const int u = ready_ops[pick];
      ready_ops[pick] = ready_ops.back();
      ready_ops.pop_back();
      ++visited;
      const auto& slots = ctx.task_mode_slots[u][rand_modes[u]];
      if (slots.size() == 1) {
        mach_seqs[dag.slot_machine(slots[0])].push_back(slots[0]);
      }
      for (const int v : ctx.job_succs[u]) {
        if (--in_deg[v] == 0) ready_ops.push_back(v);
      }
    }
    if (visited == n && dag.ResetState(reset_nodes, mach_seqs)) {
      extract_individual(rand_modes, out);
      return true;
    }
    // Fallback under tight deadlines: reload incumbent and apply random
    // feasible mode/sequence perturbations.
    if (!InstallStateIntoDag(index_, best_incumbent_.task_starts,
                             best_incumbent_.task_modes, cur_active, &ctx)) {
      return false;
    }
    std::vector<int> modes = best_incumbent_.task_modes;
    DagPatch kick;
    for (int k = 0; k < 12; ++k) {
      const int m = absl::Uniform<int>(rng, 0, num_m);
      const int h = dag.machine_head(m);
      if (h < 0 || dag.slot_next(h) < 0) continue;
      int s = h;
      const int steps = absl::Uniform<int>(rng, 0, 8);
      for (int st = 0; st < steps && dag.slot_next(s) >= 0; ++st) {
        s = dag.slot_next(s);
      }
      const int ns = dag.slot_next(s);
      if (ns >= 0 && !ctx.StaticReaches(dag.slot_node(s), dag.slot_node(ns)) &&
          dag.MakeSwapPatch(s, ns, &kick)) {
        dag.CommitPatch(kick);
      }
    }
    extract_individual(modes, out);
    return true;
  };

  // Reference persisted flat Tabu tables from `MaeFjspState`.
  const auto& mach_tabu_base = st.mach_tabu_base;
  const auto& mach_tabu_stride = st.mach_tabu_stride;
  const bool use_flat_tabu = st.use_flat_tabu;
  auto& mach_tabu = st.mach_tabu;
  auto& tabu_fallback = st.tabu_fallback;
  const int max_modes = st.max_modes;
  auto& mode_tabu = st.mode_tabu;
  int64_t& tabu_clock = st.tabu_clock;

  // Reusable scratch buffers (zero heap allocation inside hot TS/PR loops).
  std::vector<int64_t> tails(n, 0);
  std::vector<int64_t> job_heads(n, 0);
  std::vector<int64_t> job_tails(n, 0);
  std::vector<int> task_slot(n, -1);
  std::vector<int> task_mach(n, -1);
  std::vector<int> task_local(n, -1);
  std::vector<int> crit_path;
  crit_path.reserve(n);
  std::vector<int64_t> crit_stamp(n, 0);
  int64_t crit_epoch = 0;

  struct CritBlock {
    int start_idx;
    int end_idx;
    int machine;
  };
  std::vector<CritBlock> blocks;
  blocks.reserve(n);

  struct FjspMove {
    bool is_mode_move = false;
    int task = -1;
    int alt_mode = -1;
    int slot = -1;
    int after_slot = -1;
    int set_mach = -1;
    int set_local_a = -1;
    int set_local_b = -1;
    int set_node_a = -1;
    int set_node_b = -1;
  };

  auto sync_task_slot_maps = [&](absl::Span<const int> modes) {
    for (int t = 0; t < n; ++t) {
      const auto& slots = ctx.task_mode_slots[t][modes[t]];
      if (slots.size() == 1) {
        const int s = slots[0];
        task_slot[t] = s;
        task_mach[t] = dag.slot_machine(s);
        task_local[t] = dag.slot_local_idx(s);
      } else {
        task_slot[t] = -1;
        task_mach[t] = -1;
        task_local[t] = -1;
      }
    }
  };

  auto is_arc_tabu = [&](int m, int la, int lb, int na, int nb,
                         int64_t now) -> bool {
    if (m < 0 || la < 0 || lb < 0) return false;
    if (use_flat_tabu) {
      return mach_tabu[mach_tabu_base[m] +
                       static_cast<size_t>(la) * mach_tabu_stride[m] + lb] >
             now;
    }
    const auto it = tabu_fallback.find(MakeTabuKey(m, na, nb));
    return it != tabu_fallback.end() && it->second > now;
  };
  auto set_arc_tabu = [&](int m, int la, int lb, int na, int nb,
                          int64_t expiry) {
    if (m < 0 || la < 0 || lb < 0) return;
    if (use_flat_tabu) {
      mach_tabu[mach_tabu_base[m] +
                static_cast<size_t>(la) * mach_tabu_stride[m] + lb] = expiry;
    } else {
      tabu_fallback[MakeTabuKey(m, na, nb)] = expiry;
    }
  };
  auto is_mode_tabu = [&](int u, int mode, int64_t now) -> bool {
    return mode_tabu[static_cast<size_t>(u) * max_modes + mode] > now;
  };
  auto set_mode_tabu = [&](int u, int mode, int64_t expiry) {
    mode_tabu[static_cast<size_t>(u) * max_modes + mode] = expiry;
  };

  bool external_improved = false;
  FjspIndividual external_ind;
  DagPatch work_patch;

  // --- Fast N6/N7/N8 + Mastrolilli-Gambardella NA Tabu Search Burst ---
  // Evaluates ALL critical-path same-machine shifts (N^pi) and machine
  // reassignments (N^k) with O(k)/O(log n_m) BV/MG lower bounds and commits
  // ONE winning move per iteration. Returns the best schedule seen in burst.
  auto run_tabu_burst = [&](const FjspIndividual& start_ind,
                            int max_burst_iters,
                            int max_no_improve_burst) -> FjspIndividual {
    FjspIndividual burst_best = start_ind;
    if (!install_individual(start_ind, &cur_modes)) return burst_best;
    sync_task_slot_maps(cur_modes);
    if (!use_flat_tabu) tabu_fallback.clear();
    tabu_clock += 128;

    int no_improve_burst = 0;
    for (int b_iter = 0;
         b_iter < max_burst_iters && no_improve_burst < max_no_improve_burst &&
         stats_.iterations < iter_end;
         ++b_iter) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;

      if (stats_.iterations > 0 &&
          stats_.iterations % options_.sync_interval == 0) {
        if (callbacks.on_progress) callbacks.on_progress(stats_);
        PullSharedBounds(callbacks);
        if (callbacks.pull_external_incumbent) {
          std::vector<int64_t> ext_sol;
          int64_t ext_obj = kint64max;
          if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
              ext_obj < best_incumbent_.inner_objective) {
            if (ImportSolution(ext_sol, "external_sync")) {
              std::vector<int> ext_modes = best_incumbent_.task_modes;
              if (InstallStateIntoDag(index_, best_incumbent_.task_starts,
                                      ext_modes, cur_active, &ctx)) {
                best_dag_obj = dag.objective();
                best_dag_mk = dag.makespan();
                extract_individual(ext_modes, &external_ind);
                external_improved = true;
                cur_modes = std::move(ext_modes);
                sync_task_slot_maps(cur_modes);
                burst_best = external_ind;
                no_improve_burst = 0;
                if (!use_flat_tabu) tabu_fallback.clear();
                tabu_clock += 128;
              }
            }
          }
        }
      }

      DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
      ++stats_.iterations;
      if (callbacks.on_progress &&
          stats_.iterations % options_.sync_interval == 0) {
        callbacks.on_progress(stats_);
      }
      ++tabu_clock;
      const int64_t now = tabu_clock;

      dag.ComputeTailsAndCritical(&tails, /*is_crit_out=*/nullptr, &job_tails,
                                  /*topo_out=*/nullptr);
      dag.ComputeJobHeads(&job_heads);

      // Extract ONE random critical path via support-tree parents.
      const int64_t cur_mk = dag.makespan();
      int sink = -1;
      int sink_ties = 0;
      for (int t = 0; t < n; ++t) {
        if (dag.is_active(t) && dag.end(t) >= cur_mk) {
          ++sink_ties;
          if (absl::Uniform<int>(rng, 0, sink_ties) == 0) sink = t;
        }
      }
      ++crit_epoch;
      crit_path.clear();
      if (sink >= 0) {
        int cur = sink;
        int guard = 0;
        while (cur >= 0 && crit_stamp[cur] != crit_epoch && guard < n) {
          crit_stamp[cur] = crit_epoch;
          crit_path.push_back(cur);
          ++guard;
          cur = dag.parent(cur);
        }
        std::reverse(crit_path.begin(), crit_path.end());
      }
      const int crit_count = static_cast<int>(crit_path.size());
      if (crit_count <= 1) {
        ++no_improve_burst;
        continue;
      }

      // Partition `crit_path` into maximal contiguous same-machine blocks.
      // Check `slot_next` adjacency so two ops of the same job sharing a
      // machine are never merged across intervening machine slots.
      blocks.clear();
      int b_start = 0;
      while (b_start < crit_count) {
        const int u0 = crit_path[b_start];
        const int bm = task_mach[u0];
        if (bm < 0) {
          ++b_start;
          continue;
        }
        int b_end = b_start;
        while (b_end + 1 < crit_count &&
               task_mach[crit_path[b_end + 1]] == bm &&
               dag.slot_next(task_slot[crit_path[b_end]]) ==
                   task_slot[crit_path[b_end + 1]]) {
          ++b_end;
        }
        blocks.push_back({b_start, b_end, bm});
        b_start = b_end + 1;
      }
      const int num_blocks = static_cast<int>(blocks.size());

      const bool has_topo = dag.has_topo_ord();
      auto is_invalid_forward = [&](int u, int target_node) -> bool {
        if (ctx.StaticReaches(u, target_node)) return true;
        const int mu = task_mach[u];
        for (const int js : ctx.job_succs[u]) {
          if (task_mach[js] == mu &&
              (has_topo ? (dag.ord(js) <= dag.ord(target_node))
                        : (dag.start(js) <= dag.start(target_node)))) {
            return true;
          }
        }
        return false;
      };
      auto is_certified_acyclic_forward = [&](int u, int target_node) -> bool {
        const int64_t t_rem = dag.dur(target_node) + tails[target_node];
        for (const int js : ctx.job_succs[u]) {
          if (t_rem <= tails[js]) return false;
        }
        return true;
      };
      auto is_invalid_backward = [&](int u, int target_node) -> bool {
        if (ctx.StaticReaches(target_node, u)) return true;
        const int mu = task_mach[u];
        for (const int jp : ctx.job_preds[u]) {
          if (task_mach[jp] == mu &&
              (has_topo ? (dag.ord(jp) >= dag.ord(target_node))
                        : (dag.start(jp) >= dag.start(target_node)))) {
            return true;
          }
        }
        return false;
      };
      auto is_certified_acyclic_backward = [&](int u, int target_node) -> bool {
        const int64_t t_end = dag.end(target_node);
        for (const int jp : ctx.job_preds[u]) {
          if (t_end <= dag.end(jp)) return false;
        }
        return true;
      };

      FjspMove best_move;
      int64_t best_est = kint64max;
      int best_ties = 0;

      FjspMove best_tabu_move;
      int64_t best_tabu_est = kint64max;
      int best_tabu_ties = 0;

      const int64_t aspiration_target =
          std::min(best_dag_mk, burst_best.makespan);

      auto record_candidate = [&](const FjspMove& mv, int64_t est,
                                  bool is_tabu) {
        if (!is_tabu || est < aspiration_target) {
          if (est < best_est) {
            best_est = est;
            best_move = mv;
            best_ties = 1;
          } else if (est == best_est) {
            ++best_ties;
            if (absl::Uniform<int>(rng, 0, best_ties) == 0) best_move = mv;
          }
        } else {
          if (est < best_tabu_est) {
            best_tabu_est = est;
            best_tabu_move = mv;
            best_tabu_ties = 1;
          } else if (est == best_tabu_est) {
            ++best_tabu_ties;
            if (absl::Uniform<int>(rng, 0, best_tabu_ties) == 0) {
              best_tabu_move = mv;
            }
          }
        }
      };

      auto consider_shift = [&](int u, int target_node, bool is_forward) {
        const int slot_u = task_slot[u];
        const int target_slot = task_slot[target_node];
        if (slot_u < 0 || target_slot < 0 || slot_u == target_slot) return;
        const int after_slot =
            is_forward ? target_slot : dag.slot_prev(target_slot);
        if (after_slot == slot_u || after_slot == dag.slot_prev(slot_u)) return;

        const int m = task_mach[u];
        const int new_prev_s = after_slot;
        const int new_next_s =
            (after_slot >= 0) ? dag.slot_next(after_slot) : dag.machine_head(m);
        const int lu = task_local[u];
        const bool is_tabu = (new_prev_s >= 0 &&
                              is_arc_tabu(m, dag.slot_local_idx(new_prev_s), lu,
                                          dag.slot_node(new_prev_s), u, now)) ||
                             (new_next_s >= 0 &&
                              is_arc_tabu(m, lu, dag.slot_local_idx(new_next_s),
                                          u, dag.slot_node(new_next_s), now));
        const int64_t prune_threshold =
            is_tabu ? std::max(aspiration_target - 1, best_tabu_est) : best_est;

        const int64_t est = dag.EstimateMachineShiftMakespanFast(
            slot_u, after_slot, is_forward, job_heads, job_tails, tails,
            prune_threshold);
        if (est > prune_threshold) return;

        const bool certified =
            is_forward ? is_certified_acyclic_forward(u, target_node)
                       : is_certified_acyclic_backward(u, target_node);
        if (!certified) {
          if (!dag.MakeShiftPatch(slot_u, after_slot, &work_patch) ||
              !dag.EvaluatePatch(work_patch).feasible) {
            return;
          }
        }

        const int old_prev_s = dag.slot_prev(slot_u);
        const int old_next_s = dag.slot_next(slot_u);
        FjspMove mv;
        mv.is_mode_move = false;
        mv.task = u;
        mv.slot = slot_u;
        mv.after_slot = after_slot;
        mv.set_mach = m;
        if (!is_forward && old_prev_s >= 0) {
          mv.set_local_a = dag.slot_local_idx(old_prev_s);
          mv.set_local_b = lu;
          mv.set_node_a = dag.slot_node(old_prev_s);
          mv.set_node_b = u;
        } else if (is_forward && old_next_s >= 0) {
          mv.set_local_a = lu;
          mv.set_local_b = dag.slot_local_idx(old_next_s);
          mv.set_node_a = u;
          mv.set_node_b = dag.slot_node(old_next_s);
        } else if (old_prev_s >= 0) {
          mv.set_local_a = dag.slot_local_idx(old_prev_s);
          mv.set_local_b = lu;
          mv.set_node_a = dag.slot_node(old_prev_s);
          mv.set_node_b = u;
        } else if (old_next_s >= 0) {
          mv.set_local_a = lu;
          mv.set_local_b = dag.slot_local_idx(old_next_s);
          mv.set_node_a = u;
          mv.set_node_b = dag.slot_node(old_next_s);
        }
        record_candidate(mv, est, is_tabu);
      };

      // --- 1. Same-machine N6 / N7 / N8 shifts on critical blocks (N^pi) ---
      constexpr int kMaxFjspN8Steps = 12;
      for (int b = 1; b < num_blocks; ++b) {
        const int bs = blocks[b].start_idx;
        const int be = blocks[b].end_idx;
        const int first_op = crit_path[bs];
        for (int k = bs + 1; k <= be; ++k) {
          const int u = crit_path[k];
          if (!is_invalid_backward(u, first_op)) {
            consider_shift(u, first_op, /*is_forward=*/false);
          }
        }
        const int n7_hi = (b == num_blocks - 1) ? be : (be - 1);
        for (int k = bs + 2; k <= n7_hi; ++k) {
          const int tgt = crit_path[k];
          if (!is_invalid_forward(first_op, tgt)) {
            consider_shift(first_op, tgt, /*is_forward=*/true);
          }
        }
        int tgt_slot = dag.slot_prev(task_slot[first_op]);
        for (int step = 0; step < kMaxFjspN8Steps && tgt_slot >= 0; ++step) {
          const int tgt = dag.slot_node(tgt_slot);
          if (crit_stamp[tgt] == crit_epoch) break;
          bool any_valid = false;
          for (int k = bs; k <= be; ++k) {
            const int u = crit_path[k];
            if (!is_invalid_backward(u, tgt)) {
              consider_shift(u, tgt, /*is_forward=*/false);
              any_valid = true;
            }
          }
          if (!any_valid) break;
          tgt_slot = dag.slot_prev(tgt_slot);
        }
      }
      for (int b = 0; b < num_blocks - 1; ++b) {
        const int bs = blocks[b].start_idx;
        const int be = blocks[b].end_idx;
        const int last_op = crit_path[be];
        for (int k = bs; k < be; ++k) {
          const int u = crit_path[k];
          if (!is_invalid_forward(u, last_op)) {
            consider_shift(u, last_op, /*is_forward=*/true);
          }
        }
        const int n7_lo = (b == 0) ? bs : (bs + 1);
        for (int k = be - 2; k >= n7_lo; --k) {
          const int tgt = crit_path[k];
          if (!is_invalid_backward(last_op, tgt)) {
            consider_shift(last_op, tgt, /*is_forward=*/false);
          }
        }
        int tgt_slot = dag.slot_next(task_slot[last_op]);
        for (int step = 0; step < kMaxFjspN8Steps && tgt_slot >= 0; ++step) {
          const int tgt = dag.slot_node(tgt_slot);
          if (crit_stamp[tgt] == crit_epoch) break;
          bool any_valid = false;
          for (int k = bs; k <= be; ++k) {
            const int u = crit_path[k];
            if (!is_invalid_forward(u, tgt)) {
              consider_shift(u, tgt, /*is_forward=*/true);
              any_valid = true;
            }
          }
          if (!any_valid) break;
          tgt_slot = dag.slot_next(tgt_slot);
        }
      }

      // --- 2. Mastrolilli-Gambardella NA machine reassignments (N^k) ---
      for (const int u : crit_path) {
        const TaskPrimitive& task = index_.tasks()[u];
        const int num_modes = static_cast<int>(task.modes.size());
        if (num_modes <= 1) continue;
        const int cur_m = cur_modes[u];
        const int old_s = task_slot[u];
        int64_t old_gap_lb = 0;
        if (old_s >= 0) {
          const int old_prev_s = dag.slot_prev(old_s);
          const int old_next_s = dag.slot_next(old_s);
          if (old_prev_s >= 0 && old_next_s >= 0) {
            const int p = dag.slot_node(old_prev_s);
            const int q = dag.slot_node(old_next_s);
            old_gap_lb = dag.end(p) + dag.dur(q) + tails[q];
          }
        }
        const int64_t r_job = job_heads[u];
        const int64_t q_job = job_tails[u];
        for (int alt_m = 0; alt_m < num_modes; ++alt_m) {
          if (alt_m == cur_m) continue;
          if (IsModeBanned(u, alt_m)) continue;
          const auto& new_slots = ctx.task_mode_slots[u][alt_m];
          if (new_slots.size() != 1) continue;
          const int target_slot = new_slots[0];
          if (dag.slot_in_seq(target_slot) ||
              dag.slot_machine(target_slot) == task_mach[u]) {
            continue;
          }

          const bool is_tabu = is_mode_tabu(u, alt_m, now);
          const int64_t prune_threshold =
              is_tabu ? std::max(aspiration_target - 1, best_tabu_est)
                      : best_est;
          if (old_gap_lb > prune_threshold) continue;

          const TaskMode& tm = task.modes[alt_m];
          const BestMachineInsertion ins = dag.FindBestMachineInsertion(
              target_slot, tm.duration, tm.est, r_job, q_job, tails);
          if (!ins.found) continue;

          const int64_t est = std::max(ins.estimated_makespan, old_gap_lb);
          if (est > prune_threshold) continue;

          FjspMove mv;
          mv.is_mode_move = true;
          mv.task = u;
          mv.alt_mode = alt_m;
          mv.slot = target_slot;
          mv.after_slot = ins.after_slot;
          record_candidate(mv, est, is_tabu);
        }
      }

      // --- 3. Commit the single winning move ---
      auto try_commit_fjsp_move = [&](const FjspMove& mv) -> bool {
        if (mv.slot < 0) return false;
        ++stats_.moves_evaluated;
        if (!mv.is_mode_move) {
          if (!dag.MakeShiftPatch(mv.slot, mv.after_slot, &work_patch)) {
            return false;
          }
          return dag.CommitPatch(work_patch);
        }
        const int u = mv.task;
        const int old_mode = cur_modes[u];
        const TaskMode& tm = index_.tasks()[u].modes[mv.alt_mode];
        work_patch.Clear();
        if (task_slot[u] >= 0 && dag.slot_in_seq(task_slot[u])) {
          work_patch.AddRemove(task_slot[u]);
        }
        work_patch.AddNodeEdit({.node = u,
                                .active = true,
                                .dur = tm.duration,
                                .est = tm.est,
                                .lst = std::min(tm.lst, kDagMaxSafeTime),
                                .fixed_cost = 0});
        work_patch.AddInsert(mv.slot, mv.after_slot);
        if (!dag.CommitPatch(work_patch)) return false;
        cur_modes[u] = mv.alt_mode;
        task_slot[u] = mv.slot;
        task_mach[u] = dag.slot_machine(mv.slot);
        task_local[u] = dag.slot_local_idx(mv.slot);
        // Set tabu for returning `u` to `old_mode`.
        const int base_tenure = std::clamp(10 + crit_count / 4, 10, 24);
        const int tenure =
            base_tenure + absl::Uniform<int>(rng, 0, base_tenure / 2 + 1);
        set_mode_tabu(u, old_mode, now + tenure);
        return true;
      };

      bool committed = false;
      FjspMove chosen;
      const FjspMove& primary = (best_ties > 0) ? best_move : best_tabu_move;
      if (try_commit_fjsp_move(primary)) {
        committed = true;
        chosen = primary;
      } else if (best_ties > 0 && best_tabu_ties > 0 &&
                 try_commit_fjsp_move(best_tabu_move)) {
        committed = true;
        chosen = best_tabu_move;
      }

      if (committed) {
        ++stats_.moves_accepted;
        if (!chosen.is_mode_move) {
          const int base_tenure = std::clamp(10 + crit_count / 4, 10, 24);
          const int tenure =
              base_tenure + absl::Uniform<int>(rng, 0, base_tenure / 2 + 1);
          set_arc_tabu(chosen.set_mach, chosen.set_local_a, chosen.set_local_b,
                       chosen.set_node_a, chosen.set_node_b, now + tenure);
        }
        const int64_t new_mk = dag.makespan();
        const int64_t new_obj = dag.objective();
        bool recorded_global = false;
        if (new_obj < best_dag_obj ||
            new_obj + dag_obj_offset < best_incumbent_.inner_objective) {
          int64_t verified_obj = kint64max;
          if (VerifyAndRecord(dag.starts(), cur_modes, cur_active, "MAE_FJSP",
                              callbacks, &verified_obj)) {
            best_dag_obj = dag.objective();
            best_dag_mk = dag.makespan();
            recorded_global = true;
          }
        }
        if (new_mk < burst_best.makespan &&
            (recorded_global || is_current_schedule_feasible())) {
          extract_individual(cur_modes, &burst_best);
          no_improve_burst = 0;
        } else if (recorded_global) {
          no_improve_burst = 0;
        } else {
          ++no_improve_burst;
        }
      } else {
        ++no_improve_burst;
      }
    }
    return burst_best;
  };

  // --- MAE Unified-Distance Non-Critical Feasible Path Relinking ---
  // Implements Ding et al. (AAAI 2019, Algorithm 2):
  //   - Evaluates differing operations (including non-critical ops) in
  //     N_g^k (reassignment to target machine) and N_g^pi (shift toward
  //     target rank on same machine) staying 100% feasible.
  //   - Ranks strictly distance-decreasing moves by `indexDis + indexObj`
  //     and chooses uniformly among top `gamma = 5`.
  //   - Stops when `d(S_c, S_g) <= 0.4 * d(S_i, S_g)` and returns the best
  //     schedule encountered in the mid-path window `(0.4, 0.6)`.
  std::vector<std::vector<int>> mach_slots(num_m);
  std::vector<int> cur_pos(n, 0);
  std::vector<int> diff_ops;
  diff_ops.reserve(n);

  struct PrCand {
    bool is_mode_move = false;
    int task = -1;
    int alt_mode = -1;
    int slot = -1;
    int after_slot = -1;
    int new_dist = 0;
    int64_t est_mk = kint64max;
  };
  std::vector<PrCand> pr_cands;
  pr_cands.reserve(64);
  std::vector<int> rank_idx;
  std::vector<int> idx_dis;
  std::vector<int> idx_obj;
  std::vector<uint32_t> tie_rand;

  auto run_mae_path_relinking =
      [&](const FjspIndividual& s_init,
          const FjspIndividual& s_guide) -> FjspIndividual {
    ++stats_.path_relinks;
    if (!install_individual(s_init, &cur_modes)) return s_init;
    sync_task_slot_maps(cur_modes);

    auto refresh_mach_positions = [&]() -> int {
      absl::c_fill(cur_pos, 0);
      for (int m = 0; m < num_m; ++m) {
        mach_slots[m].clear();
        int pos = 0;
        for (int s = dag.machine_head(m); s >= 0; s = dag.slot_next(s)) {
          mach_slots[m].push_back(s);
          cur_pos[dag.slot_node(s)] = pos++;
        }
      }
      int dist = 0;
      for (int t = 0; t < n; ++t) {
        const int mc = task_mach[t];
        const int mg = s_guide.task_mach[t];
        const int lc = (mc >= 0) ? static_cast<int>(mach_slots[mc].size()) : 0;
        const int lg =
            (mg >= 0) ? static_cast<int>(s_guide.mach_seqs[mg].size()) : 0;
        dist += op_distance(mc, cur_pos[t], lc, mg, s_guide.task_pos[t], lg);
      }
      return dist;
    };

    const int d_init = refresh_mach_positions();
    if (d_init <= 1) return s_init;
    int d_cur = d_init;
    const int stop_dist = static_cast<int>(0.4 * d_init);
    const int window_hi = static_cast<int>(0.6 * d_init);
    const int max_pr_steps = std::min(n, 200);
    constexpr int kMaxPrOpsPerStep = 64;
    constexpr int kGamma = 5;

    FjspIndividual best_mid;
    bool has_mid = false;

    for (int step = 0; step < max_pr_steps && d_cur > stop_dist &&
                       stats_.iterations < iter_end;
         ++step) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;
      DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
      ++stats_.iterations;
      if (callbacks.on_progress &&
          stats_.iterations % options_.sync_interval == 0) {
        callbacks.on_progress(stats_);
      }

      dag.ComputeTailsAndCritical(&tails, /*is_crit_out=*/nullptr, &job_tails,
                                  /*topo_out=*/nullptr);
      dag.ComputeJobHeads(&job_heads);

      diff_ops.clear();
      for (int t = 0; t < n; ++t) {
        if (cur_modes[t] != s_guide.modes[t] ||
            cur_pos[t] != s_guide.task_pos[t]) {
          diff_ops.push_back(t);
        }
      }
      if (diff_ops.empty()) break;
      const int num_sample =
          std::min<int>(static_cast<int>(diff_ops.size()), kMaxPrOpsPerStep);
      if (num_sample < static_cast<int>(diff_ops.size())) {
        for (int i = 0; i < num_sample; ++i) {
          const int j =
              absl::Uniform<int>(rng, i, static_cast<int>(diff_ops.size()));
          std::swap(diff_ops[i], diff_ops[j]);
        }
      }

      pr_cands.clear();
      const bool has_topo = dag.has_topo_ord();

      for (int di = 0; di < num_sample; ++di) {
        const int u = diff_ops[di];
        const int m_old = task_mach[u];
        const int pos_old = cur_pos[u];
        const int m_g = s_guide.task_mach[u];
        const int pos_g = s_guide.task_pos[u];
        if (m_old < 0 || m_g < 0) continue;

        if (cur_modes[u] != s_guide.modes[u] && m_old != m_g) {
          // Case 1 (N_g^k): Move `u` to its guiding mode/machine `m_g` at the
          // cycle-free position minimizing `d_u(S, S_g)` (clamping `pos_g` to
          // Mastrolilli-Gambardella's cycle-free window `[low, high]`).
          const int alt_m = s_guide.modes[u];
          const auto& new_slots = ctx.task_mode_slots[u][alt_m];
          if (new_slots.size() != 1) continue;
          const int target_slot = new_slots[0];
          if (dag.slot_in_seq(target_slot)) continue;

          const TaskMode& tm = index_.tasks()[u].modes[alt_m];
          const int64_t r_job = job_heads[u];
          const int64_t base_r = std::max(r_job, tm.est);
          const int64_t q_job = job_tails[u];
          const auto& g_seq = mach_slots[m_g];
          const int kg = static_cast<int>(g_seq.size());

          // Binary-search M&G cycle-free window `[low, high]` on `m_g` using
          // conjunctive `r_job` (not `tm.est`) so larger mode release dates
          // never push `low` past a job descendant.
          const bool zero_dur = (tm.duration == 0);
          int lo = 0;
          int hi = kg;
          while (lo < hi) {
            const int mid = lo + ((hi - lo) >> 1);
            const int v = dag.slot_node(g_seq[mid]);
            const int64_t rv = dag.end(v);
            if (zero_dur ? (rv < r_job) : (rv <= r_job)) {
              lo = mid + 1;
            } else {
              hi = mid;
            }
          }
          const int low = lo;
          lo = 0;
          hi = kg;
          while (lo < hi) {
            const int mid = lo + ((hi - lo) >> 1);
            const int v = dag.slot_node(g_seq[mid]);
            if (dag.dur(v) + tails[v] > q_job) {
              lo = mid + 1;
            } else {
              hi = mid;
            }
          }
          const int high = lo;
          const int j_best =
              std::clamp(pos_g, std::min(low, high), std::max(low, high));

          // Compute exact new total distance over `m_old` and `m_g`.
          const auto& old_seq = mach_slots[m_old];
          const int ko = static_cast<int>(old_seq.size());
          int old_part = 0;
          int new_part = 0;
          for (int p = 0; p < ko; ++p) {
            const int v = dag.slot_node(old_seq[p]);
            const int vg = s_guide.task_mach[v];
            const int vlg =
                (vg >= 0) ? static_cast<int>(s_guide.mach_seqs[vg].size()) : 0;
            old_part += op_distance(m_old, p, ko, vg, s_guide.task_pos[v], vlg);
            if (p != pos_old) {
              const int np = (p < pos_old) ? p : (p - 1);
              new_part +=
                  op_distance(m_old, np, ko - 1, vg, s_guide.task_pos[v], vlg);
            }
          }
          for (int p = 0; p < kg; ++p) {
            const int v = dag.slot_node(g_seq[p]);
            const int vg = s_guide.task_mach[v];
            const int vlg =
                (vg >= 0) ? static_cast<int>(s_guide.mach_seqs[vg].size()) : 0;
            old_part += op_distance(m_g, p, kg, vg, s_guide.task_pos[v], vlg);
            const int np = (p < j_best) ? p : (p + 1);
            new_part +=
                op_distance(m_g, np, kg + 1, vg, s_guide.task_pos[v], vlg);
          }
          // `u` itself lands on `m_g == s_guide.task_mach[u]` at rank `j_best`.
          new_part += std::abs(j_best - pos_g);

          const int new_dist = d_cur - old_part + new_part;
          if (new_dist >= d_cur) continue;

          // O(1) makespan estimate at `j_best` on `m_g` + old gap lower bound.
          int64_t head = base_r;
          if (j_best > 0) {
            head = std::max(head, dag.end(dag.slot_node(g_seq[j_best - 1])));
          }
          if (head > std::min(tm.lst, kDagMaxSafeTime)) continue;
          int64_t tail = q_job;
          if (j_best < kg) {
            const int v = dag.slot_node(g_seq[j_best]);
            tail = std::max(tail, dag.dur(v) + tails[v]);
          }
          int64_t est_mk = head + tm.duration + tail;
          if (pos_old > 0 && pos_old + 1 < ko) {
            const int p = dag.slot_node(old_seq[pos_old - 1]);
            const int q = dag.slot_node(old_seq[pos_old + 1]);
            est_mk = std::max(est_mk, dag.end(p) + dag.dur(q) + tails[q]);
          }
          pr_cands.push_back(
              {.is_mode_move = true,
               .task = u,
               .alt_mode = alt_m,
               .slot = target_slot,
               .after_slot = (j_best == 0) ? -1 : g_seq[j_best - 1],
               .new_dist = new_dist,
               .est_mk = est_mk});
        } else if (m_old == m_g && pos_old != pos_g) {
          // Case 2 (N_g^pi): Shift `u` on `m_old` as close as feasibly possible
          // to `pos_g` using Dell'Amico-Trubian acyclicity certification.
          const auto& m_seq = mach_slots[m_old];
          const int km = static_cast<int>(m_seq.size());
          const int target_p = std::clamp(pos_g, 0, km - 1);
          if (target_p == pos_old) continue;

          const bool is_forward = (target_p > pos_old);
          int j_best = pos_old;
          if (is_forward) {
            for (int p = pos_old + 1; p <= target_p; ++p) {
              const int w = dag.slot_node(m_seq[p]);
              if (ctx.StaticReaches(u, w)) break;
              bool blocked = false;
              const int64_t w_rem = dag.dur(w) + tails[w];
              for (const int js : ctx.job_succs[u]) {
                if ((task_mach[js] == m_old &&
                     (has_topo ? (dag.ord(js) <= dag.ord(w))
                               : (dag.start(js) <= dag.start(w)))) ||
                    w_rem <= tails[js]) {
                  blocked = true;
                  break;
                }
              }
              if (blocked) break;
              j_best = p;
            }
          } else {
            for (int p = pos_old - 1; p >= target_p; --p) {
              const int w = dag.slot_node(m_seq[p]);
              if (ctx.StaticReaches(w, u)) break;
              bool blocked = false;
              const int64_t w_end = dag.end(w);
              for (const int jp : ctx.job_preds[u]) {
                if ((task_mach[jp] == m_old &&
                     (has_topo ? (dag.ord(jp) >= dag.ord(w))
                               : (dag.start(jp) >= dag.start(w)))) ||
                    w_end <= dag.end(jp)) {
                  blocked = true;
                  break;
                }
              }
              if (blocked) break;
              j_best = p;
            }
          }
          if (j_best == pos_old) continue;

          // Compute exact distance delta over the shifted segment
          // `[lo_p..hi_p]`.
          const int lo_p = std::min(pos_old, j_best);
          const int hi_p = std::max(pos_old, j_best);
          int old_part = 0;
          int new_part = 0;
          for (int p = lo_p; p <= hi_p; ++p) {
            const int v = dag.slot_node(m_seq[p]);
            const int vg = s_guide.task_mach[v];
            const int vlg =
                (vg >= 0) ? static_cast<int>(s_guide.mach_seqs[vg].size()) : 0;
            old_part += op_distance(m_old, p, km, vg, s_guide.task_pos[v], vlg);
            int np = p;
            if (p == pos_old) {
              np = j_best;
            } else if (is_forward) {
              np = p - 1;
            } else {
              np = p + 1;
            }
            new_part +=
                op_distance(m_old, np, km, vg, s_guide.task_pos[v], vlg);
          }
          const int new_dist = d_cur - old_part + new_part;
          if (new_dist >= d_cur) continue;

          const int slot_u = m_seq[pos_old];
          const int after_slot = is_forward
                                     ? m_seq[j_best]
                                     : (j_best == 0 ? -1 : m_seq[j_best - 1]);
          const int64_t est_mk = dag.EstimateMachineShiftMakespanFast(
              slot_u, after_slot, is_forward, job_heads, job_tails, tails,
              kint64max / 2);
          if (est_mk >= kint64max / 2) continue;

          pr_cands.push_back({.is_mode_move = false,
                              .task = u,
                              .alt_mode = cur_modes[u],
                              .slot = slot_u,
                              .after_slot = after_slot,
                              .new_dist = new_dist,
                              .est_mk = est_mk});
        }
      }

      if (pr_cands.empty()) break;

      // Rank-sum selection: sort by `indexDis + indexObj` (random tie-break)
      // and pick uniformly from top `gamma = 5` (Algorithm 2, lines 21-27).
      const int nc = static_cast<int>(pr_cands.size());
      rank_idx.resize(nc);
      idx_dis.resize(nc);
      idx_obj.resize(nc);
      tie_rand.resize(nc);
      for (int i = 0; i < nc; ++i) {
        rank_idx[i] = i;
        tie_rand[i] = absl::Uniform<uint32_t>(rng);
      }
      absl::c_sort(rank_idx, [&](int a, int b) {
        return pr_cands[a].new_dist < pr_cands[b].new_dist;
      });
      for (int r = 0; r < nc; ++r) {
        idx_dis[rank_idx[r]] = (r > 0 && pr_cands[rank_idx[r]].new_dist ==
                                             pr_cands[rank_idx[r - 1]].new_dist)
                                   ? idx_dis[rank_idx[r - 1]]
                                   : r;
      }
      absl::c_sort(rank_idx, [&](int a, int b) {
        return pr_cands[a].est_mk < pr_cands[b].est_mk;
      });
      for (int r = 0; r < nc; ++r) {
        idx_obj[rank_idx[r]] = (r > 0 && pr_cands[rank_idx[r]].est_mk ==
                                             pr_cands[rank_idx[r - 1]].est_mk)
                                   ? idx_obj[rank_idx[r - 1]]
                                   : r;
      }
      absl::c_sort(rank_idx, [&](int a, int b) {
        const int sa = idx_dis[a] + idx_obj[a];
        const int sb = idx_dis[b] + idx_obj[b];
        if (sa != sb) return sa < sb;
        return tie_rand[a] < tie_rand[b];
      });

      const int pick_lim = std::min(kGamma, nc);
      const int start_pick = absl::Uniform<int>(rng, 0, pick_lim);
      bool committed = false;
      for (int offset = 0; offset < nc && !committed; ++offset) {
        const int rank_pos =
            (offset < pick_lim) ? ((start_pick + offset) % pick_lim) : offset;
        const PrCand& c = pr_cands[rank_idx[rank_pos]];
        ++stats_.moves_evaluated;
        if (c.is_mode_move) {
          const TaskMode& tm = index_.tasks()[c.task].modes[c.alt_mode];
          work_patch.Clear();
          if (task_slot[c.task] >= 0 && dag.slot_in_seq(task_slot[c.task])) {
            work_patch.AddRemove(task_slot[c.task]);
          }
          work_patch.AddNodeEdit({.node = c.task,
                                  .active = true,
                                  .dur = tm.duration,
                                  .est = tm.est,
                                  .lst = std::min(tm.lst, kDagMaxSafeTime),
                                  .fixed_cost = 0});
          work_patch.AddInsert(c.slot, c.after_slot);
          if (dag.CommitPatch(work_patch)) {
            cur_modes[c.task] = c.alt_mode;
            task_slot[c.task] = c.slot;
            task_mach[c.task] = dag.slot_machine(c.slot);
            task_local[c.task] = dag.slot_local_idx(c.slot);
            committed = true;
          }
        } else {
          if (dag.MakeShiftPatch(c.slot, c.after_slot, &work_patch) &&
              dag.CommitPatch(work_patch)) {
            committed = true;
          }
        }
      }
      if (!committed) break;
      ++stats_.moves_accepted;

      d_cur = refresh_mach_positions();
      const int64_t new_obj = dag.objective();
      bool recorded_pr = false;
      if (new_obj < best_dag_obj ||
          new_obj + dag_obj_offset < best_incumbent_.inner_objective) {
        int64_t verified_obj = kint64max;
        if (VerifyAndRecord(dag.starts(), cur_modes, cur_active, "MAE_PR",
                            callbacks, &verified_obj)) {
          best_dag_obj = dag.objective();
          best_dag_mk = dag.makespan();
          recorded_pr = true;
        }
      }
      if (d_cur < window_hi &&
          (!has_mid || dag.makespan() < best_mid.makespan) &&
          (recorded_pr || is_current_schedule_feasible())) {
        extract_individual(cur_modes, &best_mid);
        has_mid = true;
      }
    }

    if (has_mid) return best_mid;
    if (is_current_schedule_feasible()) {
      FjspIndividual fallback;
      extract_individual(cur_modes, &fallback);
      return fallback;
    }
    return s_init;
  };

  // --- MAE Outer Master-Apprentice Cycle (Algorithm 1, Fig. 1) ---
  // Persisted in `mae_state_` so chunked `interleave_search` calls seamlessly
  // progress through S1/S2 initialization, Path Relinking, and `p=10` cycles.
  constexpr int kMaxBurstIters = 10000;
  constexpr int kMaxNoImproveBurst = 1500;
  constexpr int kCycleLength = 10;

  if (!st.initialized) {
    extract_individual(cur_modes, &st.s1);
    bool s2_ready = false;
    for (size_t ei = 1; ei < elite_pool_.size(); ++ei) {
      const EliteEntry& e = elite_pool_[ei];
      if (InstallStateIntoDag(index_, e.starts, e.modes, cur_active, &ctx)) {
        FjspIndividual cand;
        extract_individual(e.modes, &cand);
        if (!are_close(st.s1, cand)) {
          st.s2 = std::move(cand);
          s2_ready = true;
          break;
        }
      }
    }
    if (!s2_ready && !generate_random_individual(&st.s2)) return;
    st.s_cycle_best = (st.s1.makespan <= st.s2.makespan) ? st.s1 : st.s2;
    st.s_prev_best = st.s_cycle_best;
    st.gen = 0;
    st.phase = 0;
    st.initialized = true;
  } else if (best_dag_mk < st.s1.makespan) {
    // External incumbent arrived between chunked calls: absorb into `S1`.
    extract_individual(cur_modes, &st.s1);
  }

  auto stopped = [&]() -> bool {
    return stats_.iterations >= iter_end ||
           (time_limit != nullptr && time_limit->LimitReached());
  };

  if (st.phase == 0) {
    st.s1 = run_tabu_burst(st.s1, kMaxBurstIters, kMaxNoImproveBurst);
    if (st.s1.makespan < st.s_cycle_best.makespan) st.s_cycle_best = st.s1;
    st.phase = 1;
    if (stopped()) return;
  }
  if (st.phase == 1) {
    st.s2 = run_tabu_burst(st.s2, kMaxBurstIters, kMaxNoImproveBurst);
    if (st.s2.makespan < st.s_cycle_best.makespan) st.s_cycle_best = st.s2;
    st.s_prev_best = st.s_cycle_best;
    st.phase = 2;
    if (stopped()) return;
  }

  while (!stopped()) {
    if (external_improved) {
      external_improved = false;
      if (external_ind.makespan < st.s1.makespan) st.s1 = external_ind;
    }

    // Step 1: Bidirectional Unified-Distance Feasible Path Relinking.
    const FjspIndividual child1 = run_mae_path_relinking(st.s1, st.s2);
    if (stopped()) break;
    const FjspIndividual child2 = run_mae_path_relinking(st.s2, st.s1);
    if (stopped()) break;

    // Step 2: Tabu Search intensification on both children.
    st.s1 = run_tabu_burst(child1, kMaxBurstIters, kMaxNoImproveBurst);
    if (stopped()) break;
    st.s2 = run_tabu_burst(child2, kMaxBurstIters, kMaxNoImproveBurst);
    if (stopped()) break;

    // Step 3: Update current-cycle master `S*_c`.
    if (st.s1.makespan < st.s_cycle_best.makespan) st.s_cycle_best = st.s1;
    if (st.s2.makespan < st.s_cycle_best.makespan) st.s_cycle_best = st.s2;

    ++st.gen;
    // Step 4: End-of-cycle delayed 1-cycle master injection (`S1 <- S*_p`).
    if (st.gen >= kCycleLength) {
      st.s1 = st.s_prev_best;
      st.s_prev_best = st.s_cycle_best;
      ++stats_.restarts_or_kicks;
      st.s_cycle_best.makespan = kint64max;
      st.gen = 0;
    }

    // Step 5: Similarity collapse guard (`< 10%` ops differing => reset `S2`).
    if (are_close(st.s1, st.s2)) {
      ++stats_.restarts_or_kicks;
      FjspIndividual fresh_s2;
      if (generate_random_individual(&fresh_s2)) {
        st.s2 = std::move(fresh_s2);
      }
    }
  }
}

// ============================================================================
// Engine B: Memetic RCPSP / MRCPSP + Hartmann 2-Point Crossover + Unified
//           NoOverlap/Cumulative Serial SGS + FBI + Mode/Capacity/WET Moves
// ============================================================================
void SchedulingLocalSearchEngine::RunMemeticCumulativeSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  const int n = index_.num_tasks();
  if (n <= 1) return;

  const bool has_wet = index_.objective().has_earliness;
  const bool has_mm = index_.has_multi_mode();
  const bool use_residual = !residual_eval_.empty();

  struct Individual {
    std::vector<int> act_list;
    std::vector<int> modes;
    std::vector<uint8_t> active;
    std::vector<int64_t> starts;
    int64_t struct_obj = kint64max;
    int64_t residual_viol = 0;
    double fitness = 1e30;
    bool feasible = false;
  };

  double lag_penalty = 1000.0;
  int64_t best_eval_obj = kint64max;
  std::vector<int64_t> tmp_sol;

  // Build static precedence adjacency for fast precedence-window bounds in
  // activity-list shifts.
  std::vector<std::vector<int>> pred_of(n), succ_of(n);
  for (const TaskPrecedence& p : index_.precedences()) {
    if (p.min_delay < 0 || p.enforcement_lit != kNoLiteral ||
        p.enforcement_lit2 != kNoLiteral) {
      continue;
    }
    pred_of[p.to_task].push_back(p.from_task);
    succ_of[p.from_task].push_back(p.to_task);
  }

  // Evaluates an `(act_list, modes, active)` individual through unified
  // Serial (+ optional Parallel) SGS + Lamarckian FBI (or Earliness-Tardiness
  // Shift) + optional ResidualEvaluator.
  std::vector<double> par_prio(n, 0.0);
  std::vector<int64_t> par_starts;
  auto evaluate_individual = [&](Individual* ind, const std::string& src,
                                 bool try_parallel = false) {
    ++stats_.moves_evaluated;
    ind->feasible = false;
    ind->fitness = 1e30;
    const bool serial_ok = DecodeSerialSgs(index_, ind->act_list, ind->modes,
                                           ind->active, &ind->starts);
    if (serial_ok) {
      if (has_wet) {
        ApplyOptimalEarlinessTardinessShift(index_, ind->modes, ind->active,
                                            &ind->starts);
      } else if (index_.objective().has_makespan ||
                 index_.objective().var_capacity_costs.empty()) {
        ApplyDoubleJustificationFbi(index_, ind->modes, ind->active,
                                    &ind->starts);
      }
    }
    int64_t best_s_obj = serial_ok
                             ? FastStructuralObjective(index_, ind->starts,
                                                       ind->modes, ind->active)
                             : kint64max;

    // Dual Parallel SGS + FBI decoder (often finds tighter schedules than
    // Serial SGS on tight-resource J120 / MRCPSP instances).
    if (try_parallel && !has_wet && index_.num_cumulatives() > 0) {
      for (int i = 0; i < static_cast<int>(ind->act_list.size()); ++i) {
        par_prio[ind->act_list[i]] = static_cast<double>(i);
      }
      if (DecodeParallelSgs(index_, par_prio, ind->modes, ind->active,
                            &par_starts)) {
        if (index_.objective().has_makespan ||
            index_.objective().var_capacity_costs.empty()) {
          ApplyDoubleJustificationFbi(index_, ind->modes, ind->active,
                                      &par_starts);
        }
        const int64_t p_obj = FastStructuralObjective(index_, par_starts,
                                                      ind->modes, ind->active);
        if (!serial_ok || p_obj < best_s_obj) {
          ind->starts = par_starts;
          best_s_obj = p_obj;
        }
      }
    }
    if (ind->starts.empty()) return;

    // Lamarckian FBI update (Valls et al. 2005/2008): write the FBI-justified
    // topological ordering back into `ind->act_list` so crossover inherits the
    // improved activity sequence!
    if (!has_wet && (index_.objective().has_makespan ||
                     index_.objective().var_capacity_costs.empty())) {
      ind->act_list =
          ActivityListFromStarts(index_, ind->starts, ind->modes, ind->active);
    }

    ind->struct_obj = best_s_obj;
    ind->residual_viol = 0;
    int64_t total_eval_obj = ind->struct_obj;

    if (use_residual) {
      if (index_.WriteSolution(ind->starts, ind->modes, ind->active,
                               base_solution_, &tmp_sol)) {
        residual_eval_.LoadAssignment(tmp_sol);
        ind->residual_viol = residual_eval_.total_violation();
        total_eval_obj = ind->struct_obj + residual_eval_.residual_objective();
        ind->struct_obj = total_eval_obj;
        ind->fitness = static_cast<double>(total_eval_obj) +
                       lag_penalty * residual_eval_.weighted_violation();
        ind->feasible = (ind->residual_viol == 0);
      } else {
        ind->residual_viol = 100000;
        ind->fitness = 1e20;
      }
    } else {
      ind->feasible = true;
      ind->fitness = static_cast<double>(total_eval_obj);
    }

    if (ind->feasible && (!has_incumbent_ || total_eval_obj < best_eval_obj)) {
      if (VerifyAndRecord(ind->starts, ind->modes, ind->active, src,
                          callbacks)) {
        best_eval_obj = total_eval_obj;
      }
    }
  };

  // Seed initial population from `elite_pool_` + randomized RBRS individuals.
  std::vector<Individual> pop;
  const int target_pop = options_.memetic_population_size;
  pop.reserve(target_pop + 4);

  for (const EliteEntry& e : elite_pool_) {
    Individual ind;
    ind.modes = e.modes;
    ind.active = e.active;
    ind.starts = e.starts;
    ind.act_list = ActivityListFromStarts(index_, e.starts, e.modes, e.active);
    int64_t eval_obj =
        FastStructuralObjective(index_, e.starts, e.modes, e.active);
    if (use_residual && index_.WriteSolution(e.starts, e.modes, e.active,
                                             base_solution_, &tmp_sol)) {
      residual_eval_.LoadAssignment(tmp_sol);
      eval_obj += residual_eval_.residual_objective();
    }
    ind.struct_obj = eval_obj;
    ind.fitness = static_cast<double>(eval_obj);
    ind.feasible = true;
    best_eval_obj = std::min(best_eval_obj, eval_obj);
    pop.push_back(std::move(ind));
  }

  // Generate additional diverse population members using randomized topological
  // priority lists and NR-feasible modes.
  auto make_random_topo = [&](absl::Span<const uint8_t> active) {
    std::vector<int> indeg(n, 0);
    for (int v = 0; v < n; ++v) {
      if (!active[v]) continue;
      for (const int pr : pred_of[v]) {
        if (active[pr]) ++indeg[v];
      }
    }
    std::vector<int> ready;
    ready.reserve(n);
    for (int t = 0; t < n; ++t) {
      if (active[t] && indeg[t] == 0) ready.push_back(t);
    }
    std::vector<int> order;
    order.reserve(n);
    while (!ready.empty()) {
      const int pick =
          absl::Uniform<int>(rng, 0, static_cast<int>(ready.size()));
      const int u = ready[pick];
      ready[pick] = ready.back();
      ready.pop_back();
      order.push_back(u);
      for (const int v : succ_of[u]) {
        if (--indeg[v] == 0 && active[v]) ready.push_back(v);
      }
    }
    for (int t = 0; t < n; ++t) {
      if (!active[t]) order.push_back(t);
    }
    return order;
  };

  int seed_attempts = 0;
  while (static_cast<int>(pop.size()) < target_pop &&
         seed_attempts < target_pop * 3) {
    if (time_limit != nullptr && time_limit->LimitReached()) break;
    ++seed_attempts;
    Individual ind;
    ind.active.assign(n, 1);
    const ModeSelectionStrategy ms =
        (seed_attempts % 3 == 0)
            ? ModeSelectionStrategy::kMinNonRenewable
            : ((seed_attempts % 3 == 1)
                   ? ModeSelectionStrategy::kMinResourceLoad
                   : ModeSelectionStrategy::kRandomized);
    if (!SelectFeasibleModes(index_, ms, rng, time_limit, &ind.modes)) continue;
    ind.act_list = make_random_topo(ind.active);
    evaluate_individual(&ind, "MemeticSeed", /*try_parallel=*/true);
    if (!ind.starts.empty()) pop.push_back(std::move(ind));
  }
  if (pop.empty()) return;

  // Local VND intensification on one individual:
  //   (1) Precedence-preserving activity-list shifts,
  //   (2) ModeFlip(1) & NR-preserving ModeExchange(2,2) for MRCPSP,
  //   (3) Peak-shaving shifts for variable-capacity cumulative (`fzn_racp`).
  std::vector<int> pos_of(n, 0);
  auto intensify = [&](Individual* ind, int budget) {
    for (int step = 0; step < budget; ++step) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;
      for (int i = 0; i < static_cast<int>(ind->act_list.size()); ++i) {
        pos_of[ind->act_list[i]] = i;
      }

      Individual cand = *ind;
      const int move_type = (has_mm && absl::Bernoulli(rng, 0.35)) ? 1 : 0;

      if (move_type == 0) {
        // Precedence-preserving shift of a random task inside `[lo_pos,
        // hi_pos]`.
        const int t_pos =
            absl::Uniform<int>(rng, 0, static_cast<int>(cand.act_list.size()));
        const int t = cand.act_list[t_pos];
        if (!cand.active[t]) continue;
        int lo = 0;
        int hi = static_cast<int>(cand.act_list.size()) - 1;
        for (const int p : pred_of[t]) lo = std::max(lo, pos_of[p] + 1);
        for (const int s : succ_of[t]) hi = std::min(hi, pos_of[s] - 1);
        if (lo >= hi) continue;
        int new_pos = absl::Uniform<int>(rng, lo, hi + 1);
        if (new_pos == t_pos) new_pos = (t_pos > lo) ? lo : hi;
        if (new_pos == t_pos) continue;
        if (new_pos < t_pos) {
          for (int k = t_pos; k > new_pos; --k) {
            cand.act_list[k] = cand.act_list[k - 1];
          }
        } else {
          for (int k = t_pos; k < new_pos; ++k) {
            cand.act_list[k] = cand.act_list[k + 1];
          }
        }
        cand.act_list[new_pos] = t;
      } else {
        // ModeFlip(1) or ModeExchange(2,2) + NR budget repair.
        int t1 = absl::Uniform<int>(rng, 0, n);
        for (int tries = 0; tries < 8 && index_.tasks()[t1].modes.size() <= 1;
             ++tries) {
          t1 = absl::Uniform<int>(rng, 0, n);
        }
        if (index_.tasks()[t1].modes.size() <= 1) continue;
        const int nm1 = static_cast<int>(index_.tasks()[t1].modes.size());
        cand.modes[t1] =
            (cand.modes[t1] + absl::Uniform<int>(rng, 1, nm1)) % nm1;
        if (IsModeBanned(t1, cand.modes[t1])) continue;
        // Optional second task flip (ModeExchange) for NR trade-off.
        if (index_.num_non_renewables() > 0 && absl::Bernoulli(rng, 0.5)) {
          const int t2 = absl::Uniform<int>(rng, 0, n);
          const int nm2 = static_cast<int>(index_.tasks()[t2].modes.size());
          if (nm2 > 1 && t2 != t1) {
            cand.modes[t2] =
                (cand.modes[t2] + absl::Uniform<int>(rng, 1, nm2)) % nm2;
          }
        }
        if (!RepairModesNr(index_, &cand.modes)) continue;
      }

      evaluate_individual(&cand, stats_.engine_name);
      if (cand.fitness < ind->fitness || (cand.feasible && !ind->feasible)) {
        *ind = std::move(cand);
        ++stats_.moves_accepted;
      }
    }
  };

  auto sort_pop = [&]() {
    absl::c_sort(pop, [](const Individual& a, const Individual& b) {
      if (a.feasible != b.feasible) return a.feasible > b.feasible;
      return a.fitness < b.fitness;
    });
  };
  sort_pop();

  int64_t no_improve = 0;
  std::vector<uint8_t> in_child(n, 0);
  const int64_t iter_end = (options_.max_iterations > 0)
                               ? (stats_.iterations + options_.max_iterations)
                               : kint64max;

  while (stats_.iterations < iter_end) {
    if (time_limit != nullptr && time_limit->LimitReached()) break;

    if (stats_.iterations > 0 &&
        stats_.iterations % options_.sync_interval == 0) {
      if (callbacks.on_progress) callbacks.on_progress(stats_);
      PullSharedBounds(callbacks);
      if (callbacks.pull_external_incumbent) {
        std::vector<int64_t> ext_sol;
        int64_t ext_obj = kint64max;
        if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
            ext_obj < best_incumbent_.inner_objective) {
          if (ImportSolution(ext_sol, "external_sync")) {
            Individual ind;
            ind.modes = best_incumbent_.task_modes;
            ind.active = best_incumbent_.task_active;
            ind.starts = best_incumbent_.task_starts;
            ind.act_list = ActivityListFromStarts(index_, ind.starts, ind.modes,
                                                  ind.active);
            int64_t eval_obj = FastStructuralObjective(index_, ind.starts,
                                                       ind.modes, ind.active);
            if (use_residual) {
              residual_eval_.LoadAssignment(best_incumbent_.verified_solution);
              eval_obj += residual_eval_.residual_objective();
            }
            ind.struct_obj = eval_obj;
            ind.fitness = static_cast<double>(eval_obj);
            ind.feasible = true;
            best_eval_obj = std::min(best_eval_obj, eval_obj);
            pop.back() = std::move(ind);
            sort_pop();
            no_improve = 0;
          }
        }
      }
    }

    DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
    ++stats_.iterations;
    const int psize = static_cast<int>(pop.size());

    // Binary tournament parent selection.
    auto select_parent = [&]() -> int {
      const int a = absl::Uniform<int>(rng, 0, psize);
      const int b = absl::Uniform<int>(rng, 0, psize);
      return (a < b) ? a : b;  // `pop` is kept sorted by fitness.
    };
    const int p1_idx = select_parent();
    int p2_idx = select_parent();
    if (p2_idx == p1_idx && psize > 1) p2_idx = (p1_idx + 1) % psize;
    const Individual& p1 = pop[p1_idx];
    const Individual& p2 = pop[p2_idx];

    // Crossover: alternate Valls et al. (2008) Peak-Crossover (50% when
    // cumulative resources exist) and Hartmann 2-point crossover (50%).
    Individual child;
    child.active = p1.active;
    child.modes.resize(n);
    child.act_list.reserve(n);

    bool used_peak_xo = false;
    if (index_.num_cumulatives() > 0 && !p1.starts.empty() &&
        absl::Bernoulli(rng, 0.5)) {
      // Valls (2008) Contiguous Peak-Block Crossover:
      // Find the highest resource-utilization peak window `[t_a, t_b]` in `p1`,
      // partition tasks into:
      //   S_peak   = tasks overlapping `[t_a, t_b]` in `p1`,
      //   S_before = transitive strict predecessors of `S_peak` not in
      //   `S_peak`, S_after  = remaining tasks.
      // Emit `S_before` (in `p2` order) || `S_peak` (in `p1` order!) ||
      // `S_after` (in `p2` order) — guaranteed 100% precedence-feasible!
      int64_t mk1 = 0;
      for (int t = 0; t < n; ++t) {
        if (!p1.active[t]) continue;
        const int64_t dur = index_.tasks()[t].modes[p1.modes[t]].duration;
        mk1 = std::max(mk1, p1.starts[t] + dur);
      }
      if (mk1 > 2) {
        const int num_bins = static_cast<int>(std::min<int64_t>(mk1, 256));
        const double bin_w = static_cast<double>(mk1) / num_bins;
        std::vector<double> util(num_bins, 0.0);
        int active_cums = 0;
        for (const CumulativePrimitive& cum : index_.cumulatives()) {
          if (!cum.is_redundant && cum.max_capacity > 0) ++active_cums;
        }
        if (active_cums > 0) {
          for (int t = 0; t < n; ++t) {
            if (!p1.active[t]) continue;
            const TaskMode& tm = index_.tasks()[t].modes[p1.modes[t]];
            if (tm.duration <= 0 || tm.cum_demands.empty()) continue;
            const int b0 = std::clamp<int>(
                static_cast<int>(p1.starts[t] / bin_w), 0, num_bins - 1);
            const int b1 = std::clamp<int>(
                static_cast<int>((p1.starts[t] + tm.duration - 1) / bin_w), 0,
                num_bins - 1);
            double du = 0.0;
            for (const auto& [c_idx, dem] : tm.cum_demands) {
              if (dem <= 0) continue;
              const CumulativePrimitive& cum = index_.cumulatives()[c_idx];
              if (!cum.is_redundant && cum.max_capacity > 0) {
                du += static_cast<double>(dem) /
                      static_cast<double>(cum.max_capacity);
              }
            }
            if (du > 0.0) {
              for (int b = b0; b <= b1; ++b) util[b] += du;
            }
          }
          const double inv_c = 1.0 / active_cums;
          int best_b = 0;
          double best_u = -1.0;
          for (int b = 0; b < num_bins; ++b) {
            util[b] *= inv_c;
            const double score =
                util[b] + absl::Uniform<double>(rng, 0.0, 0.05);
            if (score > best_u) {
              best_u = score;
              best_b = b;
            }
          }
          const double thresh = best_u * absl::Uniform<double>(rng, 0.65, 0.88);
          int b_lo = best_b;
          int b_hi = best_b;
          while (b_lo > 0 && util[b_lo - 1] >= thresh) --b_lo;
          while (b_hi + 1 < num_bins && util[b_hi + 1] >= thresh) ++b_hi;
          const int64_t t_a = static_cast<int64_t>(b_lo * bin_w);
          const int64_t t_b = static_cast<int64_t>((b_hi + 1) * bin_w);

          // Mark S_peak (1) and propagate transitive predecessors as S_before
          // (2).
          std::vector<uint8_t> cls(n, 0);
          std::vector<int> q_pred;
          q_pred.reserve(n);
          for (int t = 0; t < n; ++t) {
            if (!p1.active[t]) continue;
            const int64_t s = p1.starts[t];
            const int64_t e = s + index_.tasks()[t].modes[p1.modes[t]].duration;
            if (s < t_b && e > t_a) {
              cls[t] = 1;
              q_pred.push_back(t);
            }
          }
          // Close S_peak under precedence intervals (if u in S_peak and v in
          // S_peak and u -> w -> v, mark w in S_peak so S_peak stays convex!).
          std::vector<uint8_t> reaches_peak(n, 0);
          for (size_t qi = 0; qi < q_pred.size(); ++qi) {
            const int u = q_pred[qi];
            for (const int pr : pred_of[u]) {
              if (!reaches_peak[pr]) {
                reaches_peak[pr] = 1;
                q_pred.push_back(pr);
              }
            }
          }
          std::vector<int> q_succ;
          std::vector<uint8_t> from_peak(n, 0);
          for (int t = 0; t < n; ++t) {
            if (cls[t] == 1) q_succ.push_back(t);
          }
          for (size_t qi = 0; qi < q_succ.size(); ++qi) {
            const int u = q_succ[qi];
            for (const int sc : succ_of[u]) {
              if (!from_peak[sc]) {
                from_peak[sc] = 1;
                q_succ.push_back(sc);
              }
            }
          }
          int peak_cnt = 0;
          for (int t = 0; t < n; ++t) {
            if (cls[t] == 1 || (from_peak[t] && reaches_peak[t])) {
              cls[t] = 1;
              ++peak_cnt;
            } else if (reaches_peak[t]) {
              cls[t] = 2;  // S_before.
            }
          }
          if (peak_cnt >= 2 && peak_cnt < n - 1) {
            for (const int t : p2.act_list) {
              if (cls[t] == 2) {
                child.act_list.push_back(t);
                child.modes[t] = p2.modes[t];
              }
            }
            for (const int t : p1.act_list) {
              if (cls[t] == 1) {
                child.act_list.push_back(t);
                child.modes[t] = p1.modes[t];
              }
            }
            for (const int t : p2.act_list) {
              if (cls[t] == 0) {
                child.act_list.push_back(t);
                child.modes[t] = p2.modes[t];
              }
            }
            used_peak_xo = (static_cast<int>(child.act_list.size()) == n);
          }
        }
      }
    }

    if (!used_peak_xo) {
      child.act_list.clear();
      const int q1 = absl::Uniform<int>(rng, 1, std::max(2, n - 1));
      const int q2 = absl::Uniform<int>(rng, q1, n);
      in_child.assign(n, 0);
      for (int i = 0; i < q1; ++i) {
        const int t = p1.act_list[i];
        child.act_list.push_back(t);
        child.modes[t] = p1.modes[t];
        in_child[t] = 1;
      }
      for (int i = 0; i < n && static_cast<int>(child.act_list.size()) < q2;
           ++i) {
        const int t = p2.act_list[i];
        if (!in_child[t]) {
          child.act_list.push_back(t);
          child.modes[t] = p2.modes[t];
          in_child[t] = 1;
        }
      }
      for (int i = 0; i < n; ++i) {
        const int t = p1.act_list[i];
        if (!in_child[t]) {
          child.act_list.push_back(t);
          child.modes[t] = p1.modes[t];
          in_child[t] = 1;
        }
      }
    }

    if (has_mm && !RepairModesNr(index_, &child.modes)) {
      child.modes = p1.modes;
    }

    const int64_t prev_best =
        has_incumbent_ ? best_incumbent_.inner_objective : kint64max;
    evaluate_individual(&child, stats_.engine_name,
                        /*try_parallel=*/absl::Bernoulli(rng, 0.35));
    if (!child.starts.empty()) {
      intensify(&child, /*budget=*/std::min(16, std::max(6, n / 4)));
      if (child.fitness < pop.back().fitness ||
          (child.feasible && !pop.back().feasible)) {
        // Avoid exact duplicate fitness + starts in population.
        bool dup = false;
        for (const Individual& existing : pop) {
          if (existing.struct_obj == child.struct_obj &&
              existing.starts == child.starts) {
            dup = true;
            break;
          }
        }
        if (!dup) {
          pop.back() = std::move(child);
          sort_pop();
        }
      }
    }

    if (has_incumbent_ && best_incumbent_.inner_objective < prev_best) {
      no_improve = 0;
    } else {
      ++no_improve;
    }

    // Semi-pure Lagrangian weight adaptation + population diversification.
    if (no_improve > 0 && no_improve % 40 == 0) {
      if (use_residual && !pop[0].feasible) {
        residual_eval_.BumpViolatedWeights(1.3);
        lag_penalty = std::min(lag_penalty * 1.2, 1e6);
      }
      // Replace worst quarter of population with fresh diverse individuals.
      ++stats_.restarts_or_kicks;
      const int replace_from = std::max(2, (3 * psize) / 4);
      for (int idx = replace_from; idx < psize; ++idx) {
        if (time_limit != nullptr && time_limit->LimitReached()) break;
        Individual fresh;
        fresh.active.assign(n, 1);
        if (!SelectFeasibleModes(index_, ModeSelectionStrategy::kRandomized,
                                 rng, time_limit, &fresh.modes)) {
          continue;
        }
        fresh.act_list = make_random_topo(fresh.active);
        evaluate_individual(&fresh, "MemeticRestart");
        if (!fresh.starts.empty()) pop[idx] = std::move(fresh);
      }
      sort_pop();
    }
  }
}

// ============================================================================
// Engine C: Max-Lag Iterative Makespan-Tightening + Partial-Unscheduling LNS
// ============================================================================
void SchedulingLocalSearchEngine::RunMaxLagSearch(
    absl::BitGenRef rng, TimeLimit* time_limit,
    const SchedulingSearchCallbacks& callbacks) {
  const int n = index_.num_tasks();
  if (n <= 1) return;

  const int num_c = index_.num_cumulatives();
  const int num_m = index_.num_machines();

  // Extract directed lag edges `start[v] - start[u] >= w`.
  struct LagEdge {
    int u;
    int v;
    int64_t w;
  };

  std::vector<int> modes =
      has_incumbent_ ? best_incumbent_.task_modes : std::vector<int>(n, 0);
  std::vector<uint8_t> active =
      has_incumbent_ ? best_incumbent_.task_active : std::vector<uint8_t>(n, 1);

  std::vector<LagEdge> edges;
  std::vector<std::vector<int>> adj_out(n), adj_in(n);
  const bool use_dense_w = (n <= 256);
  const int64_t kNegInf = -(int64_t{1} << 48);
  std::vector<int64_t> w_mat;

  auto rebuild_lag_graph = [&](absl::Span<const int> cur_modes) -> bool {
    edges.clear();
    for (int t = 0; t < n; ++t) {
      adj_out[t].clear();
      adj_in[t].clear();
    }
    edges.reserve(index_.precedences().size());
    for (const TaskPrecedence& p : index_.precedences()) {
      if (!IsPrecActive(index_, p, cur_modes, active)) continue;
      const int64_t w = (p.from_start ? 0
                                      : index_.tasks()[p.from_task]
                                            .modes[cur_modes[p.from_task]]
                                            .duration) +
                        p.min_delay;
      const int eid = static_cast<int>(edges.size());
      edges.push_back({p.from_task, p.to_task, w});
      adj_out[p.from_task].push_back(eid);
      adj_in[p.to_task].push_back(eid);
    }
    std::vector<int> shared_tails, shared_heads;
    std::vector<int64_t> shared_weights;
    if (!AppendSharedStartArcs(index_, active, &shared_tails, &shared_heads,
                               &shared_weights)) {
      return false;
    }
    for (size_t k = 0; k < shared_tails.size(); ++k) {
      const int eid = static_cast<int>(edges.size());
      edges.push_back({shared_tails[k], shared_heads[k], shared_weights[k]});
      adj_out[shared_tails[k]].push_back(eid);
      adj_in[shared_heads[k]].push_back(eid);
    }
    if (use_dense_w) {
      w_mat.assign(static_cast<size_t>(n) * n, kNegInf);
      for (int i = 0; i < n; ++i) w_mat[static_cast<size_t>(i) * n + i] = 0;
      for (const LagEdge& e : edges) {
        auto& cell = w_mat[static_cast<size_t>(e.u) * n + e.v];
        if (e.w > cell) cell = e.w;
      }
      for (int k = 0; k < n; ++k) {
        for (int i = 0; i < n; ++i) {
          const int64_t wik = w_mat[static_cast<size_t>(i) * n + k];
          if (wik <= kNegInf / 2) continue;
          for (int j = 0; j < n; ++j) {
            const int64_t wkj = w_mat[static_cast<size_t>(k) * n + j];
            if (wkj <= kNegInf / 2) continue;
            auto& wij = w_mat[static_cast<size_t>(i) * n + j];
            if (wik + wkj > wij) wij = wik + wkj;
          }
        }
        if (w_mat[static_cast<size_t>(k) * n + k] > 0) return false;
      }
    }
    return true;
  };

  if (!has_incumbent_ && index_.has_multi_mode()) {
    SelectFeasibleModes(index_, ModeSelectionStrategy::kRandomized, rng,
                        time_limit, &modes);
  }
  bool graph_ok = rebuild_lag_graph(modes);
  if (!graph_ok && !index_.has_multi_mode()) return;

  int64_t best_mk = has_incumbent_ ? best_incumbent_.makespan : kDagMaxSafeTime;
  int64_t best_fast_obj =
      has_incumbent_
          ? FastStructuralObjective(index_, best_incumbent_.task_starts,
                                    best_incumbent_.task_modes,
                                    best_incumbent_.task_active)
          : kint64max;

  std::vector<StepProfile> cum_profiles(num_c);
  std::vector<StepProfile> mach_profiles(num_m);
  const int64_t iter_end = (options_.max_iterations > 0)
                               ? (stats_.iterations + options_.max_iterations)
                               : kint64max;

  // Number of LNS iterations spent on one mode vector before diversifying,
  // and maximum number of mode changes when perturbing the incumbent one.
  constexpr int kItersPerModeVector = 12;
  constexpr int kMaxModeChanges = 3;
  int iters_on_modes = 0;
  while (stats_.iterations < iter_end) {
    if (time_limit != nullptr && time_limit->LimitReached()) break;

    if (stats_.iterations > 0 &&
        stats_.iterations % options_.sync_interval == 0) {
      if (callbacks.on_progress) callbacks.on_progress(stats_);
      PullSharedBounds(callbacks);
      if (callbacks.pull_external_incumbent) {
        std::vector<int64_t> ext_sol;
        int64_t ext_obj = kint64max;
        if (callbacks.pull_external_incumbent(&ext_sol, &ext_obj) &&
            ext_obj < best_incumbent_.inner_objective) {
          if (ImportSolution(ext_sol, "external_sync")) {
            best_mk = std::min(best_mk, best_incumbent_.makespan);
            best_fast_obj = FastStructuralObjective(
                index_, best_incumbent_.task_starts, best_incumbent_.task_modes,
                best_incumbent_.task_active);
          }
        }
      }
    }

    DeterministicTimer<{.scale = 5.0e-08}> dtimer(time_limit, n);
    ++stats_.iterations;
    ++stats_.moves_evaluated;

    // For multi-mode max-lag (`rcpsp_mm_max`), diversify modes periodically or
    // whenever the current mode assignment is temporally infeasible.
    if (index_.has_multi_mode() &&
        (!graph_ok || iters_on_modes >= kItersPerModeVector)) {
      iters_on_modes = 0;
      std::vector<int> cand_modes;
      bool cand_ok = false;
      // Mostly, perturb the incumbent mode vector (a few random mode
      // changes followed by a non-renewable repair) to keep its structure;
      // otherwise restart from a fresh mode vector.
      if (has_incumbent_ && stats_.iterations % 3 != 0) {
        cand_modes = best_incumbent_.task_modes;
        // Tasks are drawn among all tasks (single-mode draws are no-ops):
        // drawing among multi-mode tasks only (larger perturbations) was
        // worse (16W/1446T/56L on multi-mode RCPSP/max).
        const int num_changes = absl::Uniform<int>(rng, 1, kMaxModeChanges + 1);
        for (int c = 0; c < num_changes; ++c) {
          const int t = absl::Uniform<int>(rng, 0, n);
          const int nm = static_cast<int>(index_.tasks()[t].modes.size());
          if (nm <= 1) continue;
          cand_modes[t] = (cand_modes[t] + absl::Uniform<int>(rng, 1, nm)) % nm;
        }
        cand_ok = RepairModesNr(index_, &cand_modes);
      } else {
        const ModeSelectionStrategy strat =
            (!has_incumbent_ && stats_.iterations % 3 == 0)
                ? ModeSelectionStrategy::kShortestDuration
                : ModeSelectionStrategy::kRandomized;
        cand_ok =
            SelectFeasibleModes(index_, strat, rng, time_limit, &cand_modes);
      }
      if (cand_ok && rebuild_lag_graph(cand_modes)) {
        modes = std::move(cand_modes);
        graph_ok = true;
      } else if (!graph_ok) {
        continue;
      } else {
        rebuild_lag_graph(modes);
      }
    }
    ++iters_on_modes;

    // Target makespan cap strictly below current best makespan (when makespan
    // objective is active and an incumbent exists).
    const int64_t target_mk =
        (has_incumbent_ && index_.objective().has_makespan) ? (best_mk - 1)
                                                            : kDagMaxSafeTime;

    std::vector<int64_t> est0(n, 0);
    std::vector<int64_t> lst0(n, kDagMaxSafeTime);
    for (int t = 0; t < n; ++t) {
      const TaskMode& tm = index_.tasks()[t].modes[modes[t]];
      est0[t] = tm.est;
      lst0[t] = std::min(
          tm.lst, target_mk - std::max(tm.duration, tm.min_makespan_lag));
    }
    // Tighten `[est0, lst0]` under `target_mk`.
    bool bounds_ok = true;
    for (int it = 0; it <= std::min(n, 32); ++it) {
      bool ch = false;
      for (const LagEdge& e : edges) {
        if (est0[e.u] + e.w > est0[e.v]) {
          est0[e.v] = est0[e.u] + e.w;
          if (est0[e.v] > lst0[e.v]) {
            bounds_ok = false;
            break;
          }
          ch = true;
        }
        if (lst0[e.v] - e.w < lst0[e.u]) {
          lst0[e.u] = lst0[e.v] - e.w;
          if (est0[e.u] > lst0[e.u]) {
            bounds_ok = false;
            break;
          }
          ch = true;
        }
      }
      if (!bounds_ok || !ch) break;
    }
    if (!bounds_ok) {
      if (index_.has_multi_mode()) {
        // Current mode vector cannot beat `target_mk`; force mode switch next.
        iters_on_modes = kItersPerModeVector;
        continue;
      }
      // `target_mk` is provably infeasible via pure temporal propagation!
      if (has_incumbent_ && index_.objective().has_makespan) break;
      continue;
    }

    const int64_t horizon_hint =
        std::min<int64_t>(std::max<int64_t>(256, target_mk + 16), 131072);
    for (int c = 0; c < num_c; ++c) {
      if (!index_.cumulatives()[c].is_redundant) {
        cum_profiles[c].Reset(index_.cumulatives()[c].max_capacity,
                              horizon_hint);
      }
    }
    for (int m = 0; m < num_m; ++m) mach_profiles[m].Reset(1, horizon_hint);

    std::vector<int64_t> starts(n, 0);
    std::vector<uint8_t> placed(n, 0);
    std::vector<int> unsched_count(n, 0);
    int placed_count = 0;
    int total_active = 0;
    for (int t = 0; t < n; ++t) {
      if (active[t]) ++total_active;
    }

    auto add_to_profiles = [&](int t, int64_t s) {
      const TaskMode& tm = index_.tasks()[t].modes[modes[t]];
      for (const int m : tm.machines)
        mach_profiles[m].AddTask(s, tm.duration, 1);
      for (const auto& [ci, dem] : tm.cum_demands) {
        cum_profiles[ci].AddTask(s, tm.duration, dem);
      }
    };
    auto remove_from_profiles = [&](int t, int64_t s) {
      const TaskMode& tm = index_.tasks()[t].modes[modes[t]];
      for (const int m : tm.machines) {
        mach_profiles[m].RemoveTask(s, tm.duration, 1);
      }
      for (const auto& [ci, dem] : tm.cum_demands) {
        cum_profiles[ci].RemoveTask(s, tm.duration, dem);
      }
    };
    auto fits_all = [&](int t, int64_t s) -> bool {
      const TaskMode& tm = index_.tasks()[t].modes[modes[t]];
      for (const int m : tm.machines) {
        if (!mach_profiles[m].CanFit(s, tm.duration, 1)) return false;
      }
      for (const auto& [ci, dem] : tm.cum_demands) {
        if (!cum_profiles[ci].CanFit(s, tm.duration, dem)) return false;
      }
      return true;
    };

    // Partial-Unscheduling LNS: on odd iterations (when an incumbent exists),
    // keep a random temporally-consistent subset (50-75%) of `best_incumbent_`
    // tasks whose starts fit inside `[est0, lst0]` and re-schedule the rest!
    if (has_incumbent_ && (stats_.iterations % 2 == 1)) {
      const double keep_prob = absl::Uniform<double>(rng, 0.45, 0.75);
      for (int t = 0; t < n; ++t) {
        if (!active[t]) continue;
        const int64_t bs = best_incumbent_.task_starts[t];
        if (bs >= est0[t] && bs <= lst0[t] && absl::Bernoulli(rng, keep_prob) &&
            fits_all(t, bs)) {
          starts[t] = bs;
          placed[t] = 1;
          add_to_profiles(t, bs);
          ++placed_count;
        }
      }
    }

    const int rule_id = static_cast<int>(stats_.iterations % 4);
    int max_steps = std::max(400, 8 * n);
    bool ok = true;

    while (placed_count < total_active && --max_steps > 0) {
      std::vector<int64_t> cur_est = est0;
      std::vector<int64_t> cur_lst = lst0;
      if (use_dense_w) {
        for (int u = 0; u < n; ++u) {
          if (!placed[u]) continue;
          const int64_t su = starts[u];
          const size_t row_u = static_cast<size_t>(u) * n;
          for (int v = 0; v < n; ++v) {
            if (placed[v] || !active[v]) continue;
            const int64_t wuv = w_mat[row_u + v];
            if (wuv > kNegInf / 2 && su + wuv > cur_est[v]) {
              cur_est[v] = su + wuv;
            }
            const int64_t wvu = w_mat[static_cast<size_t>(v) * n + u];
            if (wvu > kNegInf / 2 && su - wvu < cur_lst[v]) {
              cur_lst[v] = su - wvu;
            }
          }
        }
      } else {
        for (int u = 0; u < n; ++u) {
          if (placed[u]) {
            cur_est[u] = starts[u];
            cur_lst[u] = starts[u];
          }
        }
        for (int it = 0; it < 4; ++it) {
          bool ch = false;
          for (const LagEdge& e : edges) {
            if (cur_est[e.u] + e.w > cur_est[e.v]) {
              cur_est[e.v] = cur_est[e.u] + e.w;
              ch = true;
            }
            if (cur_lst[e.v] - e.w < cur_lst[e.u]) {
              cur_lst[e.u] = cur_lst[e.v] - e.w;
              ch = true;
            }
          }
          if (!ch) break;
        }
      }

      int next_t = -1;
      double best_key = 1e30;
      for (int t = 0; t < n; ++t) {
        if (!active[t] || placed[t]) continue;
        double key = 0.0;
        if (rule_id == 0) {
          key = static_cast<double>(cur_lst[t] - cur_est[t]);
        } else if (rule_id == 1) {
          key = static_cast<double>(cur_lst[t]);
        } else if (rule_id == 2) {
          key = static_cast<double>(cur_lst[t] +
                                    index_.tasks()[t].modes[modes[t]].duration);
        } else {
          key = static_cast<double>(cur_est[t]);
        }
        key += absl::Uniform<double>(rng, 0.0, 6.0);
        if (key < best_key) {
          best_key = key;
          next_t = t;
        }
      }
      if (next_t < 0) break;

      const TaskMode& tm = index_.tasks()[next_t].modes[modes[next_t]];
      auto find_res_feasible = [&](int64_t slo, int64_t shi) -> int64_t {
        if (slo > shi) return kint64max;
        int64_t c = slo;
        while (c <= shi) {
          if (fits_all(next_t, c)) return c;
          int64_t ns = c + 1;
          for (const int m : tm.machines) {
            ns = std::max(ns, mach_profiles[m].FindEarliestFeasibleStart(
                                  c, shi, tm.duration, 1));
          }
          for (const auto& [ci, dem] : tm.cum_demands) {
            ns = std::max(ns, cum_profiles[ci].FindEarliestFeasibleStart(
                                  c, shi, tm.duration, dem));
          }
          if (ns > shi || ns == kint64max) return kint64max;
          c = ns;
        }
        return kint64max;
      };

      const int64_t cand = find_res_feasible(cur_est[next_t], cur_lst[next_t]);
      if (cand <= cur_lst[next_t] && cand != kint64max) {
        starts[next_t] = cand;
        placed[next_t] = 1;
        add_to_profiles(next_t, cand);
        ++placed_count;
      } else {
        if (++unsched_count[next_t] > 12) {
          ok = false;
          break;
        }
        int64_t force_s = find_res_feasible(
            std::max(est0[next_t], cur_est[next_t]), lst0[next_t]);
        bool unsched_res = false;
        if (force_s == kint64max || force_s > lst0[next_t]) {
          force_s = std::clamp(cur_est[next_t], est0[next_t], lst0[next_t]);
          unsched_res = true;
        }
        const int64_t force_e = force_s + tm.duration;
        for (int u = 0; u < n; ++u) {
          if (!placed[u]) continue;
          const TaskMode& um = index_.tasks()[u].modes[modes[u]];
          const bool overlaps =
              unsched_res &&
              (starts[u] < force_e && starts[u] + um.duration > force_s);
          bool temp_conflict = false;
          if (use_dense_w) {
            const int64_t wuv = w_mat[static_cast<size_t>(u) * n + next_t];
            const int64_t wvu = w_mat[static_cast<size_t>(next_t) * n + u];
            if ((wuv > kNegInf / 2 && starts[u] + wuv > force_s) ||
                (wvu > kNegInf / 2 && force_s + wvu > starts[u])) {
              temp_conflict = true;
            }
          } else {
            for (const int eid : adj_in[next_t]) {
              if (edges[eid].u == u && starts[u] + edges[eid].w > force_s) {
                temp_conflict = true;
              }
            }
            for (const int eid : adj_out[next_t]) {
              if (edges[eid].v == u && force_s + edges[eid].w > starts[u]) {
                temp_conflict = true;
              }
            }
          }
          if (overlaps || temp_conflict) {
            remove_from_profiles(u, starts[u]);
            placed[u] = 0;
            --placed_count;
          }
        }
        starts[next_t] = force_s;
        placed[next_t] = 1;
        add_to_profiles(next_t, force_s);
        ++placed_count;
      }
    }

    if (!ok || placed_count < total_active) continue;
    bool lags_ok = true;
    for (const LagEdge& e : edges) {
      if (starts[e.v] < starts[e.u] + e.w) {
        lags_ok = false;
        break;
      }
    }
    if (!lags_ok) continue;

    ++stats_.moves_accepted;
    const int64_t cand_fast_obj =
        FastStructuralObjective(index_, starts, modes, active);
    if (has_incumbent_ && !index_.objective().has_residual_obj &&
        cand_fast_obj >= best_fast_obj) {
      continue;
    }
    if (VerifyAndRecord(starts, modes, active, "MaxLagUnschedulingLNS",
                        callbacks)) {
      best_mk = best_incumbent_.makespan;
      best_fast_obj = cand_fast_obj;
    }
  }
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
