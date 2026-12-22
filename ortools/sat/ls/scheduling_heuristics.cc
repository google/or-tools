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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/ls/scheduling_index.h"
#include "ortools/sat/ls/step_profile.h"
#include "ortools/sat/ls/temporal_dag.h"
#include "ortools/sat/ls/temporal_network.h"
#include "ortools/sat/ls/time_placement.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace ls {

namespace {

// Rounds `s` upward to the smallest value allowed by task `t`'s start domain
// (handles holey calendar domains with zero allocations). Returns `kint64max`
// if no allowed value `>= s` exists.
int64_t CeilTaskStart(const SchedulingIndex& index, int t, int64_t s) {
  const AffineExpr& expr = index.tasks()[t].start;
  if (expr.is_constant()) return (s <= expr.offset) ? expr.offset : kint64max;
  const Domain& dom = index.var_domains()[expr.var];
  if (dom.NumIntervals() == 1) {
    const int64_t lo = (expr.coeff > 0)
                           ? (dom.Min() * expr.coeff + expr.offset)
                           : (dom.Max() * expr.coeff + expr.offset);
    const int64_t hi = (expr.coeff > 0)
                           ? (dom.Max() * expr.coeff + expr.offset)
                           : (dom.Min() * expr.coeff + expr.offset);
    if (s > hi) return kint64max;
    return std::max(s, lo);
  }
  // Holey domain with |coeff| == 1.
  const auto& flat = dom.FlattenedIntervals();
  if (expr.coeff == 1) {
    const int64_t need = s - expr.offset;
    for (size_t i = 0; i < flat.size(); i += 2) {
      if (flat[i + 1] >= need) {
        return std::max(need, flat[i]) + expr.offset;
      }
    }
    return kint64max;
  }
  if (expr.coeff == -1) {
    // s <= -v + offset <=> v <= offset - s. Find largest v in dom <= offset -
    // s.
    const int64_t cap = expr.offset - s;
    for (int i = static_cast<int>(flat.size()) - 2; i >= 0; i -= 2) {
      if (flat[i] <= cap) {
        const int64_t v = std::min(cap, flat[i + 1]);
        return -v + expr.offset;
      }
    }
    return kint64max;
  }
  return s;
}

// Rounds `s` downward to the largest value allowed by task `t`'s start domain.
int64_t FloorTaskStart(const SchedulingIndex& index, int t, int64_t s) {
  const AffineExpr& expr = index.tasks()[t].start;
  if (expr.is_constant()) return (s >= expr.offset) ? expr.offset : kint64min;
  const Domain& dom = index.var_domains()[expr.var];
  if (dom.NumIntervals() == 1) {
    const int64_t lo = (expr.coeff > 0)
                           ? (dom.Min() * expr.coeff + expr.offset)
                           : (dom.Max() * expr.coeff + expr.offset);
    const int64_t hi = (expr.coeff > 0)
                           ? (dom.Max() * expr.coeff + expr.offset)
                           : (dom.Min() * expr.coeff + expr.offset);
    if (s < lo) return kint64min;
    return std::min(s, hi);
  }
  const auto& flat = dom.FlattenedIntervals();
  if (expr.coeff == 1) {
    const int64_t cap = s - expr.offset;
    for (int i = static_cast<int>(flat.size()) - 2; i >= 0; i -= 2) {
      if (flat[i] <= cap) {
        return std::min(cap, flat[i + 1]) + expr.offset;
      }
    }
    return kint64min;
  }
  if (expr.coeff == -1) {
    const int64_t need = expr.offset - s;
    for (size_t i = 0; i < flat.size(); i += 2) {
      if (flat[i + 1] >= need) {
        const int64_t v = std::max(need, flat[i]);
        return -v + expr.offset;
      }
    }
    return kint64min;
  }
  return s;
}

// Builds task-level adjacency lists for active precedences (ignoring enforced
// precedences whose enforcement literal is false in `modes`/`active`).
struct TaskPrecAdj {
  std::vector<std::vector<int>> out;  // Indices into `index.precedences()`.
  std::vector<std::vector<int>> in;
};

bool PrecActiveForState(const SchedulingIndex& index,
                        const TaskPrecedence& prec, absl::Span<const int> modes,
                        absl::Span<const uint8_t> active) {
  return index.IsPrecedenceActive(prec, modes, active);
}

TaskPrecAdj BuildTaskPrecAdj(const SchedulingIndex& index,
                             absl::Span<const int> modes,
                             absl::Span<const uint8_t> active) {
  TaskPrecAdj adj;
  adj.out.resize(index.num_tasks());
  adj.in.resize(index.num_tasks());
  const auto precs = index.precedences();
  for (int i = 0; i < static_cast<int>(precs.size()); ++i) {
    const TaskPrecedence& p = precs[i];
    if (!PrecActiveForState(index, p, modes, active)) continue;
    adj.out[p.from_task].push_back(i);
    adj.in[p.to_task].push_back(i);
  }
  return adj;
}

// Topological order of the active tasks over the non-negative precedences of
// `adj` (successors first if `reverse`), breaking ties by ascending `key`.
// Sorting by times alone is not enough: with zero durations or zero delays a
// successor can tie with its predecessor.
std::vector<int> PriorityTopologicalOrder(const SchedulingIndex& index,
                                          const TaskPrecAdj& adj,
                                          absl::Span<const uint8_t> active,
                                          absl::Span<const int64_t> key,
                                          bool reverse) {
  const int n = index.num_tasks();
  const std::vector<std::vector<int>>& before = reverse ? adj.out : adj.in;
  const std::vector<std::vector<int>>& after = reverse ? adj.in : adj.out;
  auto other = [&](const TaskPrecedence& p) {
    return reverse ? p.from_task : p.to_task;
  };
  std::vector<int> num_before(n, 0);
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    for (const int pi : before[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      const int u = reverse ? p.to_task : p.from_task;
      if (p.min_delay >= 0 && active[u]) ++num_before[t];
    }
  }
  using Entry = std::pair<int64_t, int>;
  std::priority_queue<Entry, std::vector<Entry>, std::greater<Entry>> ready;
  for (int t = 0; t < n; ++t) {
    if (active[t] && num_before[t] == 0) ready.push({key[t], t});
  }
  std::vector<int> order;
  order.reserve(n);
  while (!ready.empty()) {
    const int t = ready.top().second;
    ready.pop();
    order.push_back(t);
    for (const int pi : after[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      const int v = other(p);
      if (p.min_delay >= 0 && active[v] && --num_before[v] == 0) {
        ready.push({key[v], v});
      }
    }
  }
  return order;
}

// Computes static earliest start times (`est`) and backward critical tails
// (`rem_work` / `lft`) over the positive precedence DAG.
void ComputeStaticCpm(const SchedulingIndex& index, const TaskPrecAdj& adj,
                      absl::Span<const int> modes,
                      absl::Span<const uint8_t> active,
                      std::vector<int64_t>* cpm_est,
                      std::vector<int64_t>* cpm_rem_work,
                      std::vector<int>* cpm_rem_ops,
                      std::vector<int>* topo_order) {
  const int n = index.num_tasks();
  std::vector<int> in_deg(n, 0);
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    for (const int pi : adj.out[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay >= 0 && active[p.to_task]) ++in_deg[p.to_task];
    }
  }
  topo_order->clear();
  topo_order->reserve(n);
  for (int t = 0; t < n; ++t) {
    if (active[t] && in_deg[t] == 0) topo_order->push_back(t);
  }
  for (size_t h = 0; h < topo_order->size(); ++h) {
    const int u = (*topo_order)[h];
    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0 || !active[p.to_task]) continue;
      if (--in_deg[p.to_task] == 0) topo_order->push_back(p.to_task);
    }
  }

  cpm_est->assign(n, 0);
  for (int t = 0; t < n; ++t) {
    (*cpm_est)[t] = index.tasks()[t].modes[modes[t]].est;
  }
  for (const int u : *topo_order) {
    const int64_t dur_u = index.tasks()[u].modes[modes[u]].duration;
    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0 || !active[p.to_task]) continue;
      const int64_t cand =
          (*cpm_est)[u] + (p.from_start ? 0 : dur_u) + p.min_delay;
      if (cand > (*cpm_est)[p.to_task]) (*cpm_est)[p.to_task] = cand;
    }
  }

  cpm_rem_work->assign(n, 0);
  cpm_rem_ops->assign(n, 0);
  for (int i = static_cast<int>(topo_order->size()) - 1; i >= 0; --i) {
    const int u = (*topo_order)[i];
    const int64_t dur_u = index.tasks()[u].modes[modes[u]].duration;
    int64_t best_w = dur_u;
    int best_ops = 1;
    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0 || !active[p.to_task]) continue;
      const int64_t cand_w =
          (p.from_start ? 0 : dur_u) + p.min_delay + (*cpm_rem_work)[p.to_task];
      if (cand_w > best_w) best_w = cand_w;
      best_ops = std::max(best_ops, 1 + (*cpm_rem_ops)[p.to_task]);
    }
    (*cpm_rem_work)[u] = best_w;
    (*cpm_rem_ops)[u] = best_ops;
  }
}

// Helper: computes horizon hint for dense vs sparse `StepProfile`.
int64_t EstimateHorizon(const SchedulingIndex& index,
                        absl::Span<const int> modes) {
  int64_t sum_dur = 0;
  int64_t max_est = 0;
  for (int t = 0; t < index.num_tasks(); ++t) {
    const TaskMode& m = index.tasks()[t].modes[modes[t]];
    sum_dur += std::max<int64_t>(0, m.duration);
    max_est = std::max(max_est, m.est);
  }
  return max_est + sum_dur + 16;
}

// Finds the earliest feasible start >= `earliest` on an SDST setup machine
// given currently placed `(start, end, local_idx)` tuples sorted by start.
struct PlacedSetupTask {
  int64_t start;
  int64_t end;
  int local_idx;
};

int64_t FindEarliestSetupMachineStart(const MachineSetupPrimitive& setup,
                                      absl::Span<const PlacedSetupTask> placed,
                                      int local_idx, int64_t earliest,
                                      int64_t latest, int64_t dur) {
  const int k = static_cast<int>(placed.size());
  for (int pos = 0; pos <= k; ++pos) {
    int64_t s = earliest;
    if (pos == 0) {
      s = std::max(s, setup.init_setup_est[local_idx]);
    } else {
      const PlacedSetupTask& prev = placed[pos - 1];
      s = std::max(s, prev.end + setup.setup_time[prev.local_idx][local_idx]);
    }
    if (s > latest) return kint64max;
    if (pos == k) return s;
    const PlacedSetupTask& nxt = placed[pos];
    if (s + dur + setup.setup_time[local_idx][nxt.local_idx] <= nxt.start) {
      return s;
    }
  }
  return kint64max;
}

