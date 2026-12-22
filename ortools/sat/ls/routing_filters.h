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

#ifndef ORTOOLS_SAT_LS_ROUTING_FILTERS_H_
#define ORTOOLS_SAT_LS_ROUTING_FILTERS_H_

#include <array>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#include "absl/types/span.h"
#include "ortools/sat/ls/residual_evaluator.h"
#include "ortools/sat/ls/route_state.h"
#include "ortools/sat/ls/routing_index.h"

namespace operations_research {
namespace sat {
namespace ls {

// Penalty weights controlling hard vs smooth penalized evaluation:
//   - weight == 0.0 => hard reject whenever that violation > 0.
//   - weight >  0.0 => soft penalized (Vidal HGS-CVRP/VRPTW & Lagrangian LS).
struct RoutingPenaltyWeights {
  double capacity = 0.0;
  double time_warp = 0.0;
  double budget = 0.0;
  double residual = 0.0;

  bool IsStrictlyHard() const {
    return capacity == 0.0 && time_warp == 0.0 && budget == 0.0 &&
           residual == 0.0;
  }
};

// Result of evaluating a tentative move or single-node insertion.
struct RouteMoveEval {
  bool accepted = false;       // True iff passes all hard filters & cutoff.
  bool hard_feasible = false;  // True iff zero violations across all dims/R.
  int64_t cost_delta = 0;      // Exact change in arc + self-arc objective.
  int64_t cap_excess_delta = 0;
  int64_t tw_excess_delta = 0;
  int64_t budget_used_delta = 0;
  int64_t budget_excess_delta = 0;
  int64_t residual_viol_delta = 0;
  double penalized_delta = 0.0;
};

// Cached candidate insertion slot for O(1) SWAP* and cheapest-insertion.
struct InsertionSlot {
  int after_pos = -1;  // Insert immediately after `path_node(path, after_pos)`.
  double penalized_delta = std::numeric_limits<double>::infinity();
  int64_t cost_delta = 0;
  bool valid = false;
};

// Priority-ordered, zero-allocation incremental filter & evaluator pipeline
// over `RoutingIndex` + `FlatPathState` (graph 0):
//
//   P0: Valid arcs + fixed-arc preservation (`rev_earliest_valid` O(1) check)
//   P1: `DepotDegreePrimitive` (`[min_vehicles, max_vehicles]`)
//   P2: `ArcCostFilter` (asymmetric fwd/rev prefix sums; progressive cutoff!)
//   P3: `GlobalArcBudgetFilter` (fwd/rev prefix sums)
//   P4a: `PureCapacityFilter` (O(1) prefix load + exact overload delta)
//   P4b: `TimeWindowMonoidFilter` (O(1) Vidal `TimeWarpSummary` fwd/bwd +
//        segment sparse table!)
//   P4c: `DimensionRIQFilter` (`DimensionRIQ` sparse table + exact fallback for
//        general/holey/endpoint-bounded dimensions)
//   P5: `PickupDeliveryFilter` + `ResidualConstraintFilter` (when !is_pure())
//
// Also exposes ultra-fast O(1) `EvaluateSingleInsert`, O(L)
// `FindBestInsertion`, and `FindTop3Insertions` (for Vidal's SWAP* and
// `NodeEntryQueue` GCI/SISR).
class RoutingFilterManager {
 public:
  // `base` (optional, e.g. the current incumbent) provides the values of the
  // variables not determined by the routes when evaluating residual
  // constraints (see `RoutingIndex::WriteSolution()`).
  RoutingFilterManager(const RoutingIndex& index, FlatPathState* state,
                       absl::Span<const int64_t> base = {});

  // Rebinds to a new `FlatPathState` (reusing compiled residual & cache
  // buffers) and rebuilds all per-path caches and global totals.
  void ResetState(FlatPathState* new_state);

  // Rebuilds all per-path caches and global totals from the current committed
  // `FlatPathState`. Must be called after `state->ResetRoutes(...)`.
  void SyncAll();

  // Refreshes caches only for paths whose `path_epoch` changed since last sync.
  void SyncChangedPaths();

