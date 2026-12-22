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

#include "ortools/sat/lb_tree_search.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/random/distributions.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/integer_search.h"
#include "ortools/sat/linear_programming_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/pseudo_costs.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_decision.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/logging.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

std::vector<Literal> NegateLiterals(absl::Span<const Literal> literals) {
  std::vector<Literal> result;
  result.reserve(literals.size());
  for (const Literal lit : literals) result.push_back(lit.Negated());
  return result;
}

}  // namespace

LbTreeSearch::LbTreeSearch(Model* model)
    : name_(model->Name()),
      time_limit_(model->GetOrCreate<TimeLimit>()),
      random_(*model->GetOrCreate<ModelRandomGenerator>()),
      sat_solver_(model->GetOrCreate<SatSolver>()),
      binary_implication_graph_(model->GetOrCreate<BinaryImplicationGraph>()),
      shared_stats_(model->GetOrCreate<SharedStatistics>()),
      integer_encoder_(model->GetOrCreate<IntegerEncoder>()),
      trail_(model->GetOrCreate<Trail>()),
      assignment_(trail_->Assignment()),
      integer_trail_(model->GetOrCreate<IntegerTrail>()),
      watcher_(model->GetOrCreate<GenericLiteralWatcher>()),
      shared_response_(model->GetOrCreate<SharedResponseManager>()),
      pseudo_costs_(model->GetOrCreate<PseudoCosts>()),
      sat_decision_(model->GetOrCreate<SatDecisionPolicy>()),
      search_helper_(model->GetOrCreate<IntegerSearchHelper>()),
      params_(model->GetOrCreate<SatParameters>()) {
  // We should create this class only in the presence of an objective.
  //
  // TODO(user): Start with an initial variable score for all variables in
  // the objective at their minimum value? This should emulate the first step of
  // the core approach and gives a similar bound.
  const ObjectiveDefinition* objective = model->Get<ObjectiveDefinition>();
  DCHECK(objective != nullptr);
  objective_var_ = objective->objective_var;

  // Identify an LP with the same objective variable.
  //
  // TODO(user): If we have many independent LPs, this will find nothing.
  for (LinearProgrammingConstraint* lp :
       *model->GetOrCreate<LinearProgrammingConstraintCollection>()) {
    if (lp->ObjectiveVariable() == objective_var_) {
      lp_constraint_ = lp;
    }
  }

  // Override some SAT parameters that control SatSolverHeuristic().
  // Because we always need to explore the two branches for a decision, it is
  // better to choose which one we do first randomly. This should give a better
  // estimate of the dive length required to increase the objective.
  params_->set_random_polarity_ratio(1.0);

  // We use the normal SAT search but we will bump the variable activity
  // slightly differently. In addition to the conflicts, we also bump it each
  // time the objective lower bound increases in a sub-node.
  std::vector<std::function<BooleanOrIntegerLiteral()>> heuristics;
  if (SaveLpBasisOption()) {
    heuristics.emplace_back(LpPseudoCostHeuristic(model));
  }
  heuristics.emplace_back(SatSolverHeuristic(model));
  heuristics.emplace_back(MostFractionalHeuristic(model));
  heuristics.emplace_back(IntegerValueSelectionHeuristic(
      model->GetOrCreate<SearchHeuristics>()->fixed_search, model));
  search_heuristic_ = SequentialSearch(std::move(heuristics));
}

LbTreeSearch::~LbTreeSearch() {
  if (!VLOG_IS_ON(1)) return;
  std::vector<std::pair<std::string, int64_t>> stats;
  stats.push_back({"LbTreeSearch/num_closed_dives", num_closed_dives_});
  stats.push_back(
      {"LbTreeSearch/num_closed_dives_empty", num_closed_dives_empty_});
  stats.push_back(
      {"LbTreeSearch/num_closed_dives_issues", num_closed_dives_issues_});
  stats.push_back({"LbTreeSearch/num_open_dives", num_open_dives_});
  stats.push_back({"LbTreeSearch/num_late_objective_increases",
                   num_late_objective_increase_});
  stats.push_back(
      {"LbTreeSearch/num_duplicate_in_dive", num_duplicate_in_dive_});
  shared_stats_->AddStats(stats);
}

bool LbTreeSearch::NodeHasBasis(const Node& node) const {
  return !node.basis.IsEmpty();
}

bool LbTreeSearch::NodeHasUpToDateBasis(const Node& node) const {
  if (node.basis.IsEmpty()) return false;

  // TODO(user): Do something smarter. We can at least reuse the variable
  // statuses maybe?
  if (node.basis_timestamp != lp_constraint_->num_lp_changes()) {
    return false;
  }
  return true;
}

void LbTreeSearch::EnableLpAndLoadBestBasis() {
  DCHECK(lp_constraint_ != nullptr);
  lp_constraint_->EnablePropagation(true);

  const int level = trail_->CurrentDecisionLevel();
  if (current_branch_.empty()) return;

  NodeIndex n = current_branch_[0];  // Root.
  int basis_level = -1;
  NodeIndex last_node_with_basis(-1);
  for (int i = 0; i < level; ++i) {
    if (n >= nodes_.size()) break;
    if (NodeHasBasis(nodes_[n])) {
      basis_level = i;
      last_node_with_basis = n;
    }
    const Literal decision = trail_->Decisions()[i].literal;
    if (nodes_[n].literal_index == decision.Index()) {
      n = nodes_[n].true_child;
    } else {
      DCHECK_EQ(nodes_[n].literal_index, decision.NegatedIndex());
      n = nodes_[n].false_child;
    }
  }
  if (n < nodes_.size()) {
    if (NodeHasBasis(nodes_[n])) {
      basis_level = level;
      last_node_with_basis = n;
    }
  }

  if (last_node_with_basis == -1) {
    VLOG(1) << "no basis?";
    return;
  }
  VLOG(1) << "load " << basis_level << " / " << level;

  if (!NodeHasUpToDateBasis(nodes_[last_node_with_basis])) {
    // The basis is no longer up to date, for now we do not load it.
    // TODO(user): try to do something about it.
    VLOG(1) << "Skipping potentially bad basis.";
    return;
  }

  lp_constraint_->LoadBasisState(nodes_[last_node_with_basis].basis);
}

void LbTreeSearch::SaveLpBasisInto(Node& node) {
  node.basis_timestamp = lp_constraint_->num_lp_changes();
  node.basis = lp_constraint_->GetBasisState();
}

void LbTreeSearch::UpdateParentObjective(int level) {
  DCHECK_GE(level, 0);
  DCHECK_LT(level, current_branch_.size());
  if (level == 0) return;
  const NodeIndex parent_index = current_branch_[level - 1];
  Node& parent = nodes_[parent_index];
  const NodeIndex child_index = current_branch_[level];
  const Node& child = nodes_[child_index];
  if (parent.true_child == child_index) {
    parent.UpdateTrueObjective(child.MinObjective());
  } else {
    DCHECK_EQ(parent.false_child, child_index);
    parent.UpdateFalseObjective(child.MinObjective());
  }
}

void LbTreeSearch::UpdateObjectiveFromParent(int level) {
  DCHECK_GE(level, 0);
  DCHECK_LT(level, current_branch_.size());
  if (level == 0) return;
  const NodeIndex parent_index = current_branch_[level - 1];
  const Node& parent = nodes_[parent_index];
  DCHECK_GE(parent.MinObjective(), current_objective_lb_);
  const NodeIndex child_index = current_branch_[level];
  Node& child = nodes_[child_index];
  if (parent.true_child == child_index) {
    child.UpdateObjective(parent.true_objective);
  } else {
    DCHECK_EQ(parent.false_child, child_index);
    child.UpdateObjective(parent.false_objective);
  }
}

std::string LbTreeSearch::NodeDebugString(NodeIndex n) const {
  const IntegerValue root_lb = current_objective_lb_;
  const auto shifted_lb = [root_lb](IntegerValue lb) {
    return std::max<int64_t>(0, (lb - root_lb).value());
  };

  std::string s;
  const Node& node = nodes_[n];
  if (node.literal_index != kNoLiteralIndex && !node.is_deleted) {
    absl::StrAppend(&s, "#", n.value(), " ", node.Decision().DebugString());
  } else {
    absl::StrAppend(&s, "#", n.value());
  }

  std::string true_letter = "t";
  std::string false_letter = "f";
  if (node.literal_index != kNoLiteralIndex && !node.is_deleted) {
    const Literal decision = node.Decision();
    if (assignment_.LiteralIsTrue(decision)) {
      true_letter = "T";
    }
    if (assignment_.LiteralIsFalse(decision)) {
      false_letter = "F";
    }
  }

  if (node.true_child < nodes_.size()) {
    absl::StrAppend(&s, " [", true_letter, ":#", node.true_child.value(), " ",
                    shifted_lb(node.true_objective), "]");
  } else {
    absl::StrAppend(&s, " [", true_letter, ":## ",
                    shifted_lb(node.true_objective), "]");
  }
  if (node.false_child < nodes_.size()) {
    absl::StrAppend(&s, " [", false_letter, ":#", node.false_child.value(), " ",
                    shifted_lb(node.false_objective), "]");
  } else {
    absl::StrAppend(&s, " [", false_letter, ":## ",
                    shifted_lb(node.false_objective), "]");
  }

  if (node.is_deleted) {
    absl::StrAppend(&s, " <D>");
  }
  if (NodeHasBasis(node)) {
    absl::StrAppend(&s, " <B>");
  }

  return s;
}