// Builds a topological activity list ordered by `priorities` (smaller = first)
// with optional Regret-Based Biased Random Sampling (`rbrs_alpha > 0`).
std::vector<int> BuildPriorityActivityList(const SchedulingIndex& index,
                                           const TaskPrecAdj& adj,
                                           absl::Span<const uint8_t> active,
                                           absl::Span<const double> priorities,
                                           double rbrs_alpha,
                                           absl::BitGenRef rng) {
  const int n = index.num_tasks();
  std::vector<int> in_deg(n, 0);
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    for (const int pi : adj.out[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay >= 0 && active[p.to_task]) ++in_deg[p.to_task];
    }
  }
  std::vector<int> avail;
  avail.reserve(n);
  for (int t = 0; t < n; ++t) {
    if (active[t] && in_deg[t] == 0) avail.push_back(t);
  }

  std::vector<int> list;
  list.reserve(n);
  while (!avail.empty()) {
    int chosen_idx = 0;
    if (rbrs_alpha <= 0.0 || avail.size() == 1) {
      for (size_t i = 1; i < avail.size(); ++i) {
        if (priorities[avail[i]] < priorities[avail[chosen_idx]]) {
          chosen_idx = static_cast<int>(i);
        }
      }
    } else {
      // Regret-based biased sampling (Kolisch & Drexl 1996).
      double worst = priorities[avail[0]];
      for (size_t i = 1; i < avail.size(); ++i) {
        worst = std::max(worst, priorities[avail[i]]);
      }
      double sum_w = 0.0;
      std::vector<double> weights(avail.size());
      for (size_t i = 0; i < avail.size(); ++i) {
        const double w =
            std::pow(1.0 + (worst - priorities[avail[i]]), rbrs_alpha);
        weights[i] = w;
        sum_w += w;
      }
      double pick = absl::Uniform<double>(rng, 0.0, sum_w);
      for (size_t i = 0; i < avail.size(); ++i) {
        pick -= weights[i];
        if (pick <= 0.0 || i + 1 == avail.size()) {
          chosen_idx = static_cast<int>(i);
          break;
        }
      }
    }
    const int u = avail[chosen_idx];
    avail[chosen_idx] = avail.back();
    avail.pop_back();
    list.push_back(u);
    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0 || !active[p.to_task]) continue;
      if (--in_deg[p.to_task] == 0) avail.push_back(p.to_task);
    }
  }
  return list;
}

// Verifies a candidate schedule strictly through `index.WriteSolution()` and
// `sat::SolutionIsFeasible(index.model(), sol)` before accepting it.
void TryVerifyAndRecord(const SchedulingIndex& index,
                        absl::Span<const int64_t> starts,
                        absl::Span<const int> modes,
                        absl::Span<const uint8_t> active,
                        absl::string_view name,
                        std::vector<SchedulingHeuristicResult>* results) {
  std::vector<int64_t> sol;
  if (!index.WriteSolution(starts, modes, active, {}, &sol)) return;
  if (!SolutionIsFeasible(index.model(), sol)) return;

  int64_t obj = 0;
  if (index.model().has_objective()) {
    obj = ComputeInnerObjective(index.model().objective(), sol);
  }
  int64_t mk = 0;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (active[t]) {
      const TaskMode& tm = index.tasks()[t].modes[modes[t]];
      mk = std::max(mk, starts[t] + std::max(tm.duration, tm.min_makespan_lag));
    }
  }

  SchedulingHeuristicResult res;
  res.task_starts.assign(starts.begin(), starts.end());
  res.task_modes.assign(modes.begin(), modes.end());
  res.task_active.assign(active.begin(), active.end());
  res.verified_solution = std::move(sol);
  res.inner_objective = obj;
  res.makespan = mk;
  res.heuristic_name = std::string(name);
  results->push_back(std::move(res));
}

// Giffler-Thompson active schedule generator for disjunctive scheduling
// (JSP, FJSP, OSSP, SDST, WT-JSSP) supporting MWKR, MOPNR, SPT, Dynamic ATC,
// WSPT, EDD, Min-Setup, and RBRS. `hybrid_delta` in [0, 1] restricts the
// conflict set on the bottleneck machine to the candidates starting at or
// before `min_start + hybrid_delta * (min_ect - min_start)` (Bierwirth and
// Mattfeld 1999): 1 gives active schedules, 0 non-delay schedules.
enum class GtRule : uint8_t {
  kMwkr = 0,
  kMopnr = 1,
  kSpt = 2,
  kDynamicAtc = 3,
  kWspt = 4,
  kEdd = 5,
  kMinSetup = 6,
};

bool RunGifflerThompson(const SchedulingIndex& index, GtRule rule, double atc_k,
                        bool randomized, double hybrid_delta,
                        absl::BitGenRef rng, std::vector<int64_t>* task_starts,
                        std::vector<int>* task_modes,
                        std::vector<uint8_t>* task_active) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  if (n == 0 || num_m == 0) return false;
  if (index.num_active_cumulatives() > 0) return false;

  task_starts->assign(n, 0);
  task_modes->assign(n, 0);
  task_active->assign(n, 1);

  // Build static positive precedence graph (for fixed/single-mode tasks and
  // shared-start FJSP tasks).
  std::vector<int> zero_modes(n, 0);
  const TaskPrecAdj adj = BuildTaskPrecAdj(index, zero_modes, *task_active);
  std::vector<int64_t> cpm_est;
  std::vector<int64_t> cpm_rem_work;
  std::vector<int> cpm_rem_ops;
  std::vector<int> topo;
  ComputeStaticCpm(index, adj, zero_modes, *task_active, &cpm_est,
                   &cpm_rem_work, &cpm_rem_ops, &topo);

  // Compute due dates & tardiness weights per task (propagated backward along
  // job chains so earlier operations of a tardy job inherit its urgency).
  std::vector<int64_t> task_due(n, kint64max / 4);
  std::vector<int64_t> task_weight(n, 1);
  double avg_dur = 0.0;
  for (int t = 0; t < n; ++t) {
    avg_dur += static_cast<double>(index.tasks()[t].modes[0].duration);
  }
  avg_dur = std::max(1.0, avg_dur / std::max(1, n));
  for (const TaskPiecewiseObjective& pw : index.objective().piecewise_terms) {
    if (!pw.is_earliness) {
      const int64_t d = -pw.offset;
      task_due[pw.task] = std::min(task_due[pw.task], d);
      task_weight[pw.task] = std::max(task_weight[pw.task], pw.weight);
    }
  }
  for (int t = 0; t < n; ++t) {
    if (index.objective().task_start_cost[t] > 0) {
      task_due[t] = std::min<int64_t>(task_due[t], 0);
      task_weight[t] =
          std::max(task_weight[t], index.objective().task_start_cost[t]);
    }
  }
  for (int i = static_cast<int>(topo.size()) - 1; i >= 0; --i) {
    const int u = topo[i];
    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0) continue;
      const int v = p.to_task;
      if (task_due[v] < kint64max / 8) {
        // `start[v] >= time[u] + delay`, `time[u]` = start or end of `u`.
        const int64_t implied_d =
            task_due[v] - index.tasks()[v].modes[0].duration - p.min_delay +
            (p.from_start ? index.tasks()[u].modes[0].duration : 0);
        task_due[u] = std::min(task_due[u], implied_d);
        task_weight[u] = std::max(task_weight[u], task_weight[v]);
      }
    }
  }

  // Precompute `(machine, interval_idx) -> local_idx` for SDST setups.
  std::vector<absl::flat_hash_map<int, int>> mach_iv_to_local(num_m);
  for (int m = 0; m < num_m; ++m) {
    for (int loc = 0;
         loc < static_cast<int>(index.machines()[m].intervals.size()); ++loc) {
      mach_iv_to_local[m][index.machines()[m].intervals[loc]] = loc;
    }
  }

  std::vector<int> rem_preds(n, 0);
  for (int t = 0; t < n; ++t) {
    for (const int pi : adj.in[t]) {
      if (index.precedences()[pi].min_delay >= 0) ++rem_preds[t];
    }
  }
  std::vector<int64_t> job_ready(n, 0);
  std::vector<int> ready;
  ready.reserve(n);
  for (int t = 0; t < n; ++t) {
    job_ready[t] = index.tasks()[t].modes[0].est;
    if (rem_preds[t] == 0) ready.push_back(t);
  }

  std::vector<int64_t> mach_avail(num_m, 0);
  std::vector<int> mach_last_local(num_m, -1);

  auto eval_task_mode = [&](int t, int mode_idx, int64_t* start_out,
                            int64_t* end_out, int64_t* setup_out) -> bool {
    const TaskMode& mode = index.tasks()[t].modes[mode_idx];
    int64_t s = std::max(job_ready[t], mode.est);
    int64_t max_setup = 0;
    for (const int m : mode.machines) {
      const NoOverlapPrimitive& mach = index.machines()[m];
      int64_t m_ready = mach_avail[m];
      if (mach.setup.valid()) {
        int loc = -1;
        for (const int iv : mode.active_intervals) {
          auto it = mach_iv_to_local[m].find(iv);
          if (it != mach_iv_to_local[m].end()) {
            loc = it->second;
            break;
          }
        }
        if (loc >= 0) {
          if (mach_last_local[m] < 0) {
            const int64_t init_s = mach.setup.init_setup_est[loc];
            max_setup = std::max(max_setup, init_s);
            m_ready = std::max(m_ready, init_s);
          } else {
            const int64_t st = mach.setup.setup_time[mach_last_local[m]][loc];
            max_setup = std::max(max_setup, st);
            m_ready += st;
          }
        }
      }
      s = std::max(s, m_ready);
    }
    s = CeilTaskStart(index, t, s);
    if (s > mode.lst || s == kint64max) return false;
    *start_out = s;
    *end_out = s + mode.duration;
    *setup_out = max_setup;
    return true;
  };

  int scheduled_count = 0;
  while (!ready.empty()) {
    // Step 1: Find global earliest completion `(t*, mode*)` and bottleneck
    // machine `m*`.
    int64_t min_ect = kint64max;
    int star_machine = -1;
    int fallback_idx = -1;
    int fallback_mode = 0;
    int64_t fallback_start = 0;
    for (int ri = 0; ri < static_cast<int>(ready.size()); ++ri) {
      const int t = ready[ri];
      for (int mi = 0; mi < static_cast<int>(index.tasks()[t].modes.size());
           ++mi) {
        int64_t s = 0;
        int64_t e = 0;
        int64_t su = 0;
        if (!eval_task_mode(t, mi, &s, &e, &su)) continue;
        if (e < min_ect) {
          min_ect = e;
          fallback_idx = ri;
          fallback_mode = mi;
          fallback_start = s;
          star_machine = index.tasks()[t].modes[mi].machines.empty()
                             ? -1
                             : index.tasks()[t].modes[mi].machines[0];
        }
      }
    }
    if (fallback_idx < 0) return false;

    // Step 2: Build Giffler-Thompson conflict set `C` on `star_machine`: all
    // `(ri, mode)` using `star_machine` with `start < min_ect`.
    struct Cand {
      int ready_idx;
      int mode_idx;
      int64_t start;
      int64_t end;
      double score;  // Larger = better.
    };
    std::vector<Cand> conflict_set;
    // Earliest start on `star_machine`, for the hybrid conflict-set bound.
    int64_t min_start = min_ect;
    if (star_machine >= 0 && hybrid_delta < 1.0) {
      for (const int t : ready) {
        for (int mi = 0; mi < static_cast<int>(index.tasks()[t].modes.size());
             ++mi) {
          if (!absl::c_linear_search(index.tasks()[t].modes[mi].machines,
                                     star_machine)) {
            continue;
          }
          int64_t s = 0;
          int64_t e = 0;
          int64_t su = 0;
          if (eval_task_mode(t, mi, &s, &e, &su)) {
            min_start = std::min(min_start, s);
          }
        }
      }
    }
    const int64_t max_start =
        min_start +
        static_cast<int64_t>(hybrid_delta *
                             static_cast<double>(min_ect - min_start));
    if (star_machine >= 0) {
      for (int ri = 0; ri < static_cast<int>(ready.size()); ++ri) {
        const int t = ready[ri];
        for (int mi = 0; mi < static_cast<int>(index.tasks()[t].modes.size());
             ++mi) {
          const TaskMode& mode = index.tasks()[t].modes[mi];
          if (!absl::c_linear_search(mode.machines, star_machine)) continue;
          int64_t s = 0;
          int64_t e = 0;
          int64_t su = 0;
          if (!eval_task_mode(t, mi, &s, &e, &su)) continue;
          if (s >= min_ect) continue;
          if (hybrid_delta < 1.0 && s > max_start) continue;

          double score = 0.0;
          const double dur = std::max(1.0, static_cast<double>(mode.duration));
          switch (rule) {
            case GtRule::kMwkr:
              score = static_cast<double>(cpm_rem_work[t]) -
                      0.1 * static_cast<double>(e);
              break;
            case GtRule::kMopnr:
              score = static_cast<double>(cpm_rem_ops[t]) * 1000.0 +
                      static_cast<double>(cpm_rem_work[t]);
              break;
            case GtRule::kSpt:
              score = -dur - 0.1 * static_cast<double>(s);
              break;
            case GtRule::kDynamicAtc: {
              const double slack =
                  std::max(0.0, static_cast<double>(task_due[t] - e));
              const double w = static_cast<double>(task_weight[t]);
              score = (w / dur) * std::exp(-slack / (atc_k * avg_dur));
              break;
            }
            case GtRule::kWspt:
              score = static_cast<double>(task_weight[t]) / dur;
              break;
            case GtRule::kEdd:
              score = -static_cast<double>(task_due[t]);
              break;
            case GtRule::kMinSetup:
              score = -static_cast<double>(su) * 10.0 - static_cast<double>(e) +
                      0.25 * static_cast<double>(cpm_rem_work[t]);
              break;
          }
          if (randomized) {
            score += absl::Uniform<double>(rng, -0.15, 0.15) *
                     (1.0 + std::abs(score));
          }
          conflict_set.push_back({ri, mi, s, e, score});
        }
      }
    }

    int chosen_ri = fallback_idx;
    int chosen_mode = fallback_mode;
    int64_t chosen_start = fallback_start;
    if (!conflict_set.empty()) {
      int best_c = 0;
      for (size_t i = 1; i < conflict_set.size(); ++i) {
        if (conflict_set[i].score > conflict_set[best_c].score) {
          best_c = static_cast<int>(i);
        }
      }
      chosen_ri = conflict_set[best_c].ready_idx;
      chosen_mode = conflict_set[best_c].mode_idx;
      chosen_start = conflict_set[best_c].start;
    }

    const int u = ready[chosen_ri];
    ready[chosen_ri] = ready.back();
    ready.pop_back();

    const TaskMode& mode = index.tasks()[u].modes[chosen_mode];
    (*task_starts)[u] = chosen_start;
    (*task_modes)[u] = chosen_mode;
    const int64_t end_u = chosen_start + mode.duration;
    ++scheduled_count;

    for (const int m : mode.machines) {
      mach_avail[m] = std::max(mach_avail[m], end_u);
      if (index.machines()[m].setup.valid()) {
        for (const int iv : mode.active_intervals) {
          auto it = mach_iv_to_local[m].find(iv);
          if (it != mach_iv_to_local[m].end()) {
            mach_last_local[m] = it->second;
            break;
          }
        }
      }
    }

    for (const int pi : adj.out[u]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (p.min_delay < 0) continue;
      const int v = p.to_task;
      const int64_t cand = (p.from_start ? chosen_start : end_u) + p.min_delay;
      if (cand > job_ready[v]) job_ready[v] = cand;
      if (--rem_preds[v] == 0) ready.push_back(v);
    }
  }
  return scheduled_count == n;
}