  // Evaluates all currently staged plans in `state_->staged_plans()` against
  // the priority-ordered filter pipeline. Rejects early whenever a hard filter
  // fails or (in strict hard mode) `cost_delta >= max_penalized_delta`.
  bool EvaluateStaged(const RoutingPenaltyWeights& weights,
                      double max_penalized_delta, RouteMoveEval* out);

  // Commits `state_->Commit()` and updates only modified path caches & totals.
  void CommitStaged();

  // Reverts `state_->Revert()` in O(1).
  void RevertStaged();

  // Zero-Plan-overhead O(1) evaluation of inserting inactive `node` into `path`
  // immediately after `after_pos` (`0 <= after_pos <= path_size(path) - 2`).
  bool EvaluateSingleInsert(int node, int path, int after_pos,
                            const RoutingPenaltyWeights& weights,
                            double max_penalized_delta,
                            RouteMoveEval* out) const;

  // Scans all positions on `path` for inserting inactive `node` and returns the
  // best accepted position (if any).
  bool FindBestInsertion(int node, int path,
                         const RoutingPenaltyWeights& weights,
                         int* best_after_pos, RouteMoveEval* best_eval) const;

  // Computes up to 3 lowest-penalized-delta insertion positions of `node` into
  // `path` (used by Vidal's O(1) SWAP* neighborhood).
  int FindTop3Insertions(int node, int path,
                         const RoutingPenaltyWeights& weights,
                         std::array<InsertionSlot, 3>* top3) const;

  // Evaluates current committed global state metrics.
  int64_t total_cost() const { return total_cost_; }

  // Result of `FastRelocateDelta()`.
  enum class FastEval { kReject, kFallback, kComputed };
  // True iff the model is a pure arc-cost CVRP (capacity dimensions only: no
  // time windows, general cumuls, budgets, pickup-deliveries, residuals, or
  // giant tour), so relocate / or-opt deltas are exact O(1) arithmetic.
  bool supports_fast_relocate() const { return fast_relocate_; }
  // Exact O(1) penalized delta (arc cost + capacity penalty) of moving the
  // committed segment at positions `[pos, pos + len)` of path `sp` (optionally
  // reversed) to right after position `vpos` of path `dp`. Equal to the
  // `penalized_delta` `EvaluateStaged()` computes for the same move.
  // Returns kReject if the move is invalid (missing arc, or hard capacity
  // violation in strict mode), kFallback when the depot-degree count would
  // change (source emptied or destination empty), else kComputed.
  FastEval FastRelocateDelta(int sp, int pos, int len, int dp, int vpos,
                             bool reversed, const RoutingPenaltyWeights& w,
                             double* pen_delta) const;
  // Exact O(1) penalized delta of swapping the committed segments
  // `[pos1, pos1 + len1)` of `p1` and `[pos2, pos2 + len2)` of `p2` (both kept
  // in orientation, as `FlatPathState::BuildSwapPlan()` does). Only inter-route
  // swaps are handled (`p1 == p2` returns kFallback).
  FastEval FastSwapDelta(int p1, int pos1, int len1, int p2, int pos2, int len2,
                         const RoutingPenaltyWeights& w,
                         double* pen_delta) const;
  // Exact O(1) penalized delta of the inter-route 2-opt* that exchanges the
  // committed tails after `pos1` on `p1` and after `pos2` on `p2` (each vehicle
  // keeps its own end depot, as `FlatPathState::BuildTwoOptStarPlan()` does).
  // Returns kFallback when a route would become empty.
  FastEval FastTwoOptStarDelta(int p1, int pos1, int p2, int pos2,
                               const RoutingPenaltyWeights& w,
                               double* pen_delta) const;
  int64_t total_cap_excess() const { return total_cap_excess_; }
  int64_t total_tw_excess() const { return total_tw_excess_; }
  int64_t total_budget_excess() const { return total_budget_excess_; }
  int64_t total_residual_violation() const {
    return has_residual_ ? residual_eval_.total_violation() : 0;
  }
  bool IsCurrentFeasible() const {
    return total_cap_excess_ == 0 && total_tw_excess_ == 0 &&
           total_budget_excess_ == 0 && total_residual_violation() == 0 &&
           depot_degree_ok_;
  }
  double PenalizedObjective(const RoutingPenaltyWeights& w) const;