void LbTreeSearch::DebugDisplayTree(NodeIndex root) const {
  int num_nodes = 0;

  util_intops::StrongVector<NodeIndex, int> level(nodes_.size(), 0);
  std::vector<NodeIndex> to_explore = {root};
  while (!to_explore.empty()) {
    NodeIndex n = to_explore.back();
    to_explore.pop_back();

    ++num_nodes;
    const Node& node = nodes_[n];

    std::string s(level[n], ' ');
    absl::StrAppend(&s, NodeDebugString(n));
    LOG(INFO) << s;

    if (node.true_child < nodes_.size()) {
      to_explore.push_back(node.true_child);
      level[node.true_child] = level[n] + 1;
    }
    if (node.false_child < nodes_.size()) {
      to_explore.push_back(node.false_child);
      level[node.false_child] = level[n] + 1;
    }
  }
  LOG(INFO) << "num_nodes: " << num_nodes;
}

// Here we forget the whole search tree and restart.
//
// The idea is that the heuristic now has more information so it will likely
// take better decisions which will result in a smaller overall tree.
bool LbTreeSearch::FullRestart() {
  ++num_full_restarts_;
  num_decisions_taken_at_last_restart_ = num_decisions_taken_;
  num_nodes_in_tree_ = 0;
  nodes_.clear();
  current_branch_.clear();
  return sat_solver_->ResetToLevelZero();
}

void LbTreeSearch::MarkAsDeletedNodeAndUnreachableSubtree(Node& node) {
  --num_nodes_in_tree_;
  DCHECK(!node.is_deleted);
  node.is_deleted = true;
  DCHECK_NE(node.literal_index, kNoLiteralIndex);
  if (assignment_.LiteralIsTrue(Literal(node.literal_index))) {
    MarkSubtreeAsDeleted(node.false_child);
  } else {
    MarkSubtreeAsDeleted(node.true_child);
  }
}

void LbTreeSearch::MarkBranchAsInfeasible(Node& node, bool true_branch) {
  if (true_branch) {
    node.UpdateTrueObjective(kMaxIntegerValue);
    MarkSubtreeAsDeleted(node.true_child);
    node.true_child = NodeIndex(kint32max);
  } else {
    node.UpdateFalseObjective(kMaxIntegerValue);
    MarkSubtreeAsDeleted(node.false_child);
    node.false_child = NodeIndex(kint32max);
  }
}

void LbTreeSearch::MarkSubtreeAsDeleted(NodeIndex root) {
  std::vector<NodeIndex> to_delete{root};
  for (int i = 0; i < to_delete.size(); ++i) {
    const NodeIndex n = to_delete[i];
    if (n >= nodes_.size()) continue;
    if (nodes_[n].is_deleted) continue;

    --num_nodes_in_tree_;
    nodes_[n].is_deleted = true;

    to_delete.push_back(nodes_[n].true_child);
    to_delete.push_back(nodes_[n].false_child);
  }
}

std::string LbTreeSearch::SmallProgressString() const {
  const IntegerValue ub = shared_response_->GetInnerObjectiveUpperBound();
  int64_t num_closed_leaves = 0;
  int64_t num_open_leaves = 0;
  int64_t num_at_lb = 0;
  if (!current_branch_.empty()) {
    util_intops::StrongVector<NodeIndex, bool> seen(nodes_.size(), false);
    const IntegerValue root_obj = nodes_[current_branch_[0]].MinObjective();
    seen[current_branch_[0]] = true;
    for (NodeIndex i(0); i < nodes_.size(); ++i) {
      const Node& node = nodes_[i];
      if (node.is_deleted || node.IsLeaf()) continue;
      if (!seen[i]) continue;

      if (node.true_objective > ub) {
        ++num_closed_leaves;
      } else if (node.true_child < seen.size() &&
                 !nodes_[node.true_child].IsLeaf()) {
        seen[node.true_child] = true;
      } else {
        ++num_open_leaves;
        if (node.true_objective == root_obj) ++num_at_lb;
      }

      if (node.false_objective > ub) {
        ++num_closed_leaves;
      } else if (node.false_child < seen.size() &&
                 !nodes_[node.false_child].IsLeaf()) {
        seen[node.false_child] = true;
      } else {
        ++num_open_leaves;
        if (node.false_objective == root_obj) ++num_at_lb;
      }
    }
  }

  return absl::StrCat("nodes=", FormatCounter(num_nodes_in_tree_), "/",
                      FormatCounter(nodes_.size()),
                      " #closed=", FormatCounter(num_closed_leaves),
                      " #open=", FormatCounter(num_open_leaves),
                      " #lb=", FormatCounter(num_at_lb),
                      " rc=", FormatCounter(num_rc_detected_),
                      " decisions=", FormatCounter(num_decisions_taken_),
                      " @root=", FormatCounter(num_back_to_root_node_),
                      " restarts=", FormatCounter(num_full_restarts_),
                      " lp_iters=[", FormatCounter(num_lp_iters_at_level_zero_),
                      ", ", FormatCounter(num_lp_iters_save_basis_), ", ",
                      FormatCounter(num_lp_iters_first_branch_), ", ",
                      FormatCounter(num_lp_iters_dive_), "]");
}

std::function<void()> LbTreeSearch::UpdateLpIters(int64_t* counter) {
  if (lp_constraint_ == nullptr) return []() {};
  const int64_t old_num = lp_constraint_->total_num_simplex_iterations();
  return [old_num, counter, this]() {
    const int64_t new_num = lp_constraint_->total_num_simplex_iterations();
    *counter += new_num - old_num;
  };
}

bool LbTreeSearch::LevelZeroLogic() {
  ++num_back_to_root_node_;
  num_decisions_taken_at_last_level_zero_ = num_decisions_taken_;

  // Always run the LP when we are back at level zero.
  if (SaveLpBasisOption() && !current_branch_.empty()) {
    const auto cleanup =
        absl::MakeCleanup(UpdateLpIters(&num_lp_iters_at_level_zero_));
    EnableLpAndLoadBestBasis();
    if (!sat_solver_->FinishPropagation()) {
      return false;
    }
    SaveLpBasisInto(nodes_[current_branch_[0]]);
    lp_constraint_->EnablePropagation(false);
  }

  // Import the objective upper-bound.
  // We do that manually because we disabled objective import to not "pollute"
  // the objective lower_bound and still have local reason for objective
  // improvement.
  {
    const IntegerValue ub = shared_response_->GetInnerObjectiveUpperBound();
    if (integer_trail_->UpperBound(objective_var_) > ub) {
      if (!integer_trail_->Enqueue(
              IntegerLiteral::LowerOrEqual(objective_var_, ub), {}, {})) {
        sat_solver_->NotifyThatModelIsUnsat();
        return false;
      }
      if (!sat_solver_->FinishPropagation()) {
        return false;
      }
    }
  }

  // If the search has not just been restarted (in which case nodes_ would be
  // empty), and if we are at level zero (either naturally, or if the
  // backtrack level was set to zero in the above code), let's run a different
  // heuristic to decide whether to restart the search from scratch or not.
  //
  // We ignore small search trees.
  if (num_nodes_in_tree_ > 50) {
    // Let's count how many nodes have worse objective bounds than the best
    // known external objective lower bound.
    const IntegerValue latest_lb =
        shared_response_->GetInnerObjectiveLowerBound();
    int num_nodes = 0;
    int num_nodes_with_lower_objective = 0;
    for (const Node& node : nodes_) {
      if (node.is_deleted) continue;
      ++num_nodes;
      if (node.MinObjective() < latest_lb) num_nodes_with_lower_objective++;
    }
    DCHECK_EQ(num_nodes_in_tree_, num_nodes);
    if (num_nodes_with_lower_objective * 2 > num_nodes) {
      VLOG(2) << "lb_tree_search restart nodes: "
              << num_nodes_with_lower_objective << "/" << num_nodes << " : "
              << 100.0 * num_nodes_with_lower_objective / num_nodes << "%"
              << ", decisions:" << num_decisions_taken_;
      if (!FullRestart()) return false;
    }
  }

  return true;
}

void LbTreeSearch::AnalyzeLateObjectiveIncrease(
    int base_level, absl::Span<const Literal> reason,
    IntegerValue objective_lb) {
  if (base_level == 0 || reason.empty()) return;

  std::vector<Literal> decisions = sat_solver_->GetDecisionsFixing(reason);
  if (decisions.empty()) return;

  ++num_late_objective_increase_;
  const int bump_level = trail_->Info(decisions.back().Variable()).level;
  CHECK_GT(bump_level, 0);
  CHECK_LE(bump_level, base_level);
  CHECK_LE(bump_level, current_branch_.size());
  Node& n = nodes_[current_branch_[bump_level - 1]];

  CHECK_EQ(n.Decision().Variable(), decisions.back().Variable())
      << base_level << " " << bump_level;
  if (assignment_.LiteralIsTrue(n.Decision())) {
    VLOG(2) << bump_level << " " << base_level << " " << n.true_objective << " "
            << objective_lb;
    n.UpdateTrueObjective(objective_lb);
  } else {
    VLOG(2) << bump_level << " " << base_level << " " << n.false_objective
            << " " << objective_lb;
    n.UpdateFalseObjective(objective_lb);
  }
}