// NEH / Taillard / Mastrolilli-Gambardella Best-Position Insertion Heuristic
// directly using `IncrementalTemporalDag::FindBestMachineInsertion()`.
bool RunBestPositionInsertion(const SchedulingIndex& index, bool randomized,
                              absl::BitGenRef rng,
                              std::vector<int64_t>* task_starts,
                              std::vector<int>* task_modes,
                              std::vector<uint8_t>* task_active) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  if (n == 0 || num_m == 0 || index.num_active_cumulatives() > 0 ||
      index.has_max_lag()) {
    return false;
  }

  // Only single-machine-per-mode tasks (JSP, FJSP, SDST).
  for (int t = 0; t < n; ++t) {
    for (const TaskMode& mode : index.tasks()[t].modes) {
      if (mode.machines.size() > 1) return false;
    }
  }

  task_starts->assign(n, 0);
  task_modes->assign(n, 0);
  task_active->assign(n, 1);

  std::vector<int> zero_modes(n, 0);
  const TaskPrecAdj adj = BuildTaskPrecAdj(index, zero_modes, *task_active);
  std::vector<int64_t> cpm_est;
  std::vector<int64_t> cpm_rem_work;
  std::vector<int> cpm_rem_ops;
  std::vector<int> topo;
  ComputeStaticCpm(index, adj, zero_modes, *task_active, &cpm_est,
                   &cpm_rem_work, &cpm_rem_ops, &topo);
  if (static_cast<int>(topo.size()) != n) return false;

  // Build IncrementalTemporalDag with all tasks initially inactive and all
  // machine slots empty.
  std::vector<DagNodeSpec> init_nodes(n);
  for (int t = 0; t < n; ++t) {
    const TaskMode& m0 = index.tasks()[t].modes[0];
    init_nodes[t] = {.est = m0.est,
                     .lst = std::min(m0.lst, kDagMaxSafeTime),
                     .dur = m0.duration,
                     .active = false};
  }
  std::vector<DagPrecedenceEdge> dag_precs;
  for (const TaskPrecedence& p : index.precedences()) {
    if (p.enforcement_lit == kNoLiteral && p.enforcement_lit2 == kNoLiteral &&
        p.min_delay >= 0) {
      dag_precs.push_back({.from = p.from_task,
                           .to = p.to_task,
                           .min_delay = p.min_delay,
                           .from_start = p.from_start});
    }
  }
  std::vector<std::vector<int>> mach_nodes(num_m);
  std::vector<DagMachineSetupSpec> mach_setups(num_m);
  for (int m = 0; m < num_m; ++m) {
    for (const int iv : index.machines()[m].intervals) {
      const int t = index.IntervalToTask(iv);
      if (t >= 0) mach_nodes[m].push_back(t);
    }
    if (index.machines()[m].setup.valid()) {
      mach_setups[m].init_setup_est = index.machines()[m].setup.init_setup_est;
      mach_setups[m].setup_time = index.machines()[m].setup.setup_time;
    }
  }

  IncrementalTemporalDag dag;
  dag.Build(init_nodes, dag_precs, mach_nodes, mach_setups,
            /*minimize_makespan=*/true, 1, {});
  std::vector<std::vector<int>> empty_seqs(num_m);
  if (!dag.ResetState(init_nodes, empty_seqs)) return false;

  // NEH topological insertion order: highest remaining work first.
  std::vector<double> prio(n);
  for (int t = 0; t < n; ++t) {
    prio[t] = -static_cast<double>(cpm_rem_work[t]);
  }
  const std::vector<int> insert_order = BuildPriorityActivityList(
      index, adj, *task_active, prio, randomized ? 2.5 : 0.0, rng);

  std::vector<int64_t> tails(n, 0);
  std::vector<uint8_t> is_crit(n, 0);

  for (const int t : insert_order) {
    dag.ComputeTailsAndCritical(&tails, &is_crit);
    const int64_t r_job = dag.ComputeJobHead(t);
    const int64_t q_job = cpm_rem_work[t] - index.tasks()[t].modes[0].duration;

    int best_mode = -1;
    int best_slot = -1;
    int best_after = -1;
    int64_t best_mk = kint64max;

    for (int mi = 0; mi < static_cast<int>(index.tasks()[t].modes.size());
         ++mi) {
      const TaskMode& mode = index.tasks()[t].modes[mi];
      if (mode.machines.empty()) {
        if (r_job + mode.duration < best_mk) {
          best_mk = r_job + mode.duration;
          best_mode = mi;
          best_slot = -1;
          best_after = -1;
        }
        continue;
      }
      const int m = mode.machines[0];
      const int slot = dag.FindSlot(t, m);
      if (slot < 0) continue;
      const BestMachineInsertion ins = dag.FindBestMachineInsertion(
          slot, mode.duration, mode.est, r_job, q_job, tails);
      if (ins.found && ins.estimated_makespan < best_mk) {
        best_mk = ins.estimated_makespan;
        best_mode = mi;
        best_slot = slot;
        best_after = ins.after_slot;
      }
    }
    if (best_mode < 0) return false;

    const TaskMode& chosen = index.tasks()[t].modes[best_mode];
    DagPatch patch;
    patch.AddNodeEdit({.node = t,
                       .active = true,
                       .dur = chosen.duration,
                       .est = chosen.est,
                       .lst = std::min(chosen.lst, kDagMaxSafeTime)});
    if (best_slot >= 0) patch.AddInsert(best_slot, best_after);
    if (!dag.CommitPatch(patch)) {
      // Fallback: append at tail of chosen machine.
      if (best_slot >= 0) {
        patch.Clear();
        patch.AddNodeEdit({.node = t,
                           .active = true,
                           .dur = chosen.duration,
                           .est = chosen.est,
                           .lst = std::min(chosen.lst, kDagMaxSafeTime)});
        patch.AddInsert(best_slot,
                        dag.machine_tail(dag.slot_machine(best_slot)));
        if (!dag.CommitPatch(patch)) return false;
      } else {
        return false;
      }
    }
    (*task_modes)[t] = best_mode;
  }

  for (int t = 0; t < n; ++t) {
    (*task_starts)[t] = dag.start(t);
  }
  return true;
}

// Max-lag SGS trials (see `MaxLagSgs`): the LST, minimum-slack and EST rules,
// then the same rules with random key noise (up to the mean duration). Stops
// at the time limit, after `max_trials_without_success` trials if none
// succeeded, or after as many trials without makespan improvement as there
// are deterministic rules once a schedule is found.
bool RunMaxLagUnschedulingSgs(const SchedulingIndex& index,
                              absl::Span<const int> modes,
                              absl::Span<const uint8_t> active,
                              int max_trials_without_success,
                              absl::BitGenRef rng, TimeLimit* time_limit,
                              std::vector<int64_t>* task_starts) {
  MaxLagSgs sgs;
  if (!sgs.Init(index, modes, active)) return false;
  const int n = index.num_tasks();
  constexpr int kNumRules = MaxLagSgs::kNumRules;
  std::vector<int64_t> best_starts;
  int64_t best_makespan = kint64max;
  int trials_without_improvement = 0;
  std::vector<int64_t> starts;
  std::vector<int64_t> noise(n, 0);
  for (int trial = 0;
       trials_without_improvement <= kNumRules || best_starts.empty();
       ++trial) {
    if (time_limit != nullptr && time_limit->LimitReached()) break;
    if (best_starts.empty() && trial >= max_trials_without_success) break;
    const bool randomized = trial >= kNumRules;
    const auto rule = static_cast<MaxLagSgs::Rule>(
        randomized ? absl::Uniform<int>(rng, 0, kNumRules) : trial);
    if (randomized) {
      for (int t = 0; t < n; ++t) {
        noise[t] = absl::Uniform<int64_t>(rng, 0, sgs.mean_duration() + 1);
      }
    }
    int64_t makespan = 0;
    const bool ok = sgs.Run(rule, noise, &starts, &makespan);
    // Charging each trial bounds this loop in deterministic mode.
    if (time_limit != nullptr) {
      DeterministicTimer<{.scale = 5.0e-08}> timer(time_limit,
                                                   sgs.last_run_work());
    }
    if (!ok) {
      ++trials_without_improvement;
      continue;
    }
    if (makespan < best_makespan) {
      best_makespan = makespan;
      best_starts = starts;
      trials_without_improvement = 0;
    } else {
      ++trials_without_improvement;
    }
  }
  if (best_starts.empty()) return false;
  *task_starts = std::move(best_starts);
  return true;
}
}  // namespace

bool AppendSharedStartArcs(const SchedulingIndex& index,
                           absl::Span<const uint8_t> active,
                           std::vector<int>* tails, std::vector<int>* heads,
                           std::vector<int64_t>* weights) {
  absl::flat_hash_map<int, int> var_to_first_task;
  for (int t = 0; t < index.num_tasks(); ++t) {
    if (!active[t]) continue;
    const AffineExpr& start = index.tasks()[t].start;
    if (start.is_constant()) continue;
    const auto [it, inserted] = var_to_first_task.insert({start.var, t});
    if (inserted) continue;
    const AffineExpr& first = index.tasks()[it->second].start;
    if (first.coeff != start.coeff) return false;
    const int64_t gap = start.offset - first.offset;
    tails->push_back(it->second);
    heads->push_back(t);
    weights->push_back(gap);
    tails->push_back(t);
    heads->push_back(it->second);
    weights->push_back(-gap);
  }
  return true;
}