  int64_t path_cost(int p) const { return path_caches_[p].arc_cost; }
  int64_t path_load(int p, int cap_dim_slot) const {
    return path_caches_[p].cap_total[cap_dim_slot];
  }
  int64_t path_tw_excess(int p, int tw_dim_slot) const {
    return path_caches_[p].tw_excess[tw_dim_slot];
  }
  bool path_is_feasible(int p) const {
    const PathCache& pc = path_caches_[p];
    for (const int64_t ex : pc.cap_excess) {
      if (ex > 0) return false;
    }
    for (const int64_t ex : pc.tw_excess) {
      if (ex > 0) return false;
    }
    for (const int64_t ex : pc.gen_excess) {
      if (ex > 0) return false;
    }
    return true;
  }

  // Direct access to residual evaluator for Lagrangian weight updates.
  bool has_residual() const { return has_residual_; }
  int min_vehicles() const { return min_vehicles_; }
  ResidualEvaluator* mutable_residual_evaluator() { return &residual_eval_; }
  const RoutingIndex& index() const { return index_; }
  FlatPathState* state() { return state_; }
  const FlatPathState& state() const { return *state_; }

 private:
  // Power-of-2 sparse table over `TimeWarpSummary` for O(1) range queries on
  // any untouched forward subchain `[l, r]`.
  struct TimeWarpSparseTable {
    int size = 0;
    std::vector<std::vector<TimeWarpSummary>> table;
    void Build(absl::Span<const int> nodes, const RouteGraphPrimitive& g,
               const ArcDimensionPrimitive& dim);
    TimeWarpSummary Query(int l, int r, const RouteGraphPrimitive& g,
                          const ArcDimensionPrimitive& dim,
                          absl::Span<const int> nodes) const;
  };

  struct PathCache {
    uint64_t synced_epoch = 0;
    int64_t arc_cost = 0;
    bool active = false;

    // Prefix sums along committed path `nodes[0..L-1]`:
    std::vector<int64_t> fwd_cost;  // Cost of `nodes[0] -> ... -> nodes[i]`
    std::vector<int64_t> rev_cost;  // Cost of `nodes[i] -> ... -> nodes[0]`
    std::vector<int>
        rev_earliest_valid;  // Min `l <= i` s.t. rev `[l..i]` valid.

    // Per GlobalArcBudgetPrimitive:
    std::vector<std::vector<int64_t>> fwd_budget;
    std::vector<std::vector<int64_t>> rev_budget;
    std::vector<int64_t> budget_used;

    // Per kPureCapacity dimension:
    std::vector<std::vector<int64_t>> prefix_load;
    std::vector<int64_t> cap_total;
    std::vector<int64_t> cap_excess;

    // Per kTimeWindow dimension:
    std::vector<std::vector<TimeWarpSummary>> fwd_tw;
    std::vector<std::vector<TimeWarpSummary>> bwd_tw;
    std::vector<TimeWarpSparseTable> tw_rmq;
    std::vector<int64_t> tw_excess;
    std::vector<int64_t> tw_end_time;
    std::vector<int64_t> tw_start_latest;

    // Per kGeneralCumul dimension:
    std::vector<int64_t> gen_excess;
    std::vector<int64_t> gen_start_latest;

    // Per entry of `timed_dims_`: optimal-timing objective cost.
    std::vector<int64_t> timed_cost;
  };

  void RebuildPathCache(int p);
  // Optimal-timing cost of the objective terms of `timed_dims_[slot]` along
  // the route `nodes`.
  int64_t TimedDimCost(absl::Span<const int> nodes, size_t slot) const;
  void RecomputeTotals();