void LbTreeSearch::CheckBranchAndSolverInSync(int base_level) {
  CHECK_EQ(base_level, current_branch_.size());
  int expected_level = 1;
  for (const NodeIndex index : current_branch_) {
    CHECK(!nodes_[index].is_deleted);
    const Literal decision = nodes_[index].Decision();
    CHECK_EQ(trail_->Decisions()[expected_level - 1].literal.Variable(),
             decision.Variable())
        << expected_level << " base: " << base_level;
    CHECK_EQ(trail_->Info(decision.Variable()).level, expected_level++);
    if (assignment_.LiteralIsTrue(decision)) {
      CHECK_EQ(nodes_[index].true_objective, current_objective_lb_);
    } else {
      CHECK(assignment_.LiteralIsFalse(decision));
      CHECK_EQ(nodes_[index].false_objective, current_objective_lb_);
    }
  }
}

LbTreeSearch::DiveResult LbTreeSearch::Dive(
    int base_level, const std::function<void()>& feasible_solution_observer,
    absl::Span<const std::pair<std::vector<Literal>, IntegerValue>>
        candidates) {
  // Invariant: The current branch is fully assigned, and the solver is in
  // sync. And we are not on a "bad" path.
  if (DEBUG_MODE) CheckBranchAndSolverInSync(base_level);

  // TODO(user): Sometimes integer_trail_->LowerBound(objective_var_) <
  // current_objective_lb_; experiment with trying to dive for any objective
  // lower bound increase rather than trying to improve on the current global
  // bound.
  //
  // TODO(user): In multithread, this changes the behavior a lot since we
  // dive until we beat the best shared bound. Maybe we shouldn't do that.
  const IntegerValue lb_target = current_objective_lb_;

  DiveResult result;
  result.decisions = {};
  result.objective_lb = current_objective_lb_;
  result.new_base_level = trail_->CurrentDecisionLevel();

  // We are about to take a new decision, what we will do is dive until
  // the objective lower bound increases. We will then create a bunch of new
  // nodes in the tree.
  //
  // By analyzing the reason for the increase, we can create fewer nodes than
  // if we just followed the initial heuristic.
  std::vector<Literal> literals_part_of_highest_obj_lb;
  while (true) {
    // TODO(user): We sometimes branch on the objective variable, this should
    // probably be avoided.
    if (sat_solver_->ModelIsUnsat()) return result;

    if (integer_trail_->LowerBound(objective_var_) > lb_target) {
      const IntegerValue objective_lb =
          integer_trail_->LowerBound(objective_var_);
      // Analyze the reason for the increase.
      const std::vector<Literal> reason = integer_trail_->ReasonFor(
          IntegerLiteral::GreaterOrEqual(objective_var_, objective_lb));
      std::vector<Literal> decisions = ExtractDecisions(base_level, reason);

      // Bump activities.
      const IntegerValue obj_diff =
          objective_lb - integer_trail_->LevelZeroLowerBound(objective_var_);
      pseudo_costs_->UpdateBoolPseudoCosts(reason, obj_diff);
      sat_decision_->BumpVariableActivities(reason);
      if (!decisions.empty()) {
        sat_decision_->BumpVariableActivities(
            decisions,
            static_cast<double>(obj_diff.value()) / decisions.size());
      }
      sat_decision_->UpdateVariableActivityIncrement();

      // When this happens, it means we actually increased the objective at
      // an antecedent node in the tree; just bump that node and abort.
      if (decisions.empty()) {
        AnalyzeLateObjectiveIncrease(base_level, reason, objective_lb);
        result.objective_lb = objective_lb;
        return result;
      }
      CHECK_GT(sat_solver_->CurrentDecisionLevel(), base_level);

      result.decisions = std::move(decisions);
      result.objective_lb = objective_lb;
      return result;
    }

    // This might be set by our propagation/heuristic in this class.
    //
    // If not set, we will choose the next decision with the current search
    // heuristic, via SAT activities (but we bump them a bit differently in this
    // class).
    std::optional<Literal> next_decision;

    // If there is no "propagation", we will randomly pick the negation of one
    // of these.
    IntegerValue next_choice_lb = kMinIntegerValue;
    literals_part_of_highest_obj_lb.clear();

    // Propagation (like if we learned the clause).
    bool propagation = false;
    IntegerValue last_propagation_lb = kMinIntegerValue;
    for (const auto& [list, lb] : candidates) {
      int num_others = 0;
      bool skip = false;
      Literal last_other;
      for (const Literal lit : list) {
        if (assignment_.LiteralIsTrue(lit)) continue;
        if (assignment_.LiteralIsFalse(lit)) {
          skip = true;
          break;
        }
        ++num_others;
        last_other = lit;
      }
      if (skip) continue;

      if (lb > next_choice_lb) {
        literals_part_of_highest_obj_lb.clear();
        next_choice_lb = lb;
      }
      if (lb == next_choice_lb) {
        for (const Literal lit : list) {
          if (!assignment_.LiteralIsTrue(lit)) {
            literals_part_of_highest_obj_lb.push_back(lit);
          }
        }
      }

      if (num_others == 0) {
        // We have a conflict.
        std::vector<Literal> failing_clause = NegateLiterals(list);
        result.decisions = ExtractDecisions(base_level, failing_clause);
        result.objective_lb = lb;
        return result;
      }

      // Note that we don't break because if there is a conflict on the next
      // "candidates", we want to use it instead.
      if (num_others == 1 && (!propagation || lb > last_propagation_lb)) {
        next_decision = last_other.Negated();
        propagation = true;
        last_propagation_lb = lb;
      }
    }

    if (!propagation && !literals_part_of_highest_obj_lb.empty() &&
        trail_->CurrentDecisionLevel() == result.new_base_level) {
      // Pick a random choice from the ones that gave the highest lb.
      next_decision =
          literals_part_of_highest_obj_lb
              [absl::Uniform<int>(random_, 0,
                                  literals_part_of_highest_obj_lb.size())]
                  .Negated();
    }

    LiteralIndex decision;
    if (next_decision != std::nullopt &&
        !assignment_.LiteralIsAssigned(*next_decision)) {
      decision = next_decision->Index();
    } else {
      CHECK(!propagation);
      if (!search_helper_->GetDecision(search_heuristic_, &decision)) {
        result.new_base_level =
            std::min(result.new_base_level, trail_->CurrentDecisionLevel());
        if (trail_->CurrentDecisionLevel() < base_level) {
          return result;
        }
        continue;
      }
    }

    // No new decision: search done.
    if (time_limit_->LimitReached()) return result;
    if (decision == kNoLiteralIndex) {
      // We should be at optimal!
      feasible_solution_observer();
      if (integer_trail_->LowerBound(objective_var_) <= current_objective_lb_) {
        result.found_optimal = true;
      }
      return result;
    }

    // Invariant: [base_level, result.new_base_level] only contains
    // propagations.
    CHECK_LE(result.new_base_level, trail_->CurrentDecisionLevel());
    num_decisions_taken_++;
    const int old_level = trail_->CurrentDecisionLevel();
    if (!search_helper_->TakeDecision(Literal(decision))) {
      result.new_base_level =
          std::min(result.new_base_level, trail_->CurrentDecisionLevel());
      return result;  // UNSAT.
    }

    // If we propagated something without conflict from result.new_base_level,
    // increase it.
    if (propagation && old_level == result.new_base_level &&
        trail_->CurrentDecisionLevel() == result.new_base_level + 1) {
      result.new_base_level = trail_->CurrentDecisionLevel();
    }
    result.new_base_level =
        std::min(result.new_base_level, trail_->CurrentDecisionLevel());

    if (trail_->CurrentDecisionLevel() < base_level) {
      // TODO(user): It would be nice to mark some node as infeasible if
      // this is the case. However this could happen after many decisions and
      // we realize with the lp that one of them should have been fixed
      // earlier, without any infeasibility in the current branch.
      return result;
    }
  }
}