bool MaxLagSgs::Init(const SchedulingIndex& index, absl::Span<const int> modes,
                     absl::Span<const uint8_t> active) {
  index_ = &index;
  modes_.assign(modes.begin(), modes.end());
  active_.assign(active.begin(), active.end());
  const int n = index.num_tasks();
  auto mode_of = [&](int t) -> const TaskMode& {
    return index.tasks()[t].modes[modes_[t]];
  };
  // Arc (u, v, w): s_v - s_u >= w for each active precedence.
  std::vector<int> tails, heads;
  std::vector<int64_t> weights;
  for (const TaskPrecedence& p : index.precedences()) {
    if (!PrecActiveForState(index, p, modes_, active_)) continue;
    tails.push_back(p.from_task);
    heads.push_back(p.to_task);
    weights.push_back((p.from_start ? 0 : mode_of(p.from_task).duration) +
                      p.min_delay);
  }
  if (!AppendSharedStartArcs(index, active_, &tails, &heads, &weights)) {
    return false;
  }
  const int num_arcs = static_cast<int>(tails.size());
  nonneg_preds_.assign(n, {});
  for (int a = 0; a < num_arcs; ++a) {
    if (weights[a] >= 0) nonneg_preds_[heads[a]].push_back(tails[a]);
  }
  net_.Build(n, tails, heads, weights);
  est0_.resize(n);
  lst0_.resize(n);
  int64_t sum_duration = 0;
  num_active_ = 0;
  for (int t = 0; t < n; ++t) {
    est0_[t] = mode_of(t).est;
    lst0_[t] = std::min(mode_of(t).lst, kDagMaxSafeTime);
    if (!active_[t]) continue;
    ++num_active_;
    sum_duration += mode_of(t).duration;
  }
  if (num_active_ == 0) return false;
  mean_duration_ = std::max<int64_t>(1, sum_duration / num_active_);

  // Cycle structures (iterative Tarjan) over the arcs between active tasks.
  std::vector<std::vector<int>> out_adj(n);
  for (int a = 0; a < num_arcs; ++a) out_adj[tails[a]].push_back(heads[a]);
  comp_of_.assign(n, -1);
  comps_.clear();
  {
    std::vector<int> order(n, -1), low(n, 0), stack, call;
    std::vector<size_t> next_edge(n, 0);
    std::vector<bool> on_stack(n, false);
    int counter = 0;
    for (int root = 0; root < n; ++root) {
      if (!active_[root] || order[root] >= 0) continue;
      call.push_back(root);
      while (!call.empty()) {
        const int u = call.back();
        if (order[u] < 0) {
          order[u] = low[u] = counter++;
          stack.push_back(u);
          on_stack[u] = true;
        }
        if (next_edge[u] < out_adj[u].size()) {
          const int v = out_adj[u][next_edge[u]++];
          if (order[v] < 0) {
            call.push_back(v);
          } else if (on_stack[v]) {
            low[u] = std::min(low[u], order[v]);
          }
          continue;
        }
        call.pop_back();
        if (!call.empty()) {
          low[call.back()] = std::min(low[call.back()], low[u]);
        }
        if (low[u] != order[u]) continue;
        comps_.emplace_back();
        while (true) {
          const int w = stack.back();
          stack.pop_back();
          on_stack[w] = false;
          comp_of_[w] = static_cast<int>(comps_.size()) - 1;
          comps_.back().push_back(w);
          if (w == u) break;
        }
      }
    }
  }
  const int num_comps = static_cast<int>(comps_.size());
  comp_internal_arcs_.assign(num_comps, 0);
  comp_succs_.assign(num_comps, {});
  comp_num_preds_.assign(num_comps, 0);
  for (int a = 0; a < num_arcs; ++a) {
    const int cu = comp_of_[tails[a]];
    const int cv = comp_of_[heads[a]];
    if (cu == cv) {
      ++comp_internal_arcs_[cu];
    } else {
      comp_succs_[cu].push_back(cv);
      ++comp_num_preds_[cv];
    }
  }
  horizon_hint_ = EstimateHorizon(index, modes_);
  cum_profiles_.assign(index.num_cumulatives(), StepProfile());
  mach_profiles_.assign(index.num_machines(), StepProfile());
  return true;
}

void MaxLagSgs::UpdateProfiles(int t, int64_t s, int sign) {
  const TaskMode& mode = index_->tasks()[t].modes[modes_[t]];
  for (const int m : mode.machines) {
    if (sign > 0) {
      mach_profiles_[m].AddTask(s, mode.duration, 1);
    } else {
      mach_profiles_[m].RemoveTask(s, mode.duration, 1);
    }
  }
  for (const auto& [c, dem] : mode.cum_demands) {
    if (index_->cumulatives()[c].is_redundant) continue;
    if (sign > 0) {
      cum_profiles_[c].AddTask(s, mode.duration, dem);
    } else {
      cum_profiles_[c].RemoveTask(s, mode.duration, dem);
    }
  }
}

int64_t MaxLagSgs::EarliestFit(int t, int64_t lo) const {
  const TaskMode& mode = index_->tasks()[t].modes[modes_[t]];
  int64_t s = CeilTaskStart(*index_, t, lo);
  while (s != kint64max && s <= kDagMaxSafeTime) {
    int64_t next = s;
    for (const int m : mode.machines) {
      next = std::max(next, mach_profiles_[m].FindEarliestFeasibleStart(
                                s, kDagMaxSafeTime, mode.duration, 1));
    }
    for (const auto& [c, dem] : mode.cum_demands) {
      if (index_->cumulatives()[c].is_redundant) continue;
      next = std::max(next, cum_profiles_[c].FindEarliestFeasibleStart(
                                s, kDagMaxSafeTime, mode.duration, dem));
    }
    if (next == kint64max) return kint64max;
    next = CeilTaskStart(*index_, t, next);
    if (next == s) return s;
    s = next;
  }
  return kint64max;
}

bool MaxLagSgs::Run(Rule rule, absl::Span<const int64_t> noise,
                    std::vector<int64_t>* starts, int64_t* makespan) {
  const SchedulingIndex& index = *index_;
  const int n = index.num_tasks();
  DCHECK(noise.empty() || static_cast<int>(noise.size()) == n);
  auto mode_of = [&](int t) -> const TaskMode& {
    return index.tasks()[t].modes[modes_[t]];
  };
  last_run_work_ = n;
  if (!net_.Reset(est0_, lst0_)) return false;
  for (int c = 0; c < index.num_cumulatives(); ++c) {
    if (!index.cumulatives()[c].is_redundant) {
      cum_profiles_[c].Reset(index.cumulatives()[c].max_capacity,
                             horizon_hint_);
    }
  }
  for (StepProfile& profile : mach_profiles_) profile.Reset(1, horizon_hint_);
  auto key = [&](int t) {
    const int64_t b = noise.empty() ? 0 : noise[t];
    switch (rule) {
      case Rule::kLatestStart:
        return net_.lst(t) + b;
      case Rule::kMinSlack:
        return net_.lst(t) - net_.est(t) + b;
      case Rule::kEarliestStart:
        return net_.est(t) + b;
    }
    return b;
  };

  starts->assign(n, 0);
  std::vector<int> remaining_preds = comp_num_preds_;
  std::vector<int> ready;
  for (int c = 0; c < static_cast<int>(comps_.size()); ++c) {
    if (remaining_preds[c] == 0) ready.push_back(c);
  }
  while (!ready.empty()) {
    // Ready SCC holding the smallest key.
    int best_pos = 0;
    int64_t best_key = kint64max;
    for (int pos = 0; pos < static_cast<int>(ready.size()); ++pos) {
      for (const int t : comps_[ready[pos]]) {
        if (key(t) < best_key) {
          best_key = key(t);
          best_pos = pos;
        }
      }
    }
    const int comp = ready[best_pos];
    ready[best_pos] = ready.back();
    ready.pop_back();
    const std::vector<int>& members = comps_[comp];
    int num_free = static_cast<int>(members.size());
    // Each unscheduling step delays a task of the SCC; a cycle structure may
    // need several rounds per task (quadratic in its size).
    int64_t budget = (int64_t{num_free} + comp_internal_arcs_[comp]) * num_free;
    while (num_free > 0) {
      last_run_work_ += static_cast<int64_t>(members.size());
      // Step 1.
      int best = -1;
      int best_any = -1;
      for (const int t : members) {
        if (net_.fixed(t)) continue;
        if (best_any < 0 || key(t) < key(best_any)) best_any = t;
        bool eligible = true;
        for (const int p : nonneg_preds_[t]) {
          if (!net_.fixed(p)) {
            eligible = false;
            break;
          }
        }
        if (eligible && (best < 0 || key(t) < key(best))) best = t;
      }
      const int j = best >= 0 ? best : best_any;
      // Step 2.
      const int64_t t_fit = EarliestFit(j, net_.est(j));
      if (t_fit != kint64max && t_fit <= net_.lst(j)) {
        // Step 3.
        if (!net_.Fix(j, t_fit)) return false;
        (*starts)[j] = t_fit;
        UpdateProfiles(j, t_fit, +1);
        --num_free;
        continue;
      }
      // Step 4 (with cascade).
      if (t_fit == kint64max) return false;
      int root = net_.LatestBoundRoot(j);
      if (root < 0) return false;
      int64_t need = (*starts)[root] + (t_fit - net_.lst(j));
      while (true) {
        if (root < 0 || --budget < 0) return false;
        DCHECK_EQ(comp_of_[root], comp);
        const int64_t root_start = (*starts)[root];
        for (const int t : members) {
          if (!net_.fixed(t) || (*starts)[t] < root_start) continue;
          UpdateProfiles(t, (*starts)[t], -1);
          net_.Unfix(t);
          ++num_free;
        }
        // Unscheduling only relaxes a consistent network.
        last_run_work_ += 2 * n;
        if (!net_.Recompute()) return false;
        if (need <= net_.lst(root)) {
          net_.RaiseRelease(root, need);
          if (!net_.Recompute()) return false;
          break;
        }
        const int next_root = net_.LatestBoundRoot(root);
        if (next_root >= 0) {
          need = (*starts)[next_root] + (need - net_.lst(root));
        }
        root = next_root;
      }
    }
    for (const int succ : comp_succs_[comp]) {
      if (--remaining_preds[succ] == 0) ready.push_back(succ);
    }
  }
  *makespan = 0;
  for (int t = 0; t < n; ++t) {
    if (!active_[t]) {
      (*starts)[t] = est0_[t];
      continue;
    }
    *makespan = std::max(*makespan,
                         (*starts)[t] + std::max(mode_of(t).duration,
                                                 mode_of(t).min_makespan_lag));
  }
  return true;
}