  // Chain-level fast helpers for a staged `PathPlan`.
  int PlanFirstNode(const PathPlan& plan, int chain_idx) const;
  int PlanLastNode(const PathPlan& plan, int chain_idx) const;
  bool CheckPlanArcsAndCost(const PathPlan& plan, int64_t* new_arc_cost,
                            int* new_num_nodes) const;
  void EvalPlanBudgets(const PathPlan& plan,
                       std::vector<int64_t>* new_budgets) const;
  int64_t EvalPlanCapacity(const PathPlan& plan, int cap_slot) const;
  int64_t EvalPlanTimeWindow(const PathPlan& plan, int tw_slot,
                             int64_t* new_end_time = nullptr,
                             int64_t* new_start_latest = nullptr) const;
  int64_t EvalNodesGeneralCumul(absl::Span<const int> nodes, int gen_slot,
                                int64_t* new_start_latest = nullptr) const;
  int64_t EvalPlanGeneralCumul(const PathPlan& plan, int gen_slot,
                               int64_t* new_start_latest = nullptr) const;
  bool CheckPlanPickupDeliveries(const PathPlan& plan) const;

 public:
  // Returns true iff `nodes` (a full route `[start_depot, ..., end_depot]`)
  // uses only existing arcs and has zero violation on every capacity,
  // time-window, and general-cumul dimension. If `arc_cost != nullptr`, writes
  // the route's total arc cost. Assumes no pickup-delivery constraints.
  bool IsRouteNodesFeasible(absl::Span<const int> nodes,
                            int64_t* arc_cost = nullptr) const;

 private:
  const RoutingIndex& index_;
  const RouteGraphPrimitive& graph_;
  FlatPathState* state_ = nullptr;
  bool fast_relocate_ = false;
  // Dense `tail * num_nodes + head -> arc cost` (kDimMaxInf if no arc), built
  // when `num_nodes <= kDenseCostMaxNodes` to make fast deltas one load each.
  static constexpr int kDenseCostMaxNodes = 2048;
  std::vector<int64_t> dense_cost_;
  // Returns false if arc `t -> h` does not exist.
  bool LookupArcCost(int t, int h, int64_t* cost) const {
    if (!dense_cost_.empty()) {
      *cost = dense_cost_[static_cast<size_t>(t) * graph_.num_nodes + h];
      return *cost != kDimMaxInf;
    }
    const int a = graph_.FindArc(t, h);
    if (a == kNoArc) return false;
    *cost = graph_.arcs[a].cost;
    return true;
  }

  // Partitioned dimension index lists (slots into `index_.dimensions()`).
  std::vector<int> cap_dims_;
  std::vector<int> tw_dims_;
  std::vector<int64_t> dim_depot_end_coeff_;    // Parallel to `tw_dims_`.
  std::vector<int64_t> dim_depot_start_coeff_;  // Parallel to `tw_dims_`.
  std::vector<int> gen_dims_;
  std::vector<int64_t> gen_depot_start_coeff_;  // Parallel to `gen_dims_`.
  // Dimensions whose objective terms are priced by optimal route timing.
  std::vector<int> timed_dims_;
  mutable std::vector<int64_t> scratch_times_;
  std::vector<int> budget_indices_;  // GlobalArcBudgets for graph 0.
  int min_vehicles_ = 0;
  int max_vehicles_ = std::numeric_limits<int>::max();

  std::vector<PathCache> path_caches_;
  int64_t total_cost_ = 0;
  int64_t total_cap_excess_ = 0;
  int64_t total_tw_excess_ = 0;
  int64_t total_budget_excess_ = 0;
  std::vector<int64_t> total_budget_used_;
  int active_routes_ = 0;
  bool depot_degree_ok_ = true;

  // Semi-pure residual support (idle when index_.residual_evaluator().empty()).
  bool has_residual_ = false;
  bool residual_uses_dim_vars_ = false;
  ResidualEvaluator residual_eval_;
  std::vector<int64_t> committed_sol_;
  // (var, previous value) log used to overlay `committed_sol_` temporarily.
  std::vector<std::pair<int, int64_t>> scratch_undo_;
  // Values of the variables not determined by the routes (empty: lower bounds).
  std::vector<int64_t> base_solution_;
  mutable std::vector<int> scratch_nodes_;
  mutable std::vector<int64_t> scratch_budgets_;
  mutable std::vector<VarDelta> scratch_primary_deltas_;
  mutable std::vector<VarDelta> scratch_all_deltas_;
};

}  // namespace ls
}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LS_ROUTING_FILTERS_H_