SatSolver::Status LbTreeSearch::Search(
    const std::function<void()>& feasible_solution_observer) {
  if (!sat_solver_->ResetToLevelZero()) {
    return sat_solver_->UnsatStatus();
  }

  // We currently restart the search tree from scratch from time to time:
  // - Initially, every kNumDecisionsBeforeInitialRestarts, for at most
  //   kMaxNumInitialRestarts times.
  // - Every time we backtrack to level zero, we count how many nodes are worse
  //   than the best known objective lower bound. If this is true for more than
  //   half of the existing nodes, we restart and clear all nodes. If this
  //   happens during the initial restarts phase, it resets the above counter
  //   and uses 1 of the available initial restarts.
  //
  // This has 2 advantages:
  //   - It allows our "pseudo-cost" to kick in and experimentally result in
  //     smaller trees down the road.
  //   - It removes large inefficient search trees.
  //
  // TODO(user): a strong branching initial start, or allowing a few decisions
  // per node might be a better approach.
  //
  // TODO(user): It would also be cool to exploit the reason for the LB increase
  // even more.
  const int kMaxNumInitialRestarts =
      params_->lb_tree_search_num_initial_restarts();
  const int64_t kNumDecisionsBeforeInitialRestarts = 1000;

  // If some branches already have a good lower bound, no need to call the LP
  // on those.
  watcher_->SetStopPropagationCallback([this] {
    return integer_trail_->LowerBound(objective_var_) > current_objective_lb_;
  });

  while (!time_limit_->LimitReached() && !shared_response_->ProblemIsSolved()) {
    VLOG(2) << "LOOP " << sat_solver_->CurrentDecisionLevel();

    // Each time we are back here, we bump the activities of the variables that
    // are part of the objective lower bound reason.
    //
    // Note that this is why we prefer not to increase the level zero lower
    // bound of objective_var_ with the tree root lower bound, so we can exploit
    // more reasons.
    //
    // TODO(user): This is slightly different than bumping each time we
    // push a decision that results in an LB increase. This is also called on
    // backjump for instance.
    const IntegerValue obj_diff =
        integer_trail_->LowerBound(objective_var_) -
        integer_trail_->LevelZeroLowerBound(objective_var_);
    if (obj_diff > 0) {
      std::vector<Literal> reason =
          integer_trail_->ReasonFor(IntegerLiteral::GreaterOrEqual(
              objective_var_, integer_trail_->LowerBound(objective_var_)));

      // TODO(user): We also need to update pseudo cost on conflict.
      pseudo_costs_->UpdateBoolPseudoCosts(reason, obj_diff);
      sat_decision_->BumpVariableActivities(reason);
      sat_decision_->UpdateVariableActivityIncrement();
    }

    // Propagate upward in the tree the new objective lb.
    if (!current_branch_.empty()) {
      // Our branch is always greater or equal to the level.
      // We increase the objective_lb of the current node if needed.
      {
        const int current_level = sat_solver_->CurrentDecisionLevel();
        const IntegerValue current_objective_lb =
            integer_trail_->LowerBound(objective_var_);
        if (DEBUG_MODE) {
          CHECK_LE(current_level, current_branch_.size());
          for (int i = 0; i < current_level; ++i) {
            CHECK(!nodes_[current_branch_[i]].is_deleted);
            CHECK(assignment_.LiteralIsAssigned(
                nodes_[current_branch_[i]].Decision()));
          }
        }
        if (current_level < current_branch_.size()) {
          nodes_[current_branch_[current_level]].UpdateObjective(
              current_objective_lb);
        }

        // Minor optim: sometimes, because of the LP and cuts, the reason for
        // objective_var_ only contains lower level literals, so we can exploit
        // that.
        //
        // TODO(user): No point checking that if the objective lb wasn't
        // assigned at this level.
        //
        // TODO(user): Exploit the reasons further.
        if (current_objective_lb >
            integer_trail_->LevelZeroLowerBound(objective_var_)) {
          const std::vector<Literal> reason =
              integer_trail_->ReasonFor(IntegerLiteral::GreaterOrEqual(
                  objective_var_, current_objective_lb));
          int max_level = 0;
          for (const Literal l : reason) {
            max_level = std::max<int>(
                max_level,
                sat_solver_->LiteralTrail().Info(l.Variable()).level);
          }
          if (max_level < current_level) {
            nodes_[current_branch_[max_level]].UpdateObjective(
                current_objective_lb);
          }
        }
      }

      // Propagate upward any new bounds.
      for (int level = current_branch_.size(); --level > 0;) {
        UpdateParentObjective(level);
      }
    }

    if (SaveLpBasisOption()) {
      // We disable LP automatic propagation and only enable it:
      // - at root node
      // - when we go to a new branch.
      lp_constraint_->EnablePropagation(false);
    }
    if (sat_solver_->ModelIsUnsat()) return sat_solver_->UnsatStatus();

    // This will import other workers' bounds if we are back to level zero.
    // It might also decide to restart.
    if (!search_helper_->BeforeTakingDecision()) {
      return sat_solver_->UnsatStatus();
    }

    // This is the current bound we try to improve. We cache it here to avoid
    // getting the lock many times and it is also easier to follow the code if
    // this is assumed constant for one iteration. Take the max with our locally
    // proven bound so FullRestart() within a chunk does not regress to a stale
    // synchronized bound when always_synchronize is false.
    current_objective_lb_ = std::max(
        current_objective_lb_, shared_response_->GetInnerObjectiveLowerBound());
    const IntegerValue ub =
        std::min(integer_trail_->LevelZeroUpperBound(objective_var_),
                 shared_response_->GetInnerObjectiveUpperBound());
    if (!current_branch_.empty()) {
      nodes_[current_branch_[0]].UpdateObjective(current_objective_lb_);
      for (int i = 1; i < current_branch_.size(); ++i) {
        UpdateObjectiveFromParent(i);
      }

      // If the root lb increased, update global shared objective lb.
      const IntegerValue bound = nodes_[current_branch_[0]].MinObjective();
      if (bound > current_objective_lb_) {
        shared_response_->UpdateInnerObjectiveBounds(
            absl::StrCat(name_, " (", SmallProgressString(), ") "), bound,
            integer_trail_->LevelZeroUpperBound(objective_var_));
        current_objective_lb_ = bound;
        if (VLOG_IS_ON(3)) DebugDisplayTree(current_branch_[0]);
      }
    }
    if (current_objective_lb_ > ub) {
      return SatSolver::INFEASIBLE;
    }

    // Forget the whole tree and restart.
    // We will do it periodically at the beginning of the search each time we
    // cross the kNumDecisionsBeforeInitialRestarts decisions since the last
    // restart. This will happen at most kMaxNumInitialRestarts times.
    if (num_decisions_taken_ >= num_decisions_taken_at_last_restart_ +
                                    kNumDecisionsBeforeInitialRestarts &&
        num_full_restarts_ < kMaxNumInitialRestarts) {
      VLOG(2) << "lb_tree_search (initial_restart " << SmallProgressString()
              << ")";
      if (!FullRestart()) return sat_solver_->UnsatStatus();
      continue;
    }

    // Periodic backtrack to level zero so we can import bounds.
    if (num_decisions_taken_ >=
        num_decisions_taken_at_last_level_zero_ + 10000) {
      if (!sat_solver_->ResetToLevelZero()) {
        return sat_solver_->UnsatStatus();
      }
    }

    // Backtrack if needed.
    //
    // Our algorithm stops exploring a branch as soon as its objective lower
    // bound is greater than the root lower bound. We then backtrack to the
    // first node in the branch that is not yet closed under this bound.
    //
    // TODO(user): If we remember how far we can backjump for both true/false
    // branch, we could be more efficient.
    while (current_branch_.size() > sat_solver_->CurrentDecisionLevel() + 1 ||
           (current_branch_.size() > 1 &&
            nodes_[current_branch_.back()].MinObjective() >
                current_objective_lb_)) {
      current_branch_.pop_back();
    }

    // Backtrack the solver to be in sync with current_branch_.
    {
      const int backtrack_level =
          std::max(0, static_cast<int>(current_branch_.size()) - 1);
      sat_solver_->Backtrack(backtrack_level);
      if (!sat_solver_->FinishPropagation()) {
        return sat_solver_->UnsatStatus();
      }
      if (sat_solver_->CurrentDecisionLevel() < backtrack_level) {
        continue;
      }
    }

    if (sat_solver_->CurrentDecisionLevel() == 0) {
      if (!LevelZeroLogic()) {
        return sat_solver_->UnsatStatus();
      }
    }

    // Some invariants here.
    if (DEBUG_MODE) {
      CHECK_LE(sat_solver_->CurrentDecisionLevel(), current_branch_.size());
      for (int i = 0; i < sat_solver_->CurrentDecisionLevel(); ++i) {
        CHECK_EQ(trail_->Decisions()[i].literal.Variable(),
                 nodes_[current_branch_[i]].Decision().Variable());
      }
    }

    // Dive on the known tree: Follow the branch with lowest objective.
    // Note that we do not create new nodes here.
    //
    // TODO(user): If we have new information and our current objective bound
    // is higher than any bound in a whole subtree, we might want to just
    // restart this subtree exploration?
    while (true) {
      const int size = current_branch_.size();
      const int level = sat_solver_->CurrentDecisionLevel();

      // Invariants are tricky:
      // current_branch_ contains one entry per decision taken + the last one
      // which we are about to take. If we don't have the last entry, it means
      // we are about to take a new decision.
      DCHECK(size == level || size == level + 1);
      if (size == level) break;  // Take new decision.

      const NodeIndex node_index = current_branch_[level];
      Node& node = nodes_[node_index];
      DCHECK_GT(node.true_child, node_index);
      DCHECK_GT(node.false_child, node_index);

      // If the bound of this node is high, restart the main loop.
      node.UpdateObjective(std::max(
          current_objective_lb_, integer_trail_->LowerBound(objective_var_)));
      if (node.MinObjective() > current_objective_lb_) break;
      DCHECK_EQ(node.MinObjective(), current_objective_lb_) << level;

      // This will be set to the next node index.
      NodeIndex n;
      DCHECK(!node.is_deleted);
      node.literal_index =
          binary_implication_graph_->RepresentativeOf(node.Decision()).Index();
      const Literal node_literal = node.Decision();

      // If the variable is already fixed, we bypass the node and connect
      // its parent directly to the relevant child.
      //
      // TODO(user): Shall we keep this literal somewhere in case the
      // propagation does not repropagate it next time?
      if (assignment_.LiteralIsAssigned(node_literal)) {
        IntegerValue new_lb;
        if (assignment_.LiteralIsTrue(node_literal)) {
          n = node.true_child;
          new_lb = node.true_objective;
        } else {
          n = node.false_child;
          new_lb = node.false_objective;
        }
        MarkAsDeletedNodeAndUnreachableSubtree(node);

        // We jump directly to the subnode.
        // Else we will change the root.
        current_branch_.pop_back();
        if (!current_branch_.empty()) {
          const NodeIndex parent = current_branch_.back();
          DCHECK(!nodes_[parent].is_deleted);
          const Literal parent_literal = nodes_[parent].Decision();
          if (assignment_.LiteralIsTrue(parent_literal)) {
            nodes_[parent].true_child = n;
            nodes_[parent].UpdateTrueObjective(new_lb);
          } else {
            DCHECK(assignment_.LiteralIsFalse(parent_literal));
            nodes_[parent].false_child = n;
            nodes_[parent].UpdateFalseObjective(new_lb);
          }
          if (new_lb > current_objective_lb_) {
            // This is probably not needed.
            if (n < nodes_.size() && !nodes_[n].IsLeaf()) {
              current_branch_.push_back(n);
              nodes_[n].UpdateObjective(new_lb);
            }
            break;
          }
        } else {
          if (n >= nodes_.size()) {
            // We never explored the other branch, so we can just clear all
            // nodes.
            num_nodes_in_tree_ = 0;
            nodes_.clear();
          } else if (nodes_[n].IsLeaf()) {
            // Keep the saved basis.
            num_nodes_in_tree_ = 1;
            Node root = std::move(nodes_[n]);
            nodes_.clear();
            nodes_.push_back(std::move(root));
            n = NodeIndex(0);
          } else {
            // We always make sure the root is at zero.
            // The root is no longer at zero, that might cause issues.
            // Cleanup.
          }
        }
      } else {
        // See if we have better bounds using the current LP state.
        ExploitReducedCosts(current_branch_[level]);
        if (node.MinObjective() > current_objective_lb_) break;

        // If both lower bounds are the same, we pick the literal branch. We do
        // that because this is the polarity that was chosen by the SAT
        // heuristic in the first place. We tried random, it doesn't seem to
        // work as well.
        num_decisions_taken_++;
        const bool choose_true = node.true_objective <= node.false_objective;
        Literal next_decision;
        if (choose_true) {
          n = node.true_child;
          next_decision = node_literal;
        } else {
          n = node.false_child;
          next_decision = node_literal.Negated();
        }

        // If we are taking this branch for the first time, we enable the LP and
        // make sure we solve it before taking the decision. This allows having
        // proper pseudo-costs, and also being incremental for the decision we
        // are about to take.
        //
        // We also enable the LP if we have no basis info for this node.
        if (SaveLpBasisOption() &&
            (n >= nodes_.size() || !NodeHasBasis(node))) {
          const auto cleanup =
              absl::MakeCleanup(UpdateLpIters(&num_lp_iters_save_basis_));

          VLOG(1) << "~~~~";
          EnableLpAndLoadBestBasis();
          const int level = sat_solver_->CurrentDecisionLevel();
          if (!sat_solver_->FinishPropagation()) {
            return sat_solver_->UnsatStatus();
          }
          if (sat_solver_->CurrentDecisionLevel() < level) {
            node.UpdateObjective(kMaxIntegerValue);
            break;
          }

          // The decision might have become assigned, in which case we loop.
          if (assignment_.LiteralIsAssigned(next_decision)) {
            continue;
          }

          SaveLpBasisInto(node);

          // If we are not at the end, disable the LP propagation.
          if (n < nodes_.size()) {
            lp_constraint_->EnablePropagation(false);
          }
        }

        // Skip intermediate LP solves while re-descending internal nodes of the
        // existing tree, and re-enable LP propagation once we reach a leaf.
        if (!SaveLpBasisOption() && lp_constraint_ != nullptr) {
          const bool is_internal = (n < nodes_.size() && !nodes_[n].IsLeaf());
          lp_constraint_->EnablePropagation(!is_internal);
        }

        // Take the decision.
        const auto cleanup =
            absl::MakeCleanup(UpdateLpIters(&num_lp_iters_first_branch_));
        DCHECK(!assignment_.LiteralIsAssigned(next_decision));
        search_helper_->TakeDecision(next_decision);

        // Conflict?
        if (current_branch_.size() != sat_solver_->CurrentDecisionLevel()) {
          MarkBranchAsInfeasible(node, choose_true);
          break;
        }

        // Update the proper field and abort the dive if we crossed the
        // threshold.
        const IntegerValue lb = integer_trail_->LowerBound(objective_var_);
        if (choose_true) {
          node.UpdateTrueObjective(lb);
        } else {
          node.UpdateFalseObjective(lb);
        }

        if (n < nodes_.size()) {
          nodes_[n].UpdateObjective(lb);
        } else if (SaveLpBasisOption()) {
          SaveLpBasisInto(nodes_[CreateNewEmptyNodeIfNeeded()]);
        }

        if (lb > current_objective_lb_) break;
      }

      if (VLOG_IS_ON(2)) {
        shared_response_->LogMessageWithThrottling(
            "TreeS", absl::StrCat(" (", SmallProgressString(), ")"));
      }

      if (n < nodes_.size() && !nodes_[n].IsLeaf()) {
        current_branch_.push_back(n);
      } else {
        break;
      }
    }

    // Re-enable LP propagation if it was disabled while descending internal
    // nodes (e.g., on conflict, literal bypass, or an already-closed node).
    if (!SaveLpBasisOption() && lp_constraint_ != nullptr &&
        !lp_constraint_->PropagationIsEnabled()) {
      lp_constraint_->EnablePropagation(true);
      if (sat_solver_->ModelIsUnsat()) return sat_solver_->UnsatStatus();
      if (current_branch_.size() == sat_solver_->CurrentDecisionLevel()) {
        const auto cleanup =
            absl::MakeCleanup(UpdateLpIters(&num_lp_iters_first_branch_));
        if (!sat_solver_->FinishPropagation()) {
          return sat_solver_->UnsatStatus();
        }
      }
    }

    // If a conflict occurred, we will backtrack.
    if (current_branch_.size() != sat_solver_->CurrentDecisionLevel()) {
      continue;
    }

    // Some invariants here.
    CHECK_LE(sat_solver_->CurrentDecisionLevel(), current_branch_.size());
    for (int i = 0; i < sat_solver_->CurrentDecisionLevel(); ++i) {
      CHECK_EQ(trail_->Decisions()[i].literal.Variable(),
               nodes_[current_branch_[i]].Decision().Variable());
    }

    // This test allows not taking a decision when the branch is already closed
    // (i.e. the true branch or false branch lb is high enough). Adding it
    // basically changes if we take the decision later when we explore the
    // branch or right now.
    //
    // I feel taking it later is better. It also avoids creating unneeded nodes.
    // It does change the behavior on a few problems though. For instance on
    // irp.mps.gz, the search works better without this, whatever the random
    // seed. Not sure why, maybe it creates more diversity?
    //
    // Another difference is that if the search is done and we have a feasible
    // solution, we will not report it because of this test (except if we are
    // at the optimal).
    if (integer_trail_->LowerBound(objective_var_) > current_objective_lb_) {
      const IntegerValue obj_lb = integer_trail_->LowerBound(objective_var_);
      const std::vector<Literal> reason = integer_trail_->ReasonFor(
          IntegerLiteral::GreaterOrEqual(objective_var_, obj_lb));
      AnalyzeLateObjectiveIncrease(trail_->CurrentDecisionLevel(), reason,
                                   obj_lb);
      continue;
    }

    // TODO(user): The code is hard to follow. Fix and merge that with test
    // below.
    if (!current_branch_.empty()) {
      const Node& final_node = nodes_[current_branch_.back()];
      if (assignment_.LiteralIsTrue(final_node.Decision())) {
        CHECK(final_node.true_child >= nodes_.size() ||
              nodes_[final_node.true_child].IsLeaf());
        if (final_node.true_objective > current_objective_lb_) {
          continue;
        }
      } else {
        DCHECK(assignment_.LiteralIsFalse(final_node.Decision()));
        CHECK(final_node.false_child >= nodes_.size() ||
              nodes_[final_node.false_child].IsLeaf());
        if (final_node.false_objective > current_objective_lb_) {
          continue;
        }
      }
    }

    if (DEBUG_MODE) CheckBranchAndSolverInSync(trail_->CurrentDecisionLevel());

    const auto cleanup = absl::MakeCleanup(UpdateLpIters(&num_lp_iters_dive_));

    if (current_branch_.empty()) {
      VLOG(2) << "DIVE from empty tree";
    } else {
      VLOG(2) << "DIVE from " << NodeDebugString(current_branch_.back());
    }

    if (SaveLpBasisOption() && !lp_constraint_->PropagationIsEnabled()) {
      // This reuses or creates a node to store the basis.
      const NodeIndex index = CreateNewEmptyNodeIfNeeded();

      EnableLpAndLoadBestBasis();
      const int level = sat_solver_->CurrentDecisionLevel();
      if (!sat_solver_->FinishPropagation()) {
        return sat_solver_->UnsatStatus();
      }

      // Loop on backtrack or bound improvement.
      if (sat_solver_->CurrentDecisionLevel() < level) {
        Node& node = nodes_[index];
        node.UpdateObjective(kMaxIntegerValue);
        continue;
      }

      SaveLpBasisInto(nodes_[index]);

      const IntegerValue obj_lb = integer_trail_->LowerBound(objective_var_);
      if (obj_lb > current_objective_lb_) {
        nodes_[index].UpdateObjective(obj_lb);
        if (!current_branch_.empty()) {
          Node& parent_node = nodes_[current_branch_.back()];
          const Literal node_literal = parent_node.Decision();
          DCHECK(assignment_.LiteralIsAssigned(node_literal));
          if (assignment_.LiteralIsTrue(node_literal)) {
            parent_node.UpdateTrueObjective(obj_lb);
          } else {
            parent_node.UpdateFalseObjective(obj_lb);
          }
        }
        continue;
      }
    }

    const int base_level = sat_solver_->CurrentDecisionLevel();
    bool restart_main_loop = false;

    // Collect candidate decision sets after base_level that increase the
    // objective. Intuitively, this is similar to letting the SAT solver run in
    // a subtree to prove that its objective must increase.
    std::vector<std::pair<std::vector<Literal>, IntegerValue>> candidates;

    // This is quadratic, but we don't really care too much here.
    const auto add_with_dup_removal = [this, &candidates](
                                          std::vector<Literal> new_decisions,
                                          IntegerValue new_lb) {
      bool duplicate = false;
      for (auto& [decisions, lb] : candidates) {
        if (decisions == new_decisions) {
          lb = std::max(lb, new_lb);
          duplicate = true;
          break;
        }
      }
      if (duplicate) {
        ++num_duplicate_in_dive_;
      } else {
        candidates.push_back({std::move(new_decisions), new_lb});
      }
    };

    // Hopefully we have enough randomness to try various trajectories, and we
    // also force the first decision in a dive to be the negation of one of the
    // literals that explained the highest objective increase.
    bool closed = false;
    int backtrack_level = base_level;
    const int limit = std::max(1, params_->lb_tree_search_num_dives());
    for (int i = 0; i < limit; ++i) {
      CHECK_GE(backtrack_level, base_level);
      CHECK_GE(sat_solver_->CurrentDecisionLevel(), backtrack_level);

      if (sat_solver_->CurrentDecisionLevel() > backtrack_level) {
        if (!sat_solver_->BacktrackAndPropagateReimplications(
                backtrack_level)) {
          return sat_solver_->UnsatStatus();
        }
        if (trail_->CurrentDecisionLevel() < base_level) {
          restart_main_loop = true;
          break;
        }
      }

      auto [new_decisions, new_lb, new_base_level, found_optimal] =
          Dive(base_level, feasible_solution_observer, candidates);
      if (found_optimal) return SatSolver::FEASIBLE;
      if (time_limit_->LimitReached()) return SatSolver::LIMIT_REACHED;
      backtrack_level = new_base_level;

      // We say that the subtree is "closed" if we managed to improve the lower
      // bound with only "propagation". Note that if resolution is false, this
      // fact might not be directly visible.
      if (new_base_level == trail_->CurrentDecisionLevel()) closed = true;

      bool run_resolution =
          !new_decisions.empty() && params_->lb_tree_search_use_resolution();
      while (run_resolution && !new_decisions.empty()) {
        run_resolution = false;

        const std::vector<Literal> further_extension =
            ExtractDecisions(base_level, NegateLiterals(new_decisions),
                             /*go_to_last_level_decision=*/true);
        if (further_extension.empty()) {
          add_with_dup_removal(new_decisions, new_lb);

          // Note that we must not call AnalyzeLateObjectiveIncrease() with
          // NegateLiterals(new_decisions) as the reason here: the candidate
          // "new_decisions => objective >= new_lb" was derived by
          // ExtractDecisions(base_level, ...), which drops all the literals
          // assigned at a level <= base_level from its reason, so it only
          // holds under the full base_level prefix. GetDecisionsFixing() on
          // new_decisions alone can return a level < base_level, and bumping
          // the node there would attach the bound to a too-shallow subtree
          // and report an invalid objective lower bound. The empty candidate
          // added below after the loop already bumps the branch at
          // base_level.
          new_decisions.clear();
          break;
        }

        const int last_level =
            trail_->Info(further_extension.back().Variable()).level;
        CHECK_GT(last_level, 0);
        const Literal last_decision =
            trail_->Decisions()[last_level - 1].literal;
        CHECK_EQ(further_extension.back(), last_decision);

        // See if last_decision was propagated; if yes, we can resolve the
        // clause.
        std::vector<Literal> propagated_reason;
        IntegerValue propagated_lb;
        bool resolve = false;
        for (const auto& [list, lb] : candidates) {
          for (const Literal lit : list) {
            if (assignment_.LiteralIsTrue(lit)) {
              if (trail_->Info(lit.Variable()).level >= last_level) {
                resolve = false;
                break;
              }
            } else {
              if (lit != last_decision.Negated()) {
                resolve = false;
                break;
              } else {
                resolve = true;
              }
            }
          }
          if (resolve) {
            propagated_reason = list;
            propagated_lb = lb;
            break;
          }
        }
        if (resolve) {
          // We still remember the "clause" before resolution; that should help
          // our heuristic once all candidates are collected.
          add_with_dup_removal(new_decisions, new_lb);
          if (new_decisions.back() != last_decision) {
            add_with_dup_removal(further_extension, new_lb);
          }

          std::vector<Literal> failing_clause;
          for (const Literal lit : further_extension) {
            failing_clause.push_back(lit.Negated());
          }
          failing_clause.pop_back();
          for (const Literal lit : propagated_reason) {
            if (lit != last_decision.Negated()) {
              failing_clause.push_back(lit.Negated());
            }
          }
          absl::c_sort(failing_clause);
          failing_clause.erase(
              std::unique(failing_clause.begin(), failing_clause.end()),
              failing_clause.end());

          new_decisions = ExtractDecisions(base_level, failing_clause);
          new_lb = std::min(new_lb, propagated_lb);
          run_resolution = true;
        }
      }

      // If the subtree was "closed", then the resolution should have ended up
      // in an empty "new_decisions".
      if (params_->lb_tree_search_use_resolution()) {
        CHECK(!closed || new_decisions.empty());
      }

      // If we get duplicate diving decisions, do not add them again.
      add_with_dup_removal(new_decisions, new_lb);

      if (sat_solver_->ModelIsUnsat()) return sat_solver_->UnsatStatus();
      if (trail_->CurrentDecisionLevel() <= base_level) {
        restart_main_loop = true;
        break;
      }

      // An empty decisions vector means the objective increase was propagated
      // after the fact at base_level or earlier, so we need to pick another
      // branch to explore, and we will not expand the tree further here.
      if (closed || new_decisions.empty()) break;
    }
    if (restart_main_loop) continue;

    // First backtrack to base level, then propagate and construct the
    // branch at the same time.
    if (sat_solver_->CurrentDecisionLevel() > base_level) {
      if (!sat_solver_->BacktrackAndPropagateReimplications(base_level)) {
        return sat_solver_->UnsatStatus();
      }
    }
    if (sat_solver_->ModelIsUnsat()) return sat_solver_->UnsatStatus();
    if (trail_->CurrentDecisionLevel() < base_level) continue;

    // Filter candidates to remove assigned literals.
    FilterAndSortCandidates(candidates);

    if (candidates.empty()) continue;
    if (candidates.front().first.empty()) {
      ++num_closed_dives_empty_;

      // First make sure we update the bound of the current branch.
      const IntegerValue new_lb = candidates.front().second;
      BumpObjectiveOfCurrentBranch(new_lb);

      // Continue if this branch is closed but we haven't gone back to level
      // zero to update the objective upper bound yet.
      if (new_lb > shared_response_->GetInnerObjectiveUpperBound()) {
        continue;
      }

      if (candidates.size() == 1) continue;
    }

    // First algo: Our dive "closed" the branch via propagation, and we know the
    // objective will increase. We will create a single branch where all
    // alternatives increase the objective.
    //
    // TODO(user): Also do that when we don't have a fully closed branch?
    // TODO(user): Create a more complex subtree than a single branch.
    // TODO(user): How to minimize the size of the branch we create? Like if
    // there is a lot of non-relevant propagation, we shouldn't need to add
    // them first in the branch.
    if (closed || candidates.front().first.empty()) {
      ExpandBranchUsingPropagation(base_level, candidates);

      // Loop if we had a conflict.
      if (current_branch_.size() != trail_->CurrentDecisionLevel()) {
        continue;
      }

      // This is true if expansion heuristic didn't increase the branch at all.
      // In that case we will use the other heuristic, otherwise we continue.
      if (current_branch_.size() <= base_level) {
        ++num_closed_dives_issues_;
      } else {
        continue;
      }
    }

    // Filter candidates to remove assigned literals.
    FilterAndSortCandidates(candidates);

    // This could happen if the propagated part excludes all the tried branches.
    if (candidates.empty()) continue;

    // Pick a branch so we don't waste the computation done, even if that will
    // increase the number of open leaves.
    ExpandBranchByPickingOneCandidate(candidates);
  }

  return SatSolver::LIMIT_REACHED;
}

