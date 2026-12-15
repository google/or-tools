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

#ifndef ORTOOLS_SAT_LINEAR_PROPAGATION_H_
#define ORTOOLS_SAT_LINEAR_PROPAGATION_H_

#include <stdint.h>

#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/enforcement.h"
#include "ortools/sat/enforcement_helper.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/rev.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

// Helper class to decide on the constraint propagation order.
//
// Each constraint might push some variables which might in turn make other
// constraints tighter. In general, it seems better to make sure we push first
// constraints that are not affected by other variables and delay the
// propagation of constraints that we know will become tighter. This also likely
// simplifies the reasons.
//
// Note that we can have cycles in this graph, and that this is not necessarily
// a conflict.
class ConstraintPropagationOrder {
 public:
  ConstraintPropagationOrder(absl::BitGenRef random, TimeLimit* time_limit)
      : random_(random), time_limit_(time_limit) {}

  void Resize(int num_vars, int num_ids) {
    var_has_entry_.Resize(IntegerVariable(num_vars));
    var_to_id_.resize(num_vars);
    var_to_lb_.resize(num_vars);
    var_to_pos_.resize(num_vars);

    in_ids_.resize(num_ids);
  }

  void Register(int id, IntegerVariable var, IntegerValue lb) {
    DCHECK_LT(id, in_ids_.size());
    DCHECK_LT(var.value(), var_to_id_.size());
    if (var_has_entry_[var]) {
      if (var_to_lb_[var] >= lb) return;
    } else {
      var_has_entry_.Set(var);
      var_to_pos_[var] = to_clear_.size();
      to_clear_.push_back(var);
    }
    var_to_lb_[var] = lb;
    var_to_id_[var] = id;
    if (!in_ids_[id]) {
      in_ids_.Set(id);

      // All new ids are likely not in a cycle, we want to test them first.
      ids_.push_front(id);
    }
  }

  void Clear() {
    for (const IntegerVariable var : to_clear_) {
      var_has_entry_.Clear(var);
    }
    to_clear_.clear();
    for (const int id : ids_) {
      in_ids_.Clear(id);
    }
    ids_.clear();
  }

  // Return -1 if there is none.
  // This returns a constraint with min degree.
  //
  // TODO(user): fix quadratic or even linear algo? We can use
  // var_to_ids_func_() to maintain the degree. But note that since we reorder
  // constraints and because we expect mainly degree zero, this seems to be
  // faster.
  template <typename IdToVars>
  int NextId(const IdToVars& id_to_vars) {
    if (ids_.empty()) return -1;
    if (ids_.size() == 1 || to_clear_.empty()) {
      const int id = ids_.front();
      ids_.pop_front();
      in_ids_.Clear(id);
      return id;
    }

    DeterministicTimer<{.scale = 6.3e-09, .offset = 2.0e-07}> timer(
        time_limit_);
    int best_id = 0;
    int best_num_vars = 0;
    int best_degree = kint32max;
    int64_t work_done = 0;
    const int size = ids_.size();
    const auto var_has_entry = var_has_entry_.const_view();
    for (int i = 0; i < size; ++i) {
      const int id = ids_.front();
      ids_.pop_front();
      DCHECK(in_ids_[id]);

      // By degree, we mean the number of variables of the constraint that do
      // not yet have their lower bounds up to date; they will be pushed by
      // other constraints as we propagate them. If possible, we want to delay
      // the propagation of a constraint with positive degree until all involved
      // lower bounds are up to date (i.e. degree == 0).
      int degree = 0;
      const absl::Span<const IntegerVariable> vars = id_to_vars(id);
      const int num_vars = vars.size();
      const int max_degree =
          num_vars < best_num_vars ? best_degree : best_degree - 1;
      int scanned = 0;
      for (const IntegerVariable var : vars) {
        ++scanned;
        if (var_has_entry[var]) {
          if (var_has_entry[NegationOf(var)] &&
              var_to_id_[NegationOf(var)] == id) {
            // We have two constraints, this one (id) pushes NegationOf(var),
            // and var_to_id_[var] pushes var. So whichever order we choose, the
            // first constraint will need to be scanned at least twice. Let's
            // not count this situation in the degree.
            continue;
          }

          DCHECK_NE(var_to_id_[var], id);
          ++degree;
          if (degree > max_degree) break;
        }
      }
      work_done += scanned;

      // We select the min-degree and prefer lower constraint size.
      // We however stop at the first degree zero.
      if (degree <= max_degree) {
        best_degree = degree;
        best_num_vars = num_vars;
        best_id = id;
        if (best_degree == 0) {
          in_ids_.Clear(best_id);
          return best_id;
        }
      }

      ids_.push_back(id);
    }

    if (work_done > 100) {
      timer.Advance(work_done);
    }

    // We didn't find any degree zero, we scanned the whole queue.
    // Extract best_id while keeping the order stable.
    //
    // We tried to randomize the order, it does add more variance but also seems
    // worse overall.
    int new_size = 0;
    for (const int id : ids_) {
      if (id == best_id) continue;
      ids_[new_size++] = id;
    }
    ids_.resize(new_size);
    in_ids_.Clear(best_id);
    return best_id;
  }