bool SelectFeasibleModes(const SchedulingIndex& index,
                         ModeSelectionStrategy strategy, absl::BitGenRef rng,
                         TimeLimit* time_limit, std::vector<int>* modes) {
  const int n = index.num_tasks();
  modes->assign(n, 0);
  if (!index.has_multi_mode()) return true;

  // Map `(task, mode) -> normalized non-renewable demand` for strategy scoring.
  std::vector<std::vector<double>> nr_score(n);
  for (int t = 0; t < n; ++t) {
    nr_score[t].assign(index.tasks()[t].modes.size(), 0.0);
  }
  for (const NonRenewablePrimitive& nr : index.non_renewables()) {
    const double cap = std::max(1.0, static_cast<double>(nr.capacity));
    for (const auto& [t, dems] : nr.task_mode_demands) {
      for (size_t m = 0; m < dems.size(); ++m) {
        nr_score[t][m] += static_cast<double>(dems[m]) / cap;
      }
    }
  }

  for (int t = 0; t < n; ++t) {
    const auto& tmodes = index.tasks()[t].modes;
    if (tmodes.size() <= 1) continue;
    if (strategy == ModeSelectionStrategy::kRandomized) {
      (*modes)[t] = absl::Uniform<int>(rng, 0, static_cast<int>(tmodes.size()));
      continue;
    }
    int best_m = 0;
    double best_val = 1e30;
    for (int m = 0; m < static_cast<int>(tmodes.size()); ++m) {
      double val = 0.0;
      if (strategy == ModeSelectionStrategy::kShortestDuration) {
        val = static_cast<double>(tmodes[m].duration);
      } else if (strategy == ModeSelectionStrategy::kMinNonRenewable) {
        val = nr_score[t][m] * 1000.0 + static_cast<double>(tmodes[m].duration);
      } else {
        // kMinResourceLoad: sum of duration * normalized renewable demand.
        double load = 0.0;
        for (const auto& [c, dem] : tmodes[m].cum_demands) {
          const double cap = std::max(
              1.0, static_cast<double>(index.cumulatives()[c].max_capacity));
          load += static_cast<double>(dem) / cap;
        }
        val = static_cast<double>(tmodes[m].duration) * (1.0 + load);
      }
      if (val < best_val) {
        best_val = val;
        best_m = m;
      }
    }
    (*modes)[t] = best_m;
  }

  const int num_nr = index.num_non_renewables();
  const auto conflicts = index.mode_conflicts();
  const bool check_temporal = index.has_max_lag();
  if (num_nr == 0 && conflicts.empty() && !check_temporal) return true;

  // Repair violated non-renewable budgets, pairwise mode incompatibilities, and
  // positive-length temporal cycles (for `rcpsp_mm_max`).
  //
  // penalty = 100 * (total non-renewable excess) + #active mode conflicts. It
  // is maintained incrementally: flipping the mode of task t only touches the
  // non-renewables and conflicts of t, so a flip is evaluated in O(deg(t)).
  std::vector<std::vector<std::pair<int, const std::vector<int64_t>*>>> task_nr(
      n);
  std::vector<int64_t> nr_usage(num_nr);
  for (int r = 0; r < num_nr; ++r) {
    const NonRenewablePrimitive& nr = index.non_renewables()[r];
    nr_usage[r] = nr.fixed_demand;
    for (const auto& [t, dems] : nr.task_mode_demands) {
      nr_usage[r] += dems[(*modes)[t]];
      task_nr[t].push_back({r, &dems});
    }
  }
  std::vector<std::vector<int>> task_conflicts(n);
  for (int i = 0; i < static_cast<int>(conflicts.size()); ++i) {
    task_conflicts[conflicts[i].task1].push_back(i);
    if (conflicts[i].task2 != conflicts[i].task1) {
      task_conflicts[conflicts[i].task2].push_back(i);
    }
  }
  auto nr_excess = [&](int r, int64_t usage) {
    return std::max<int64_t>(0, usage - index.non_renewables()[r].capacity);
  };
  auto conflict_is_active = [&](int i) {
    const ModeConflict& mc = conflicts[i];
    return (*modes)[mc.task1] == mc.mode1 && (*modes)[mc.task2] == mc.mode2;
  };
  int64_t penalty = 0;
  for (int r = 0; r < num_nr; ++r) penalty += 100 * nr_excess(r, nr_usage[r]);
  for (int i = 0; i < static_cast<int>(conflicts.size()); ++i) {
    if (conflict_is_active(i)) ++penalty;
  }
  // Penalty change when switching task t to mode m (`*modes` is unchanged).
  auto flip_delta = [&](int t, int m) -> int64_t {
    const int old_m = (*modes)[t];
    int64_t delta = 0;
    for (const auto& [r, dems] : task_nr[t]) {
      const int64_t usage = nr_usage[r];
      delta += 100 * (nr_excess(r, usage - (*dems)[old_m] + (*dems)[m]) -
                      nr_excess(r, usage));
    }
    for (const int i : task_conflicts[t]) {
      const bool before = conflict_is_active(i);
      (*modes)[t] = m;
      const bool after = conflict_is_active(i);
      (*modes)[t] = old_m;
      delta += static_cast<int>(after) - static_cast<int>(before);
    }
    return delta;
  };
  auto apply_flip = [&](int t, int m) {
    penalty += flip_delta(t, m);
    for (const auto& [r, dems] : task_nr[t]) {
      nr_usage[r] += (*dems)[m] - (*dems)[(*modes)[t]];
    }
    (*modes)[t] = m;
  };

  // Bellman-Ford check for temporal acyclicity and `[est, lst]` consistency
  // under the current mode vector; populates `bad_tasks` with multi-mode tasks
  // on any detected positive cycle or violated bound chain.
  const std::vector<uint8_t> all_active(n, 1);
  auto check_temporal_feasible = [&](std::vector<int>* bad_tasks) -> bool {
    bad_tasks->clear();
    if (!check_temporal) return true;
    struct Edge {
      int u;
      int v;
      int64_t w;
    };
    std::vector<Edge> edges;
    edges.reserve(index.precedences().size());
    for (const TaskPrecedence& p : index.precedences()) {
      if (!index.IsPrecedenceActive(p, *modes, all_active)) continue;
      const int64_t w = (p.from_start ? 0
                                      : index.tasks()[p.from_task]
                                            .modes[(*modes)[p.from_task]]
                                            .duration) +
                        p.min_delay;
      edges.push_back({p.from_task, p.to_task, w});
    }
    std::vector<int64_t> est(n);
    std::vector<int64_t> lst(n);
    std::vector<int> parent(n, -1);
    for (int t = 0; t < n; ++t) {
      const TaskMode& tm = index.tasks()[t].modes[(*modes)[t]];
      est[t] = tm.est;
      lst[t] = std::min(tm.lst, kDagMaxSafeTime);
    }
    int viol_node = -1;
    bool positive_cycle = false;
    for (int iter = 0; iter <= n; ++iter) {
      bool changed = false;
      int last_upd = -1;
      for (const Edge& e : edges) {
        const int64_t cand = CapAdd(est[e.u], e.w);
        if (cand > est[e.v]) {
          est[e.v] = cand;
          parent[e.v] = e.u;
          changed = true;
          last_upd = e.v;
          if (est[e.v] > lst[e.v]) {
            viol_node = e.v;
            break;
          }
        }
      }
      if (viol_node >= 0) break;
      if (!changed) break;
      if (iter == n) {
        positive_cycle = true;
        viol_node = last_upd;
      }
    }
    if (viol_node < 0 && !positive_cycle) return true;
    // Trace back along parent pointers to isolate tasks on the cycle/chain.
    int cur = viol_node;
    if (positive_cycle) {
      for (int k = 0; k < n && cur >= 0; ++k) cur = parent[cur];
    }
    std::vector<uint8_t> seen(n, 0);
    for (int k = 0; k < n && cur >= 0 && !seen[cur]; ++k) {
      seen[cur] = 1;
      if (index.tasks()[cur].modes.size() > 1) bad_tasks->push_back(cur);
      cur = parent[cur];
    }
    if (bad_tasks->empty()) {
      for (int t = 0; t < n; ++t) {
        if (index.tasks()[t].modes.size() > 1) bad_tasks->push_back(t);
      }
    }
    return false;
  };

  std::vector<int> multi_tasks;
  for (int t = 0; t < n; ++t) {
    if (index.tasks()[t].modes.size() > 1) multi_tasks.push_back(t);
  }
  std::vector<int> bad_tasks;
  if (multi_tasks.empty()) {
    return penalty == 0 && check_temporal_feasible(&bad_tasks);
  }

  const int max_steps = std::max(200, 8 * n);
  for (int step = 0; step < max_steps; ++step) {
    if (time_limit != nullptr && time_limit->LimitReached()) return false;
    if (penalty == 0) {
      if (check_temporal_feasible(&bad_tasks)) return true;
      // Flip one multi-mode task on the positive cycle / violated chain,
      // preferring a mode that keeps `penalty == 0`.
      int pick_t = -1;
      int pick_m = -1;
      int64_t best_delta = kint64max;
      int tie = 0;
      for (const int t : bad_tasks) {
        const int num_tm = static_cast<int>(index.tasks()[t].modes.size());
        for (int m = 0; m < num_tm; ++m) {
          if (m == (*modes)[t]) continue;
          const int64_t delta = flip_delta(t, m);
          if (delta < best_delta) {
            best_delta = delta;
            pick_t = t;
            pick_m = m;
            tie = 1;
          } else if (delta == best_delta &&
                     absl::Uniform<int>(rng, 0, ++tie) == 0) {
            pick_t = t;
            pick_m = m;
          }
        }
      }
      if (pick_t < 0) break;
      apply_flip(pick_t, pick_m);
      continue;
    }

    int best_t = -1;
    int best_m = -1;
    int64_t best_delta = 0;
    int tie = 0;
    for (const int t : multi_tasks) {
      const int num_tm = static_cast<int>(index.tasks()[t].modes.size());
      for (int m = 0; m < num_tm; ++m) {
        if (m == (*modes)[t]) continue;
        const int64_t delta = flip_delta(t, m);
        if (delta < best_delta) {
          best_delta = delta;
          best_t = t;
          best_m = m;
          tie = 1;
        } else if (delta == best_delta && delta < 0 &&
                   absl::Uniform<int>(rng, 0, ++tie) == 0) {
          best_t = t;
          best_m = m;
        }
      }
    }
    if (best_t >= 0) {
      apply_flip(best_t, best_m);
    } else {
      // Escaping local minimum in NR + conflict space: random perturbation.
      const int rt =
          multi_tasks[absl::Uniform<size_t>(rng, 0, multi_tasks.size())];
      const int num_tm = static_cast<int>(index.tasks()[rt].modes.size());
      apply_flip(
          rt,
          ((*modes)[rt] + 1 + absl::Uniform<int>(rng, 0, num_tm - 1)) % num_tm);
    }
  }
  return penalty == 0 && check_temporal_feasible(&bad_tasks);
}