void LbTreeSearch::FilterAndSortCandidates(
    std::vector<std::pair<std::vector<Literal>, IntegerValue>>& candidates) {
  int new_size = 0;
  for (const auto& [decisions, obj_lb] : candidates) {
    bool keep = true;
    std::vector<Literal> new_decisions;
    for (const Literal lit : decisions) {
      if (assignment_.LiteralIsFalse(lit)) {
        keep = false;
        break;
      } else if (!assignment_.LiteralIsTrue(lit)) {
        new_decisions.push_back(lit);
      }
    }
    if (!keep) continue;
    candidates[new_size++] = {std::move(new_decisions), obj_lb};
  }
  candidates.resize(new_size);

  // Sort by size and then by decreasing objective lower bound.
  std::sort(candidates.begin(), candidates.end(),
            [](const std::pair<std::vector<Literal>, IntegerValue>& a,
               const std::pair<std::vector<Literal>, IntegerValue>& b) {
              if (a.first.size() != b.first.size()) {
                return a.first.size() < b.first.size();
              }
              return a.second > b.second;
            });
}

void LbTreeSearch::BumpObjectiveOfCurrentBranch(IntegerValue objective_lb) {
  if (current_branch_.empty()) {
    if (objective_lb > current_objective_lb_) {
      shared_response_->UpdateInnerObjectiveBounds(
          absl::StrCat(name_, " (", SmallProgressString(), ") "), objective_lb,
          integer_trail_->LevelZeroUpperBound(objective_var_));
      current_objective_lb_ = objective_lb;
    }
    return;
  }

  Node& node = nodes_[current_branch_.back()];
  const Literal last_decision = node.Decision();
  if (assignment_.LiteralIsTrue(last_decision)) {
    if (objective_lb > node.true_objective) {
      node.UpdateTrueObjective(objective_lb);
    }
  } else {
    CHECK(assignment_.LiteralIsFalse(last_decision));
    if (objective_lb > node.false_objective) {
      node.UpdateFalseObjective(objective_lb);
    }
  }
}