  void UpdateBound(IntegerVariable var, IntegerValue lb) {
    if (!var_has_entry_[var]) return;
    if (lb < var_to_lb_[var]) return;

    var_has_entry_.Clear(var);
    const int pos = var_to_pos_[var];
    to_clear_[pos] = to_clear_.back();
    var_to_pos_[to_clear_.back()] = pos;
    to_clear_.pop_back();
  }

  bool IsEmpty() const { return ids_.empty(); }

  bool VarShouldBePushedById(IntegerVariable var, int id) {
    if (!var_has_entry_[var]) return false;
    if (var_to_id_[var] != id) return false;
    return true;
  }

 public:
  absl::BitGenRef random_;
  TimeLimit* time_limit_;

  // For each variable we only keep the constraint id that pushes it further.
  // In case of tie, we only keep the first to be registered.
  Bitset64<IntegerVariable> var_has_entry_;
  util_intops::StrongVector<IntegerVariable, int> var_to_id_;
  util_intops::StrongVector<IntegerVariable, IntegerValue> var_to_lb_;
  util_intops::StrongVector<IntegerVariable, int> var_to_pos_;
  std::vector<IntegerVariable> to_clear_;

  // Set/queue of constraints to be propagated.
  int start_ = 0;
  Bitset64<int> in_ids_;
  std::deque<int> ids_;
};