bool DecodeSerialSgs(const SchedulingIndex& index,
                     absl::Span<const int> activity_list,
                     absl::Span<const int> modes,
                     absl::Span<const uint8_t> active,
                     std::vector<int64_t>* task_starts) {
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  const int num_c = index.num_cumulatives();
  task_starts->assign(n, 0);

  const TaskPrecAdj adj = BuildTaskPrecAdj(index, modes, active);
  const int64_t horizon_hint = EstimateHorizon(index, modes);

  std::vector<StepProfile> mach_profiles(num_m);
  std::vector<std::vector<PlacedSetupTask>> setup_placed(num_m);
  std::vector<absl::flat_hash_map<int, int>> mach_iv_to_local(num_m);
  for (int m = 0; m < num_m; ++m) {
    if (index.machines()[m].setup.valid()) {
      for (int loc = 0;
           loc < static_cast<int>(index.machines()[m].intervals.size());
           ++loc) {
        mach_iv_to_local[m][index.machines()[m].intervals[loc]] = loc;
      }
    } else {
      mach_profiles[m].Reset(1, horizon_hint);
    }
  }
  std::vector<StepProfile> cum_profiles(num_c);
  for (int c = 0; c < num_c; ++c) {
    if (!index.cumulatives()[c].is_redundant) {
      cum_profiles[c].Reset(index.cumulatives()[c].max_capacity, horizon_hint);
    }
  }

  std::vector<uint8_t> placed(n, 0);
  for (const int t : activity_list) {
    if (!active[t]) continue;
    const TaskMode& mode = index.tasks()[t].modes[modes[t]];
    int64_t es = mode.est;
    for (const int pi : adj.in[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (!placed[p.from_task] || p.min_delay < 0) continue;
      const int u = p.from_task;
      const int64_t u_ref =
          (*task_starts)[u] +
          (p.from_start ? 0 : index.tasks()[u].modes[modes[u]].duration);
      es = std::max(es, u_ref + p.min_delay);
    }

    int64_t s = CeilTaskStart(index, t, es);
    const int64_t lst = mode.lst;
    while (s <= lst && s != kint64max) {
      int64_t next_s = s;
      for (const int m : mode.machines) {
        if (index.machines()[m].setup.valid()) {
          int loc = -1;
          for (const int iv : mode.active_intervals) {
            auto it = mach_iv_to_local[m].find(iv);
            if (it != mach_iv_to_local[m].end()) {
              loc = it->second;
              break;
            }
          }
          if (loc >= 0) {
            next_s =
                std::max(next_s, FindEarliestSetupMachineStart(
                                     index.machines()[m].setup, setup_placed[m],
                                     loc, s, lst, mode.duration));
          }
        } else {
          next_s = std::max(next_s, mach_profiles[m].FindEarliestFeasibleStart(
                                        s, lst, mode.duration, 1));
        }
      }
      for (const auto& [c, dem] : mode.cum_demands) {
        next_s = std::max(next_s, cum_profiles[c].FindEarliestFeasibleStart(
                                      s, lst, mode.duration, dem));
      }
      if (next_s == kint64max || next_s > lst) return false;
      next_s = CeilTaskStart(index, t, next_s);
      if (next_s == s) break;
      s = next_s;
    }
    if (s > lst || s == kint64max) return false;

    (*task_starts)[t] = s;
    placed[t] = 1;
    for (const int m : mode.machines) {
      if (index.machines()[m].setup.valid()) {
        int loc = -1;
        for (const int iv : mode.active_intervals) {
          auto it = mach_iv_to_local[m].find(iv);
          if (it != mach_iv_to_local[m].end()) {
            loc = it->second;
            break;
          }
        }
        if (loc >= 0) {
          auto& vec = setup_placed[m];
          vec.push_back({s, s + mode.duration, loc});
          absl::c_sort(vec,
                       [](const PlacedSetupTask& a, const PlacedSetupTask& b) {
                         return a.start < b.start;
                       });
        }
      } else {
        mach_profiles[m].AddTask(s, mode.duration, 1);
      }
    }
    for (const auto& [c, dem] : mode.cum_demands) {
      cum_profiles[c].AddTask(s, mode.duration, dem);
    }
  }
  return true;
}

bool DecodeParallelSgs(const SchedulingIndex& index,
                       absl::Span<const double> priorities,
                       absl::Span<const int> modes,
                       absl::Span<const uint8_t> active,
                       std::vector<int64_t>* task_starts) {
  if (index.has_setup_circuits()) return false;
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  const int num_c = index.num_cumulatives();
  task_starts->assign(n, 0);

  const TaskPrecAdj adj = BuildTaskPrecAdj(index, modes, active);
  const int64_t horizon_hint = EstimateHorizon(index, modes);

  std::vector<StepProfile> mach_profiles(num_m);
  for (int m = 0; m < num_m; ++m) mach_profiles[m].Reset(1, horizon_hint);
  std::vector<StepProfile> cum_profiles(num_c);
  for (int c = 0; c < num_c; ++c) {
    if (!index.cumulatives()[c].is_redundant) {
      cum_profiles[c].Reset(index.cumulatives()[c].max_capacity, horizon_hint);
    }
  }

  std::vector<int> rem_preds(n, 0);
  std::vector<int64_t> min_start(n, 0);
  std::vector<uint8_t> placed(n, 0);
  int total_active = 0;
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    ++total_active;
    min_start[t] =
        CeilTaskStart(index, t, index.tasks()[t].modes[modes[t]].est);
    for (const int pi : adj.in[t]) {
      if (index.precedences()[pi].min_delay >= 0) ++rem_preds[t];
    }
  }

  int64_t cur_time = kint64max;
  for (int t = 0; t < n; ++t) {
    if (active[t] && rem_preds[t] == 0) {
      cur_time = std::min(cur_time, min_start[t]);
    }
  }
  if (cur_time == kint64max) return total_active == 0;

  std::vector<int64_t> finish_events;
  int placed_count = 0;
  std::vector<int> eligible;
  eligible.reserve(n);

  while (placed_count < total_active) {
    eligible.clear();
    for (int t = 0; t < n; ++t) {
      if (!active[t] || placed[t] || rem_preds[t] > 0) continue;
      if (min_start[t] <= cur_time) eligible.push_back(t);
    }
    absl::c_sort(eligible,
                 [&](int a, int b) { return priorities[a] < priorities[b]; });

    bool placed_any = false;
    for (const int t : eligible) {
      const TaskMode& mode = index.tasks()[t].modes[modes[t]];
      const int64_t s = CeilTaskStart(index, t, cur_time);
      if (s != cur_time || s > mode.lst) continue;
      bool ok = true;
      for (const int m : mode.machines) {
        if (!mach_profiles[m].CanFit(s, mode.duration, 1)) {
          ok = false;
          break;
        }
      }
      if (ok) {
        for (const auto& [c, dem] : mode.cum_demands) {
          if (!cum_profiles[c].CanFit(s, mode.duration, dem)) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) continue;

      (*task_starts)[t] = s;
      placed[t] = 1;
      ++placed_count;
      placed_any = true;
      for (const int m : mode.machines)
        mach_profiles[m].AddTask(s, mode.duration, 1);
      for (const auto& [c, dem] : mode.cum_demands) {
        cum_profiles[c].AddTask(s, mode.duration, dem);
      }
      const int64_t end_t = s + mode.duration;
      if (end_t > cur_time) finish_events.push_back(end_t);
      for (const int pi : adj.out[t]) {
        const TaskPrecedence& p = index.precedences()[pi];
        if (p.min_delay < 0) continue;
        const int v = p.to_task;
        const int64_t cand = (p.from_start ? s : end_t) + p.min_delay;
        min_start[v] = std::max(min_start[v], CeilTaskStart(index, v, cand));
        --rem_preds[v];
      }
    }

    if (placed_count == total_active) break;
    if (placed_any)
      continue;  // Re-check newly released zero-dur tasks at cur_time.

    // Advance `cur_time` to the smallest event time strictly > `cur_time`.
    int64_t next_time = kint64max;
    for (const int64_t ev : finish_events) {
      if (ev > cur_time && ev < next_time) next_time = ev;
    }
    for (int t = 0; t < n; ++t) {
      if (active[t] && !placed[t] && rem_preds[t] == 0) {
        if (min_start[t] > cur_time && min_start[t] < next_time) {
          next_time = min_start[t];
        }
      }
    }
    if (next_time == kint64max) return false;
    cur_time = next_time;
  }
  return true;
}

void ApplyDoubleJustificationFbi(const SchedulingIndex& index,
                                 absl::Span<const int> modes,
                                 absl::Span<const uint8_t> active,
                                 std::vector<int64_t>* task_starts) {
  if (index.has_setup_circuits() || index.has_max_lag()) return;
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  const int num_c = index.num_cumulatives();
  if (n <= 1) return;

  const TaskPrecAdj adj = BuildTaskPrecAdj(index, modes, active);
  int64_t makespan = 0;
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const TaskMode& tm = index.tasks()[t].modes[modes[t]];
    makespan =
        std::max(makespan, (*task_starts)[t] +
                               std::max(tm.duration, tm.min_makespan_lag));
  }

  std::vector<StepProfile> mach_profiles(num_m);
  std::vector<StepProfile> cum_profiles(num_c);
  auto reset_profiles = [&]() {
    for (int m = 0; m < num_m; ++m) mach_profiles[m].Reset(1, makespan + 8);
    for (int c = 0; c < num_c; ++c) {
      if (!index.cumulatives()[c].is_redundant) {
        cum_profiles[c].Reset(index.cumulatives()[c].max_capacity,
                              makespan + 8);
      }
    }
  };

  // Pass 1: Right-justification (reverse topological, descending end time).
  std::vector<int64_t> key(n, 0);
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const TaskMode& tm = index.tasks()[t].modes[modes[t]];
    key[t] = -((*task_starts)[t] + std::max(tm.duration, tm.min_makespan_lag));
  }
  std::vector<int> order =
      PriorityTopologicalOrder(index, adj, active, key, /*reverse=*/true);
  // A zero-delay cycle leaves tasks out of any topological order.
  if (static_cast<int>(order.size()) !=
      static_cast<int>(absl::c_count(active, 1))) {
    return;
  }

  std::vector<int64_t> right_starts = *task_starts;
  reset_profiles();
  std::vector<uint8_t> placed(n, 0);
  bool right_ok = true;
  for (const int t : order) {
    const TaskMode& mode = index.tasks()[t].modes[modes[t]];
    int64_t ls = std::min(
        mode.lst, makespan - std::max(mode.duration, mode.min_makespan_lag));
    for (const int pi : adj.out[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      if (!placed[p.to_task]) continue;
      const int64_t bound = right_starts[p.to_task] - p.min_delay -
                            (p.from_start ? 0 : mode.duration);
      ls = std::min(ls, bound);
    }
    int64_t s = FloorTaskStart(index, t, ls);
    while (s >= mode.est && s != kint64min) {
      int64_t next_s = s;
      for (const int m : mode.machines) {
        next_s = std::min(next_s, mach_profiles[m].FindLatestFeasibleStart(
                                      mode.est, s, mode.duration, 1));
      }
      for (const auto& [c, dem] : mode.cum_demands) {
        next_s = std::min(next_s, cum_profiles[c].FindLatestFeasibleStart(
                                      mode.est, s, mode.duration, dem));
      }
      if (next_s == kint64min || next_s < mode.est) {
        right_ok = false;
        break;
      }
      next_s = FloorTaskStart(index, t, next_s);
      if (next_s == s) break;
      s = next_s;
    }
    if (!right_ok || s < mode.est || s == kint64min) {
      right_ok = false;
      break;
    }
    right_starts[t] = s;
    placed[t] = 1;
    for (const int m : mode.machines)
      mach_profiles[m].AddTask(s, mode.duration, 1);
    for (const auto& [c, dem] : mode.cum_demands) {
      cum_profiles[c].AddTask(s, mode.duration, dem);
    }
  }
  if (!right_ok) return;

  // Pass 2: Left-justification (topological, ascending right-justified
  // start time).
  order = PriorityTopologicalOrder(index, adj, active, right_starts,
                                   /*reverse=*/false);
  std::vector<int64_t> left_starts;
  if (DecodeSerialSgs(index, order, modes, active, &left_starts)) {
    int64_t new_mk = 0;
    for (const int t : order) {
      const TaskMode& tm = index.tasks()[t].modes[modes[t]];
      new_mk = std::max(
          new_mk, left_starts[t] + std::max(tm.duration, tm.min_makespan_lag));
    }
    if (new_mk <= makespan) {
      *task_starts = std::move(left_starts);
    }
  }
}