// TODO(user): Rather than create a single branch, we could create a full
// subtree.
void LbTreeSearch::ExpandBranchUsingPropagation(
    int base_level,
    absl::Span<const std::pair<std::vector<Literal>, IntegerValue>>
        candidates) {
  ++num_closed_dives_;
  IntegerValue current_branch_lb = current_objective_lb_;
  std::vector<std::pair<Literal, IntegerValue>> propagations;
  for (int i = 0; i < candidates.size(); i++) {
    // Inspect the learned clauses from the dive to see what we can
    // "propagate". Any negation of the propagated literal will increase the
    // objective.
    //
    // TODO(user): We could filter the list as we go to improve the complexity,
    // but this is not on the hot loop.
    propagations.clear();
    for (const auto& [list, lb] : candidates) {
      int num_others = 0;
      Literal last_other;
      for (const Literal lit : list) {
        if (!assignment_.LiteralIsTrue(lit)) {
          ++num_others;
          last_other = lit;
        }
      }

      if (num_others == 0) {
        current_branch_lb = std::max(current_branch_lb, lb);
      } else if (num_others == 1 && !assignment_.LiteralIsFalse(last_other)) {
        propagations.push_back({last_other, lb});
      }
    }

    // This can happen if the new propagation we did below didn't push the
    // objective lower bound even though the one we did during Dive() did.
    // This can happen because of the LP. But since we remembered the actual
    // objective increase, we don't need to go further and can just update
    // our branch.
    if (current_branch_lb > current_objective_lb_) {
      BumpObjectiveOfCurrentBranch(current_branch_lb);
    }

    if (propagations.empty()) break;

    // If we can propagate both lit and lit.Negated(), we decide to take
    // that decision, and stop the branch there.
    absl::flat_hash_map<Literal, IntegerValue> prop_to_bound;
    for (const auto [lit, obj_lb] : propagations) {
      prop_to_bound[lit] = obj_lb;
    }
    for (const auto [lit, obj_lb] : propagations) {
      const auto it = prop_to_bound.find(lit.Negated());
      if (it == prop_to_bound.end()) continue;
      current_branch_lb =
          std::max(current_branch_lb, std::min(obj_lb, it->second));
    }
    BumpObjectiveOfCurrentBranch(current_branch_lb);

    Literal decision;
    IntegerValue objective_lb = kMinIntegerValue;
    for (const auto [lit, lb] : propagations) {
      if (lb > objective_lb) {
        decision = lit;
        objective_lb = lb;
      }
    }
    CHECK_NE(objective_lb, kMinIntegerValue);

    // We don't want to grow the branch if the bound we computed is lower
    // than its parent. Note that both < and <= make sense here, it is just a
    // different heuristic. It seems < is better on MIPLIB though.
    if (objective_lb < current_branch_lb) break;

    // We know that if we push "decision" we increase the objective.
    AppendNewNodeToCurrentBranch(base_level + i, decision);
    nodes_[current_branch_.back()].UpdateTrueObjective(objective_lb);
    ExploitReducedCosts(current_branch_.back());

    // Now take the other branch.
    num_decisions_taken_++;
    if (!search_helper_->TakeDecision(decision.Negated())) return;
    if (trail_->CurrentDecisionLevel() != base_level + i + 1) return;
    if (integer_trail_->LowerBound(objective_var_) > current_objective_lb_) {
      current_branch_lb = std::max(current_branch_lb,
                                   integer_trail_->LowerBound(objective_var_));
      nodes_[current_branch_.back()].UpdateFalseObjective(current_branch_lb);
    }
  }

  // TODO(user): We should probably save the basis in more cases.
  //
  // TODO(user): This assumes all the branch is assigned, which is not
  // necessarily the case now, so we need to test for it. We should
  // probably revisit this to save the basis as we compute the best branch
  // to add above.
  if (SaveLpBasisOption() &&
      trail_->CurrentDecisionLevel() == current_branch_.size()) {
    SaveLpBasisInto(nodes_[CreateNewEmptyNodeIfNeeded()]);
  }
}