// This is meant to supersede both IntegerSumLE and the PrecedencePropagator.
//
// TODO(user): This is a work in progress and is currently incomplete:
// - Lack more incremental support for faster propag.
// - Lack detection and propagation of at least one of these linear constraints
//   is true which can be used to propagate more bounds if a variable appears
//   in all these constraints.
class LinearPropagator : public PropagatorInterface,
                         ReversibleInterface,
                         LazyReasonInterface {
 public:
  explicit LinearPropagator(Model* model);
  ~LinearPropagator() override;
  bool Propagate() final;
  void SetLevel(int level) final;

  // In FIXED_SEARCH, Propagate() initially only propagates unit linear
  // constraints to be faster. Disables this mode and schedules all constraints
  // for propagation on the next GenericLiteralWatcher pass.
  void EnableFullPropagation();
  bool OnlyPropagateUnitLinear() const { return only_propagate_unit_linear_; }

  std::string LazyReasonName() const override { return "LinearPropagator"; }

  // Adds a new constraint to the propagator. We support adding constraints at a
  // positive level. Note that this will not trigger any propagation.
  //
  // You can call Propagate() after loading the constraint if needed.
  void AddConstraint(absl::Span<const Literal> enforcement_literals,
                     absl::Span<const IntegerVariable> vars,
                     absl::Span<const IntegerValue> coeffs,
                     IntegerValue upper_bound);

  // For LazyReasonInterface.
  void Explain(int id, IntegerLiteral to_explain, IntegerReason* reason) final;

  void SetPushAffineUbForBinaryRelation() {
    push_affine_ub_for_binary_relations_ = true;
  }

 private:
  // We try to pack the struct as much as possible. Using a maximum size of
  // 1 << 29 should be okay since we split long constraints anyway. Technically
  // we could use int16_t or even int8_t if we wanted, but we just need to make
  // sure we do split ALL constraints, not just the ones from the initial model.
  //
  // TODO(user): We could also move some less often used fields out, like
  // initial size and enf_id that are only needed when we push something.
  struct ConstraintInfo {
    unsigned int enf_status : 2;
    // With Visual Studio or minGW, using bool here breaks the struct packing.
    unsigned int all_coeffs_are_one : 1;
    unsigned int initial_size : 29;  // Const. The size including all terms.

    EnforcementId enf_id;  // Const. The id in enforcement_propagator_.
    int start;             // Const. The start of the constraint in the buffers.
    int rev_size;          // The size of the non-fixed terms.
    IntegerValue rev_rhs;  // The current rhs, updated on fixed terms.
  };

  static_assert(sizeof(ConstraintInfo) == 24,
                "ERROR_ConstraintInfo_is_not_well_compacted");

  absl::Span<IntegerValue> GetCoeffs(const ConstraintInfo& info);
  absl::Span<IntegerVariable> GetVariables(const ConstraintInfo& info);

  // Called when the lower bound of a variable changes. The id is the constraint
  // id that caused this change or -1 if it comes from an external source.
  void OnVariableChange(IntegerVariable var, IntegerValue lb, int id);
  void AddVarConstraintsToQueue(IntegerVariable var);

  // Returns false on conflict.
  [[nodiscard]] bool PropagateOneConstraint(int id);
  [[nodiscard]] bool PropagateInfeasibleConstraint(int id, IntegerValue slack);
  [[nodiscard]] bool ReportConflictingCycle();
  [[nodiscard]] bool DisassembleSubtree(int root_id, int num_tight);

  // This loops over the given constraint and returns the coefficient of var and
  // NegationOf(next_var). Both should be non-zero (Checked).
  //
  // If the slack of this constraint was tight for next_var, then pushing var
  // will push next_var again depending on these coefficients.
  std::pair<IntegerValue, IntegerValue> GetCycleCoefficients(
      int id, IntegerVariable var, IntegerVariable next_var);

  // Returns (slack, num_to_push) of the given constraint.
  // If slack < 0 we have a conflict or might push the enforcement.
  // If slack >= 0 the first num_to_push variables can be pushed.
  std::pair<IntegerValue, int> AnalyzeConstraint(int id);

  void ClearPropagatedBy();
  void CanonicalizeConstraint(int id);
  void AddToQueueIfNeeded(int id);
  void SetPropagatedBy(IntegerVariable var, int id);
  std::string ConstraintDebugString(int id);

  void PushPendingLin2Bounds();

  // External class needed.
  Trail* trail_;
  SatSolver* sat_solver_;
  IntegerTrail* integer_trail_;
  EnforcementPropagator* enforcement_propagator_;
  EnforcementHelper* enforcement_helper_;
  GenericLiteralWatcher* watcher_;
  TimeLimit* time_limit_;
  RevIntRepository* rev_int_repository_;
  EnforcedLinear2Bounds* precedences_;
  Linear2Indices* lin2_indices_;
  Linear2BoundsFromLinear3* linear3_bounds_;

  absl::BitGenRef random_;
  SharedStatistics* shared_stats_ = nullptr;
  const int watcher_id_;

  bool push_affine_ub_for_binary_relations_ = false;

  // To know when we backtracked. See SetLevel().
  int previous_level_ = 0;

  // The key to our incrementality. This will be cleared once the propagation
  // is done, and automatically updated by the integer_trail_ with all the
  // IntegerVariable that changed since the last clear.
  SparseBitset<IntegerVariable> modified_vars_;

  // Per constraint info used during propagation. Reversible rev_size/rev_rhs
  // updates are trailed in saved_constraint_states_ and restored in SetLevel(),
  // allowing contiguous std::vector storage instead of std::deque.
  struct SavedConstraintState {
    int id;
    int rev_size;
    IntegerValue rev_rhs;
  };
  std::vector<ConstraintInfo> infos_;
  std::vector<SavedConstraintState> saved_constraint_states_;
  std::vector<int> saved_state_starts_;
  std::vector<IntegerValue> initial_rhs_;

  // Buffer of the constraints data.
  std::vector<IntegerVariable> variables_buffer_;
  std::vector<IntegerValue> coeffs_buffer_;
  std::vector<IntegerValue> buffer_of_ones_;

  // Cached result of AnalyzeConstraint(id) during the current Propagate()
  // call, avoiding a redundant second scan in PropagateOneConstraint().
  struct CachedAnalysis {
    IntegerValue slack;
    int num_to_push;
    int64_t epoch = -1;
  };
  std::vector<CachedAnalysis> cached_analysis_;
  int64_t analysis_epoch_ = 0;

  // For reasons computation. Parallel vectors.
  std::vector<IntegerLiteral> integer_reason_;
  std::vector<IntegerValue> reason_coeffs_;
  std::vector<Literal> literal_reason_;

  // Queue of constraints to propagate.
  Bitset64<int> in_queue_;
  std::deque<int> propagation_queue_;

  // Whether to only propagate linear constraints with exactly one non-fixed
  // variable. This only applies before the first conflict is detected.
  bool only_propagate_unit_linear_;

  // Set when level-zero propagation is interrupted (e.g., by a temporary time
  // limit during shaving) before draining all pending constraints. On the next
  // level-zero Propagate() once the limit is no longer reached, all constraints
  // are re-queued so no level-zero deductions are lost across backtracks.
  bool level_zero_propagation_aborted_ = false;

  // Indices into `lin2_cache_` that need to be processed to push lin2 bounds.
  SparseBitset<int> lin3_cache_indices_;

  // This only contains constraints that currently push some bounds.
  ConstraintPropagationOrder order_;

  // Unenforced constraints are marked as "in_queue_" but not actually added
  // to the propagation_queue_.
  int rev_unenforced_size_ = 0;
  std::vector<int> unenforced_constraints_;

  // Watchers.
  util_intops::StrongVector<IntegerVariable, bool> is_watched_;
  util_intops::StrongVector<IntegerVariable, absl::InlinedVector<int, 6>>
      var_to_constraint_ids_;

  // For a heuristic similar to Tarjan's contribution to the Bellman-Ford
  // algorithm. We mark for each variable the last constraint that pushed it,
  // and also keep the count of propagated variables for each constraint.
  SparseBitset<IntegerVariable> propagated_by_was_set_;
  util_intops::StrongVector<IntegerVariable, int> propagated_by_;
  std::vector<int> id_to_propagation_count_;

  // Used by DisassembleSubtree().
  struct DissasembleQueueEntry {
    int id;
    IntegerVariable var;
    IntegerValue increase;
  };
  std::vector<DissasembleQueueEntry> disassemble_queue_;
  std::vector<DissasembleQueueEntry> disassemble_branch_;
  std::vector<std::pair<IntegerVariable, IntegerValue>> disassemble_candidates_;

  // We cache once and for all the 3 lin2 with affine bound that are "implied"
  // by an unenforced linear3, stored densely in `lin2_cache_` and indexed via
  // `id_to_lin2_cache_index_` to avoid allocating entries for other
  // constraints.
  struct Lin2AffineBoundsCache {
    LinearExpression2Index indices[3];
    IntegerValue gcds[3];
    AffineExpression affine_ubs[3];
  };
  std::vector<int> id_to_lin2_cache_index_;
  std::vector<Lin2AffineBoundsCache> lin2_cache_;

  // This is used to update the deterministic time.
  int64_t num_terms_for_dtime_update_ = 0;

  // Stats.
  int64_t num_pushes_ = 0;
  int64_t num_enforcement_pushes_ = 0;
  int64_t num_cycles_ = 0;
  int64_t num_failed_cycles_ = 0;
  int64_t num_short_reasons_ = 0;
  int64_t num_long_reasons_ = 0;
  int64_t num_scanned_ = 0;
  int64_t num_explored_in_disassemble_ = 0;
  int64_t num_delayed_ = 0;
  int64_t num_bool_aborts_ = 0;
  int64_t num_loop_aborts_ = 0;
  int64_t num_ignored_ = 0;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_LINEAR_PROPAGATION_H_