namespace {

// Optimal re-timing of a feasible schedule for an earliness/tardiness
// objective, keeping its resource orders (see `TimePlacementProblem`):
// - consecutive tasks of each machine keep their order;
// - on each cumulative, every pair of tasks that do not overlap keeps its
//   order. Then any set of tasks that overlap in the new schedule pairwise
//   overlapped in the old one, hence (1D Helly property) all overlapped at a
//   common time, where the old schedule already met the capacity. So the new
//   schedule is resource-feasible.
// Precedences and [est, lst] windows are kept as difference constraints.
// Replaces `task_starts` only if the piecewise cost strictly decreases and
// every start stays in its (possibly holey) domain. Returns true if replaced.
bool ApplyTimePlacementWithFixedResourceOrders(
    const SchedulingIndex& index, absl::Span<const int> modes,
    absl::Span<const uint8_t> active, const TaskPrecAdj& adj,
    const std::function<int64_t(int, int64_t)>& eval_task_cost,
    std::vector<int64_t>* task_starts) {
  const SchedulingObjective& obj = index.objective();
  if (obj.has_makespan) return false;
  for (const TaskPiecewiseObjective& pw : obj.piecewise_terms) {
    if (pw.weight < 0) return false;
  }
  const int n = index.num_tasks();
  const std::vector<int64_t>& starts = *task_starts;
  auto duration = [&](int t) {
    return index.tasks()[t].modes[modes[t]].duration;
  };

  TimePlacementProblem problem;
  std::vector<int> point(n, -1);
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const TaskMode& mode = index.tasks()[t].modes[modes[t]];
    point[t] = problem.AddTimePoint(mode.est, mode.lst, obj.task_start_cost[t]);
  }
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    for (const int pi : adj.out[t]) {
      const TaskPrecedence& p = index.precedences()[pi];
      problem.AddPrecedence(point[t], point[p.to_task],
                            (p.from_start ? 0 : duration(t)) + p.min_delay);
    }
  }
  std::vector<std::vector<int>> machine_tasks(index.num_machines());
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    for (const int m : index.tasks()[t].modes[modes[t]].machines) {
      machine_tasks[m].push_back(t);
    }
  }
  for (std::vector<int>& tasks : machine_tasks) {
    absl::c_sort(tasks, [&](int a, int b) { return starts[a] < starts[b]; });
    for (size_t k = 1; k < tasks.size(); ++k) {
      problem.AddPrecedence(point[tasks[k - 1]], point[tasks[k]],
                            duration(tasks[k - 1]));
    }
  }
  for (int c = 0; c < index.num_cumulatives(); ++c) {
    if (index.cumulatives()[c].is_redundant) continue;
    std::vector<int> tasks;
    for (int t = 0; t < n; ++t) {
      if (!active[t] || duration(t) == 0) continue;
      for (const auto& [cum, dem] :
           index.tasks()[t].modes[modes[t]].cum_demands) {
        if (cum == c && dem > 0) tasks.push_back(t);
      }
    }
    // Transitive reduction: in start order, i -> j is implied by i -> k -> j
    // when task k (after i) ends before j starts, so i links only to the
    // tasks starting before the earliest end among those already linked.
    absl::c_sort(tasks, [&](int a, int b) { return starts[a] < starts[b]; });
    for (size_t a = 0; a < tasks.size(); ++a) {
      const int i = tasks[a];
      const int64_t end_i = starts[i] + duration(i);
      auto it = std::partition_point(tasks.begin() + a + 1, tasks.end(),
                                     [&](int j) { return starts[j] < end_i; });
      int64_t min_linked_end = std::numeric_limits<int64_t>::max();
      for (; it != tasks.end() && starts[*it] < min_linked_end; ++it) {
        problem.AddPrecedence(point[i], point[*it], duration(i));
        min_linked_end = std::min(min_linked_end, starts[*it] + duration(*it));
      }
    }
  }
  // weight * max(min_val, sign * (s + c) + offset), with c = duration if
  // `from_end`, equals weight * min_val plus a tardiness hinge (sign = +1, due
  // min_val - offset - c) or an earliness hinge (sign = -1, due
  // offset - c - min_val).
  for (const TaskPiecewiseObjective& pw : obj.piecewise_terms) {
    if (!active[pw.task]) continue;
    const int64_t c = pw.from_end ? duration(pw.task) : 0;
    if (pw.is_earliness) {
      problem.AddEarliness(point[pw.task], pw.offset - c - pw.min_val,
                           pw.weight);
    } else {
      problem.AddTardiness(point[pw.task], pw.min_val - pw.offset - c,
                           pw.weight);
    }
  }

  std::vector<int64_t> times;
  if (!problem.Solve(&times)) return false;
  int64_t old_cost = 0;
  int64_t new_cost = 0;
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const int64_t s = times[point[t]];
    if (CeilTaskStart(index, t, s) != s) return false;
    old_cost += eval_task_cost(t, starts[t]);
    new_cost += eval_task_cost(t, s);
  }
  if (new_cost >= old_cost) return false;
  for (int t = 0; t < n; ++t) {
    if (active[t]) (*task_starts)[t] = times[point[t]];
  }
  return true;
}

}  // namespace

void ApplyOptimalEarlinessTardinessShift(const SchedulingIndex& index,
                                         absl::Span<const int> modes,
                                         absl::Span<const uint8_t> active,
                                         std::vector<int64_t>* task_starts) {
  if (!index.objective().has_earliness || index.has_setup_circuits() ||
      index.has_max_lag()) {
    return;
  }
  const int n = index.num_tasks();
  const int num_m = index.num_machines();
  const int num_c = index.num_cumulatives();
  const TaskPrecAdj adj = BuildTaskPrecAdj(index, modes, active);

  // Build per-task piecewise objective terms for O(1) 1D cost evaluation.
  std::vector<std::vector<int>> task_pw(n);
  for (int i = 0;
       i < static_cast<int>(index.objective().piecewise_terms.size()); ++i) {
    task_pw[index.objective().piecewise_terms[i].task].push_back(i);
  }
  const std::function<int64_t(int, int64_t)> eval_task_cost =
      [&](int t, int64_t s) -> int64_t {
    const int64_t dur = index.tasks()[t].modes[modes[t]].duration;
    int64_t cost = index.objective().task_start_cost[t] * s;
    for (const int idx : task_pw[t]) {
      const TaskPiecewiseObjective& pw = index.objective().piecewise_terms[idx];
      const int64_t tv = pw.from_end ? (s + dur) : s;
      const int64_t v =
          std::max(pw.min_val, (pw.is_earliness ? -tv : tv) + pw.offset);
      cost += pw.weight * v;
    }
    return cost;
  };

  // Optimal re-timing under the current resource orders first; the 1D shifts
  // below may then still exploit resource slack that changes these orders.
  ApplyTimePlacementWithFixedResourceOrders(index, modes, active, adj,
                                            eval_task_cost, task_starts);

  int64_t max_lst = 0;
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const TaskMode& mode = index.tasks()[t].modes[modes[t]];
    int64_t target_end = (*task_starts)[t] + mode.duration;
    for (const int idx : task_pw[t]) {
      const TaskPiecewiseObjective& pw = index.objective().piecewise_terms[idx];
      const int64_t tv =
          pw.is_earliness ? (pw.offset - pw.min_val) : (pw.min_val - pw.offset);
      const int64_t bp_end = pw.from_end ? tv : (tv + mode.duration);
      if (bp_end > target_end) target_end = bp_end;
    }
    max_lst = std::max(max_lst, std::min(mode.lst + mode.duration, target_end));
  }

  std::vector<StepProfile> mach_profiles(num_m);
  for (int m = 0; m < num_m; ++m) mach_profiles[m].Reset(1, max_lst + 8);
  std::vector<StepProfile> cum_profiles(num_c);
  for (int c = 0; c < num_c; ++c) {
    if (!index.cumulatives()[c].is_redundant) {
      cum_profiles[c].Reset(index.cumulatives()[c].max_capacity, max_lst + 8);
    }
  }
  for (int t = 0; t < n; ++t) {
    if (!active[t]) continue;
    const TaskMode& mode = index.tasks()[t].modes[modes[t]];
    for (const int m : mode.machines) {
      mach_profiles[m].AddTask((*task_starts)[t], mode.duration, 1);
    }
    for (const auto& [c, dem] : mode.cum_demands) {
      cum_profiles[c].AddTask((*task_starts)[t], mode.duration, dem);
    }
  }

  std::vector<int> order;
  order.reserve(n);
  for (int t = 0; t < n; ++t) {
    if (active[t]) order.push_back(t);
  }
  absl::c_sort(order, [&](int a, int b) {
    return (*task_starts)[a] > (*task_starts)[b];
  });

  // 2 passes of right-to-left optimal 1D coordinate shifts.
  for (int pass = 0; pass < 2; ++pass) {
    bool improved = false;
    for (const int t : order) {
      const TaskMode& mode = index.tasks()[t].modes[modes[t]];
      const int64_t cur_s = (*task_starts)[t];
      // Compute precedence window `[lo, hi]`.
      int64_t lo = mode.est;
      int64_t hi = mode.lst;
      for (const int pi : adj.in[t]) {
        const TaskPrecedence& p = index.precedences()[pi];
        const int u = p.from_task;
        const int64_t u_ref =
            (*task_starts)[u] +
            (p.from_start ? 0 : index.tasks()[u].modes[modes[u]].duration);
        lo = std::max(lo, u_ref + p.min_delay);
      }
      for (const int pi : adj.out[t]) {
        const TaskPrecedence& p = index.precedences()[pi];
        const int64_t v_bound = (*task_starts)[p.to_task] - p.min_delay -
                                (p.from_start ? 0 : mode.duration);
        hi = std::min(hi, v_bound);
      }
      if (lo >= hi) continue;

      // Collect ideal due-date target breakpoints inside `[lo, hi]`.
      std::vector<int64_t> targets = {lo, hi};
      for (const int idx : task_pw[t]) {
        const TaskPiecewiseObjective& pw =
            index.objective().piecewise_terms[idx];
        // Breakpoint where `(+/- tv + offset) == min_val`.
        const int64_t tv = pw.is_earliness ? (pw.offset - pw.min_val)
                                           : (pw.min_val - pw.offset);
        const int64_t s_bp = pw.from_end ? (tv - mode.duration) : tv;
        if (s_bp >= lo && s_bp <= hi) targets.push_back(s_bp);
      }

      // Remove `t` from profiles, test feasible slots near targets, re-insert.
      for (const int m : mode.machines) {
        mach_profiles[m].RemoveTask(cur_s, mode.duration, 1);
      }
      for (const auto& [c, dem] : mode.cum_demands) {
        cum_profiles[c].RemoveTask(cur_s, mode.duration, dem);
      }

      int64_t best_s = cur_s;
      int64_t best_c = eval_task_cost(t, cur_s);

      auto try_slot = [&](int64_t cand) {
        if (cand < lo || cand > hi || cand == kint64max || cand == kint64min) {
          return;
        }
        if (CeilTaskStart(index, t, cand) != cand) return;
        for (const int m : mode.machines) {
          if (!mach_profiles[m].CanFit(cand, mode.duration, 1)) return;
        }
        for (const auto& [c, dem] : mode.cum_demands) {
          if (!cum_profiles[c].CanFit(cand, mode.duration, dem)) return;
        }
        const int64_t c_val = eval_task_cost(t, cand);
        if (c_val < best_c) {
          best_c = c_val;
          best_s = cand;
        }
      };

      for (const int64_t tgt : targets) {
        try_slot(tgt);
        // Also probe earliest feasible >= tgt and latest feasible <= tgt.
        int64_t s_right = tgt;
        int64_t s_left = tgt;
        for (const auto& [c, dem] : mode.cum_demands) {
          s_right = std::max(s_right, cum_profiles[c].FindEarliestFeasibleStart(
                                          tgt, hi, mode.duration, dem));
          s_left = std::min(s_left, cum_profiles[c].FindLatestFeasibleStart(
                                        lo, tgt, mode.duration, dem));
        }
        for (const int m : mode.machines) {
          s_right =
              std::max(s_right, mach_profiles[m].FindEarliestFeasibleStart(
                                    tgt, hi, mode.duration, 1));
          s_left = std::min(s_left, mach_profiles[m].FindLatestFeasibleStart(
                                        lo, tgt, mode.duration, 1));
        }
        if (s_right <= hi) try_slot(CeilTaskStart(index, t, s_right));
        if (s_left >= lo) try_slot(FloorTaskStart(index, t, s_left));
      }

      (*task_starts)[t] = best_s;
      if (best_s != cur_s) improved = true;
      for (const int m : mode.machines) {
        mach_profiles[m].AddTask(best_s, mode.duration, 1);
      }
      for (const auto& [c, dem] : mode.cum_demands) {
        cum_profiles[c].AddTask(best_s, mode.duration, dem);
      }
    }
    if (!improved) break;
  }
}