void LbTreeSearch::ExpandBranchByPickingOneCandidate(
    absl::Span<const std::pair<std::vector<Literal>, IntegerValue>>
        candidates) {
  ++num_open_dives_;

  // This will be used to sort the list so that literals that can be propagated
  // with fewer decisions are first.
  absl::flat_hash_map<Literal, int> lit_to_min_size;
  for (const auto& [decisions, obj_lb] : candidates) {
    for (const Literal lit : decisions) {
      auto [it, inserted] = lit_to_min_size.insert({lit, decisions.size()});
      if (!inserted) {
        it->second = std::min<int>(it->second, decisions.size());
      }
    }
  }

  // Heuristic: select one of the options as a branch.
  std::vector<Literal> selected;
  double selected_score = -1.0;
  IntegerValue selected_obj_lb = kMinIntegerValue;

  for (auto [decision_to_test, obj_lb] : candidates) {
    absl::c_sort(decision_to_test, [&lit_to_min_size](Literal a, Literal b) {
      const auto it_a = lit_to_min_size.find(a.Negated());
      const auto it_b = lit_to_min_size.find(b.Negated());
      const int score_a = it_a == lit_to_min_size.end() ? 1000 : it_a->second;
      const int score_b = it_b == lit_to_min_size.end() ? 1000 : it_b->second;
      return score_a < score_b;
    });

    // In the branch "decision_to_test" of size n, try to evaluate the objective
    // lb in all n + 1 open nodes, as well as the min of all alternatives in
    // overall_branch_lb.
    absl::flat_hash_set<Literal> in_branch;
    IntegerValue overall_branch_lb = obj_lb;
    double score =
        static_cast<double>((obj_lb - current_objective_lb_).value());
    for (const Literal d : decision_to_test) {
      in_branch.insert(d);

      IntegerValue alternative_lb = current_objective_lb_;
      for (const auto& [decisions, lb] : candidates) {
        if (decisions.size() > in_branch.size()) continue;
        int num_positive = 0;
        int num_negative = 0;
        Literal last_negative;
        for (const Literal lit : decisions) {
          if (in_branch.contains(lit)) {
            ++num_positive;
          } else if (in_branch.contains(lit.Negated())) {
            ++num_negative;
            last_negative = lit;
          }
        }

        if (num_negative == 1 && num_positive + 1 == decisions.size() &&
            last_negative == d.Negated()) {
          alternative_lb = std::max(alternative_lb, lb);
        }
      }
      overall_branch_lb = std::min(overall_branch_lb, alternative_lb);
      score +=
          static_cast<double>((alternative_lb - current_objective_lb_).value());
    }

    // Bump current branch lower bound.
    if (overall_branch_lb > current_objective_lb_ && !current_branch_.empty()) {
      Node& n = nodes_[current_branch_.back()];
      if (assignment_.LiteralIsTrue(n.Decision())) {
        n.UpdateTrueObjective(overall_branch_lb);
      } else {
        CHECK(assignment_.LiteralIsFalse(n.Decision()));
        n.UpdateFalseObjective(overall_branch_lb);
      }
    }

    // We use the average objective increase of the n + 1 branches.
    score /= decision_to_test.size() + 1;

    if (score > selected_score) {
      selected = std::move(decision_to_test);
      selected_obj_lb = obj_lb;
      selected_score = score;
    }
  }

  // Create one node per new decision and propagate right away.
  // The idea behind doing the full propagation is that we can exploit a bit
  // better the information we have before backtrack.
  DCHECK_EQ(current_branch_.size(), trail_->CurrentDecisionLevel());
  for (Literal d : selected) {
    if (assignment_.LiteralIsTrue(d)) continue;
    if (assignment_.LiteralIsFalse(d)) break;

    IntegerValue true_branch_lb = current_objective_lb_;
    IntegerValue false_branch_lb = current_objective_lb_;
    for (const auto& [decisions, lb] : candidates) {
      int num_others = 0;
      Literal last_other;
      for (const Literal lit : decisions) {
        if (!assignment_.LiteralIsTrue(lit)) {
          ++num_others;
          last_other = lit;
        }
      }
      if (num_others == 0) {
        true_branch_lb = std::max(true_branch_lb, lb);
        false_branch_lb = std::max(false_branch_lb, lb);
      } else if (num_others == 1) {
        if (last_other == d) {
          true_branch_lb = std::max(true_branch_lb, lb);
        } else if (last_other == d.Negated()) {
          false_branch_lb = std::max(false_branch_lb, lb);
        }
      }
    }

    if (d == selected.back()) {
      // In the rare case where propagation does not repropagate.
      true_branch_lb = std::max(true_branch_lb, selected_obj_lb);

      // On the last decision, prefer to leave the solver on the lower branch.
      if (false_branch_lb < true_branch_lb) {
        d = d.Negated();
        std::swap(true_branch_lb, false_branch_lb);
      }
    }

    const int current_level = trail_->CurrentDecisionLevel();
    AppendNewNodeToCurrentBranch(current_level, d);
    ExploitReducedCosts(current_branch_.back());

    num_decisions_taken_++;
    if (!search_helper_->TakeDecision(d)) return;
    if (trail_->CurrentDecisionLevel() != current_level + 1) return;

    Node& node = nodes_[current_branch_.back()];
    true_branch_lb =
        std::max(true_branch_lb, integer_trail_->LowerBound(objective_var_));
    node.UpdateTrueObjective(true_branch_lb);
    node.UpdateFalseObjective(false_branch_lb);
  }
}

std::vector<Literal> LbTreeSearch::ExtractDecisions(
    int base_level, absl::Span<const Literal> conflict,
    bool go_to_last_level_decision) {
  std::vector<int> num_per_level(sat_solver_->CurrentDecisionLevel() + 1, 0);
  std::vector<bool> is_marked;
  for (const Literal l : conflict) {
    const AssignmentInfo& info = trail_->Info(l.Variable());
    if (info.level <= base_level) continue;
    num_per_level[info.level]++;
    if (info.trail_index >= is_marked.size()) {
      is_marked.resize(info.trail_index + 1);
    }
    is_marked[info.trail_index] = true;
  }

  std::vector<Literal> result;
  if (is_marked.empty()) return result;
  for (int i = is_marked.size() - 1; i >= 0; --i) {
    if (!is_marked[i]) continue;

    const Literal l = (*trail_)[i];
    const AssignmentInfo& info = trail_->Info(l.Variable());
    if (info.level <= base_level) break;
    if (num_per_level[info.level] == 1) {
      if (!go_to_last_level_decision || !result.empty() ||
          info.type == AssignmentType::kSearchDecision) {
        result.push_back(l);
        continue;
      }
    }

    // Expand.
    num_per_level[info.level]--;
    for (const Literal new_l : trail_->Reason(l.Variable())) {
      const AssignmentInfo& new_info = trail_->Info(new_l.Variable());
      if (new_info.level <= base_level) continue;
      if (is_marked[new_info.trail_index]) continue;
      is_marked[new_info.trail_index] = true;
      num_per_level[new_info.level]++;
    }
  }

  // We prefer to keep the same order.
  std::reverse(result.begin(), result.end());

  // Tricky: this is a bit messy but important.
  for (Literal& lit : result) {
    lit = binary_implication_graph_->RepresentativeOf(lit);
  }
  return result;
}

LbTreeSearch::NodeIndex LbTreeSearch::CreateNewEmptyNodeIfNeeded() {
  NodeIndex n(0);
  if (current_branch_.empty()) {
    if (nodes_.empty()) {
      ++num_nodes_in_tree_;
      nodes_.emplace_back(current_objective_lb_);
    } else {
      DCHECK_EQ(nodes_.size(), 1);
    }
  } else {
    const NodeIndex parent = current_branch_.back();
    DCHECK(!nodes_[parent].is_deleted);
    const Literal parent_literal = nodes_[parent].Decision();
    if (assignment_.LiteralIsTrue(parent_literal)) {
      if (nodes_[parent].true_child >= nodes_.size()) {
        n = NodeIndex(nodes_.size());
        ++num_nodes_in_tree_;
        nodes_[parent].true_child = NodeIndex(nodes_.size());
        nodes_.emplace_back(current_objective_lb_);
      } else {
        n = nodes_[parent].true_child;
      }
      nodes_[parent].UpdateTrueObjective(current_objective_lb_);
    } else {
      DCHECK(assignment_.LiteralIsFalse(parent_literal));
      if (nodes_[parent].false_child >= nodes_.size()) {
        n = NodeIndex(nodes_.size());
        ++num_nodes_in_tree_;
        nodes_[parent].false_child = NodeIndex(nodes_.size());
        nodes_.emplace_back(current_objective_lb_);
      } else {
        n = nodes_[parent].false_child;
      }
      nodes_[parent].UpdateFalseObjective(current_objective_lb_);
    }
  }
  DCHECK(!nodes_[n].is_deleted);
  DCHECK_EQ(nodes_[n].literal_index, kNoLiteralIndex);
  return n;
}

void LbTreeSearch::AppendNewNodeToCurrentBranch(int base_level,
                                                Literal decision) {
  // Make sure the decision is a representative.
  decision = binary_implication_graph_->RepresentativeOf(decision);

  NodeIndex n(nodes_.size());
  if (current_branch_.empty()) {
    if (nodes_.empty()) {
      ++num_nodes_in_tree_;
      nodes_.emplace_back(current_objective_lb_);
    } else {
      DCHECK_EQ(nodes_.size(), 1);
      n = 0;
    }
  } else {
    const NodeIndex parent = current_branch_.back();
    DCHECK(!nodes_[parent].is_deleted);
    const Literal parent_literal = nodes_[parent].Decision();
    if (current_branch_.size() > base_level ||
        assignment_.LiteralIsTrue(parent_literal)) {
      if (nodes_[parent].true_child < nodes_.size()) {
        n = nodes_[parent].true_child;
      } else {
        ++num_nodes_in_tree_;
        nodes_.emplace_back(current_objective_lb_);
        nodes_[parent].true_child = n;
      }
      nodes_[parent].UpdateTrueObjective(current_objective_lb_);
    } else {
      DCHECK(assignment_.LiteralIsFalse(parent_literal));
      if (nodes_[parent].false_child < nodes_.size()) {
        n = nodes_[parent].false_child;
      } else {
        ++num_nodes_in_tree_;
        nodes_.emplace_back(current_objective_lb_);
        nodes_[parent].false_child = n;
      }
      nodes_[parent].UpdateFalseObjective(current_objective_lb_);
    }
  }
  DCHECK_LT(n, nodes_.size());
  DCHECK_EQ(nodes_[n].literal_index, kNoLiteralIndex) << " issue " << n;
  nodes_[n].SetDecision(decision);
  nodes_[n].UpdateObjective(current_objective_lb_);
  current_branch_.push_back(n);
}

// Looking at the reduced costs, we can already have a bound for one of the
// branches. Increasing the corresponding objective can save some branches,
// and also allow for a more incremental LP solving since we do less
// back-and-forth.
//
// TODO(user): The code to recover that is a bit convoluted. Alternatively
// Maybe we should do a "fast" propagation without the LP in each branch.
// That will work as long as we keep these optimal LP constraints around
// and propagate them.
//
// TODO(user): Incorporate this in the heuristic so we choose more Booleans
// inside these LP explanations?
void LbTreeSearch::ExploitReducedCosts(NodeIndex n) {
  if (lp_constraint_ == nullptr) return;

  // TODO(user): we could consider earlier constraints instead of just
  // looking at the last one, but experiments didn't really show a big
  // gain.
  const auto& cts = lp_constraint_->OptimalConstraints();
  if (cts.empty()) return;
  const std::unique_ptr<IntegerSumLE128>& rc = cts.back();

  // Note that this returns literals EQUIVALENT to the node.literal, not just
  // implied by it. We need that for correctness.
  int num_tests = 0;
  Node& node = nodes_[n];
  DCHECK(!node.is_deleted);
  const Literal node_literal = node.Decision();

  // This can happen if we have re-implication and propagation...
  if (assignment_.LiteralIsAssigned(node_literal)) return;

  for (const IntegerLiteral integer_literal :
       integer_encoder_->GetIntegerLiterals(node_literal)) {
    // To avoid a bad corner case. Not sure it ever triggers.
    if (++num_tests > 10) break;

    const std::pair<IntegerValue, IntegerValue> bounds =
        rc->ConditionalLb(integer_literal, objective_var_);
    if (bounds.first > node.false_objective) {
      ++num_rc_detected_;
      node.UpdateFalseObjective(bounds.first);
    }
    if (bounds.second > node.true_objective) {
      ++num_rc_detected_;
      node.UpdateTrueObjective(bounds.second);
    }
  }
}

}  // namespace sat
}  // namespace operations_research