std::vector<SchedulingHeuristicResult> RunSchedulingFirstSolutionPortfolio(
    const SchedulingIndex& index, absl::BitGenRef rng, TimeLimit* time_limit,
    int max_returned_solutions) {
  std::vector<SchedulingHeuristicResult> results;
  if (!index.has_scheduling()) return results;

  const int n = index.num_tasks();
  std::vector<uint8_t> active(n, 1);
  // Optional tasks without a positive reward default to active (or inactive if
  // they have positive fixed cost); we try both when optional tasks exist.
  std::vector<int64_t> starts;
  std::vector<int> modes(n, 0);

  // --- Branch 1: Max-Lag Unscheduling SGS (`rcpsp_sm_max`, `rcpsp_mm_max`) ---
  if (index.has_max_lag()) {
    const std::vector<ModeSelectionStrategy> m_strats =
        index.has_multi_mode()
            ? std::vector<
                  ModeSelectionStrategy>{ModeSelectionStrategy::
                                             kMinNonRenewable,
                                         ModeSelectionStrategy::
                                             kShortestDuration,
                                         ModeSelectionStrategy::
                                             kMinResourceLoad,
                                         ModeSelectionStrategy::kRandomized,
                                         ModeSelectionStrategy::kRandomized,
                                         ModeSelectionStrategy::kRandomized,
                                         ModeSelectionStrategy::kRandomized,
                                         ModeSelectionStrategy::kRandomized,
                                         ModeSelectionStrategy::kRandomized}
            : std::vector<ModeSelectionStrategy>{
                  ModeSelectionStrategy::kShortestDuration};
    for (const ModeSelectionStrategy ms : m_strats) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;
      if (!SelectFeasibleModes(index, ms, rng, time_limit, &modes)) continue;
      // Single mode: keep trying (randomized) until the time limit. Multi
      // mode: after the deterministic rules and as many randomized trials,
      // move on to the next mode vector.
      const int max_trials_without_success =
          index.has_multi_mode()
              ? 2 * MaxLagSgs::kNumRules
              : (time_limit != nullptr ? kint32max : MaxLagSgs::kNumRules);
      if (RunMaxLagUnschedulingSgs(index, modes, active,
                                   max_trials_without_success, rng, time_limit,
                                   &starts)) {
        TryVerifyAndRecord(index, starts, modes, active,
                           "MaxLagUnschedulingSGS", &results);
      }
    }
  }

  // --- Branch 2: Pure Disjunctive Heuristics (Giffler-Thompson + NEH) ---
  if (index.num_machines() > 0 && index.num_active_cumulatives() == 0 &&
      !index.has_max_lag()) {
    // Choose dispatch rules adapted to the objective & setup structure.
    struct GtConfig {
      GtRule rule;
      double atc_k;
      bool rand;
      const char* name;
      double hybrid_delta = 1.0;
    };
    std::vector<GtConfig> configs;
    if (!index.objective().piecewise_terms.empty() ||
        !index.objective().has_makespan) {
      configs.push_back({GtRule::kDynamicAtc, 1.0, false, "GT_ATC_1.0"});
      configs.push_back({GtRule::kDynamicAtc, 2.0, false, "GT_ATC_2.0"});
      configs.push_back({GtRule::kDynamicAtc, 3.5, false, "GT_ATC_3.5"});
      configs.push_back({GtRule::kWspt, 2.0, false, "GT_WSPT"});
      configs.push_back({GtRule::kEdd, 2.0, false, "GT_EDD"});
      configs.push_back({GtRule::kDynamicAtc, 2.0, true, "GT_ATC_RBRS"});
      configs.push_back({GtRule::kDynamicAtc, 2.0, false, "GT_ATC_2.0_ND",
                         /*hybrid_delta=*/0.0});
      configs.push_back({GtRule::kDynamicAtc, 2.0, false, "GT_ATC_2.0_H05",
                         /*hybrid_delta=*/0.5});
    }
    if (index.has_setup_circuits()) {
      configs.push_back({GtRule::kMinSetup, 2.0, false, "GT_MinSetup"});
      configs.push_back({GtRule::kMinSetup, 2.0, true, "GT_MinSetup_RBRS"});
    }
    configs.push_back({GtRule::kMwkr, 2.0, false, "GT_MWKR"});
    configs.push_back({GtRule::kMopnr, 2.0, false, "GT_MOPNR"});
    configs.push_back({GtRule::kSpt, 2.0, false, "GT_SPT"});
    configs.push_back({GtRule::kMwkr, 2.0, true, "GT_MWKR_RBRS1"});
    configs.push_back({GtRule::kMwkr, 2.0, true, "GT_MWKR_RBRS2"});

    for (const GtConfig& cfg : configs) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;
      if (RunGifflerThompson(index, cfg.rule, cfg.atc_k, cfg.rand,
                             cfg.hybrid_delta, rng, &starts, &modes, &active)) {
        if (index.objective().has_makespan && !index.has_setup_circuits()) {
          ApplyDoubleJustificationFbi(index, modes, active, &starts);
        }
        TryVerifyAndRecord(index, starts, modes, active, cfg.name, &results);
      }
    }

    // NEH / Mastrolilli-Gambardella Best-Position Insertion.
    if (time_limit == nullptr || !time_limit->LimitReached()) {
      if (RunBestPositionInsertion(index, /*randomized=*/false, rng, &starts,
                                   &modes, &active)) {
        TryVerifyAndRecord(index, starts, modes, active,
                           "BestPositionInsertion_NEH", &results);
      }
    }
    if (time_limit == nullptr || !time_limit->LimitReached()) {
      if (RunBestPositionInsertion(index, /*randomized=*/true, rng, &starts,
                                   &modes, &active)) {
        TryVerifyAndRecord(index, starts, modes, active,
                           "BestPositionInsertion_RBRS", &results);
      }
    }
  }

  // --- Branch 3: Unified Serial & Parallel SGS + FBI (RCPSP, MRCPSP, Mixed)
  // ---
  if (!index.has_max_lag()) {
    const std::vector<ModeSelectionStrategy> mode_strats =
        index.has_multi_mode()
            ? std::vector<
                  ModeSelectionStrategy>{ModeSelectionStrategy::
                                             kMinNonRenewable,
                                         ModeSelectionStrategy::
                                             kShortestDuration,
                                         ModeSelectionStrategy::
                                             kMinResourceLoad,
                                         ModeSelectionStrategy::kRandomized}
            : std::vector<ModeSelectionStrategy>{
                  ModeSelectionStrategy::kShortestDuration};

    auto try_mode_vector = [&](ModeSelectionStrategy ms) {
      if (!SelectFeasibleModes(index, ms, rng, time_limit, &modes)) return;

      const TaskPrecAdj adj = BuildTaskPrecAdj(index, modes, active);
      std::vector<int64_t> cpm_est;
      std::vector<int64_t> cpm_rem_work;
      std::vector<int> cpm_rem_ops;
      std::vector<int> topo;
      ComputeStaticCpm(index, adj, modes, active, &cpm_est, &cpm_rem_work,
                       &cpm_rem_ops, &topo);
      if (static_cast<int>(topo.size()) != n) return;

      // Priority vectors (smaller = higher priority):
      //   0: LFT / Min-LST (`lst` or `-cpm_rem_work`)
      //   1: MTS (`-cpm_rem_ops`)
      //   2: EST (`cpm_est`)
      //   3: RBRS biased random over LFT
      std::vector<std::pair<const char*, std::vector<double>>> rules;
      std::vector<double> p_lft(n);
      std::vector<double> p_mts(n);
      std::vector<double> p_est(n);
      for (int t = 0; t < n; ++t) {
        const TaskMode& tm = index.tasks()[t].modes[modes[t]];
        p_lft[t] = (tm.lst < kDagMaxSafeTime / 2)
                       ? static_cast<double>(tm.lst + tm.duration)
                       : -static_cast<double>(cpm_rem_work[t]);
        p_mts[t] = -static_cast<double>(cpm_rem_ops[t]);
        p_est[t] = static_cast<double>(cpm_est[t]);
      }
      rules.push_back({"SerialSGS_LFT", p_lft});
      rules.push_back({"SerialSGS_MTS", p_mts});
      rules.push_back({"SerialSGS_EST", p_est});

      for (const auto& [rname, prio] : rules) {
        if (time_limit != nullptr && time_limit->LimitReached()) break;
        const std::vector<int> act_list = BuildPriorityActivityList(
            index, adj, active, prio, /*rbrs_alpha=*/0.0, rng);
        if (DecodeSerialSgs(index, act_list, modes, active, &starts)) {
          if (index.objective().has_earliness) {
            ApplyOptimalEarlinessTardinessShift(index, modes, active, &starts);
          } else {
            ApplyDoubleJustificationFbi(index, modes, active, &starts);
          }
          TryVerifyAndRecord(index, starts, modes, active, rname, &results);
        }
      }

      // Parallel SGS (LFT) + FBI.
      if ((time_limit == nullptr || !time_limit->LimitReached()) &&
          DecodeParallelSgs(index, p_lft, modes, active, &starts)) {
        if (index.objective().has_earliness) {
          ApplyOptimalEarlinessTardinessShift(index, modes, active, &starts);
        } else {
          ApplyDoubleJustificationFbi(index, modes, active, &starts);
        }
        TryVerifyAndRecord(index, starts, modes, active, "ParallelSGS_LFT",
                           &results);
      }

      // 3 RBRS randomized Serial SGS trials for elite pool diversity.
      for (int r = 0; r < 3; ++r) {
        if (time_limit != nullptr && time_limit->LimitReached()) break;
        const std::vector<int> act_list = BuildPriorityActivityList(
            index, adj, active, p_lft, /*rbrs_alpha=*/2.0, rng);
        if (DecodeSerialSgs(index, act_list, modes, active, &starts)) {
          if (index.objective().has_earliness) {
            ApplyOptimalEarlinessTardinessShift(index, modes, active, &starts);
          } else {
            ApplyDoubleJustificationFbi(index, modes, active, &starts);
          }
          TryVerifyAndRecord(index, starts, modes, active, "SerialSGS_RBRS",
                             &results);
        }
      }
    };
    for (const ModeSelectionStrategy ms : mode_strats) {
      if (time_limit != nullptr && time_limit->LimitReached()) break;
      try_mode_vector(ms);
    }
    // Multi-mode: the non-renewable budgets may leave few schedulable mode
    // vectors. Keep drawing random ones until one schedules or the time limit
    // is reached (each draw is charged to the deterministic time, which also
    // bounds this loop in deterministic mode).
    while (index.has_multi_mode() && results.empty() && time_limit != nullptr &&
           !time_limit->LimitReached()) {
      // A draw runs several serial/parallel SGS passes, each quadratic.
      DeterministicTimer<{.scale = 5.0e-08}> timer(
          time_limit,
          static_cast<uint64_t>(n) * (n + index.precedences().size()));
      try_mode_vector(ModeSelectionStrategy::kRandomized);
    }
  }

  // Sort verified results by ascending inner objective and deduplicate equal
  // `(objective, starts)` schedules.
  absl::c_sort(results, [](const SchedulingHeuristicResult& a,
                           const SchedulingHeuristicResult& b) {
    if (a.inner_objective != b.inner_objective) {
      return a.inner_objective < b.inner_objective;
    }
    return a.makespan < b.makespan;
  });
  std::vector<SchedulingHeuristicResult> unique_results;
  unique_results.reserve(
      std::min<int>(max_returned_solutions, static_cast<int>(results.size())));
  for (auto& res : results) {
    bool dup = false;
    for (const auto& kept : unique_results) {
      if (kept.inner_objective == res.inner_objective &&
          kept.task_starts == res.task_starts &&
          kept.task_modes == res.task_modes) {
        dup = true;
        break;
      }
    }
    if (!dup) {
      unique_results.push_back(std::move(res));
      if (static_cast<int>(unique_results.size()) >= max_returned_solutions) {
        break;
      }
    }
  }
  return unique_results;
}

}  // namespace ls
}  // namespace sat
}  // namespace operations_research
